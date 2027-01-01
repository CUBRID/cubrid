/*
 * Copyright 2008 Search Solution Corporation
 * Copyright 2016 CUBRID Corporation
 *
 *  Licensed under the Apache License, Version 2.0 (the "License");
 *  you may not use this file except in compliance with the License.
 *  You may obtain a copy of the License at
 *
 *      http://www.apache.org/licenses/LICENSE-2.0
 *
 *  Unless required by applicable law or agreed to in writing, software
 *  distributed under the License is distributed on an "AS IS" BASIS,
 *  WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 *  See the License for the specific language governing permissions and
 *  limitations under the License.
 *
 */

/*
 * btree_sort.c - External sort dedicated to the b+tree bulk loader (CBRD-27235)
 *
 * This is the index-build copy of the external sort engine that used to be shared with the query
 * processor (external_sort.c).  It sorts the (key, OID) records produced by btree_sort_get_next ()
 * and feeds them to btree_construct_leafs (), either serially or through the parallel index-leaf
 * pipeline (per-worker sector scans -> per-worker runs -> key-range shards -> parallel leaf build).
 *
 * Everything the query processor needs but the index build does not (SORT_ELIM_DUP merge, top-N limit,
 * ORDER BY / GROUP BY / ANALYTIC parallel arms, trace statistics) is intentionally absent.
 *
 * The in-memory run sorters live in btree_sort_<name>.cpp behind BTSORT_RUN_SORTER (btree_sort.h);
 * btsort_run_pick_sorter () picks one per index build.
 */

#ident "$Id$"

#include "config.h"

#include <stdio.h>
#include <string.h>
#include <stddef.h>
#include <stdlib.h>
#include <math.h>

#include "error_manager.h"
#include "system_parameter.h"
#include "memory_alloc.h"
#include "memory_segment.h"
#include "work_memory.h"
#include "btree.h"
#include "btree_sort.h"
#include "btree_sort_radix.hpp"
#include "btree_load.h"
#include "object_domain.h"
#include "object_primitive.h"
#include "language_support.h"
#include "file_manager.h"
#include "heap_file.h"
#include "page_buffer.h"
#include "log_manager.h"
#include "disk_manager.h"
#include "overflow_file.h"
#include "boot_sr.h"
#if defined(SERVER_MODE)
#include "connection_error.h"
#endif /* SERVER_MODE */
#include "server_support.h"
#include "thread_entry_task.hpp"
#include "thread_manager.hpp"
#include "object_representation.h"
#include "px_worker_manager.hpp"
#include "px_callable_task.hpp"
#include "xasl.h"
#include "xasl_unpack_info.hpp"
#include "alloc_error.hpp"
#include "ftab_set.hpp"
#include <functional>
#include "perf_monitor.h"
#include "scope_exit.hpp"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* The placeholder of a record in the multipage file: a BIGONE header and the record's VPID */
#define BTSORT_BIGONE_REC_SIZE  (BTSORT_REC_HEADER_SIZE + (int) sizeof (VPID))
#define BTSORT_BIGONE_VPID(rec) ((VPID *) BTSORT_REC_BODY (rec))

/* Lower limit on the number of input (and of output) files of a merge pass; the temp file count is twice this.
 * Fewer than two input files cannot merge. */
#define BTSORT_MIN_HALF_FILES      2

/* Initial size of the dynamic array that keeps the file contents list */
#define BTSORT_INITIAL_DYN_ARRAY_SIZE 30

/* Expansion Ratio of the dynamic array that keeps the file contents list */
#define BTSORT_EXPAND_DYN_ARRAY_RATIO 1.5

/* Largest record an empty run page accepts: the aligned offset past the header that
 * btsort_spage_initialize leaves, less the slot and the alignment waste find_free charges. */
#define BTSORT_MAXREC_LENGTH             \
        ((ssize_t) DB_ALIGN_BELOW (DB_PAGESIZE - DB_ALIGN ((int) sizeof (BTSORT_SPAGE_HEADER), \
                                                          (int) INT_ALIGNMENT) \
                                   - (int) sizeof (BTSORT_PAGE_SLOT), (int) INT_ALIGNMENT))

/* Smallest record area worth offering to the input function: below it the sort buffer counts as
 * full and the run is flushed. A record that stores its class OID is never shorter than this, any
 * other one only 8 bytes shorter. */
#define BTSORT_MIN_REC_AREA  ((ssize_t) (BTSORT_REC_HEADER_SIZE + 2 * OR_OID_SIZE + (int) INT_ALIGNMENT))

#define BTSORT_MAX_PARALLEL	PRM_MAX_PARALLELISM
/* Runs the workers of a parallel sort leave to the main thread, at most: it merges them itself, or the shard put
 * cuts them into key ranges (btsort_px_slice_runs_index_leaf). A worker leaves the runs of its last pass when their
 * count times the number of workers is no more than this, so that all workers together never leave more, and merges
 * them into one result run otherwise. Leaving saves the workers a pass over their runs; merging keeps the fan-in of
 * the main thread's merge small. With an int key and limited I/O, leaving was faster up to 47 runs, merging from
 * 71 on. */
#define BTSORT_PX_LEADER_FANIN	64
/* a worker that does not leave its runs leaves one result run: the bound holds only for no more workers than it */
static_assert (BTSORT_MAX_PARALLEL <= BTSORT_PX_LEADER_FANIN, "the workers may leave more runs than the leader takes");
/* Pages of the sort buffer a worker of a parallel build sorts in, at least. A smaller slice makes more runs and more
 * merge passes, so a smaller buffer takes fewer workers. The default buffer has a slice for BTSORT_MAX_PARALLEL. */
#define BTSORT_PX_MIN_WORKER_BUFFERS	128
#define BTSORT_IS_PARALLEL(t)	((t)->px_parallel_num > 1)

// *INDENT-OFF*
#define BTSORT_EXECUTE_PARALLEL(num, px_sort_param, function)  \
    do {                          \
	for (int i = 0; i < num; i++) {				\
	    parallel_query::callable_task * task =		\
	       shmem_new_unlimited (SHMEM_ID_THREAD_MGR, parallel_query::callable_task, sort_param->px_worker_manager, \
	          [p = &px_sort_param[i]] (THREAD_ENTRY &thrd) { \
	            if (p->qctx != NULL) { workmem_qctx_attach (p->qctx); } \
	            auto px_qctx_guard = make_scope_exit ([p] () { \
	              if (p->qctx != NULL) { workmem_qctx_detach (p->qctx); } \
	              if (p->ori_sort_param != NULL && p->ori_sort_param->px_active_workers != NULL) { \
	                p->ori_sort_param->px_active_workers->fetch_sub (1, std::memory_order_release); \
	              } \
	            }); \
	            function (thrd, p); \
	          });	\
	    if (task == NULL) {					\
	        er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (parallel_query::callable_task)); \
	        pthread_mutex_lock (sort_param->px_mtx);	\
	        for (int j = i; j < num; j++) {			\
	            px_sort_param[j].px_status = BTSORT_PX_ERR_FAILED; \
	        }						\
	        pthread_mutex_unlock (sort_param->px_mtx);	\
	        break;						\
	    }							\
	    sort_param->px_active_workers->fetch_add (1, std::memory_order_relaxed); \
	    sort_param->px_worker_manager->push_task(task);	\
	  }	\
    } while (0)
// *INDENT-ON*

#define BTSORT_WAIT_PARALLEL(parallel_num, sort_param, px_sort_param) \
    do {                          \
	  pthread_mutex_lock (sort_param->px_mtx); \
      while (1) \
	{ \
	  int done = true;  \
	  for (int i = 0; i < parallel_num; i++)  \
	    {  \
	      if (px_sort_param[i].px_status == BTSORT_PX_PROGRESS)  \
		{  \
		  done = false; \
		  break; \
		} \
	      else if (px_sort_param[i].px_status == BTSORT_PX_ERR_FAILED) \
		{ \
		  error = ER_FAILED; \
		} \
	    } \
	  if (done) \
	    { \
	      break; \
	    } \
	  pthread_cond_wait (sort_param->complete_cond, sort_param->px_mtx); \
	} \
      pthread_mutex_unlock (sort_param->px_mtx); \
      sort_param->px_worker_manager->wait_workers (); \
      assert (sort_param->px_active_workers->load (std::memory_order_acquire) == 0); \
    } while (0)

enum btsort_px_status
{
  BTSORT_PX_ERR_FAILED = -1,
  BTSORT_PX_DONE = 0,
  BTSORT_PX_PROGRESS
};
typedef enum btsort_px_status BTSORT_PX_STATUS;

enum btsort_parallel_type
{
  BTSORT_PX_SINGLE = 0,
  BTSORT_PX_MAIN_IN_PARALLEL = 1,
  BTSORT_PX_THREAD_IN_PARALLEL
};
typedef enum btsort_parallel_type BTSORT_PARALLEL_TYPE;

typedef struct btsort_file_contents BTSORT_FILE_CONTENTS;
struct btsort_file_contents
{				/* runs of one temp file, in file order: a queue over a dynamic array */
  int *num_pages;		/* Dynamic array whose elements keep the sizes of the runs contained in the file in
				 * terms of number of slotted pages it occupies */
  int num_slots;		/* Total number of elements the array has */
  int first_run;		/* The index of the array element keeping the size of the first run of the file. */
  int last_run;			/* The index of the array element keeping the size of the last run of the file. */
};

/* Pages of the first run of a temp file. The merge takes off the pages it reads, so during a pass this is what is
 * left of the run. */
#define BTSORT_FIRST_RUN_PAGES_LEFT(contents) ((contents)->num_pages[(contents)->first_run])

typedef struct btsort_index_shard BTSORT_INDEX_SHARD;
struct btsort_index_shard
{
  int start_page;
  int start_slot;
  int end_page;
  int end_slot;
};
typedef struct btsort_px_merge_input BTSORT_PX_MERGE_INPUT;
struct btsort_px_merge_input
{
  VFID temp;			/* source worker run */
  int npages;			/* run length in pages */
  BTSORT_INDEX_SHARD range;	/* this shard's [start, end) slice of the run */
  FILE_FIND_NTH_CURSOR cursor;	/* this shard's page lookup position in the run above. every shard owns its own
				 * BTSORT_PX_MERGE_INPUT array, so shards reading the same run do not share it. */
};

/* the index_cmpdisk () of a type (pr_type::index_cmpdisk_function_type) */
typedef DB_VALUE_COMPARE_RESULT BTSORT_CMPDISK_FUNC (void *, void *, TP_DOMAIN *, int, int, int *);

/* the argument of the comparator btsort_pick_compare () picks */
typedef struct btsort_cmp_arg BTSORT_CMP_ARG;
struct btsort_cmp_arg
{
  SORT_ARGS *sort_args;
  TP_DOMAIN *key_type;
  bool is_desc;			/* a key of one column runs down */
  BTSORT_CMPDISK_FUNC *cmpdisk;	/* a key of one column: the index_cmpdisk () of its type */

  /* a VARCHAR or a CHAR key: the comparison of its collation, and whether it ignores trailing spaces */
  LANG_COLLATION *coll;
  int (*fastcmp) (const LANG_COLLATION *, const unsigned char *, int, const unsigned char *, int, bool);
  bool ti;
};

typedef struct btsort_param BTSORT_PARAM;
struct btsort_param
{
  VFID *temp;			/* Temporary file identifiers; temp_slots entries */
  /* Where the previous page lookup landed in each temp file's user page table. Sorting walks a temp file in page
   * order, so remembering the position turns each lookup into a single page access instead of a walk of the whole
   * table. This lives in BTSORT_PARAM because every parallel worker gets its own copy, which is what makes it usable
   * while several workers read the same file. Reset it whenever temp[i] changes. */
  FILE_FIND_NTH_CURSOR *temp_cursor;	/* temp_slots entries */
  VFID multipage_file;		/* Temporary file for multi page sorting records */
  BTSORT_FILE_CONTENTS *file_contents;	/* Contents of each temporary file; temp_slots entries */

  bool tde_encrypted;		/* whether related temp files are encrypted (TDE) or not */

  char *internal_memory;	/* Internal_memory used for internal sorting phase and as input/output buffers for temp
				 * files during merging phase */
  size_t internal_memory_bytes;	/* Allocated byte size of internal_memory */
  workmem_area_t wm_area;	/* Tunable work memory reservation */
  int tot_runs;			/* Total number of runs */
  int tot_buffers;		/* Size of internal memory used in terms of number of buffers it occupies */
  int tot_tempfiles;		/* Total number of temporary files */
  int temp_slots;		/* Entries of temp, temp_cursor and file_contents: the tot_tempfiles the sort was set up
				 * with (btsort_alloc_temp_slots) */
  int half_files;		/* Half number of temporary files */
  int in_half;			/* Which half of temp files is for input */

  /* Comparison function to use in the internal sorting and the merging phases */
  BTSORT_CMP_FUNC *cmp_fn;
  void *cmp_arg;

  /* The sorter of the in-memory runs */
  const BTSORT_RUN_SORTER *sorter;

  /* input function to apply on temporary records */
  BTSORT_GET_FUNC *get_fn;
  void *get_arg;

  /* output function to apply on temporary records */
  BTSORT_PUT_FUNC *put_fn;
  void *put_arg;

  /* Estimated number of pages in each temp file (used in initialization) */
  int tmp_file_pgs;

  /* Data sectors of the heaps the sort reads, 0 if unknown; a temp file takes a sector at least, so the sort makes no
   * more files than that (see btsort_get_num_half_tmpfiles) */
  int data_sects;

  /* total number of recordes */
  unsigned int total_numrecs;

  /* support parallelism */
  BTSORT_PX_STATUS px_status;
  THREAD_ENTRY *px_orig_thread_p;
  BTSORT_PARAM *ori_sort_param;
  int px_parallel_num;
    parallel_query::worker_manager * px_worker_manager;
    cuberr::context * main_error_context;
  bool px_error_published;	/* first-error-wins guard: set (under px_mtx) by the first failing worker that
				 * publishes its error context into main_error_context; later failures keep quiet
				 * so the root cause is not overwritten (lives on the main BTSORT_PARAM only) */
  BTSORT_PX_MERGE_INPUT *px_merge_inputs;	/* index-leaf shard put: key-range slice of each worker run */
  int px_merge_n_inputs;
  UINT64 *px_stats;		/* statistics of the workers that ran on this slot (sort, then index-leaf), handed over
				 * as each ends; btsort's cleanup merges them into the main thread once all are done */
#if defined(SERVER_MODE)
  workmem_query_ctx_t *qctx;
    std::atomic < int >*px_active_workers;
  pthread_mutex_t *px_mtx;	/* px_status mutex */
  pthread_cond_t *complete_cond;	/* complete condition */
#endif
  HL_HEAPID qctx_hid;
};

/* One input of the external merge phase: the first run of a temp file, a window of sectsize pages over it, and the
 * smallest record that window currently exposes. The file may belong to another sort's parameters: the main thread
 * of a parallel sort merges the runs of the workers' files (btsort_merge_px_runs). */
typedef struct btsort_merge_input BTSORT_MERGE_INPUT;
struct btsort_merge_input
{
  VFID *vfid;			/* the temp file the run is read from */
  FILE_FIND_NTH_CURSOR *temp_cursor;	/* page lookup position in that file */
  BTSORT_FILE_CONTENTS *file_contents;	/* its run list; the first run is the one being consumed */
  int file_next_page;		/* page of the file the next section load reads */
  char *sectaddr;		/* first page of the input section */
  int sectsize;			/* pages of the input section */
  char *cur_pgptr;		/* current page: the cur_page_idx-th of the section */
  int cur_page_idx;		/* index of the current page in the section */
  int loaded_pages;		/* pages of the run read into the section, sectsize at most */
  int cur_slotid;		/* slot of the current record on the current page */
  int cur_page_nrecs;		/* records on the current page */
  RECDES rec;			/* smallest record of this input: the record at cur_slotid of cur_pgptr */
  RECDES long_rec;		/* the long record rec stands for when rec is a BIGONE placeholder */
};

/* The output section of the external merge phase: the pages the output run is assembled in before they are written
 * to the output file */
typedef struct btsort_merge_output BTSORT_MERGE_OUTPUT;
struct btsort_merge_output
{
  char *sectaddr;		/* first page of the output section */
  int sectsize;			/* pages of the output section */
  char *cur_pgptr;		/* current page: the cur_page_idx-th of the section */
  int cur_page_idx;		/* index of the current page in the section */
  int file_idx;			/* output file receiving the run */
  int run_written_pages;	/* pages of the run written to the file so far */
};

/* State of the external merge phase (btsort_exphase_merge) */
typedef struct btsort_merge_ctx BTSORT_MERGE_CTX;
struct btsort_merge_ctx
{
  BTSORT_PARAM *sort_param;
  int act_infiles;		/* inputs: in a pass, the input files that still hold a run, the first act_infiles of
				 * the input half */
  BTSORT_MERGE_INPUT *in;	/* the inputs; half_files entries in a pass */

  int out_half;			/* first output file of the pass: 0 or half_files */
  BTSORT_MERGE_OUTPUT out;	/* the output section */

  int *file_next_page;		/* page of each output temp file the pass writes next; tot_tempfiles entries */

  int *heap;			/* min-heap of the active inputs, ordered by their smallest records; heap[0] is the
				 * input holding the minimum record; half_files entries */
  RECDES tail_long_rec;		/* long record behind the last record of the min input's page when that record is
				 * a BIGONE placeholder; grown and reused like the inputs' long_rec */
  bool page_tail_is_min;	/* false: must find the min record; true: the last record of the min input's page is
				 * not above any other input's smallest record, so the rest of the page is output
				 * without comparing */
};

typedef struct btsort_spage_header BTSORT_SPAGE_HEADER;
struct btsort_spage_header
{
  INT16 nslots;			/* Number of allocated slots for the page */
  INT16 nrecs;			/* Number of records on page */
  INT16 alignment;		/* Alignment for records. */
  INT16 tfree;			/* Total free space on page */
  INT16 foffset;		/* Byte offset from the beginning of the page to the first free byte area on the page. */
};

/* One slot of a run page: where the record starts in the page. */
typedef INT16 BTSORT_PAGE_SLOT;

/* the length bits of the record header reach every record that fits in a run page
 * (BTSORT_MAXREC_LENGTH) */
static_assert (IO_MAX_PAGE_SIZE - sizeof (BTSORT_SPAGE_HEADER) - sizeof (BTSORT_PAGE_SLOT) <= BTSORT_REC_MAX_LENGTH,
	       "the record of a full run page must fit in the length field of its header");

/************************************************************************/
/* Run page and record section                                          */
/************************************************************************/

static void btsort_spage_initialize (PAGE_PTR pgptr);
static INT16 btsort_spage_get_numrecs (PAGE_PTR pgptr);
static INT16 btsort_spage_find_free (PAGE_PTR pgptr, BTSORT_PAGE_SLOT ** sptr, INT16 length, INT16 * space);
static INT16 btsort_spage_insert (PAGE_PTR pgptr, RECDES * recdes);
static SCAN_CODE btsort_spage_get_record (PAGE_PTR pgptr, INT16 slotid, RECDES * recdes, bool peek_p);
STATIC_INLINE int btsort_compare_keys (const void *first, const void *second, void *arg)
  __attribute__ ((ALWAYS_INLINE));
static int btsort_compare_records (const void *first, const void *second, void *arg);
static int btsort_compare_column (const void *first, const void *second, void *arg);
static bool btsort_get_uncompressed_string (char *key, unsigned char **str, int *size);
static int btsort_compare_string (const void *first, const void *second, void *arg);
static BTSORT_CMP_FUNC *btsort_pick_compare (SORT_ARGS * sort_args, BTSORT_CMP_ARG * cmp_arg);
static char *btsort_retrieve_longrec (THREAD_ENTRY * thread_p, RECDES * address, RECDES * memory);

/************************************************************************/
/* Sort entry section                                                   */
/************************************************************************/

static void btsort_log_build_summary (const BTSORT_PARAM * sort_param, const BTSORT_PARAM * px_sort_param);
static int btsort_listfile_internal (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param);
static void btsort_return_used_resources (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param,
					  BTSORT_PARALLEL_TYPE parallel_type);

/************************************************************************/
/* Run generation section                                               */
/************************************************************************/

static const BTSORT_RUN_SORTER *btsort_run_pick_sorter (const SORT_ARGS * sort_args);
static int btsort_inphase_sort (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param, BTSORT_GET_FUNC * get_fn,
				void *get_arg, unsigned int *total_numrecs);
static int btsort_run_flush (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param, int out_file, int *cur_page,
			     char *output_buffer, const BTSORT_RUN_SORTER * sorter, BTSORT_RUN * run);

#if defined(SERVER_MODE)
/************************************************************************/
/* Parallel sort section                                                */
/************************************************************************/

static int btsort_compute_parallel_degree (int parallelism, int n_data_pages);
static int btsort_check_parallelism (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param);
static int btsort_start_parallelism (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param);
static int btsort_copy_sort_param (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param,
				   int parallel_num);
static void btsort_listfile_execute (cubthread::entry & thread_ref, BTSORT_PARAM * sort_param);
static void btsort_px_initialize_stats (THREAD_ENTRY * thread_p);
static void btsort_px_hand_over_stats (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param);
static int btsort_end_parallelism (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param);
static void btsort_retire_px_temp_files (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, int parallel_num);
#endif /* SERVER_MODE */

/************************************************************************/
/* External merge section                                               */
/************************************************************************/

static const RECDES *btsort_merge_resolve_rec (const RECDES * rec, const RECDES * long_rec);
STATIC_INLINE int btsort_merge_fetch_slot (THREAD_ENTRY * thread_p, char *pgbuf, int slot, RECDES * rec,
					   RECDES * long_rec) __attribute__ ((ALWAYS_INLINE));
static int btsort_merge_count_active_infiles (const BTSORT_PARAM * sort_param);
static int btsort_merge_count_pass_runs (const BTSORT_PARAM * sort_param, int act_infiles);
static int btsort_merge_prepare_outfiles (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param, int out_half,
					  bool put_to_caller);
static void btsort_merge_assign_sections (BTSORT_MERGE_CTX * ctx, bool put_to_caller);
static void btsort_merge_reset_out_section (BTSORT_MERGE_CTX * ctx);
static void btsort_merge_bind_input (BTSORT_MERGE_INPUT * in, BTSORT_PARAM * owner, int file_idx);
static int btsort_merge_load_in_section (THREAD_ENTRY * thread_p, BTSORT_MERGE_INPUT * in) __attribute__ ((noinline));
static int btsort_merge_advance_input (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int in_idx, bool * run_done);
static int btsort_merge_cmp_inputs (const BTSORT_MERGE_INPUT * in, int a, int b, BTSORT_CMP_FUNC * cmp_fn,
				    void *cmp_arg);
STATIC_INLINE void btsort_merge_heap_sift_down (const BTSORT_MERGE_INPUT * in, int *heap, int heap_n, int pos,
						BTSORT_CMP_FUNC * cmp_fn, void *cmp_arg)
  __attribute__ ((ALWAYS_INLINE));
static int btsort_merge_heap_second (const BTSORT_MERGE_INPUT * in, const int *heap, int heap_n,
				     BTSORT_CMP_FUNC * cmp_fn, void *cmp_arg);
static void btsort_merge_heap_build (const BTSORT_MERGE_INPUT * in, int *heap, int heap_n, BTSORT_CMP_FUNC * cmp_fn,
				     void *cmp_arg);
static int btsort_merge_heap_replace_top (const BTSORT_MERGE_INPUT * in, int *heap, int heap_n, int second,
					  BTSORT_CMP_FUNC * cmp_fn, void *cmp_arg);
static int btsort_merge_check_page_tail (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int min, int second);
static int btsort_merge_put_to_caller (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int in_idx);
static int btsort_merge_flush_out_section (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int num_pages);
static int btsort_merge_append_to_run (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int in_idx);
static int btsort_merge_close_run (BTSORT_MERGE_CTX * ctx);
static int btsort_merge_copy_run (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, BTSORT_MERGE_INPUT * in);
static int btsort_merge_start_run (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx);
static int btsort_merge_produce_run (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, bool put_to_caller);
static int btsort_exphase_merge (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param);

#if defined(SERVER_MODE)
/************************************************************************/
/* Parallel merge section                                               */
/************************************************************************/

static int btsort_merge_run_for_parallel_index_leaf_build (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param,
							   BTSORT_PARAM * sort_param, int parallel_num);
static int btsort_merge_px_runs (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param,
				 int parallel_num);

/************************************************************************/
/* Parallel index leaf build section                                    */
/************************************************************************/

static int btsort_index_page_decode_key (THREAD_ENTRY * thread_p, char *pgbuf, int slot, LOAD_ARGS * load_args,
					 DB_VALUE * key);
static int btsort_index_run_decode_key_at (THREAD_ENTRY * thread_p, VFID * temp, FILE_FIND_NTH_CURSOR * cursor,
					   char *iomem, LOAD_ARGS * load_args, int page, int slot, DB_VALUE * key);
static int btsort_px_run_lower_bound (THREAD_ENTRY * thread_p, VFID * temp, FILE_FIND_NTH_CURSOR * cursor, int npages,
				      char *iomem, LOAD_ARGS * load_args, TP_DOMAIN * key_type, DB_VALUE * splitter,
				      int *page_out, int *slot_out);
static int btsort_px_select_splitters (THREAD_ENTRY * thread_p, VFID * run_temp, const int *run_npages, int n_runs,
				       char *iomem, LOAD_ARGS * load_args, TP_DOMAIN * key_type, int parallel_num,
				       DB_VALUE * splitters, int *n_splitters);
static void btsort_px_free_shard_inputs (THREAD_ENTRY * thread_p, BTSORT_PX_MERGE_INPUT ** shard_inputs, int n_shards);
static int btsort_px_slice_runs_index_leaf (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param,
					    BTSORT_PARAM * sort_param, int parallel_num,
					    BTSORT_PX_MERGE_INPUT ** shard_inputs, int *n_runs_out, int *n_shards_out,
					    INT64 * total_pages_out);
static bool btsort_px_merge_cursor_done (const BTSORT_PX_MERGE_INPUT * input, int page, int slot);
static bool btsort_px_merge_cursor_less (BTSORT_CMP_FUNC * compare, void *compare_arg, RECDES * cur_rec,
					 RECDES * long_rec, int a, int b);
static void btsort_px_merge_heap_sift_down (int *heap, int heap_n, int pos, BTSORT_CMP_FUNC * compare,
					    void *compare_arg, RECDES * cur_rec, RECDES * long_rec);
static void btsort_put_result_index_leaf (cubthread::entry & thread_ref, BTSORT_PARAM * sort_param);
static BT_LOAD_PX_OUTCOME btsort_px_construct_index_leaf (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param,
							  BTSORT_PARAM * sort_param, int parallel_num);
#endif /* SERVER_MODE */

/************************************************************************/
/* Temp file and run list section                                       */
/************************************************************************/

static int btsort_alloc_temp_slots (BTSORT_PARAM * sort_param);
static void btsort_free_temp_slots (BTSORT_PARAM * sort_param);
static int btsort_add_new_file (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor,
				int file_pg_cnt_est, bool force_alloc, bool tde_encrypted);
static int btsort_write_area (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int first_page,
			      INT32 num_pages, char *area_start, bool tde_encrypted);
static int btsort_read_area (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int first_page,
			     INT32 num_pages, char *area_start);
static int btsort_get_num_data_sectors (THREAD_ENTRY * thread_p, const BTSORT_PARAM * sort_param, int *n_sects);
static int btsort_get_num_half_tmpfiles (int tot_buffers, int data_sects);
static int btsort_run_add_new (HL_HEAPID qctx_hid, BTSORT_FILE_CONTENTS * file_contents, int num_pages);
static void btsort_run_remove_first (BTSORT_FILE_CONTENTS * file_contents);
static int btsort_run_count (const BTSORT_FILE_CONTENTS * file_contents);

/************************************************************************/
/* Run page and record section                                          */
/************************************************************************/

/*
 * btsort_spage_initialize () - Initialize a run page
 *   return: void
 *   pgptr(in): Pointer to the page
 *
 * Note: A run page must be initialized before records are inserted on it. Every run page appends its records
 *       in order and keeps them INT_ALIGNMENT-aligned; no slot is ever freed or reused.
 */
static void
btsort_spage_initialize (PAGE_PTR pgptr)
{
  BTSORT_SPAGE_HEADER *sphdr;
  INT16 waste;

  sphdr = (BTSORT_SPAGE_HEADER *) pgptr;

  sphdr->nslots = 0;
  sphdr->nrecs = 0;
  sphdr->alignment = INT_ALIGNMENT;

  /* the first record starts at the first aligned offset past the header */
  waste = DB_WASTED_ALIGN (sizeof (BTSORT_SPAGE_HEADER), INT_ALIGNMENT);
  sphdr->foffset = sizeof (BTSORT_SPAGE_HEADER) + waste;
  sphdr->tfree = DB_PAGESIZE - sphdr->foffset;
}

/*
 * btsort_spage_get_numrecs () - Return the total number of records on the slotted page
 *   return: number of records on the page
 *   pgptr(in): Pointer to slotted page
 */
static INT16
btsort_spage_get_numrecs (PAGE_PTR pgptr)
{
  BTSORT_SPAGE_HEADER *sphdr;

  sphdr = (BTSORT_SPAGE_HEADER *) pgptr;

  return sphdr->nrecs;
}

/*
 * btsort_spage_find_free () - Find a free area/slot where a record of the given length
 *                  can be inserted onto the given slotted page
 *   return: A slot identifier or NULL_SLOTID
 *   pgptr(in): Pointer to slotted page
 *   sptr(out): Pointer to slotted page array pointer
 *   length(in): Length of area/record
 *   space(out): Space used/defined
 *
 * Note: If there is not enough space on the page, an error condition is
 *       indicated and NULLSLOTID is returned.
 */
static INT16
btsort_spage_find_free (PAGE_PTR pgptr, BTSORT_PAGE_SLOT ** sptr, INT16 length, INT16 * space)
{
  BTSORT_SPAGE_HEADER *sphdr;
  INT16 slotid;
  INT16 waste;

  sphdr = (BTSORT_SPAGE_HEADER *) pgptr;

  /* Calculate the wasting space that this record will introduce. We need to take in consideration the wasting space
   * when there is space saved */
  waste = DB_WASTED_ALIGN (length, sphdr->alignment);
  *space = length + waste;

  /* Runs are append-only: the record always takes a new slot at the end of the slot array. Make
   * sure the record and its slot both fit. */
  *space += sizeof (BTSORT_PAGE_SLOT);
  if (*space > sphdr->tfree)
    {
      *sptr = NULL;
      *space = 0;
      return NULL_SLOTID;
    }

  slotid = sphdr->nslots;
  *sptr = (BTSORT_PAGE_SLOT *) ((char *) pgptr + DB_PAGESIZE - sizeof (BTSORT_PAGE_SLOT)) - slotid;
  sphdr->nslots++;

  /* Now separate an empty area for the record */
  **sptr = sphdr->foffset;

  /* Adjust the header */
  sphdr->nrecs++;
  sphdr->tfree -= *space;
  sphdr->foffset += length + waste;

  /* The page is set dirty somewhere else */

  return slotid;
}

/*
 * btsort_spage_insert () - Insert a record onto the given slotted page
 *   return: A slot identifier
 *   pgptr(in): Pointer to slotted page
 *   recdes(in): Pointer to a record descriptor
 *
 * Note: If the record does not fit on the page, an error condition is
 *       indicated and NULL_SLOTID is returned.
 */
static INT16
btsort_spage_insert (PAGE_PTR pgptr, RECDES * recdes)
{
  BTSORT_PAGE_SLOT *sptr;
  INT16 slotid;
  INT16 used_space;

  if (recdes->length > BTSORT_MAXREC_LENGTH)
    {
      return NULL_SLOTID;
    }

  assert (recdes->length == BTSORT_REC_HDR (recdes->data)->length);

  slotid = btsort_spage_find_free (pgptr, &sptr, recdes->length, &used_space);
  if (slotid != NULL_SLOTID)
    {
      /* Find the free slot and insert the record */
      memcpy (((char *) pgptr + *sptr), recdes->data, recdes->length);
    }

  return slotid;
}

/*
 * btsort_spage_get_record () - Get specific record
 *   return: S_SUCCESS, S_DOESNT_FIT, S_DOESNT_EXIST
 *   pgptr(in): Pointer to slotted page
 *   slotid(in): Slot identifier of current record
 *   recdes(in): Pointer to a record descriptor
 *   peek_p(in): Indicates whether the record is going to be copied or peeked
 *
 * Note: When ispeeking is PEEK, the desired available record is peeked onto
 *       the page. The address of the record descriptor is set to the portion
 *       of the buffer where the record is stored. Peeking a record should be
 *       executed with caution since the slotted module may decide to move
 *       the record around. In general, no other operation should be executed
 *       on the page until the peeking of the record is done. The page should
 *       be fixed and locked to avoid any funny behavior. RECORD should NEVER
 *       be MODIFIED DIRECTLY. Only reads should be performed, otherwise
 *       header information and other records may be corrupted.
 *
 *       When ispeeking is COPY, the desired available record is
 *       read onto the area pointed by the record descriptor. If the record
 *       does not fit in such an area, the length of the record is returned
 *       as a negative value in recdes->length and an error is indicated in the
 *       return value.
 */
static SCAN_CODE
btsort_spage_get_record (PAGE_PTR pgptr, INT16 slotid, RECDES * recdes, bool peek_p)
{
  BTSORT_SPAGE_HEADER *sphdr;
  BTSORT_PAGE_SLOT *sptr;
  char *rec;
  INT16 length;

  sphdr = (BTSORT_SPAGE_HEADER *) pgptr;

  sptr = (BTSORT_PAGE_SLOT *) ((char *) pgptr + DB_PAGESIZE - sizeof (BTSORT_PAGE_SLOT));

  sptr -= slotid;

  /* runs are append-only: a slot is never freed, so a live slotid always has a record */
  if (slotid < 0 || slotid >= sphdr->nslots)
    {
      recdes->length = 0;
      return S_DOESNT_EXIST;
    }

  /* the length and the type of the record are in its header; a long record appears here only
   * as its BIGONE placeholder, since the record itself exceeds the 14-bit length field */
  rec = (char *) pgptr + *sptr;
  length = (INT16) BTSORT_REC_HDR (rec)->length;
  assert (length > 0 && *sptr + length <= sphdr->foffset);

  /*
   * If peeking, the address of the data in the descriptor is set to the
   * address of the record in the buffer. Otherwise, the record is copied
   * onto the area specified by the descriptor
   */
  if (peek_p == PEEK)
    {
      recdes->area_size = -1;
      recdes->data = rec;
    }
  else
    {
      /* copy the record */

      if (length > recdes->area_size)
	{
	  /*
	   * DOES NOT FIT
	   * Give a hint to the user of the needed length. Hint is given as a
	   * negative value
	   */
	  recdes->length = -length;
	  return S_DOESNT_FIT;
	}

      memcpy (recdes->data, rec, length);
    }

  recdes->length = length;
  recdes->type = BTSORT_REC_HDR (rec)->is_bigone ? REC_BIGONE : REC_HOME;

  return S_SUCCESS;
}

/*
 * btsort_compare_keys () - Compares the keys of two sort records, without the OID
 *   return: DB_LT, DB_EQ or DB_GT
 *   first(in): sort record (bt_load_put_buf_to_record ())
 *   second(in): sort record
 *   arg(in): BTSORT_CMP_ARG *
 *
 * Note: The key is compared by bt_load_cmp_key_bytes (), in the order the leaf loader expects.
 */
STATIC_INLINE int
btsort_compare_keys (const void *first, const void *second, void *arg)
{
  char *mem1 = (char *) first;
  char *mem2 = (char *) second;
  int has_null;
  SORT_ARGS *sort_args;
  TP_DOMAIN *key_type;
  int c = DB_UNK;

  sort_args = ((BTSORT_CMP_ARG *) arg)->sort_args;
  key_type = sort_args->key_type;

  assert (PTR_ALIGN (mem1, INT_ALIGNMENT) == mem1);
  assert (PTR_ALIGN (mem2, INT_ALIGNMENT) == mem2);

  /* key_off skips the OIDs and the MVCCIDs at once */
  has_null = BTSORT_REC_HDR (mem1)->has_null || BTSORT_REC_HDR (mem2)->has_null;

  mem1 = BTSORT_REC_KEY (mem1);
  mem2 = BTSORT_REC_KEY (mem2);

  assert (PTR_ALIGN (mem1, INT_ALIGNMENT) == mem1);
  assert (PTR_ALIGN (mem2, INT_ALIGNMENT) == mem2);

#if !defined(NDEBUG)
  if (TP_DOMAIN_TYPE (key_type) == DB_TYPE_MIDXKEY)
    {
      int i;
      TP_DOMAIN *dom;

      for (i = 0, dom = key_type->setdomain; dom; dom = dom->next, i++);
      assert (i == key_type->precision);

      if (sort_args->func_index_info != NULL)
	{
	  /* In the following cases, the precision may be smaller than n_attrs.  
	   * create index idx on tbl(left(s2, v1),v3); 
	   * So, remove the assert().  */
	  //assert (sort_args->n_attrs <= key_type->precision);
	}
      else
	{
	  assert (sort_args->n_attrs == key_type->precision);
	}
      assert (key_type->setdomain != NULL);
    }
#endif

  c = bt_load_cmp_key_bytes (key_type, mem1, mem2, has_null != 0);

  /* the sort engine reads DB_UNK (-2) as "less than", which would silently break the order */
  assert_release (c == DB_LT || c == DB_EQ || c == DB_GT);

  return c;
}

/*
 * btsort_compare_records () - Compares two sort records in index key order
 *   return: DB_LT or DB_GT (a key tie is broken by OID)
 *   first(in): sort record (bt_load_put_buf_to_record ())
 *   second(in): sort record
 *   arg(in): BTSORT_CMP_ARG *
 */
static int
btsort_compare_records (const void *first, const void *second, void *arg)
{
  int c = btsort_compare_keys (first, second, arg);

  /* compare OID for non-unique index */
  if (c == DB_EQ)
    {
      OID first_oid, second_oid;

      OR_GET_OID (BTSORT_REC_OID (first), &first_oid);
      OR_GET_OID (BTSORT_REC_OID (second), &second_oid);

      assert_release (!OID_EQ (&first_oid, &second_oid));
      return (OID_LT (&first_oid, &second_oid) ? DB_LT : DB_GT);
    }

  return c;
}

/*
 * btsort_compare_order () - The order of two sort records of a key of one column, from the order of their keys
 *   return: DB_LT or DB_GT (a key tie is broken by OID)
 *   first(in): sort record
 *   second(in): sort record
 *   c(in): the order of the keys in their type
 *   is_desc(in): the key runs down
 */
static int
btsort_compare_order (const void *first, const void *second, int c, bool is_desc)
{
  OID first_oid, second_oid;

  /* the sort engine reads DB_UNK (-2) as "less than", which would silently break the order */
  assert_release (c == DB_LT || c == DB_EQ || c == DB_GT);

  if (c != DB_EQ)
    {
      return is_desc ? -c : c;
    }

  OR_GET_OID (BTSORT_REC_OID (first), &first_oid);
  OR_GET_OID (BTSORT_REC_OID (second), &second_oid);

  assert_release (!OID_EQ (&first_oid, &second_oid));

  return (OID_LT (&first_oid, &second_oid) ? DB_LT : DB_GT);
}

/*
 * btsort_compare_column () - Compares two sort records of a key of one column by the index_cmpdisk () of its type
 *   return: DB_LT or DB_GT (a key tie is broken by OID)
 *   first(in): sort record
 *   second(in): sort record
 *   arg(in): BTSORT_CMP_ARG *
 */
static int
btsort_compare_column (const void *first, const void *second, void *arg)
{
  BTSORT_CMP_ARG *cmp_arg = (BTSORT_CMP_ARG *) arg;
  int c;

  c = (*cmp_arg->cmpdisk) (BTSORT_REC_KEY (first), BTSORT_REC_KEY (second), cmp_arg->key_type, 0, 1, NULL);

  return btsort_compare_order (first, second, c, cmp_arg->is_desc);
}

/*
 * btsort_get_uncompressed_string () - The bytes of a VARCHAR or a CHAR key, where they can be read in place
 *   return: false for a compressed value
 *   key(in): the key image
 *   str(out): the bytes
 *   size(out): the number of bytes
 *
 * Note: A value is its length byte and its bytes. One of OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION bytes or more has
 *       the compressed and the original size after the length byte, and is stored as it was when the compressed size
 *       is 0.
 */
static bool
btsort_get_uncompressed_string (char *key, unsigned char **str, int *size)
{
  OR_BUF buf;
  int compressed_size;

  if ((unsigned char) key[0] < OR_MINIMUM_STRING_LENGTH_FOR_COMPRESSION)
    {
      *str = (unsigned char *) key + OR_BYTE_SIZE;
      *size = (unsigned char) key[0];
      return true;
    }

  or_init (&buf, key, 0);
  if (or_get_varchar_compression_lengths (&buf, &compressed_size, size) != NO_ERROR || compressed_size > 0)
    {
      return false;
    }

  *str = (unsigned char *) buf.ptr;

  return true;
}

/*
 * btsort_compare_string () - Compares two sort records of a VARCHAR or a CHAR key by the comparison of its collation
 *   return: DB_LT or DB_GT (a key tie is broken by OID)
 *   first(in): sort record
 *   second(in): sort record
 *   arg(in): BTSORT_CMP_ARG *
 */
static int
btsort_compare_string (const void *first, const void *second, void *arg)
{
  BTSORT_CMP_ARG *cmp_arg = (BTSORT_CMP_ARG *) arg;
  unsigned char *str1, *str2;
  int size1, size2;
  int c;

  if (!btsort_get_uncompressed_string (BTSORT_REC_KEY (first), &str1, &size1)
      || !btsort_get_uncompressed_string (BTSORT_REC_KEY (second), &str2, &size2))
    {
      /* index_cmpdisk () reads a compressed value */
      return btsort_compare_column (first, second, arg);
    }

  c = (*cmp_arg->fastcmp) (cmp_arg->coll, str1, size1, str2, size2, cmp_arg->ti);

  return btsort_compare_order (first, second, DB_INT_TO_COMPARE_RESULT (c), cmp_arg->is_desc);
}

/*
 * btsort_pick_compare () - Picks the comparator of the sort records by the key domain, once per sort
 *   return: the comparator
 *   sort_args(in):
 *   cmp_arg(out): the argument of the comparator
 *
 * Note: A key of one column takes the comparison function of its type, and a VARCHAR or a CHAR key that of its
 *       collation, so that no comparison looks them up again. A MIDXKEY takes btsort_compare_records ().
 */
static BTSORT_CMP_FUNC *
btsort_pick_compare (SORT_ARGS * sort_args, BTSORT_CMP_ARG * cmp_arg)
{
  TP_DOMAIN *key_type = sort_args->key_type;

  memset (cmp_arg, 0, sizeof (*cmp_arg));
  cmp_arg->sort_args = sort_args;
  cmp_arg->key_type = key_type;

  if (key_type == NULL || TP_DOMAIN_TYPE (key_type) == DB_TYPE_MIDXKEY)
    {
      return btsort_compare_records;
    }

  cmp_arg->is_desc = key_type->is_desc;
  cmp_arg->cmpdisk = key_type->type->get_index_cmpdisk_function ();

  if (TP_DOMAIN_TYPE (key_type) == DB_TYPE_VARCHAR || TP_DOMAIN_TYPE (key_type) == DB_TYPE_CHAR)
    {
      /* as index_cmpdisk () does: CHAR ignores trailing spaces, VARCHAR does by ignore_trailing_space */
      cmp_arg->coll = lang_get_collation (key_type->collation_id);
      cmp_arg->fastcmp = cmp_arg->coll->fastcmp;
      cmp_arg->ti = (TP_DOMAIN_TYPE (key_type) == DB_TYPE_CHAR || prm_get_bool_value (PRM_ID_IGNORE_TRAILING_SPACE));

      return btsort_compare_string;
    }

  return btsort_compare_column;
}

/*
 * btsort_retrieve_longrec () - Read the long record a BIGONE placeholder stands for
 *   return: the record data (memory->data), or NULL on error
 *   address(in): the BIGONE placeholder record (header and VPID) of the long record
 *   memory(in/out): receives the record; its buffer is grown as needed and reused across calls, freed by the caller
 */
static char *
btsort_retrieve_longrec (THREAD_ENTRY * thread_p, RECDES * address, RECDES * memory)
{
  int needed_area_size;

  /* Find the required area for the long record */
  needed_area_size = overflow_get_length (thread_p, BTSORT_BIGONE_VPID (address->data));
  if (needed_area_size == -1)
    {
      return NULL;
    }

  /* If necessary allocate dynamic area for the long record */
  if (needed_area_size > memory->area_size)
    {
      /* There is already a small area; free it. */
      if (memory->data != NULL)
	{
	  db_private_free_and_init (thread_p, memory->data);
	}

      /* Allocate dynamic area for this long record */
      memory->area_size = needed_area_size;
      memory->data = (char *) db_private_alloc (thread_p, memory->area_size);
      if (memory->data == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) memory->area_size);
	  return NULL;
	}
    }

  /* Retrieve the long record */
  if (overflow_get (thread_p, BTSORT_BIGONE_VPID (address->data), memory, NULL) != S_SUCCESS)
    {
      return NULL;
    }

  return memory->data;
}

/************************************************************************/
/* Sort entry section                                                   */
/************************************************************************/

/*
 * btree_sort () - External sort entry point for the b+tree bulk loader
 *   return: NO_ERROR or error code
 *   get_fn(in): input function (btree_sort_get_next)
 *   sort_args(in): the key domain and the scan state of this index build
 *   put_fn(in): output function (btree_construct_leafs)
 *   put_arg(in): LOAD_ARGS *
 *   includes_tde_class(in): whether any scanned class is TDE-encrypted (temp files follow)
 *
 * Note: The former sort_listfile() of external_sort.c shared with the query processor.  Only the SORT_INDEX_LEAF shape
 *       survives here: duplicates are always kept (SORT_DUP), there is no top-N limit, and the buffer is
 *       sized from the sort buffer parameter (the loader never passes an input page estimate).
 */
int
btree_sort (THREAD_ENTRY * thread_p, BTSORT_GET_FUNC * get_fn, SORT_ARGS * sort_args, BTSORT_PUT_FUNC * put_fn,
	    void *put_arg, bool includes_tde_class)
{
  int error = NO_ERROR;
  BTSORT_PARAM ori_sort_param;
  BTSORT_PARAM *sort_param = &ori_sort_param;
  BTSORT_CMP_ARG cmp_arg;
  int min_buffers;

  /* for parallel sort */
  BTSORT_PARAM *px_sort_param = NULL;
  bool px_runs_handed_over = false;
#if defined(SERVER_MODE)
  pthread_mutex_t px_mtx;	/* px_status mutex */
  pthread_cond_t complete_cond;	/* complete condition */
  std::atomic < int >px_active_workers
  {
  0};
#endif

#if defined(SERVER_MODE)
  if (pthread_mutex_init (&px_mtx, NULL) != 0)
    {
      error = ER_CSS_PTHREAD_MUTEX_INIT;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
      return error;
    }
  if (pthread_cond_init (&complete_cond, NULL) != 0)
    {
      error = ER_CSS_PTHREAD_COND_INIT;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
      pthread_mutex_destroy (&px_mtx);
      return error;
    }
  sort_param->px_mtx = &px_mtx;
  sort_param->complete_cond = &complete_cond;
  sort_param->qctx = sort_args->qctx;
  sort_param->px_active_workers = &px_active_workers;
#endif /* SERVER_MODE */
  sort_param->qctx_hid = sort_args->qctx_hid;

  sort_param->cmp_fn = btsort_pick_compare (sort_args, &cmp_arg);
  sort_param->cmp_arg = &cmp_arg;

  sort_param->sorter = btsort_run_pick_sorter (sort_args);

  sort_param->get_fn = get_fn;
  sort_param->get_arg = sort_args;

  sort_param->put_fn = put_fn;
  sort_param->put_arg = put_arg;

  sort_param->tot_tempfiles = 0;
  sort_param->data_sects = 0;

  sort_param->px_parallel_num = 1;

  /* initialize memory allocable fields */
  sort_param->temp = NULL;
  sort_param->temp_cursor = NULL;
  sort_param->file_contents = NULL;
  sort_param->temp_slots = 0;
  sort_param->internal_memory = NULL;
  sort_param->internal_memory_bytes = 0;
  memset (&sort_param->wm_area, 0, sizeof (sort_param->wm_area));
  sort_param->px_stats = NULL;

  /* initialize temp. overflow file. Real value will be assigned in btsort_inphase_sort function, if long size sorting
   * records are encountered. */
  VFID_SET_NULL (&sort_param->multipage_file);

  /* index_build_buffer_size is entered in bytes and kept in IO pages (PRM_SIZE_UNIT | PRM_DIFFER_UNIT); the loader
   * gives no size estimate of its input. A run sort needs four pages at least: one page goes to the output buffer
   * and the slots grow down from it. The workers of a parallel build sort in slices of this buffer, of
   * BTSORT_PX_MIN_WORKER_BUFFERS pages at least, while the leader waits for them. */
#if defined(SERVER_MODE)
  /* once, as it reserves the workers */
  sort_param->px_parallel_num = btsort_check_parallelism (thread_p, sort_param);
  assert (sort_param->px_parallel_num >= 1);
#endif
  min_buffers = (sort_param->px_parallel_num > 1) ? sort_param->px_parallel_num * BTSORT_PX_MIN_WORKER_BUFFERS : 4;
  sort_param->tot_buffers = MAX (min_buffers, prm_get_integer_value (PRM_ID_INDEX_BUILD_BUFFER_SIZE));
  sort_param->tot_buffers = MIN (sort_param->tot_buffers, BTSORT_RUN_MAX_BUFFERS);

  {
    size_t floor_bytes = (size_t) min_buffers * (size_t) DB_PAGESIZE;
    size_t ceiling_bytes = (size_t) sort_param->tot_buffers * (size_t) DB_PAGESIZE;
    workmem_query_account_t *acc =
#if defined (SERVER_MODE)
      (sort_param->qctx != NULL) ? workmem_qctx_get_account (sort_param->qctx) :
#endif
      ((thread_p != NULL) ? workmem_heap_get_account (thread_p->private_heap_id) : NULL);
    size_t grant_bytes = workmem_area_acquire (&sort_param->wm_area, false, true, floor_bytes, ceiling_bytes, acc);
    int granted_buffers = (int) (grant_bytes / (size_t) DB_PAGESIZE);
    if (granted_buffers < min_buffers)
      {
	granted_buffers = min_buffers;
      }
    if (granted_buffers < sort_param->tot_buffers)
      {
	sort_param->tot_buffers = granted_buffers;
      }
  }

  sort_param->internal_memory_bytes = (size_t) sort_param->tot_buffers * (size_t) DB_PAGESIZE;
  er_stack_push ();
  sort_param->internal_memory =
    (char *) workmem_buf_alloc_for (&sort_param->wm_area, sort_param->internal_memory_bytes,
				    "sort buffer of an index build");
  er_stack_pop ();
  if (sort_param->internal_memory == NULL)
    {
      sort_param->tot_buffers = min_buffers;
      sort_param->internal_memory_bytes = (size_t) sort_param->tot_buffers * (size_t) DB_PAGESIZE;
      sort_param->internal_memory =
	(char *) workmem_buf_alloc_for (&sort_param->wm_area, sort_param->internal_memory_bytes,
					"smallest sort buffer of an index build");
      if (sort_param->internal_memory == NULL)
	{
	  sort_param->internal_memory_bytes = 0;
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) (sort_param->tot_buffers * DB_PAGESIZE));
	  goto cleanup;
	}
    }

  /* a temp file takes a sector at least: the sort makes no more files than its input holds sectors */
  error = btsort_get_num_data_sectors (thread_p, sort_param, &sort_param->data_sects);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  sort_param->half_files = btsort_get_num_half_tmpfiles (sort_param->tot_buffers, sort_param->data_sects);
  sort_param->tot_tempfiles = sort_param->half_files * 2;
  sort_param->in_half = 0;

  error = btsort_alloc_temp_slots (sort_param);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  /* Size estimate of an input temp file: its share of one sort buffer, so that the input files together reserve
   * no more than one buffer of pages however small their runs are, and no more than a sector: file_create adds the
   * file table to the size, so a file of 64 pages would take two sectors. A file that receives full runs grows a
   * sector at a time as they are flushed. */
  sort_param->tmp_file_pgs =
    MIN (CEIL_PTVDIV (sort_param->tot_buffers, sort_param->half_files), DISK_SECTOR_NPAGES - 1);

  sort_param->tde_encrypted = includes_tde_class;
  sort_param->px_error_published = false;
  sort_param->px_merge_inputs = NULL;
  sort_param->px_merge_n_inputs = 0;

  tde_er_log ("btree_sort(): tde_encrypted = %d\n", sort_param->tde_encrypted);

#if defined(SERVER_MODE)
  if (sort_param->px_parallel_num == 1)
    {
      SORT_ARGS *sort_args_p = (SORT_ARGS *) sort_param->get_arg;

      /* the shard put is restricted to genuinely parallel construction. This is the single-process
       * shape (parallelism threshold not met, or no workers could be reserved) -- demote to the
       * serial put now, strictly before btree_create_file()/any content page write below. */
      bt_load_demote_to_serial ((LOAD_ARGS *) sort_param->put_arg);
      memset (&sort_args_p->hfscan_cache, 0, sizeof (HEAP_SCANCACHE));
      memset (&sort_args_p->attr_info, 0, sizeof (HEAP_CACHE_ATTRINFO));
      if (bt_load_heap_scancache_start_for_attrinfo (thread_p, sort_args_p, NULL, NULL, true) != NO_ERROR)
	{
	  error = ER_FAILED;
	  goto cleanup;
	}
      log_sysop_start (thread_p);
      if (btree_create_file (thread_p, &sort_args_p->class_ids[0], sort_args_p->attr_ids[0],
			     sort_args_p->btid->sys_btid) != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  log_sysop_abort (thread_p);
	  bt_load_heap_scancache_end_for_attrinfo (thread_p, sort_args_p, NULL, NULL);
	  error = ER_FAILED;
	  goto cleanup;
	}
      vacuum_log_add_dropped_file (thread_p, &sort_args_p->btid->sys_btid->vfid, NULL,
				   VACUUM_LOG_ADD_DROPPED_FILE_UNDO);

      error = btsort_listfile_internal (thread_p, sort_param);

      bt_load_heap_scancache_end_for_attrinfo (thread_p, sort_args_p, NULL, NULL);
      if (error != NO_ERROR)
	{
	  log_sysop_abort (thread_p);
	}
    }
  else
    {
      px_sort_param =
	(BTSORT_PARAM *) bt_load_alloc (sort_param->qctx_hid, sizeof (BTSORT_PARAM) * sort_param->px_parallel_num);
      if (px_sort_param == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, sizeof (BTSORT_PARAM));
	  goto cleanup;
	}

      /* parallel process */
      error = btsort_start_parallelism (thread_p, px_sort_param, sort_param);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}

      /* execute parallel sort */
      BTSORT_EXECUTE_PARALLEL (sort_param->px_parallel_num, px_sort_param, btsort_listfile_execute);

      /* wait for threads */
      BTSORT_WAIT_PARALLEL (sort_param->px_parallel_num, sort_param, px_sort_param);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}

      /* the main thread's merge / shard build own (and retire) the worker runs from here on */
      px_runs_handed_over = true;
      error = btsort_end_parallelism (thread_p, px_sort_param, sort_param);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
    }

#else
  /* single process for stand alone mode */
  error = btsort_listfile_internal (thread_p, sort_param);
#endif

  if (error == NO_ERROR)
    {
      btsort_log_build_summary (sort_param, px_sort_param);
    }

cleanup:
#if defined(SERVER_MODE)
  pthread_mutex_destroy (&px_mtx);
  pthread_cond_destroy (&complete_cond);
#endif

  /* free sort_param */
#if defined(SERVER_MODE)
  if (sort_param->px_parallel_num > 1)
    {
      if (!px_runs_handed_over)
	{
	  btsort_retire_px_temp_files (thread_p, px_sort_param, sort_param->px_parallel_num);
	}

      if (px_sort_param != NULL)
	{
	  for (int i = 0; i < sort_param->px_parallel_num; i++)
	    {
	      /* everything the workers of both phases counted (page fixes, I/O, ...), merged once now that
	       * they are all done, whether or not the build succeeded */
	      if (px_sort_param[i].px_stats != NULL)
		{
		  perfmon_add_values_to_local (thread_p, px_sort_param[i].px_stats);
		  perfmon_free_values (px_sort_param[i].px_stats);
		  px_sort_param[i].px_stats = NULL;
		}
	      btsort_return_used_resources (thread_p, &px_sort_param[i], BTSORT_PX_THREAD_IN_PARALLEL);
	    }
	}

      btsort_return_used_resources (thread_p, sort_param, BTSORT_PX_MAIN_IN_PARALLEL);
      sort_param->px_worker_manager->release_workers ();
      bt_load_free (sort_param->qctx_hid, px_sort_param);
      px_sort_param = NULL;
    }
  else
#endif
    {
      btsort_return_used_resources (thread_p, sort_param, BTSORT_PX_SINGLE);
    }

  return error;
}

/*
 * btsort_log_build_summary () - Logs the result of the sort, once per index build
 *   return: void
 *   sort_param(in):
 *   px_sort_param(in): the workers' sort parameters, summed when parallel
 *
 * Note: Logged regardless of er_log_debug. A single run output from memory is not counted as flushed.
 */
static void
btsort_log_build_summary (const BTSORT_PARAM * sort_param, const BTSORT_PARAM * px_sort_param)
{
  const SORT_ARGS *sort_args = (const SORT_ARGS *) sort_param->get_arg;
  unsigned int numrecs = 0;
  int runs = 0;
  int i;

  if (sort_param->px_parallel_num > 1)
    {
      for (i = 0; i < sort_param->px_parallel_num; i++)
	{
	  numrecs += px_sort_param[i].total_numrecs;
	  runs += px_sort_param[i].tot_runs;
	}
    }
  else
    {
      numrecs = sort_param->total_numrecs;
      runs = sort_param->tot_runs;
    }

  _er_log_debug (ARG_FILE_LINE, "btree_sort: btid(%d, (%d, %d)), sorter %s, parallel %d, %u records, "
		 "%d runs flushed, buffer %d pages\n", BTID_AS_ARGS (sort_args->btid->sys_btid),
		 sort_param->sorter->name, sort_param->px_parallel_num, numrecs, runs, sort_param->tot_buffers);
}

/*
 * btsort_listfile_internal () - Sort the records get_fn provides: generate the runs, then merge them
 *   return: NO_ERROR, or error code
 *   sort_param(in/out): sort parameters
 *
 * Note: A sort whose records fit one run is output from memory by the run generation; only a sort of several runs
 *       needs the merge.
 */
static int
btsort_listfile_internal (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param)
{
  int error = NO_ERROR;

  error =
    btsort_inphase_sort (thread_p, sort_param, sort_param->get_fn, sort_param->get_arg, &sort_param->total_numrecs);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (sort_param->tot_runs > 1)
    {
      /* the merge passes create the output temp files they write */
      error = btsort_exphase_merge (thread_p, sort_param);
    }

  return error;
}

/*
 * btsort_return_used_resources () - Free the sort buffer (the leader's, which the workers slice), temp files and (for a
 *                                   worker) its SORT_ARGS copy
 *   return: void
 *   sort_param(in): sort parameters to release
 *   parallel_type(in): BTSORT_PX_SINGLE, BTSORT_PX_MAIN_IN_PARALLEL or BTSORT_PX_THREAD_IN_PARALLEL
 */
static void
btsort_return_used_resources (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param, BTSORT_PARALLEL_TYPE parallel_type)
{
  int k;

  if (sort_param == NULL)
    {
      return;			/* nop */
    }

  /* a worker sorts in a slice of the leader's buffer */
  if (parallel_type != BTSORT_PX_THREAD_IN_PARALLEL)
    {
      if (sort_param->internal_memory != NULL)
	{
	  workmem_buf_free (&sort_param->wm_area, sort_param->internal_memory, sort_param->internal_memory_bytes);
	  sort_param->internal_memory = NULL;
	  sort_param->internal_memory_bytes = 0;
	}
      workmem_area_release (&sort_param->wm_area);
    }

  /* temp is NULL when the slots were never allocated or their allocation failed */
  if ((parallel_type == BTSORT_PX_SINGLE || parallel_type == BTSORT_PX_MAIN_IN_PARALLEL) && sort_param->temp != NULL)
    {
      for (k = 0; k < sort_param->tot_tempfiles; k++)
	{
	  if (!VFID_ISNULL (&sort_param->temp[k]))
	    {
	      (void) file_temp_retire (thread_p, &sort_param->temp[k]);
	    }
	}
    }

  if (!VFID_ISNULL (&sort_param->multipage_file))
    {
      (void) file_temp_retire (thread_p, &(sort_param->multipage_file));
    }

  btsort_free_temp_slots (sort_param);

  if (parallel_type == BTSORT_PX_THREAD_IN_PARALLEL)
    {
#if defined (SERVER_MODE)
      if (sort_param->get_arg != NULL)
	{
	  SORT_ARGS *sort_args_p = (SORT_ARGS *) sort_param->get_arg;
	  if (sort_args_p->ftab_sets != NULL)
	    {
	      sort_args_p->ftab_sets->~vector ();
	      bt_load_free (sort_param->qctx_hid, sort_args_p->ftab_sets);
	      sort_args_p->ftab_sets = NULL;
	    }
	  bt_load_free (sort_param->qctx_hid, sort_param->get_arg);
	  sort_param->get_arg = NULL;
	}
#endif /* SERVER_MODE */
    }
}

/************************************************************************/
/* Run generation section                                               */
/************************************************************************/

/*
 * btsort_run_pick_sorter () - Picks the in-memory run sorter of this index build
 *   return: the sorter, never NULL
 *   sort_args(in):
 *
 * Note: index_sort_method = compare keeps the merge sorter, and auto or radix takes the radix sorter when the key
 *       domain has a radix key.
 */
static const BTSORT_RUN_SORTER *
btsort_run_pick_sorter (const SORT_ARGS * sort_args)
{
  int method = prm_get_integer_value (PRM_ID_INDEX_SORT_METHOD);
  const TP_DOMAIN *key_domain = sort_args->key_type;

  if (method == INDEX_SORT_METHOD_COMPARE)
    {
      return &btsort_merge_sorter;
    }

  if (radix_sort_supports_key (key_domain))
    {
      return &btsort_radix_sorter;
    }

  if (method == INDEX_SORT_METHOD_RADIX)
    {
      er_log_debug (ARG_FILE_LINE, "index_sort_method=radix: no radix key for the key domain (type %d), "
		    "compare sorting", key_domain != NULL ? (int) TP_DOMAIN_TYPE (key_domain) : -1);
    }

  return &btsort_merge_sorter;
}

/*
 * btsort_inphase_sort () - Internal sorting phase
 *   return: NO_ERROR, or error code
 *   sort_param(in): sort parameters
 *   get_fn(in): user-supplied function: provides the temporary record for
 *               the given input record
 *   get_arg(in): arguments for get_fn
 *   total_numrecs(out): records sorted
 *
 */
static int
btsort_inphase_sort (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param, BTSORT_GET_FUNC * get_fn, void *get_arg,
		     unsigned int *total_numrecs)
{
  /* Variables for the input file */
  BTSORT_STATUS status;

  /* Variables for the current output file */
  int out_curfile;
  char *output_buffer;
  int *cur_page = NULL;		/* current page of each input temp file; half_files entries */

  /* Variables for the internal memory */
  RECDES temp_recdes;
  RECDES long_recdes;		/* Record desc. for reading in long sorting records */
  const BTSORT_RUN_SORTER *sorter = sort_param->sorter;
  BTSORT_RUN run;
  bool once_flushed = false;	/* the first run is a normal one, still readable from memory */
  char *rec_ptr;		/* from reserve () */
  const char *sorted_rec;	/* from next () */
  int room;			/* bytes writable at rec_ptr */
  BTSORT_REC_HEADER *header;
  int i;
  int error = NO_ERROR;

#if defined (SERVER_MODE)
  int rv = NO_ERROR;
#endif /* SERVER_MODE */

  /* the current page of every temp file starts at 0 */
  cur_page = (int *) db_private_alloc (thread_p, (size_t) MAX (sort_param->half_files, 1) * sizeof (int));
  if (cur_page != NULL)
    {
      memset (cur_page, 0, (size_t) MAX (sort_param->half_files, 1) * sizeof (int));
    }
  if (cur_page == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) sort_param->half_files * sizeof (int));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  sort_param->tot_runs = 0;
  out_curfile = sort_param->in_half;

  output_buffer = sort_param->internal_memory + ((long) (sort_param->tot_buffers - 1) * DB_PAGESIZE);
  assert (output_buffer > sort_param->internal_memory);

  *total_numrecs = 0;
  BTSORT_RUN_INIT (&run, sort_param->internal_memory, output_buffer, sort_param->cmp_fn, sort_param->cmp_arg);
  run.key_cmp_fn = btsort_compare_keys;

  rec_ptr = NULL;
  temp_recdes.area_size = BTSORT_MAXREC_LENGTH;
  temp_recdes.length = 0;

  long_recdes.area_size = 0;
  long_recdes.data = NULL;

  sorter->init (&run, ((SORT_ARGS *) get_arg)->key_type);

  for (;;)
    {
      rec_ptr = sorter->reserve (&run, BTSORT_MAXREC_LENGTH, &room);

      if (rec_ptr == NULL || room <= BTSORT_MIN_REC_AREA)
	{
	  /* internal memory is not enough */
	  status = BTSORT_REC_DOESNT_FIT;
	}
      else
	{
	  temp_recdes.data = rec_ptr;
	  temp_recdes.area_size = room;

	  status = (*get_fn) (thread_p, &temp_recdes, get_arg);
	  /* There are no more input records; So, break the loop */
	  if (status == BTSORT_NOMORE_RECS)
	    {
	      break;
	    }
	}

      switch (status)
	{
	case BTSORT_ERROR_OCCURRED:
	  error = er_errid ();
	  assert (error != NO_ERROR);
	  goto exit_on_error;

	case BTSORT_REC_DOESNT_FIT:
	  if (run.numrecs > 0)
	    {
	      /* Perform internal sorting and flush the run */

	      error = sorter->sort (thread_p, &run);
	      if (error != NO_ERROR)
		{
		  goto exit_on_error;
		}
	      *total_numrecs += run.numrecs;

	      error = btsort_run_flush (thread_p, sort_param, out_curfile, cur_page, output_buffer, sorter, &run);
	      if (error != NO_ERROR)
		{
		  goto exit_on_error;
		}

	      if (sort_param->tot_runs == 1)
		{
		  once_flushed = true;
		}

	      /* new run, and the flushed run stays readable from memory if the input ends here */
	      sorter->reset (&run);

	      /* Switch to the next Temp file */
	      if (++out_curfile >= sort_param->half_files)
		{
		  out_curfile = sort_param->in_half;
		}
	    }

	  /* Check if the record would fit into a single slotted page. If not, take special action for this record. */
	  if (temp_recdes.length > BTSORT_MAXREC_LENGTH)
	    {
	      /* A long record makes a run of its own */

	      if (long_recdes.area_size < temp_recdes.length)
		{
		  /* read in the long record to a dynamic memory area */
		  if (long_recdes.data)
		    {
		      db_private_free_and_init (thread_p, long_recdes.data);
		    }

		  long_recdes.area_size = temp_recdes.length;
		  long_recdes.data = (char *) db_private_alloc (thread_p, long_recdes.area_size);

		  if (long_recdes.data == NULL)
		    {
		      error = ER_OUT_OF_VIRTUAL_MEMORY;
		      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) long_recdes.area_size);
		      goto exit_on_error;
		    }
		}

	      /* Obtain the long record */
	      status = (*get_fn) (thread_p, &long_recdes, get_arg);

	      if (status != BTSORT_SUCCESS)
		{
		  /* Obtaining the long record has failed */
		  if (status == BTSORT_REC_DOESNT_FIT || status == BTSORT_NOMORE_RECS)
		    {
		      /* This should never happen */
		      error = ER_GENERIC_ERROR;
		      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
		    }
		  else
		    {
		      ASSERT_ERROR ();
		      error = er_errid ();
		    }

		  assert (error != NO_ERROR);

		  goto exit_on_error;
		}

	      /* Put the record to the multipage area & put the pointer to internal memory area */

	      /* If necessary create the multipage_file */
	      if (VFID_ISNULL (&sort_param->multipage_file))
		{
		  TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;
		  /* Create the multipage file */
		  sort_param->multipage_file.volid = sort_param->temp[0].volid;

		  error = file_create_temp (thread_p, 1, &sort_param->multipage_file);
		  if (error != NO_ERROR)
		    {
		      ASSERT_ERROR ();
		      goto exit_on_error;
		    }
		  if (sort_param->tde_encrypted)
		    {
		      tde_algo = (TDE_ALGORITHM) prm_get_integer_value (PRM_ID_TDE_DEFAULT_ALGORITHM);
		      if (file_apply_tde_algorithm (thread_p, &sort_param->multipage_file, tde_algo) != NO_ERROR)
			{
			  file_temp_retire (thread_p, &sort_param->multipage_file);
			  ASSERT_ERROR ();
			  goto exit_on_error;
			}
		    }
		}

	      /* the run is empty, so the placeholder fits */
	      rec_ptr = sorter->reserve (&run, BTSORT_BIGONE_REC_SIZE, &room);
	      if (rec_ptr == NULL || room < BTSORT_BIGONE_REC_SIZE)
		{
		  /* This should never happen */
		  error = ER_GENERIC_ERROR;
		  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
		  goto exit_on_error;
		}

	      /* Create a multipage record for this long record : insert to multipage_file and put the pointer as the
	       * first record in this run */
	      if (overflow_insert (thread_p, &sort_param->multipage_file, BTSORT_BIGONE_VPID (rec_ptr),
				   &long_recdes, FILE_TEMP) != NO_ERROR)
		{
		  ASSERT_ERROR_AND_SET (error);
		  goto exit_on_error;
		}

	      /* the placeholder: a BIGONE header ahead of the VPID that overflow_insert wrote */
	      header = BTSORT_REC_HDR (rec_ptr);
	      header->length = BTSORT_BIGONE_REC_SIZE;
	      header->is_bigone = 1;
	      header->has_null = 0;
	      header->key_off = 0;
	      header->flags = 0;

	      /* a run of the placeholder alone */
	      sorter->accept (&run, BTSORT_BIGONE_REC_SIZE);
	      error = sorter->sort (thread_p, &run);
	      if (error != NO_ERROR)
		{
		  goto exit_on_error;
		}

	      error = btsort_run_flush (thread_p, sort_param, out_curfile, cur_page, output_buffer, sorter, &run);
	      if (error != NO_ERROR)
		{
		  goto exit_on_error;
		}

	      /* new run, as a BIGONE run is never output from memory */
	      sorter->reset (&run);

	      /* Switch to the next Temp file */
	      if (++out_curfile >= sort_param->half_files)
		{
		  out_curfile = sort_param->in_half;
		}
	    }
	  break;

	case BTSORT_SUCCESS:
	  /* the record length goes in its header */
	  assert (temp_recdes.length <= BTSORT_REC_MAX_LENGTH);
	  BTSORT_REC_HDR (rec_ptr)->length = temp_recdes.length;
	  sorter->accept (&run, temp_recdes.length);
	  break;

	default:
	  /* This should never happen */
	  error = ER_GENERIC_ERROR;
	  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	  goto exit_on_error;
	}
    }

  if (run.numrecs > 0)
    {
      /* The input file has finished; process whatever is left over in the internal memory */

      error = sorter->sort (thread_p, &run);
      if (error != NO_ERROR)
	{
	  goto exit_on_error;
	}
      *total_numrecs += run.numrecs;

      if (sort_param->tot_runs > 0 || BTSORT_IS_PARALLEL (sort_param))
	{
	  /* There has been other runs produced already */

	  error = btsort_run_flush (thread_p, sort_param, out_curfile, cur_page, output_buffer, sorter, &run);
	  if (error != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	}
      else
	{
	  /* No run has been produced yet There is no need for the merging phase; directly output the sorted temp
	   * records. */

	  while ((sorted_rec = sorter->next (&run)) != NULL)
	    {
	      /* Obtain the output record for this temporary record */
	      temp_recdes.data = (char *) sorted_rec;
	      temp_recdes.length = BTSORT_REC_HDR (temp_recdes.data)->length;

	      error = (*sort_param->put_fn) (thread_p, &temp_recdes, sort_param->put_arg);
	      if (error != NO_ERROR)
		{
		  goto exit_on_error;
		}
	    }
	}
    }
  else if (sort_param->tot_runs == 1 && !BTSORT_IS_PARALLEL (sort_param))
    {
      if (once_flushed)
	{
	  /* the only run is still in the buffer, and next () reads it from the start */
	  while ((sorted_rec = sorter->next (&run)) != NULL)
	    {
	      /* Obtain the output record for this temporary record */
	      temp_recdes.data = (char *) sorted_rec;
	      temp_recdes.length = BTSORT_REC_HDR (temp_recdes.data)->length;

	      error = (*sort_param->put_fn) (thread_p, &temp_recdes, sort_param->put_arg);
	      if (error != NO_ERROR)
		{
		  goto exit_on_error;
		}
	    }
	}
      else
	{
	  /*
	   * The only way to get here is if we had exactly one record to
	   * sort, and that record required overflow pages.  In that case we
	   * have done a ridiculous amount of work, but there doesn't seem to
	   * be an easy way to restructure the existing btsort_inphase_sort code to
	   * cope with the situation.  Just go get the record and be happy...
	   */
	  error = NO_ERROR;
	  temp_recdes.data = NULL;
	  long_recdes.area_size = 0;
	  if (long_recdes.data)
	    {
	      db_private_free_and_init (thread_p, long_recdes.data);
	    }

	  if (btsort_read_area (thread_p, &sort_param->temp[0], &sort_param->temp_cursor[0], 0, 1, output_buffer) !=
	      NO_ERROR || btsort_spage_get_record (output_buffer, 0, &temp_recdes, PEEK) != S_SUCCESS
	      || btsort_retrieve_longrec (thread_p, &temp_recdes, &long_recdes) == NULL
	      || (*sort_param->put_fn) (thread_p, &long_recdes, sort_param->put_arg) != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      error = er_errid ();
	      goto exit_on_error;
	    }
	}
    }

exit_on_error:

  if (long_recdes.data)
    {
      db_private_free_and_init (thread_p, long_recdes.data);
    }
  db_private_free_and_init (thread_p, cur_page);

  return error;
}

/*
 * btsort_run_flush () - Flush run
 *   return: NO_ERROR, or error code
 *   sort_param(in): sort parameters
 *   out_file(in): index of output file to flush the run
 *   cur_page(in): current page of each temp file (used to determine
 *                 where, within the file, the run should be flushed)
 *   output_buffer(in): output buffer to use for flushing the records
 *   sorter(in):
 *   run(in/out): sorted run
 *
 * Note: Writes the records in next () order to the output buffer, and the buffer to the file page by
 *       page.
 */
static int
btsort_run_flush (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param, int out_file, int *cur_page, char *output_buffer,
		  const BTSORT_RUN_SORTER * sorter, BTSORT_RUN * run)
{
  int error = NO_ERROR;
  int run_size;
  RECDES out_recdes;
  const char *rec;

  /* Make sure the the temp file indexed by out_file has been created; if not, create it now. */
  if (VFID_ISNULL (&sort_param->temp[out_file]))
    {
      error =
	btsort_add_new_file (thread_p, &sort_param->temp[out_file], &sort_param->temp_cursor[out_file],
			     sort_param->tmp_file_pgs, false, sort_param->tde_encrypted);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  run_size = 0;
  btsort_spage_initialize (output_buffer);

  /* Insert each record to the output buffer and flush the buffer when it is full */
  while ((rec = sorter->next (run)) != NULL)
    {
      out_recdes.data = (char *) rec;
      out_recdes.length = BTSORT_REC_HDR (out_recdes.data)->length;

      if (btsort_spage_insert (output_buffer, &out_recdes) == NULL_SLOTID)
	{
	  /* Output buffer is full */
	  error =
	    btsort_write_area (thread_p, &sort_param->temp[out_file], &sort_param->temp_cursor[out_file],
			       cur_page[out_file], 1, output_buffer, sort_param->tde_encrypted);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }

	  cur_page[out_file]++;
	  run_size++;
	  btsort_spage_initialize (output_buffer);

	  if (btsort_spage_insert (output_buffer, &out_recdes) == NULL_SLOTID)
	    {
	      /* Slotted page module refuses to insert a short size record to an empty page. This
	       * should never happen. */
	      error = ER_GENERIC_ERROR;
	      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	      return error;
	    }
	}
    }

  if (btsort_spage_get_numrecs (output_buffer))
    {
      /* Flush the partially full output page */
      error =
	btsort_write_area (thread_p, &sort_param->temp[out_file], &sort_param->temp_cursor[out_file],
			   cur_page[out_file], 1, output_buffer, sort_param->tde_encrypted);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* Update sort parameters */
      cur_page[out_file]++;
      run_size++;
    }

  /* Record the insertion of the new pages of the file to global parameters */
  error = btsort_run_add_new (sort_param->qctx_hid, &sort_param->file_contents[out_file], run_size);
  if (error != NO_ERROR)
    {
      return error;
    }

  sort_param->tot_runs++;

  return NO_ERROR;
}

#if defined(SERVER_MODE)
/************************************************************************/
/* Parallel sort section                                                */
/************************************************************************/

/*
 * btsort_compute_parallel_degree () - Compute the parallel degree of the index build sort
 *   return: degree (< 2 means serial)
 *   parallelism(in): PARALLEL n of the statement, 0 when it gave none
 *   n_data_pages(in): data pages of the heap(s) to scan
 *
 * Note: A build is serial below parallel_index_build_page_threshold pages, and from there on takes PARALLEL n
 *       of the statement, or index_build_parallelism when the statement gave none, capped by the core count and
 *       by the size of the heap.
 */
static int
btsort_compute_parallel_degree (int parallelism, int n_data_pages)
{
  const int start_degree = 2;
  int core_count = (int) cubthread::system_core_count ();
  int degree;

  if (core_count <= start_degree)
    {
      return 0;
    }

  if (n_data_pages < prm_get_integer_value (PRM_ID_PARALLEL_INDEX_BUILD_PAGE_THRESHOLD))
    {
      return 0;
    }

  if (parallelism <= 0)
    {
      parallelism = prm_get_integer_value (PRM_ID_INDEX_BUILD_PARALLELISM);
      if (parallelism < 0)
	{
	  parallelism = prm_get_integer_value (PRM_ID_PARALLELISM);
	}
    }

  /* the parser bounds PARALLEL n, but the request of a client is not to be trusted */
  degree = MIN (parallelism, BTSORT_MAX_PARALLEL);
  degree = MIN (degree, core_count);
  /* At least 256 pages a worker, by measurement: each worker has a fixed cost, so too many of them slow down the build
   * of a small heap. A heap over the threshold takes 2 workers even below 512 pages. */
  degree = MIN (degree, MAX (start_degree, n_data_pages / 256));
  return (degree < start_degree) ? 0 : degree;
}

/*
 * btsort_check_parallelism () - Decide the parallel degree of the index build sort
 *   return: parallel_num (1 = single process)
 *   sort_param(in):
 *
 * Note: See btsort_compute_parallel_degree for the degree policy. The degree is then limited by
 *       the sort buffer, a slice of BTSORT_PX_MIN_WORKER_BUFFERS pages a worker, by the number of data sectors
 *       and by the parallel workers actually reserved.
 */
static int
btsort_check_parallelism (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param)
{
  int parallel_num = 1;
  SORT_ARGS *sort_args_p = (SORT_ARGS *) sort_param->get_arg;
  int n_data_pages = 0, n_sects = 0, error_code = NO_ERROR;

  if (sort_args_p->n_classes != 1)
    {
      /* not partition, partition has own indexes, this means like this :
       * create t1; create t2 under t1;  Nothing to look at when there is no class either. */
      return 1;
    }
  /* get number of pages to sort and number of data sectors to scan */
  error_code = heap_get_num_data_pages (thread_p, &sort_args_p->hfids[0], &n_data_pages);
  if (error_code != NO_ERROR)
    {
      return 1;
    }
  error_code = file_get_num_data_sectors (thread_p, &sort_args_p->hfids[0].vfid, &n_sects);
  if (error_code != NO_ERROR)
    {
      return 1;
    }

  parallel_num = btsort_compute_parallel_degree (sort_args_p->parallelism, n_data_pages);
  /* the sort buffer bounds the workers, each sorting in a slice of it, before they are reserved */
  parallel_num =
    MIN (parallel_num, prm_get_integer_value (PRM_ID_INDEX_BUILD_BUFFER_SIZE) / BTSORT_PX_MIN_WORKER_BUFFERS);
  if (parallel_num < 2)
    {
      /* single process */
      return 1;
    }

  if (n_sects < parallel_num)
    {
      /* no sector in some threads */
      return 1;
    }

  /* check worker */
  sort_param->px_worker_manager = parallel_query::worker_manager::try_reserve_workers (parallel_num);
  if (sort_param->px_worker_manager == NULL)
    {
      return 1;
    }
  else
    {
      /* clamp to the number of workers actually reserved (partial reservation under contention). */
      return sort_param->px_worker_manager->get_reserved_workers ();
    }
}

/*
 * btsort_start_parallelism () - Prepare one BTSORT_PARAM per worker and split the heap data sectors among them
 *   return: NO_ERROR or error code
 *   px_sort_param(out): array of px_parallel_num worker parameters
 *   sort_param(in): main sort parameters
 */
static int
btsort_start_parallelism (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param)
{
  int error = NO_ERROR;
  int parallel_num = sort_param->px_parallel_num;
  SORT_ARGS *sort_args_p = (SORT_ARGS *) sort_param->get_arg, *px_sort_args_p;
  cubmem::heap_id hid (bt_load_effective_hid (sort_param->qctx_hid));
  ftab_set::ftab_vector ftab_sets (hid);
  FILE_FTAB_COLLECTOR collector;

  /* copy sort_param for parallel sort */
  error = btsort_copy_sort_param (thread_p, px_sort_param, sort_param, parallel_num);
  if (error != NO_ERROR)
    {
      return ER_FAILED;
    }

  for (int i = 0; i < parallel_num; i++)
    {
      px_sort_param[i].get_arg = NULL;
    }

  for (int i = 0; i < parallel_num; i++)
    {
      px_sort_args_p = (SORT_ARGS *) bt_load_alloc (sort_param->qctx_hid, sizeof (SORT_ARGS));
      if (px_sort_args_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SORT_ARGS));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      memcpy (px_sort_args_p, sort_param->get_arg, sizeof (SORT_ARGS));
      px_sort_args_p->qctx = sort_param->qctx;
      px_sort_args_p->qctx_hid = sort_param->qctx_hid;
      px_sort_param[i].get_arg = px_sort_args_p;
      px_sort_param[i].get_fn = &btree_sort_get_next_parallel;
      px_sort_args_p->ftab_sets = NULL;
      px_sort_args_p->curr_sec = FILE_PARTIAL_SECTOR_INITIALIZER;
      px_sort_args_p->curr_pgoffset = 0;
      px_sort_args_p->n_ovf_keys = 0;
      px_sort_args_p->sum_ovf_pages = 0;
      px_sort_args_p->in_recdes =
      {
      0, 0, 0, NULL};
    }

  /* split ftab into each parallel sort param */
  for (int i = 0; i < sort_args_p->n_classes; i++)
    {
      error = file_get_all_data_sectors (thread_p, &sort_args_p->hfids[i].vfid, &collector);
      if (error != NO_ERROR)
	{
	  return error;
	}
      /* not an exception: the workers are reserved, and nobody further up gives them back */
      // *INDENT-OFF*
      error = cubmem::catch_alloc_error ([&] { ftab_sets = ftab_set::split (&collector, parallel_num, hid); });
      // *INDENT-ON*
      db_private_free_and_init (thread_p, collector.partsect_ftab);
      if (error != NO_ERROR)
	{
	  return error;
	}
      for (int j = 0; j < parallel_num; j++)
	{
	  px_sort_args_p = (SORT_ARGS *) px_sort_param[j].get_arg;
	  if (px_sort_args_p->ftab_sets == NULL)
	    {
	      using ftab_vec_t = cubmem::vector < ftab_set >;
	      px_sort_args_p->ftab_sets = (ftab_vec_t *) bt_load_alloc (sort_param->qctx_hid, sizeof (ftab_vec_t));
	      if (px_sort_args_p->ftab_sets == NULL)
		{
		  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (ftab_vec_t));
		  return ER_OUT_OF_VIRTUAL_MEMORY;
		}
	      placement_new (px_sort_args_p->ftab_sets, hid);
	    }
	  /* Always push (even if empty) to keep ftab_sets index aligned with cur_class.
	   * An empty ftab_set causes get_next_vpid() to return S_END immediately. */
	  // *INDENT-OFF*
	  error = cubmem::catch_alloc_error ([&] { px_sort_args_p->ftab_sets->push_back (std::move (ftab_sets[j])); });
	  // *INDENT-ON*
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
    }

  return error;
}

/*
 * btsort_copy_sort_param () - copy sort param from src_param to dest_param
 *   return: NO_ERROR
 *   dest_param(in):
 *   src_param(in):
 *   parallel_num(in):
 */
static int
btsort_copy_sort_param (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param,
			int parallel_num)
{
  int error = NO_ERROR;
  int i, slice;

  /* init stats */
  sort_param->ori_sort_param = NULL;

  /* copy from origin sort param */
  for (i = 0; i < parallel_num; i++)
    {
      memcpy (&px_sort_param[i], sort_param, sizeof (BTSORT_PARAM));
    }

  /* init */
  for (i = 0; i < parallel_num; i++)
    {
      px_sort_param[i].internal_memory = NULL;
      /* The memcpy above shallow-copies main's caller-owned pointers into
       * every worker slot. If a later alloc in this function fails, cleanup
       * runs btsort_return_used_resources(BTSORT_PX_THREAD_IN_PARALLEL) which would
       * then free those pointers (e.g. main's stack-allocated GROUPBY_STATE)
       * as if they belonged to the worker. Null them out up front so the
       * cleanup short-circuits on the failure path. */
      px_sort_param[i].get_arg = NULL;
      px_sort_param[i].put_arg = NULL;
      px_sort_param[i].ori_sort_param = NULL;
      /* the copy above brought main's temp file arrays along; workers sort into their own files */
      px_sort_param[i].temp = NULL;
      px_sort_param[i].temp_cursor = NULL;
      px_sort_param[i].file_contents = NULL;
      px_sort_param[i].temp_slots = 0;
      px_sort_param[i].px_stats = NULL;
    }

  /* the workers sort in slices of the leader's buffer, which the leader leaves alone until they are done */
  slice = sort_param->tot_buffers / parallel_num;
  for (i = 0; i < parallel_num; i++)
    {
      px_sort_param[i].internal_memory = sort_param->internal_memory + i * slice * (size_t) DB_PAGESIZE;
      px_sort_param[i].tot_buffers = slice;
      /* a worker reads its share of the data sectors, and makes no more files than that */
      px_sort_param[i].half_files = btsort_get_num_half_tmpfiles (slice, sort_param->data_sects / parallel_num);
      px_sort_param[i].tot_tempfiles = px_sort_param[i].half_files * 2;
      px_sort_param[i].tmp_file_pgs = MIN (CEIL_PTVDIV (slice, px_sort_param[i].half_files), DISK_SECTOR_NPAGES - 1);
      error = btsort_alloc_temp_slots (&px_sort_param[i]);
      if (error != NO_ERROR)
	{
	  goto clear;
	}

      /* init px variable */
      px_sort_param[i].px_status = BTSORT_PX_PROGRESS;
      px_sort_param[i].px_parallel_num = parallel_num;
      /* Copy the parent's thread_p. */
      px_sort_param[i].px_orig_thread_p =
	thread_p->m_px_orig_thread_entry ? thread_p->m_px_orig_thread_entry : thread_p;
      px_sort_param[i].ori_sort_param = sort_param;
      px_sort_param[i].main_error_context = &cuberr::context::get_thread_local_context ();
    }

clear:
  if (error != NO_ERROR)
    {
      /* free memory */
      for (i = 0; i < parallel_num; i++)
	{
	  btsort_free_temp_slots (&px_sort_param[i]);
	}
    }

  return error;
}

/*
 * btsort_px_initialize_stats () - Give a worker its own statistics array when its transaction's statistics are read
 *   thread_p(in): the worker, with the main thread's tran_index and on_trace already copied
 *
 * Note: every worker shares the main thread's tran_index, so without an array of its own perfmon_add_at_offset would
 *	 add to the same pstat_Global.tran_stats[] element with a non-atomic +=, which the workers would race on,
 *	 whenever the transaction's statistics are watched (SET @collect_exec_stats = 1) or traced.
 */
static void
btsort_px_initialize_stats (THREAD_ENTRY * thread_p)
{
  if (!perfmon_parallel_stats_needed (thread_p))
    {
      return;
    }

  perfmon_initialize_parallel_stats (thread_p);
  if (thread_p->m_uses_px_stats == false)
    {
      /* the OOM is already in the error log; clear it so that a later failure of this worker does not publish it
       * as the build's error. The worker then races on the shared counters, as it would with no array. */
      er_log_debug (ARG_FILE_LINE, "btsort_px_initialize_stats: perfmon isolation lost to OOM; "
		    "workers share pstat_Global.tran_stats\n");
      er_clear ();
    }
}

/*
 * btsort_px_hand_over_stats () - Hand the statistics a worker counted to its sort parameters
 *   thread_p(in): the worker
 *   sort_param(in/out): the worker's sort parameters; btsort's cleanup merges their px_stats into the main thread
 *
 * Note: call it after the worker's last statistic, before its task returns: the pool destroys the array of a thread
 *	 entry it recycles. The index-leaf phase reuses the sort phase's parameters, so a second hand-over adds to
 *	 the first.
 */
static void
btsort_px_hand_over_stats (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param)
{
  UINT64 *stats = perfmon_take_parallel_stats (thread_p);

  if (stats == NULL)
    {
      return;
    }

  if (sort_param->px_stats == NULL)
    {
      sort_param->px_stats = stats;
    }
  else
    {
      perfmon_merge_values (sort_param->px_stats, stats);
      perfmon_free_values (stats);
      stats = NULL;
    }
}

/*
 * btsort_listfile_execute () - Parallel worker body: sort this worker's heap sectors into one run, or into the few
 *                             runs the main thread merges itself
 *   return: void (status is published through sort_param->px_status)
 *   thread_ref(in): worker thread
 *   sort_param(in): this worker's sort parameters (get_arg is a per-worker SORT_ARGS copy)
 */
static void
btsort_listfile_execute (cubthread::entry & thread_ref, BTSORT_PARAM * sort_param)
{
  THREAD_ENTRY *thread_p = &thread_ref;
  workmem_worker_guard mem_guard (thread_ref.private_heap_id,
				  (sort_param->qctx != NULL) ? workmem_qctx_get_account (sort_param->qctx) : nullptr);
  BTSORT_PX_STATUS px_status;
  PRED_EXPR_WITH_CONTEXT *filter_pred = NULL;
  FILTER_INDEX_INFO filter_index_info = { NULL, 0 };
  FUNCTION_INDEX_INFO func_index_info;
  XASL_UNPACK_INFO *func_unpack_info = NULL;
  DB_TYPE single_node_type = DB_TYPE_NULL;
  SORT_ARGS *sort_args_p = (SORT_ARGS *) sort_param->get_arg;

  thread_p->push_resource_tracks ();

  thread_ref.tran_index = sort_param->px_orig_thread_p->tran_index;
  thread_ref.m_px_orig_thread_entry = sort_param->px_orig_thread_p;
  thread_ref.conn_entry = sort_param->px_orig_thread_p->conn_entry;
  thread_ref.on_trace = sort_param->px_orig_thread_p->on_trace;
  btsort_px_initialize_stats (thread_p);

  func_index_info.expr_stream = NULL;
  func_index_info.expr_stream_size = 0;

  if (sort_args_p->filter != NULL)
    {
      filter_index_info = *sort_args_p->filter_index_info;
    }

  if (sort_args_p->func_index_info != NULL)
    {
      func_index_info = *sort_args_p->func_index_info;
    }

  sort_args_p->filter = NULL;
  sort_args_p->func_index_info = NULL;

  if (btree_load_filter_pred_function_info
      (thread_p, sort_args_p, &filter_pred, &filter_index_info, &func_index_info, &func_unpack_info,
       &single_node_type) != NO_ERROR)
    {
      px_status = BTSORT_PX_ERR_FAILED;
      goto cleanup;
    }

  sort_args_p->attrinfo_inited = false;
  sort_args_p->scancache_inited = false;
  memset (&sort_args_p->hfscan_cache, 0, sizeof (HEAP_SCANCACHE));
  memset (&sort_args_p->attr_info, 0, sizeof (HEAP_CACHE_ATTRINFO));
  if (bt_load_heap_scancache_start_for_attrinfo (thread_p, sort_args_p, NULL, NULL, true) != NO_ERROR)
    {
      px_status = BTSORT_PX_ERR_FAILED;
      goto cleanup;
    }

  if (btsort_listfile_internal (&thread_ref, sort_param) != NO_ERROR)
    {
      px_status = BTSORT_PX_ERR_FAILED;
    }
  else
    {
      px_status = BTSORT_PX_DONE;
    }

cleanup:
  bt_load_heap_scancache_end_for_attrinfo (thread_p, sort_args_p, NULL, NULL);
  bt_load_clear_pred_and_unpack (thread_p, sort_args_p, func_unpack_info);

  /* the files that hold no run are dead here; the main thread consumes and retires the others */
  for (int k = 0; k < sort_param->tot_tempfiles; k++)
    {
      if (btsort_run_count (&sort_param->file_contents[k]) == 0 && !VFID_ISNULL (&sort_param->temp[k]))
	{
	  (void) file_temp_retire (thread_p, &sort_param->temp[k]);
	  VFID_SET_NULL (&sort_param->temp[k]);
	  file_find_nth_cursor_reset (&sort_param->temp_cursor[k]);
	}
    }

  btsort_px_hand_over_stats (thread_p, sort_param);

  thread_p->pop_resource_tracks ();
  /* the pool recycles this entry without resetting on_trace or conn_entry, so a later unrelated task would
   * otherwise see thread_is_on_trace () as true and a conn_entry that may already be freed (both are cleared the
   * same way in px_task_manager.hpp) */
  thread_ref.on_trace = false;
  thread_ref.conn_entry = NULL;

  /* done */
  pthread_mutex_lock (sort_param->px_mtx);
  sort_param->px_status = px_status;
  if (px_status == BTSORT_PX_ERR_FAILED)
    {
      /* first-error-wins: only the first failing worker publishes its error context into the main
       * thread's context; a later failure must not overwrite the root cause. */
      if (sort_param->ori_sort_param == NULL || !sort_param->ori_sort_param->px_error_published)
	{
	  if (sort_param->ori_sort_param != NULL)
	    {
	      sort_param->ori_sort_param->px_error_published = true;
	    }
	  sort_param->main_error_context->get_current_error_level ().swap (cuberr::context::get_thread_local_error ());
	}
    }
  thread_ref.m_px_orig_thread_entry = NULL;
  pthread_cond_signal (sort_param->complete_cond);
  pthread_mutex_unlock (sort_param->px_mtx);
}

/*
 * btsort_end_parallelism () - Fan-in after all workers finished: merge the worker runs and build the leaf level
 *   return: NO_ERROR or error code
 *   px_sort_param(in): worker parameters
 *   sort_param(in): main sort parameters
 */
static int
btsort_end_parallelism (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param)
{
  int error = NO_ERROR;
  int parallel_num = sort_param->px_parallel_num;

  error = btsort_merge_run_for_parallel_index_leaf_build (thread_p, px_sort_param, sort_param, parallel_num);
  if (error != NO_ERROR)
    {
      return ER_FAILED;
    }

  return error;
}

/*
 * btsort_retire_px_temp_files () - Retire every temp file the workers still hold
 *   return: void
 *   px_sort_param(in): worker parameters
 *   parallel_num(in): number of workers
 *
 * Note: Before btsort_end_parallelism () only on a failure. Afterwards the main thread's merge or the shard build
 *       retires the runs it consumed, and the leaf build retires them here when it fails before either starts.
 */
static void
btsort_retire_px_temp_files (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, int parallel_num)
{
  int i, k;

  if (px_sort_param == NULL)
    {
      return;
    }

  for (i = 0; i < parallel_num; i++)
    {
      if (px_sort_param[i].temp == NULL)
	{
	  /* btsort_copy_sort_param failed before this worker's slots were allocated, or freed them */
	  continue;
	}

      for (k = 0; k < px_sort_param[i].tot_tempfiles; k++)
	{
	  if (!VFID_ISNULL (&px_sort_param[i].temp[k]))
	    {
	      (void) file_temp_retire (thread_p, &px_sort_param[i].temp[k]);
	      VFID_SET_NULL (&px_sort_param[i].temp[k]);
	      file_find_nth_cursor_reset (&px_sort_param[i].temp_cursor[k]);
	    }
	}
    }
}
#endif /* SERVER_MODE */

/************************************************************************/
/* External merge section                                               */
/************************************************************************/

/*
 * btsort_merge_resolve_rec () - The record the merge compares and outputs for one input slot
 *   return: rec, or long_rec when rec is a BIGONE placeholder
 *   rec(in): record peeked from an input section page
 *   long_rec(in): long record retrieved for rec when rec is a BIGONE placeholder
 */
static const RECDES *
btsort_merge_resolve_rec (const RECDES * rec, const RECDES * long_rec)
{
  return (rec->type == REC_BIGONE) ? long_rec : rec;
}

/*
 * btsort_merge_fetch_slot () - Peek a record of an input section page; retrieve it when it is a long record
 *   return: NO_ERROR, or error code
 *   pgbuf(in): page of the input section
 *   slot(in): slot of the record in pgbuf
 *   rec(out): the peeked record
 *   long_rec(in/out): receives the long record when rec is a BIGONE placeholder; grown and reused across
 *                     records by btsort_retrieve_longrec, freed once by the caller
 *
 * Note: Always inlined: the merge loop fetches a record per output record, and with the call sites of the parallel
 *       leaf build the compiler would otherwise leave it out of line.
 */
STATIC_INLINE int
btsort_merge_fetch_slot (THREAD_ENTRY * thread_p, char *pgbuf, int slot, RECDES * rec, RECDES * long_rec)
{
  int error;

  if (btsort_spage_get_record (pgbuf, slot, rec, PEEK) != S_SUCCESS)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
      return ER_SORT_TEMP_PAGE_CORRUPTED;
    }

  if (rec->type == REC_BIGONE)
    {
      if (btsort_retrieve_longrec (thread_p, rec, long_rec) == NULL)
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
    }

  return NO_ERROR;
}

/*
 * btsort_merge_count_active_infiles () - Number of input files that still hold a run
 *   return: the count; the active files are the first ones of the input half
 *   sort_param(in): sort parameters
 *
 * Note: Runs are dealt to the files of a half in turn, so once a file holds none, no later file of the half does
 *       either; the count stops at the first empty file.
 */
static int
btsort_merge_count_active_infiles (const BTSORT_PARAM * sort_param)
{
  int i;

  for (i = sort_param->in_half; i < sort_param->in_half + sort_param->half_files; i++)
    {
      if (sort_param->file_contents[i].first_run == -1)
	{
	  break;
	}
    }

  return (i - sort_param->in_half);
}

/*
 * btsort_merge_count_pass_runs () - Number of runs the longest active input file holds
 *   return: the run count; each run of a merge pass takes one run from every active input file
 *   sort_param(in): sort parameters
 *   act_infiles(in): number of active input files
 */
static int
btsort_merge_count_pass_runs (const BTSORT_PARAM * sort_param, int act_infiles)
{
  int num_runs = 0;
  int len;
  int i;

  for (i = sort_param->in_half; i < sort_param->in_half + act_infiles; i++)
    {
      len = btsort_run_count (&sort_param->file_contents[i]);
      if (len > num_runs)
	{
	  num_runs = len;
	}
    }

  return num_runs;
}

/*
 * btsort_merge_prepare_outfiles () - Give the output files of a pass the pages its runs will take
 *   return: NO_ERROR, or error code
 *   sort_param(in): sort parameters
 *   out_half(in): index of the first output file
 *   put_to_caller(in): true when the single run of this pass goes to put_fn, so no output file receives pages
 *
 * Note: Deals the runs of the input files to the output files as the pass will, which gives the pages each output
 *       file needs. An output file that needs pages is created if it does not exist yet, or grown to that size;
 *       one that needs none is retired so that its pages can be reused.
 */
static int
btsort_merge_prepare_outfiles (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param, int out_half, bool put_to_caller)
{
  int *needed_pages;		/* pages each temp file receives in this pass; tot_tempfiles entries */
  BTSORT_FILE_CONTENTS *contents;
  int contains;
  int alloc_pages;
  int i, k;
  int error_code = NO_ERROR;

  needed_pages = (int *) db_private_alloc (thread_p, (size_t) MAX (sort_param->tot_tempfiles, 1) * sizeof (int));
  if (needed_pages != NULL)
    {
      memset (needed_pages, 0, (size_t) MAX (sort_param->tot_tempfiles, 1) * sizeof (int));
    }
  if (needed_pages == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) sort_param->tot_tempfiles * sizeof (int));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* The k-th output run of the pass merges the k-th runs of the input files and goes to output file
   * out_half + k % half_files; its size is estimated as the pages of those input runs. A pass whose records go to
   * put_fn needs no output pages, so every output file is retired below */
  if (!put_to_caller)
    {
      for (i = sort_param->in_half; i < sort_param->in_half + sort_param->half_files; i++)
	{
	  contents = &sort_param->file_contents[i];
	  for (k = 0; k < btsort_run_count (contents); k++)
	    {
	      needed_pages[out_half + k % sort_param->half_files] += contents->num_pages[contents->first_run + k];
	    }
	}
    }

  /* The pages are allocated without being initialized: nothing is logged on them, since their state after a rollback
   * or a crash does not matter, and the merge writes every page it uses. The files are traversed in reverse order so
   * that the unneeded ones are retired first and their pages can serve the allocations that follow. */
  for (i = out_half + sort_param->half_files - 1; i >= out_half; i--)
    {
      if (needed_pages[i] > 0)
	{
	  if (VFID_ISNULL (&sort_param->temp[i]))
	    {
	      /* the first pass that writes to the file creates it, with the pages it needs */
	      error_code =
		btsort_add_new_file (thread_p, &sort_param->temp[i], &sort_param->temp_cursor[i], needed_pages[i], true,
				     sort_param->tde_encrypted);
	      if (error_code != NO_ERROR)
		{
		  ASSERT_ERROR ();
		  goto exit;
		}
	      continue;
	    }

	  error_code = file_get_num_user_pages (thread_p, &sort_param->temp[i], &contains);
	  if (error_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      goto exit;
	    }
	  alloc_pages = (needed_pages[i] - contains);
	  if (alloc_pages > 0)
	    {
	      error_code = file_alloc_multiple (thread_p, &sort_param->temp[i], NULL, NULL, alloc_pages, NULL);
	      if (error_code != NO_ERROR)
		{
		  ASSERT_ERROR ();
		  goto exit;
		}
	    }
	}
      else
	{
	  /* If there is a file not to be used anymore, destroy it in order to reuse spaces. */
	  if (!VFID_ISNULL (&sort_param->temp[i]))
	    {
	      error_code = file_temp_retire (thread_p, &sort_param->temp[i]);
	      if (error_code != NO_ERROR)
		{
		  ASSERT_ERROR ();
		  goto exit;
		}
	      VFID_SET_NULL (&sort_param->temp[i]);
	      file_find_nth_cursor_reset (&sort_param->temp_cursor[i]);
	    }
	}
    }
exit:
  db_private_free_and_init (thread_p, needed_pages);

  return error_code;
}

/*
 * btsort_merge_assign_sections () - Split internal_memory into one section per active input file and the
 *                                        output section
 *   return: void
 *   ctx(in/out): merge state; reads act_infiles, sets the section sizes and addresses
 *   put_to_caller(in): true when the records of the pass go to put_fn, so the pass has no output section to size
 *
 * Note: The buffer is divided evenly among the inputs and the output, and what the division leaves over goes to
 *       the output section, so the output never has fewer pages than an input; at a high fan-in the remainder makes
 *       it the larger one (128 pages over 64 inputs: one page per input, 64 for the output). The output pages go to
 *       the output file through the page buffer one at a time (btsort_write_area ()), so the output needs no more
 *       pages than an input. A pass whose records go to put_fn divides the whole buffer among its inputs.
 */
static void
btsort_merge_assign_sections (BTSORT_MERGE_CTX * ctx, bool put_to_caller)
{
  BTSORT_PARAM *sort_param = ctx->sort_param;
  int sectsize = MAX (1, sort_param->tot_buffers / (ctx->act_infiles + (put_to_caller ? 0 : 1)));
  int i;

  ctx->out.sectsize = sort_param->tot_buffers - sectsize * ctx->act_infiles;

  for (i = 0; i < ctx->act_infiles; i++)
    {
      ctx->in[i].sectaddr = sort_param->internal_memory + (i * sectsize * DB_PAGESIZE);
      ctx->in[i].sectsize = sectsize;
    }

  ctx->out.sectaddr = sort_param->internal_memory + (ctx->act_infiles * sectsize * DB_PAGESIZE);
}

/*
 * btsort_merge_reset_out_section () - Make every page of the output section an empty slotted page and point
 *                                      the output cursor at the first one
 *   return: void
 *   ctx(in/out): merge state
 */
static void
btsort_merge_reset_out_section (BTSORT_MERGE_CTX * ctx)
{
  int i;

  ctx->out.cur_page_idx = 0;
  ctx->out.cur_pgptr = ctx->out.sectaddr;
  for (i = 0; i < ctx->out.sectsize; i++)
    {
      btsort_spage_initialize (ctx->out.sectaddr + (i * DB_PAGESIZE));
    }
}

/*
 * btsort_merge_bind_input () - Point an input at the first run of a temp file
 *   return: void
 *   in(out): the input; its section is assigned separately
 *   owner(in): the sort parameters the file belongs to: this sort's, or a worker's when the main thread of a
 *              parallel sort merges the workers' runs
 *   file_idx(in): the file, among the owner's temp files
 */
static void
btsort_merge_bind_input (BTSORT_MERGE_INPUT * in, BTSORT_PARAM * owner, int file_idx)
{
  in->vfid = &owner->temp[file_idx];
  in->temp_cursor = &owner->temp_cursor[file_idx];
  in->file_contents = &owner->file_contents[file_idx];
  in->file_next_page = 0;
}

/*
 * btsort_merge_load_in_section () - Read the next pages of the first run of an input's file into its section and
 *                                  position the input on the first record of the first page
 *   return: NO_ERROR, or error code
 *   in(in/out): the input
 *
 * Note: Reads at most sectsize pages and takes them off the run's page count. The caller fetches the record.
 *       Never inlined: it runs once per section, and inlined into the merge loop it costs the per-record path
 *       about 0.4% more instructions (register pressure).
 */
static int
btsort_merge_load_in_section (THREAD_ENTRY * thread_p, BTSORT_MERGE_INPUT * in)
{
  int read_pages;
  int error;

  read_pages = MIN (BTSORT_FIRST_RUN_PAGES_LEFT (in->file_contents), in->sectsize);

  error = btsort_read_area (thread_p, in->vfid, in->temp_cursor, in->file_next_page, read_pages, in->sectaddr);
  if (error != NO_ERROR)
    {
      return error;
    }

  in->file_next_page += read_pages;
  BTSORT_FIRST_RUN_PAGES_LEFT (in->file_contents) -= read_pages;

  in->cur_pgptr = in->sectaddr;
  in->cur_page_idx = 0;
  in->loaded_pages = read_pages;
  in->cur_slotid = 0;
  in->cur_page_nrecs = btsort_spage_get_numrecs (in->cur_pgptr);

  return NO_ERROR;
}

/*
 * btsort_merge_advance_input () - Step an input past the record just output
 *   return: NO_ERROR, or error code
 *   ctx(in/out): merge state
 *   in_idx(in): the input whose smallest record was just output
 *   run_done(out): true when the input's current run is exhausted, so it has no record left to fetch
 *
 * Note: Moves to the next slot, else to the next page of the section, else reads the next pages of the run.
 *       Leaving the page clears page_tail_is_min. The caller fetches the record the cursor now points at.
 */
static int
btsort_merge_advance_input (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int in_idx, bool * run_done)
{
  BTSORT_MERGE_INPUT *in = &ctx->in[in_idx];

  *run_done = false;

  if (++in->cur_slotid < in->cur_page_nrecs)
    {
      return NO_ERROR;
    }

  /* The current input page is finished */
  ctx->page_tail_is_min = false;

  if (++in->cur_page_idx < in->loaded_pages)
    {
      /* Switch to the next page in the input section */
      in->cur_pgptr = in->sectaddr + in->cur_page_idx * DB_PAGESIZE;
      in->cur_slotid = 0;
      in->cur_page_nrecs = btsort_spage_get_numrecs (in->cur_pgptr);
      return NO_ERROR;
    }

  /* The input section is finished */
  if (BTSORT_FIRST_RUN_PAGES_LEFT (in->file_contents) == 0)
    {
      /* Current input run on this input file has finished */
      *run_done = true;
      return NO_ERROR;
    }

  /* There are still some pages in the current input run */
  return btsort_merge_load_in_section (thread_p, in);
}

/*
 * btsort_merge_cmp_inputs () - Compare the smallest records of two inputs
 *   return: the comparison result of cmp_fn
 *   in(in): input sections
 *   a(in), b(in): input section indexes
 *   cmp_fn(in), cmp_arg(in): the comparison function and its argument
 *
 * Note: cmp_fn and cmp_arg come as arguments rather than from the merge state so that the merge loop can keep them
 *       in registers across the calls.
 */
static int
btsort_merge_cmp_inputs (const BTSORT_MERGE_INPUT * in, int a, int b, BTSORT_CMP_FUNC * cmp_fn, void *cmp_arg)
{
  return (*cmp_fn) (btsort_merge_resolve_rec (&in[a].rec, &in[a].long_rec)->data,
		    btsort_merge_resolve_rec (&in[b].rec, &in[b].long_rec)->data, cmp_arg);
}

/*
 * btsort_merge_heap_sift_down () - Sink a heap entry until neither of its children compares smaller
 *   return: void
 *   in(in): input sections
 *   heap(in/out): min-heap of input indexes
 *   heap_n(in): entries in the heap
 *   pos(in): position of the entry to sink
 *   cmp_fn(in), cmp_arg(in): the comparison function and its argument
 *
 * Note: Always inlined: the merge loop comes here whenever the minimum input changes, and at a small fan-in the
 *       call would cost more than the loop.
 */
STATIC_INLINE void
btsort_merge_heap_sift_down (const BTSORT_MERGE_INPUT * in, int *heap, int heap_n, int pos, BTSORT_CMP_FUNC * cmp_fn,
			     void *cmp_arg)
{
  int child;
  int tmp;

  for (;;)
    {
      child = 2 * pos + 1;
      if (child >= heap_n)
	{
	  break;
	}

      if (child + 1 < heap_n && btsort_merge_cmp_inputs (in, heap[child + 1], heap[child], cmp_fn, cmp_arg) < 0)
	{
	  child++;
	}

      if (btsort_merge_cmp_inputs (in, heap[pos], heap[child], cmp_fn, cmp_arg) <= 0)
	{
	  break;
	}

      tmp = heap[pos];
      heap[pos] = heap[child];
      heap[child] = tmp;
      pos = child;
    }
}

/*
 * btsort_merge_heap_second () - Find the smaller child of the heap root: the input holding the second smallest record
 *   return: its heap position, 1 or 2; 0 when the root has no child
 *   in(in): input sections
 *   heap(in): min-heap of input indexes
 *   heap_n(in): entries in the heap
 *   cmp_fn(in), cmp_arg(in): the comparison function and its argument
 */
static int
btsort_merge_heap_second (const BTSORT_MERGE_INPUT * in, const int *heap, int heap_n, BTSORT_CMP_FUNC * cmp_fn,
			  void *cmp_arg)
{
  if (heap_n < 2)
    {
      return 0;
    }

  if (heap_n > 2 && btsort_merge_cmp_inputs (in, heap[2], heap[1], cmp_fn, cmp_arg) < 0)
    {
      return 2;
    }

  return 1;
}

/*
 * btsort_merge_heap_build () - Put the active inputs into the heap, ordered by their smallest records
 *   return: void
 *   in(in): input sections
 *   heap(out): min-heap of input indexes; heap[0] is the input holding the minimum record
 *   heap_n(in): active inputs, the entries of the heap
 *   cmp_fn(in), cmp_arg(in): the comparison function and its argument
 *
 * Note: Floyd's bottom-up construction: at most 2 * heap_n comparisons.
 */
static void
btsort_merge_heap_build (const BTSORT_MERGE_INPUT * in, int *heap, int heap_n, BTSORT_CMP_FUNC * cmp_fn, void *cmp_arg)
{
  int i;

  for (i = 0; i < heap_n; i++)
    {
      heap[i] = i;
    }

  for (i = heap_n / 2 - 1; i >= 0; i--)
    {
      btsort_merge_heap_sift_down (in, heap, heap_n, i, cmp_fn, cmp_arg);
    }
}

/*
 * btsort_merge_heap_replace_top () - Restore the heap after the smallest record of the root input changed
 *   return: the heap position of the smaller child of the root afterwards (see btsort_merge_heap_second)
 *   in(in): input sections
 *   heap(in/out): min-heap of input indexes
 *   heap_n(in): entries in the heap
 *   second(in): the heap position of the smaller child of the root before the change
 *   cmp_fn(in), cmp_arg(in): the comparison function and its argument
 *
 * Note: The children of the root are as they were, so the new record is compared with the known smaller child
 *       first: one comparison settles the usual case where the root input still holds the minimum. Otherwise the
 *       root sinks from that child's position and the smaller child is found again.
 */
static int
btsort_merge_heap_replace_top (const BTSORT_MERGE_INPUT * in, int *heap, int heap_n, int second,
			       BTSORT_CMP_FUNC * cmp_fn, void *cmp_arg)
{
  int tmp;

  if (second == 0 || btsort_merge_cmp_inputs (in, heap[0], heap[second], cmp_fn, cmp_arg) <= 0)
    {
      /* the root input still holds the minimum record */
      return second;
    }

  tmp = heap[0];
  heap[0] = heap[second];
  heap[second] = tmp;
  btsort_merge_heap_sift_down (in, heap, heap_n, second, cmp_fn, cmp_arg);

  return btsort_merge_heap_second (in, heap, heap_n, cmp_fn, cmp_arg);
}

/*
 * btsort_merge_check_page_tail () - Test whether the rest of the min input's page can be output without
 *                                     comparing
 *   return: NO_ERROR, or error code
 *   ctx(in/out): merge state; page_tail_is_min is set when the last record of the min input's current page
 *                does not compare greater than the second smallest input's record
 *   min(in): the input holding the minimum record
 *   second(in): the input holding the second smallest record, or -1 when min is the only input left
 *
 * Note: Only raises page_tail_is_min. The callers clear it when the min input leaves its page.
 */
static int
btsort_merge_check_page_tail (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int min, int second)
{
  BTSORT_PARAM *sort_param = ctx->sort_param;
  BTSORT_MERGE_INPUT *min_in = &ctx->in[min];
  RECDES tail_rec = RECDES_INITIALIZER;
  char *tail_key, *second_key;
  int error;

  if (second < 0)
    {
      /* the min input is the only one left */
      return NO_ERROR;
    }

  error =
    btsort_merge_fetch_slot (thread_p, min_in->cur_pgptr, min_in->cur_page_nrecs - 1, &tail_rec, &ctx->tail_long_rec);
  if (error != NO_ERROR)
    {
      return error;
    }

  tail_key = btsort_merge_resolve_rec (&tail_rec, &ctx->tail_long_rec)->data;
  second_key = btsort_merge_resolve_rec (&ctx->in[second].rec, &ctx->in[second].long_rec)->data;
  if ((*sort_param->cmp_fn) (tail_key, second_key, sort_param->cmp_arg) <= 0)
    {
      ctx->page_tail_is_min = true;
    }

  return NO_ERROR;
}

/*
 * btsort_merge_put_to_caller () - Hand an input's smallest record to put_fn
 *   return: NO_ERROR, or the error put_fn returned
 *   ctx(in): merge state
 *   in_idx(in): the input
 *
 * Note: The very last run of a serial merge goes to the caller this way instead of to a temp file.
 */
static int
btsort_merge_put_to_caller (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int in_idx)
{
  BTSORT_PARAM *sort_param = ctx->sort_param;
  BTSORT_MERGE_INPUT *in = &ctx->in[in_idx];
  const RECDES *rec = btsort_merge_resolve_rec (&in->rec, &in->long_rec);

  return (*sort_param->put_fn) (thread_p, rec, sort_param->put_arg);
}

/*
 * btsort_merge_flush_out_section () - Write the first num_pages pages of the output section to the output file
 *   return: NO_ERROR, or error code
 *   ctx(in/out): merge state; the output file's file_next_page and out.run_written_pages grow by num_pages
 *   num_pages(in): pages to write
 */
static int
btsort_merge_flush_out_section (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int num_pages)
{
  BTSORT_PARAM *sort_param = ctx->sort_param;
  int out_file_idx = ctx->out.file_idx;
  int error;

  error =
    btsort_write_area (thread_p, &sort_param->temp[out_file_idx], &sort_param->temp_cursor[out_file_idx],
		       ctx->file_next_page[out_file_idx], num_pages, ctx->out.sectaddr, sort_param->tde_encrypted);
  if (error != NO_ERROR)
    {
      return error;
    }

  ctx->file_next_page[out_file_idx] += num_pages;
  ctx->out.run_written_pages += num_pages;

  return NO_ERROR;
}

/*
 * btsort_merge_append_to_run () - Insert an input's smallest record into the output section
 *   return: NO_ERROR, or error code
 *   ctx(in/out): merge state
 *   in_idx(in): the input
 *
 * Note: A full page moves the cursor to the next page of the section; a full section is flushed first. A BIGONE
 *       placeholder is written as is; the long record stays in the overflow file.
 */
static int
btsort_merge_append_to_run (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, int in_idx)
{
  RECDES *rec = &ctx->in[in_idx].rec;
  int error;

  if (btsort_spage_insert (ctx->out.cur_pgptr, rec) != NULL_SLOTID)
    {
      return NO_ERROR;
    }

  /* Current output buffer is full */
  if (++ctx->out.cur_page_idx < ctx->out.sectsize)
    {
      /* There is another buffer in the output section; so insert the new record there */
      ctx->out.cur_pgptr += DB_PAGESIZE;
    }
  else
    {
      /* Output section is full; flush it and start over at its first buffer */
      error = btsort_merge_flush_out_section (thread_p, ctx, ctx->out.sectsize);
      if (error != NO_ERROR)
	{
	  return error;
	}

      btsort_merge_reset_out_section (ctx);
    }

  if (btsort_spage_insert (ctx->out.cur_pgptr, rec) == NULL_SLOTID)
    {
      /* Slotted page module refuses to insert a short size record (a temporary record that was already in a
       * slotted page) to an empty page. This should never happen. */
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_GENERIC_ERROR;
    }

  return NO_ERROR;
}

/*
 * btsort_merge_close_run () - Record the run just produced and move on to the next output file
 *   return: NO_ERROR, or error code
 *   ctx(in/out): merge state
 *
 * Note: Takes the consumed run off every input file of the half, the inactive ones included.
 */
static int
btsort_merge_close_run (BTSORT_MERGE_CTX * ctx)
{
  BTSORT_PARAM *sort_param = ctx->sort_param;
  int error;
  int i;

  for (i = sort_param->in_half; i < sort_param->in_half + sort_param->half_files; i++)
    {
      btsort_run_remove_first (&sort_param->file_contents[i]);
    }

  error = btsort_run_add_new (sort_param->qctx_hid, &sort_param->file_contents[ctx->out.file_idx],
			      ctx->out.run_written_pages);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (++ctx->out.file_idx >= ctx->out_half + sort_param->half_files)
    {
      ctx->out.file_idx = ctx->out_half;
    }

  return NO_ERROR;
}

/*
 * btsort_merge_copy_run () - Copy the first run of an input to the current output file as it is
 *   return: NO_ERROR, or error code
 *   ctx(in/out): merge state
 *   in(in/out): the input
 *
 * Note: Used when one input is the only active one on the last run of a pass: there is nothing to merge. The whole
 *       internal_memory is the copy buffer. The run moves from the input file's list to the output file's list.
 */
static int
btsort_merge_copy_run (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, BTSORT_MERGE_INPUT * in)
{
  BTSORT_PARAM *sort_param = ctx->sort_param;
  int out_file_idx = ctx->out.file_idx;
  int cp_pages = BTSORT_FIRST_RUN_PAGES_LEFT (in->file_contents);
  int read_pages;
  int error;

  error = btsort_run_add_new (sort_param->qctx_hid, &sort_param->file_contents[out_file_idx], cp_pages);
  if (error != NO_ERROR)
    {
      return error;
    }
  btsort_run_remove_first (in->file_contents);

  while (cp_pages > 0)
    {
      read_pages = MIN (cp_pages, sort_param->tot_buffers);

      error =
	btsort_read_area (thread_p, in->vfid, in->temp_cursor, in->file_next_page, read_pages,
			  sort_param->internal_memory);
      if (error != NO_ERROR)
	{
	  return error;
	}
      in->file_next_page += read_pages;

      error =
	btsort_write_area (thread_p, &sort_param->temp[out_file_idx], &sort_param->temp_cursor[out_file_idx],
			   ctx->file_next_page[out_file_idx], read_pages, sort_param->internal_memory,
			   sort_param->tde_encrypted);
      if (error != NO_ERROR)
	{
	  return error;
	}
      ctx->file_next_page[out_file_idx] += read_pages;

      cp_pages -= read_pages;
    }

  return NO_ERROR;
}

/*
 * btsort_merge_start_run () - Set up the inputs and the output section for the next output run
 *   return: NO_ERROR, or error code
 *   ctx(in/out): merge state
 *
 * Note: Loads the first pages of every input run, fetches their first records and empties the output section. The
 *       caller builds the heap over the inputs.
 */
static int
btsort_merge_start_run (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx)
{
  int error;
  int i;

  for (i = 0; i < ctx->act_infiles; i++)
    {
      error = btsort_merge_load_in_section (thread_p, &ctx->in[i]);
      if (error != NO_ERROR)
	{
	  return error;
	}

      error =
	btsort_merge_fetch_slot (thread_p, ctx->in[i].cur_pgptr, ctx->in[i].cur_slotid, &ctx->in[i].rec,
				 &ctx->in[i].long_rec);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  btsort_merge_reset_out_section (ctx);
  ctx->out.run_written_pages = 0;

  return NO_ERROR;
}

/*
 * btsort_merge_produce_run () - Merge the first run of every active input file into one output run
 *   return: NO_ERROR, or error code
 *   ctx(in/out): merge state
 *   put_to_caller(in): true when the records go to put_fn instead of the output section: the final run of a
 *                      serial merge
 *
 * Note: The caller decides where the run goes. Every other run, the final run of a parallel merge included, goes to
 *       the current output file.
 */
static int
btsort_merge_produce_run (THREAD_ENTRY * thread_p, BTSORT_MERGE_CTX * ctx, bool put_to_caller)
{
  /* what the merge loop touches per record stays out of ctx, so that no call forces it to be read again */
  BTSORT_CMP_FUNC *cmp_fn = ctx->sort_param->cmp_fn;
  void *cmp_arg = ctx->sort_param->cmp_arg;
  BTSORT_MERGE_INPUT *in = ctx->in;
  int *heap = ctx->heap;
  int heap_n;			/* inputs in the heap: those whose run still holds a record */
  int second;			/* heap position (1 or 2) of the input holding the second smallest record; 0 when none */
  bool run_done;
  int min_in_idx;
  int error;

  error = btsort_merge_start_run (thread_p, ctx);
  if (error != NO_ERROR)
    {
      return error;
    }

  heap_n = ctx->act_infiles;
  btsort_merge_heap_build (in, heap, heap_n, cmp_fn, cmp_arg);
  second = btsort_merge_heap_second (in, heap, heap_n, cmp_fn, cmp_arg);

  /* page tail check */
  ctx->page_tail_is_min = false;
  error = btsort_merge_check_page_tail (thread_p, ctx, heap[0], (second > 0) ? heap[second] : -1);
  if (error != NO_ERROR)
    {
      return error;
    }

  for (;;)
    {
      /* Output the minimum record */
      min_in_idx = heap[0];
      if (put_to_caller)
	{
	  error = btsort_merge_put_to_caller (thread_p, ctx, min_in_idx);
	}
      else
	{
	  error = btsort_merge_append_to_run (thread_p, ctx, min_in_idx);
	}
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* Advance that input to its next record */
      error = btsort_merge_advance_input (thread_p, ctx, min_in_idx, &run_done);
      if (error != NO_ERROR)
	{
	  return error;
	}

      if (run_done)
	{
	  /* drop the exhausted input from the heap: the last entry takes the root and sinks to its place */
	  heap[0] = heap[--heap_n];
	  if (heap_n == 0)
	    {
	      break;
	    }
	  btsort_merge_heap_sift_down (in, heap, heap_n, 0, cmp_fn, cmp_arg);
	  second = btsort_merge_heap_second (in, heap, heap_n, cmp_fn, cmp_arg);
	  continue;
	}

      error =
	btsort_merge_fetch_slot (thread_p, ctx->in[min_in_idx].cur_pgptr, ctx->in[min_in_idx].cur_slotid,
				 &ctx->in[min_in_idx].rec, &ctx->in[min_in_idx].long_rec);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* Find the new minimum record */
      if (!ctx->page_tail_is_min)
	{
	  second = btsort_merge_heap_replace_top (in, heap, heap_n, second, cmp_fn, cmp_arg);
	  if (in[heap[0]].cur_slotid == 0)
	    {
	      /* new input page is entered */
	      error = btsort_merge_check_page_tail (thread_p, ctx, heap[0], (second > 0) ? heap[second] : -1);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	    }
	}
    }

  if (!put_to_caller)
    {
      /* Flush whatever is left on the output section; out.cur_page_idx counts from 0 */
      error = btsort_merge_flush_out_section (thread_p, ctx, ctx->out.cur_page_idx + 1);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  return NO_ERROR;
}

/*
 * btsort_exphase_merge () - Merge the runs of the temp files pass by pass until one run is left
 *   return: NO_ERROR, or error code
 *   sort_param(in/out): sort parameters
 *
 * Note: A pass merges the first runs of the active input files into one output run until the input runs are used
 *       up, deals the output runs to the output files in turn, and then exchanges the input and output halves.
 *       The pass that produces one run is the last: a serial merge hands its records to put_fn, a parallel merge
 *       writes them to an output file for the main thread, or, when BTSORT_PX_LEADER_FANIN allows, leaves that
 *       pass to the main thread altogether, with its input runs where they are.
 */
static int
btsort_exphase_merge (THREAD_ENTRY * thread_p, BTSORT_PARAM * sort_param)
{
  BTSORT_MERGE_CTX ctx;		/* input/output sections and the heap of the inputs' smallest records */
  int pre_act_infiles;		/* active input files before the recount of the last run */
  int num_runs;			/* output runs of this pass */
  bool very_last_run;		/* this pass produces the final run of the sort */
  bool put_to_caller;		/* the final run goes to put_fn instead of an output file */
  int error;
  int runs_left;		/* runs of the pass still to produce */
  int prev_in_half;		/* for the in/out half exchange */
  int i;
  int num_files;		/* temp files in use, for the log */
  size_t arrays_size;		/* the block holding in, file_next_page and heap */

  error = NO_ERROR;

  memset (&ctx, 0, sizeof (ctx));
  ctx.sort_param = sort_param;

  /* the per-input and per-file arrays of the merge state, in one block: in[half_files], file_next_page[tot_tempfiles],
   * heap[half_files]. The inputs start zeroed so that bailout finds no long record buffer to free. */
  arrays_size = (size_t) sort_param->half_files * sizeof (BTSORT_MERGE_INPUT)
    + (size_t) (sort_param->tot_tempfiles + sort_param->half_files) * sizeof (int);
  ctx.in = (BTSORT_MERGE_INPUT *) db_private_alloc (thread_p, MAX (arrays_size, (size_t) 1));
  if (ctx.in != NULL)
    {
      memset (ctx.in, 0, MAX (arrays_size, (size_t) 1));
    }
  if (ctx.in == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, arrays_size);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  ctx.file_next_page = (int *) (ctx.in + sort_param->half_files);
  ctx.heap = ctx.file_next_page + sort_param->tot_tempfiles;

  ctx.out_half = (sort_param->in_half == 0) ? sort_param->half_files : 0;

  /* One pass per iteration, while more than one input file holds a run */
  while ((ctx.act_infiles = btsort_merge_count_active_infiles (sort_param)) > 1)
    {
      /* The active files of the input half are the inputs of the pass; every file is read and written from its first
       * page */
      for (i = 0; i < ctx.act_infiles; i++)
	{
	  btsort_merge_bind_input (&ctx.in[i], sort_param, sort_param->in_half + i);
	}
      for (i = 0; i < sort_param->tot_tempfiles; i++)
	{
	  ctx.file_next_page[i] = 0;
	}

      ctx.out.file_idx = ctx.out_half;

      /* Runs this pass produces; the pass that produces one is the last */
      num_runs = btsort_merge_count_pass_runs (sort_param, ctx.act_infiles);

      very_last_run = (num_runs == 1);
      if (very_last_run && BTSORT_IS_PARALLEL (sort_param)
	  && ctx.act_infiles * sort_param->px_parallel_num <= BTSORT_PX_LEADER_FANIN)
	{
	  /* the main thread takes the runs of this pass as they are, one per file, with those of the other workers:
	   * leave them */
	  if (prm_get_bool_value (PRM_ID_LOG_BTREE_OPS))
	    {
	      _er_log_debug (ARG_FILE_LINE, "DEBUG_BTREE: btsort merge: %d run(s) left to the main thread",
			     ctx.act_infiles);
	    }
	  break;
	}

      /* the final run of a parallel merge goes to an output file, which the main thread reads */
      put_to_caller = very_last_run && !BTSORT_IS_PARALLEL (sort_param);

      /* Distribute the internal memory to the input and output sections */
      btsort_merge_assign_sections (&ctx, put_to_caller);

      /* Create or grow the output files for the runs of this pass; the final run of a serial merge goes to put_fn
       * and takes no pages */
      error = btsort_merge_prepare_outfiles (thread_p, sort_param, ctx.out_half, put_to_caller);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto bailout;
	}

      if (prm_get_bool_value (PRM_ID_LOG_BTREE_OPS))
	{
	  for (i = 0, num_files = 0; i < sort_param->tot_tempfiles; i++)
	    {
	      num_files += !VFID_ISNULL (&sort_param->temp[i]);
	    }
	  _er_log_debug (ARG_FILE_LINE, "DEBUG_BTREE: btsort merge pass: fan-in %d, %d run(s)%s, %d temp files",
			 ctx.act_infiles, num_runs, put_to_caller ? " to put_fn" : "", num_files);
	}

      /* Produce the runs of the pass */
      for (runs_left = num_runs; runs_left > 0; runs_left--)
	{
	  if (!very_last_run && (runs_left == 1))
	    {
	      /* Last run of the pass: some input files may have run out */
	      pre_act_infiles = ctx.act_infiles;
	      ctx.act_infiles = btsort_merge_count_active_infiles (sort_param);
	      if (ctx.act_infiles != pre_act_infiles)
		{
		  if (ctx.act_infiles == 1)
		    {
		      /* One active input file: nothing to merge, copy its run to the current output file. The active files
		       * are the first ones of the input half, so the one left is input 0. */
		      error = btsort_merge_copy_run (thread_p, &ctx, &ctx.in[0]);
		      if (error != NO_ERROR)
			{
			  goto bailout;
			}

		      /* copy_run moved the run itself, and this was the last run of the pass */
		      continue;
		    }

		  /* There are more than one active input files; redistribute buffers */
		  btsort_merge_assign_sections (&ctx, put_to_caller);
		}
	    }

	  error = btsort_merge_produce_run (thread_p, &ctx, put_to_caller);
	  if (error != NO_ERROR)
	    {
	      goto bailout;
	    }

	  error = btsort_merge_close_run (&ctx);
	  if (error != NO_ERROR)
	    {
	      goto bailout;
	    }
	}

      /* Exchange input and output file indices */
      prev_in_half = sort_param->in_half;
      sort_param->in_half = ctx.out_half;
      ctx.out_half = prev_in_half;
    }

bailout:

  for (i = 0; i < sort_param->half_files; i++)
    {
      if (ctx.in[i].long_rec.data != NULL)
	{
	  db_private_free_and_init (thread_p, ctx.in[i].long_rec.data);
	}
    }

  if (ctx.tail_long_rec.data != NULL)
    {
      db_private_free_and_init (thread_p, ctx.tail_long_rec.data);
    }
  db_private_free_and_init (thread_p, ctx.in);

  return error;
}

#if defined(SERVER_MODE)
/************************************************************************/
/* Parallel merge section                                               */
/************************************************************************/

/*
 * btsort_merge_run_for_parallel_index_leaf_build () - Build the leaf level from the runs the workers left
 *   return: NO_ERROR, or error code
 *   px_sort_param(in): worker parameters
 *   sort_param(in): main sort parameters; put_fn builds the leaf level
 *   parallel_num(in): number of workers
 *
 * Note: The shard put partitions the runs the workers left into key ranges and builds them in parallel
 *       (btsort_px_construct_index_leaf). Otherwise the main thread merges every run the workers left in one pass
 *       and hands the records to put_fn, as the final pass of a serial sort does.
 */
static int
btsort_merge_run_for_parallel_index_leaf_build (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param,
						BTSORT_PARAM * sort_param, int parallel_num)
{
  int error = NO_ERROR;
  int i;
  SORT_ARGS *sort_args_p;
  LOAD_ARGS *load_args_p;

  if (parallel_num > BTSORT_MAX_PARALLEL)
    {
      return ER_FAILED;
    }

  sort_args_p = (SORT_ARGS *) sort_param->get_arg;
  load_args_p = (LOAD_ARGS *) sort_param->put_arg;

  for (i = 0; i < parallel_num; i++)
    {
      SORT_ARGS *px_sort_args_p = (SORT_ARGS *) px_sort_param[i].get_arg;
      sort_args_p->n_oids += px_sort_args_p->n_oids;
      sort_args_p->n_nulls += px_sort_args_p->n_nulls;
      sort_args_p->n_ovf_keys += px_sort_args_p->n_ovf_keys;
      sort_args_p->sum_ovf_pages += px_sort_args_p->sum_ovf_pages;
    }

  /*
   * the shard put is restricted to genuinely parallel construction.  btsort_px_construct_index_leaf
   * owns both the shard-count decision and the main/overflow-key file creation: it creates and attaches both
   * files, in one sysop, only once it has committed to n_shards >= 2, and demotes load_args_p to the serial
   * put (with no file created yet) whenever it falls back to BT_PX_NOT_ATTEMPTED.  This removes the
   * previous eager file-creation window (main file created and attached to the outer transaction ahead of
   * knowing whether the shard build would actually engage): on the n_shards < 2 fallthrough, no file exists
   * yet when we reach the legacy path below, so there is nothing left orphaned if the eventual put fails --
   * the legacy path creates the file itself, wrapped in the very sysop the put's failure would abort.
   */
  {
    /*
     * Build the tree straight from the workers' sorted runs.  Each shard worker k-way merges its own key
     * range of every run while putting, so the leaf level is built by several threads rather than by the main
     * thread alone.  BT_PX_NOT_ATTEMPTED falls through to the legacy path below, where the main thread merges
     * every run into put_fn (btsort_merge_px_runs).
     */
    BT_LOAD_PX_OUTCOME outcome = btsort_px_construct_index_leaf (thread_p, px_sort_param, sort_param, parallel_num);
    if (outcome != BT_PX_NOT_ATTEMPTED)
      {
	/* the workers' runs were consumed in place; nothing staged them into sort_param->temp, so retire their
	 * files here (the BTSORT_PX_THREAD_IN_PARALLEL resource cleanup never retires temp files). */
	for (i = 0; i < parallel_num; i++)
	  {
	    for (int k = 0; k < px_sort_param[i].tot_tempfiles; k++)
	      {
		int retire_error;

		if (btsort_run_count (&px_sort_param[i].file_contents[k]) == 0
		    || VFID_ISNULL (&px_sort_param[i].temp[k]))
		  {
		    continue;
		  }
		retire_error = file_temp_retire (thread_p, &px_sort_param[i].temp[k]);
		if (retire_error == NO_ERROR)
		  {
		    VFID_SET_NULL (&px_sort_param[i].temp[k]);
		    file_find_nth_cursor_reset (&px_sort_param[i].temp_cursor[k]);
		  }
		else
		  {
		    ASSERT_ERROR ();
		    error = retire_error;
		  }
	      }
	  }
	return outcome == BT_PX_TREE_DONE ? error : ER_FAILED;
      }
  }

  /* the shard put is restricted to genuinely parallel construction, so by construction we never
   * reach here with it still enabled -- btsort_px_construct_index_leaf above either committed to
   * the parallel shard path (returning before this point) or demoted load_args_p to the serial put before
   * returning BT_PX_NOT_ATTEMPTED. The file was therefore never created above; create it now and leave the
   * wrapping sysop open through the put below, exactly like the single-process (serial) fallback in
   * btree_sort() does -- xbtree_load_index attaches it to the outer transaction once the tree is fully
   * built. */
  assert (!bt_load_parallel_enabled (load_args_p));
  log_sysop_start (thread_p);
  if (btree_create_file
      (thread_p, &sort_args_p->class_ids[0], sort_args_p->attr_ids[0], sort_args_p->btid->sys_btid) != NO_ERROR)
    {
      ASSERT_ERROR ();
      log_sysop_abort (thread_p);
      /* the runs are not merged: retire them here, as btsort_merge_px_runs would */
      btsort_retire_px_temp_files (thread_p, px_sort_param, parallel_num);
      return ER_FAILED;
    }

  /* if loading is aborted or if transaction is aborted, vacuum must be notified before file is destoyed. */
  vacuum_log_add_dropped_file (thread_p, &sort_args_p->btid->sys_btid->vfid, NULL, VACUUM_LOG_ADD_DROPPED_FILE_UNDO);

  if (btsort_merge_px_runs (thread_p, px_sort_param, sort_param, parallel_num) != NO_ERROR)
    {
      /* A sysop is open here unconditionally (the create-file above), so the abort is unconditional. */
      log_sysop_abort (thread_p);
      error = ER_FAILED;
    }

  return error;
}

/*
 * btsort_merge_px_runs () - Merge the runs the workers left into put_fn in one pass
 *   return: NO_ERROR, or error code
 *   px_sort_param(in): worker parameters; every temp file of theirs that holds a run is an input
 *   sort_param(in): main sort parameters: the comparison and put functions
 *   parallel_num(in): number of workers
 *
 * Note: A worker ends with one result run, or with the runs of its last pass when btsort_exphase_merge left them to
 *       this merge (BTSORT_PX_LEADER_FANIN). The runs of a worker are read through its sort buffer, free once the
 *       worker is done, divided into one input section per run. The workers' temp files are retired here, whether
 *       the merge succeeds or not.
 */
static int
btsort_merge_px_runs (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param,
		      int parallel_num)
{
  BTSORT_MERGE_CTX ctx;
  BTSORT_PARAM *px;
  BTSORT_MERGE_INPUT *in;
  int n_inputs = 0;
  int runs;			/* runs one worker left */
  int sectsize;			/* pages of each of its input sections */
  size_t arrays_size;
  int error = NO_ERROR;
  int w, k, j;

  for (w = 0; w < parallel_num; w++)
    {
      for (k = 0; k < px_sort_param[w].tot_tempfiles; k++)
	{
	  n_inputs += btsort_run_count (&px_sort_param[w].file_contents[k]);
	}
    }
  if (n_inputs == 0)
    {
      /* no records at all */
      btsort_retire_px_temp_files (thread_p, px_sort_param, parallel_num);
      return NO_ERROR;
    }

  memset (&ctx, 0, sizeof (ctx));
  ctx.sort_param = sort_param;

  /* the inputs and the heap over them, in one block; the inputs start zeroed so that no long record buffer is freed
   * before it exists */
  arrays_size = sizeof (BTSORT_MERGE_INPUT) * n_inputs + sizeof (int) * n_inputs;
  ctx.in = (BTSORT_MERGE_INPUT *) db_private_alloc (thread_p, MAX (arrays_size, (size_t) 1));
  if (ctx.in != NULL)
    {
      memset (ctx.in, 0, MAX (arrays_size, (size_t) 1));
    }
  if (ctx.in == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, arrays_size);
      btsort_retire_px_temp_files (thread_p, px_sort_param, parallel_num);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  ctx.heap = (int *) (ctx.in + n_inputs);

  /* every run a worker left is an input; the runs of one worker share its sort buffer as their sections */
  in = ctx.in;
  for (w = 0; w < parallel_num; w++)
    {
      px = &px_sort_param[w];
      runs = 0;
      for (k = 0; k < px->tot_tempfiles; k++)
	{
	  runs += btsort_run_count (&px->file_contents[k]);
	}
      if (runs == 0)
	{
	  continue;
	}
      assert (runs <= px->tot_buffers);
      sectsize = MAX (1, px->tot_buffers / runs);
      for (k = 0, j = 0; k < px->tot_tempfiles; k++)
	{
	  if (btsort_run_count (&px->file_contents[k]) == 0)
	    {
	      continue;
	    }
	  /* a worker leaves the runs of one pass, one per file */
	  assert (btsort_run_count (&px->file_contents[k]) == 1);
	  btsort_merge_bind_input (in, px, k);
	  in->sectaddr = px->internal_memory + ((size_t) j * sectsize * DB_PAGESIZE);
	  in->sectsize = sectsize;
	  in++;
	  j++;
	}
    }
  ctx.act_infiles = n_inputs;

  if (prm_get_bool_value (PRM_ID_LOG_BTREE_OPS))
    {
      _er_log_debug (ARG_FILE_LINE, "DEBUG_BTREE: btsort main thread merge: fan-in %d from %d workers, to put_fn",
		     n_inputs, parallel_num);
    }

  error = btsort_merge_produce_run (thread_p, &ctx, true);

  for (k = 0; k < n_inputs; k++)
    {
      if (ctx.in[k].long_rec.data != NULL)
	{
	  db_private_free_and_init (thread_p, ctx.in[k].long_rec.data);
	}
    }
  if (ctx.tail_long_rec.data != NULL)
    {
      db_private_free_and_init (thread_p, ctx.tail_long_rec.data);
    }
  db_private_free_and_init (thread_p, ctx.in);

  /* the workers' runs are consumed, or abandoned on an error */
  btsort_retire_px_temp_files (thread_p, px_sort_param, parallel_num);

  return error;
}

/************************************************************************/
/* Parallel index leaf build section                                    */
/************************************************************************/

/*
 * btsort_index_page_decode_key () - decode the index key of the record at slot of an already-loaded run page.
 *   BIGONE records are assembled from the multipage file first.  The key value owns its memory
 *   (bt_load_decode_sort_record_key reads it with copy semantics), so it stays valid after the page buffer
 *   is overwritten; the caller must pr_clear_value() it.
 */
static int
btsort_index_page_decode_key (THREAD_ENTRY * thread_p, char *pgbuf, int slot, LOAD_ARGS * load_args, DB_VALUE * key)
{
  RECDES record = RECDES_INITIALIZER;
  RECDES long_record = RECDES_INITIALIZER;
  int error;

  if (btsort_spage_get_record (pgbuf, slot, &record, PEEK) != S_SUCCESS)
    {
      return ER_SORT_TEMP_PAGE_CORRUPTED;
    }
  if (record.type == REC_BIGONE)
    {
      if (btsort_retrieve_longrec (thread_p, &record, &long_record) == NULL)
	{
	  return er_errid () != NO_ERROR ? er_errid () : ER_FAILED;
	}
      error = bt_load_decode_sort_record_key (thread_p, &long_record, load_args, key);
      db_private_free_and_init (thread_p, long_record.data);
    }
  else
    {
      error = bt_load_decode_sort_record_key (thread_p, &record, load_args, key);
    }
  return error;
}

static int
btsort_index_run_decode_key_at (THREAD_ENTRY * thread_p, VFID * temp, FILE_FIND_NTH_CURSOR * cursor, char *iomem,
				LOAD_ARGS * load_args, int page, int slot, DB_VALUE * key)
{
  int error = btsort_read_area (thread_p, temp, cursor, page, 1, iomem);
  if (error != NO_ERROR)
    {
      return error;
    }
  return btsort_index_page_decode_key (thread_p, iomem, slot, load_args, key);
}

/*
 * btsort_px_run_lower_bound () - first (page, slot) of the run whose key is >= splitter; (npages, 0) when every
 *   record's key is smaller.  Records with equal keys never straddle the returned position in different
 *   directions, so partitioning every run by the same splitter keys keeps each duplicate-key group whole.
 */
static int
btsort_px_run_lower_bound (THREAD_ENTRY * thread_p, VFID * temp, FILE_FIND_NTH_CURSOR * cursor, int npages,
			   char *iomem, LOAD_ARGS * load_args, TP_DOMAIN * key_type, DB_VALUE * splitter, int *page_out,
			   int *slot_out)
{
  DB_VALUE key;
  int lo, hi, first_ge_page;
  int cmp;
  int error;

  db_make_null (&key);

  /* first page whose FIRST key is >= splitter */
  lo = 0;
  hi = npages - 1;
  first_ge_page = npages;
  while (lo <= hi)
    {
      int mid = lo + (hi - lo) / 2;
      error = btsort_index_run_decode_key_at (thread_p, temp, cursor, iomem, load_args, mid, 0, &key);
      if (error != NO_ERROR)
	{
	  return error;
	}
      cmp = btree_compare_key (splitter, &key, key_type, 0, 1, NULL);
      pr_clear_value (&key);
      if (cmp == DB_GT)
	{
	  lo = mid + 1;
	}
      else if (cmp == DB_EQ || cmp == DB_LT)
	{
	  first_ge_page = mid;
	  hi = mid - 1;
	}
      else
	{
	  return ER_FAILED;
	}
    }

  if (first_ge_page == 0)
    {
      *page_out = 0;
      *slot_out = 0;
      return NO_ERROR;
    }

  /* the boundary lies inside page (first_ge_page - 1) or exactly at (first_ge_page, 0) */
  {
    int p = first_ge_page - 1;
    int nrecs, first_ge_slot;

    error = btsort_read_area (thread_p, temp, cursor, p, 1, iomem);
    if (error != NO_ERROR)
      {
	return error;
      }
    nrecs = btsort_spage_get_numrecs (iomem);
    if (nrecs <= 0)
      {
	assert (false);
	return ER_SORT_TEMP_PAGE_CORRUPTED;
      }
    /* slot 0's key is known < splitter (page binary search) */
    lo = 1;
    hi = nrecs - 1;
    first_ge_slot = nrecs;
    while (lo <= hi)
      {
	int mid = lo + (hi - lo) / 2;
	error = btsort_index_page_decode_key (thread_p, iomem, mid, load_args, &key);
	if (error != NO_ERROR)
	  {
	    return error;
	  }
	cmp = btree_compare_key (splitter, &key, key_type, 0, 1, NULL);
	pr_clear_value (&key);
	if (cmp == DB_GT)
	  {
	    lo = mid + 1;
	  }
	else if (cmp == DB_EQ || cmp == DB_LT)
	  {
	    first_ge_slot = mid;
	    hi = mid - 1;
	  }
	else
	  {
	    return ER_FAILED;
	  }
      }
    if (first_ge_slot >= nrecs)
      {
	*page_out = p + 1;
	*slot_out = 0;
      }
    else
      {
	*page_out = p;
	*slot_out = first_ge_slot;
      }
  }
  return NO_ERROR;
}

/* oversampling factor for global weighted-quantile splitter selection: each run contributes up to
 * c * (parallel_num - 1) page-proportional key samples. */
#define BTSORT_PX_SPLITTER_OVERSAMPLE 4

typedef struct btsort_px_splitter_cand BTSORT_PX_SPLITTER_CAND;
struct btsort_px_splitter_cand
{
  DB_VALUE key;			/* decoded sample key; owned here until moved into splitters[] */
  INT64 weight;			/* fixed-point page mass: (run_npages << 16) / n_pos of its run */
  bool moved;			/* ownership transferred to splitters[] -- must not be cleared here */
};

typedef struct btsort_px_key_group BTSORT_PX_KEY_GROUP;
struct btsort_px_key_group
{
  int cand_idx;			/* representative candidate (first in merge order); key stays in cand[] */
  INT64 weight;			/* accumulated weight of all equal-key candidates */
};

/*
 * btsort_px_select_splitters () - choose up to parallel_num - 1 strictly increasing distinct splitter keys from
 *   page-proportional samples of EVERY run (weighted global quantiles).  A single hot key group whose weight
 *   reaches W / parallel_num is atomically isolated into a dedicated shard (its start/end boundary keys are
 *   force-emitted under a reserved budget), which is the optimum reachable under group atomicity.
 *   Correctness never depends on where splitters come from: every run is cut by the same keys with
 *   btsort_px_run_lower_bound, so no duplicate-key group is ever split.  Any decode/compare error fails the
 *   parallel build (no serial fallback).  Selected keys own their memory; the caller clears them.
 */
static int
btsort_px_select_splitters (THREAD_ENTRY * thread_p, VFID * run_temp, const int *run_npages, int n_runs,
			    char *iomem, LOAD_ARGS * load_args, TP_DOMAIN * key_type, int parallel_num,
			    DB_VALUE * splitters, int *n_splitters)
{
  BTSORT_PX_SPLITTER_CAND *cand = NULL;
  BTSORT_PX_KEY_GROUP *grp = NULL;
  int *hot_order = NULL;
  bool *forced = NULL;
  bool *iso = NULL;
  int cand_begin[BTSORT_PX_LEADER_FANIN], cand_end[BTSORT_PX_LEADER_FANIN], head[BTSORT_PX_LEADER_FANIN];
  /* one page lookup position per run. this runs on the main thread only, so plain locals are enough. */
  FILE_FIND_NTH_CURSOR run_cursor[BTSORT_PX_LEADER_FANIN];
  int n_cand = 0, k = 0, n_hot = 0, n_iso = 0, used = 0, m = 0;
  const int B = parallel_num - 1;
  INT64 W = 0, iso_mass = 0, thr;
  int error = NO_ERROR;

  *n_splitters = 0;
  assert (n_runs >= 1 && n_runs <= BTSORT_PX_LEADER_FANIN && parallel_num >= 2);

  for (int r = 0; r < n_runs; r++)
    {
      int n_pos = MIN (BTSORT_PX_SPLITTER_OVERSAMPLE * B, run_npages[r]);
      assert (n_pos >= 1);
      file_find_nth_cursor_reset (&run_cursor[r]);
      cand_begin[r] = n_cand;
      n_cand += n_pos;
      cand_end[r] = n_cand;
    }

  /* cand must be allocated AND fully initialized before any other allocation can fail: the common cleanup
   * path reads cand[i].moved and clears cand[i].key for every element, so reaching it with a partially
   * initialized cand[] would touch garbage. */
  cand = (BTSORT_PX_SPLITTER_CAND *) db_private_alloc (thread_p, (size_t) n_cand * sizeof (BTSORT_PX_SPLITTER_CAND));
  if (cand == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) n_cand * sizeof (BTSORT_PX_SPLITTER_CAND));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto cleanup;
    }
  for (int i = 0; i < n_cand; i++)
    {
      db_make_null (&cand[i].key);
      cand[i].moved = false;
    }
  grp = (BTSORT_PX_KEY_GROUP *) db_private_alloc (thread_p, (size_t) n_cand * sizeof (BTSORT_PX_KEY_GROUP));
  hot_order = (int *) db_private_alloc (thread_p, (size_t) n_cand * sizeof (int));
  forced = (bool *) db_private_alloc (thread_p, ((size_t) n_cand + 1) * sizeof (bool));
  iso = (bool *) db_private_alloc (thread_p, (size_t) n_cand * sizeof (bool));
  if (grp == NULL || hot_order == NULL || forced == NULL || iso == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) n_cand * sizeof (BTSORT_PX_KEY_GROUP));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto cleanup;
    }
  memset (forced, 0, ((size_t) n_cand + 1) * sizeof (bool));
  memset (iso, 0, (size_t) n_cand * sizeof (bool));

  /* candidate collection: page-proportional slot-0 keys; per-run candidate lists are ascending by key
   * because each run is sorted. */
  for (int r = 0; r < n_runs; r++)
    {
      int n_pos = cand_end[r] - cand_begin[r];
      INT64 w = (((INT64) run_npages[r]) << 16) / n_pos;
      for (int i = 0; i < n_pos; i++)
	{
	  int page = (int) (((INT64) run_npages[r] * i) / n_pos);
	  BTSORT_PX_SPLITTER_CAND *c = &cand[cand_begin[r] + i];
	  error = btsort_index_run_decode_key_at (thread_p, &run_temp[r], &run_cursor[r], iomem, load_args, page, 0,
						  &c->key);
	  if (error != NO_ERROR)
	    {
	      goto cleanup;
	    }
	  c->weight = w;
	  W += w;
	}
      head[r] = cand_begin[r];
    }

  /* n_runs-way merge of the per-run ascending lists, aggregating equal keys into distinct groups grp[0..k).
   * Every comparison can fail immediately (DB_UNK -> build failure) -- no error-blind qsort comparator. */
  for (int done = 0; done < n_cand; done++)
    {
      int best = -1;
      for (int r = 0; r < n_runs; r++)
	{
	  int cmp;
	  if (head[r] >= cand_end[r])
	    {
	      continue;
	    }
	  if (best < 0)
	    {
	      best = r;
	      continue;
	    }
	  cmp = btree_compare_key (&cand[head[r]].key, &cand[head[best]].key, key_type, 0, 1, NULL);
	  if (cmp == DB_LT)
	    {
	      best = r;		/* DB_EQ keeps the lower run index: stable and deterministic */
	    }
	  else if (cmp != DB_GT && cmp != DB_EQ)
	    {
	      error = ER_FAILED;
	      goto cleanup;
	    }
	}
      assert (best >= 0);
      {
	int idx = head[best]++;
	if (k > 0)
	  {
	    int cmp = btree_compare_key (&cand[grp[k - 1].cand_idx].key, &cand[idx].key, key_type, 0, 1, NULL);
	    if (cmp == DB_EQ)
	      {
		grp[k - 1].weight += cand[idx].weight;
		continue;
	      }
	    if (cmp != DB_LT)
	      {
		error = ER_FAILED;
		goto cleanup;
	      }
	  }
	grp[k].cand_idx = idx;
	grp[k].weight = cand[idx].weight;
	k++;
      }
    }
  assert (k >= 1);

  /* Pass 1 -- atomic hot admission (all-or-nothing per hot group; shared boundaries counted once).
   * Priority: weight descending, ties by ascending group index -- deterministic. */
  thr = W / parallel_num;
  if (thr > 0)
    {
      for (int j = 0; j < k; j++)
	{
	  if (grp[j].weight >= thr)
	    {
	      hot_order[n_hot++] = j;
	    }
	}
    }
  for (int a = 1; a < n_hot; a++)
    {
      int j = hot_order[a];
      int b = a - 1;
      while (b >= 0 && (grp[hot_order[b]].weight < grp[j].weight
			|| (grp[hot_order[b]].weight == grp[j].weight && hot_order[b] > j)))
	{
	  hot_order[b + 1] = hot_order[b];
	  b--;
	}
      hot_order[b + 1] = j;
    }
  for (int a = 0; a < n_hot; a++)
    {
      int j = hot_order[a];
      int need = (j > 0 && !forced[j] ? 1 : 0) + (j < k - 1 && !forced[j + 1] ? 1 : 0);
      if (used + need > B)
	{
	  continue;		/* not isolated at all -- ordinary mass; partial isolation is prohibited */
	}
      if (j > 0)
	{
	  forced[j] = true;
	}
      if (j < k - 1)
	{
	  forced[j + 1] = true;
	}
      used += need;
      iso[j] = true;
      n_iso++;
      iso_mass += grp[j].weight;
    }

  /* Pass 2 -- boundary emission.  Invariant m + F <= B reserves budget so every forced boundary is emitted
   * (no silent partial isolation); every group's mass is attributed exactly once regardless of emission. */
  {
    int last_j = -1, F = used, attributed = 0, S = parallel_num - n_iso;
    INT64 M = W - iso_mass, acc = 0, consumed = 0;

    for (int j = 1; j < k; j++)
      {
	bool take_f, take_g;
	if (!iso[j - 1])
	  {
	    acc += grp[j - 1].weight;
	    attributed++;
	  }
	take_f = forced[j];
	take_g = (!take_f && S >= 2 && acc >= M / S && m < B - F);
	if (!take_f && !take_g)
	  {
	    continue;
	  }
	assert (j > last_j && m < B);
	if (m > 0)
	  {
	    /* strictly-increasing check BEFORE the move: splitters[m - 1] owns the previous key, the source
	     * candidate is untouched.  Distinct ascending groups make a non-DB_LT result impossible unless
	     * the comparison itself failed -- treat it as a hard error either way. */
	    int cmp = btree_compare_key (&splitters[m - 1], &cand[grp[j].cand_idx].key, key_type, 0, 1, NULL);
	    if (cmp != DB_LT)
	      {
		error = ER_FAILED;
		goto cleanup;
	      }
	  }
	splitters[m] = cand[grp[j].cand_idx].key;	/* struct move -- source is never referenced again */
	cand[grp[j].cand_idx].moved = true;
	m++;
	last_j = j;
	if (take_f)
	  {
	    F--;
	  }
	if (acc > 0)
	  {
	    consumed += acc;	/* a non-hot segment just became a shard */
	    M -= acc;
	    S = MAX (S - 1, 1);
	    acc = 0;
	  }
      }
    if (!iso[k - 1])
      {
	attributed++;		/* the last group needs no boundary; it belongs to the last shard */
      }
    attributed += n_iso;
    assert (F == 0);		/* forced subset of emitted: m + F <= B held throughout */
    assert (m <= B);
    assert (attributed == k);	/* every group attributed exactly once */
    assert (consumed + acc + (iso[k - 1] ? 0 : grp[k - 1].weight) + iso_mass == W);	/* mass conservation */
  }

  /* m == 0 (no usable splitter: every sampled candidate fell into one key group) -> caller demotes to the legacy
   * serial path.  Candidates are only the slot-0 keys of page-proportional positions, so this does not imply that
   * the runs hold a single distinct key. */
  *n_splitters = m;

cleanup:
  if (cand != NULL)
    {
      for (int i = 0; i < n_cand; i++)
	{
	  if (!cand[i].moved)
	    {
	      pr_clear_value (&cand[i].key);
	    }
	}
      db_private_free_and_init (thread_p, cand);
    }
  if (grp != NULL)
    {
      db_private_free_and_init (thread_p, grp);
    }
  if (hot_order != NULL)
    {
      db_private_free_and_init (thread_p, hot_order);
    }
  if (forced != NULL)
    {
      db_private_free_and_init (thread_p, forced);
    }
  if (iso != NULL)
    {
      db_private_free_and_init (thread_p, iso);
    }
  /* on error, keys already moved into splitters[] are cleared by the caller's common exit path */
  return error;
}

static void
btsort_px_free_shard_inputs (THREAD_ENTRY * thread_p, BTSORT_PX_MERGE_INPUT ** shard_inputs, int n_shards)
{
  for (int s = 0; s < n_shards; s++)
    {
      if (shard_inputs[s] != NULL)
	{
	  db_private_free_and_init (thread_p, shard_inputs[s]);
	}
    }
}

/*
 * btsort_px_slice_runs_index_leaf () - key-partition every worker run into up to parallel_num shards without
 *   merging them first.  On success with *n_shards_out >= 2, shard_inputs[s] is a malloc'ed array of
 *   *n_runs_out slices ([start, end) coordinates per run); otherwise nothing is allocated and the caller
 *   falls back to the legacy single-run path.
 */
static int
btsort_px_slice_runs_index_leaf (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param,
				 int parallel_num, BTSORT_PX_MERGE_INPUT ** shard_inputs, int *n_runs_out,
				 int *n_shards_out, INT64 * total_pages_out)
{
  VFID run_temp[BTSORT_PX_LEADER_FANIN];
  int run_npages[BTSORT_PX_LEADER_FANIN];
  /* one page lookup position per run, see btsort_px_select_splitters */
  FILE_FIND_NTH_CURSOR run_cursor[BTSORT_PX_LEADER_FANIN];
  DB_VALUE splitters[BTSORT_MAX_PARALLEL];
  int *bp_page = NULL, *bp_slot = NULL;
  LOAD_ARGS *load_args = (LOAD_ARGS *) sort_param->put_arg;
  TP_DOMAIN *key_type = ((SORT_ARGS *) sort_param->get_arg)->key_type;
  char *iomem = sort_param->internal_memory;
  int n_runs = 0, m = 0, n_shards;
  INT64 total_pages = 0;
  int error = NO_ERROR;

  *n_runs_out = 0;
  *n_shards_out = 0;
  *total_pages_out = 0;

  /* every run a worker left: a worker leaves the runs of one pass, one per file from its page 0, and all workers
   * together leave BTSORT_PX_LEADER_FANIN at most (btsort_exphase_merge) */
  for (int i = 0; i < parallel_num; i++)
    {
      for (int k = 0; k < px_sort_param[i].tot_tempfiles; k++)
	{
	  BTSORT_FILE_CONTENTS *contents = &px_sort_param[i].file_contents[k];

	  if (btsort_run_count (contents) == 0)
	    {
	      continue;
	    }
	  assert (btsort_run_count (contents) == 1 && n_runs < BTSORT_PX_LEADER_FANIN);
	  run_temp[n_runs] = px_sort_param[i].temp[k];
	  run_npages[n_runs] = contents->num_pages[contents->first_run];
	  file_find_nth_cursor_reset (&run_cursor[n_runs]);
	  total_pages += run_npages[n_runs];
	  n_runs++;
	}
    }
  *n_runs_out = n_runs;
  *total_pages_out = total_pages;
  if (n_runs == 0)
    {
      return NO_ERROR;
    }

  for (int i = 0; i < parallel_num; i++)
    {
      db_make_null (&splitters[i]);
    }

  error = btsort_px_select_splitters (thread_p, run_temp, run_npages, n_runs, iomem, load_args, key_type,
				      parallel_num, splitters, &m);
  if (error != NO_ERROR)
    {
      goto end;
    }
  if (m == 0)
    {
      *n_shards_out = 1;
      goto end;
    }

  bp_page = (int *) db_private_alloc (thread_p, (size_t) n_runs * m * sizeof (int));
  bp_slot = (int *) db_private_alloc (thread_p, (size_t) n_runs * m * sizeof (int));
  if (bp_page == NULL || bp_slot == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) n_runs * m * sizeof (int));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
      goto end;
    }
  for (int r = 0; r < n_runs && error == NO_ERROR; r++)
    {
      for (int b = 0; b < m; b++)
	{
	  error =
	    btsort_px_run_lower_bound (thread_p, &run_temp[r], &run_cursor[r], run_npages[r], iomem, load_args,
				       key_type, &splitters[b], &bp_page[r * m + b], &bp_slot[r * m + b]);
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	  assert (b == 0 || bp_page[r * m + b - 1] < bp_page[r * m + b]
		  || (bp_page[r * m + b - 1] == bp_page[r * m + b] && bp_slot[r * m + b - 1] <= bp_slot[r * m + b]));
	}
    }
  if (error != NO_ERROR)
    {
      goto end;
    }

  n_shards = m + 1;
  for (int s = 0; s < n_shards; s++)
    {
      BTSORT_PX_MERGE_INPUT *arr =
	(BTSORT_PX_MERGE_INPUT *) db_private_alloc (thread_p, (size_t) n_runs * sizeof (BTSORT_PX_MERGE_INPUT));
      if (arr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) n_runs * sizeof (BTSORT_PX_MERGE_INPUT));
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  btsort_px_free_shard_inputs (thread_p, shard_inputs, s);
	  goto end;
	}
      for (int r = 0; r < n_runs; r++)
	{
	  arr[r].temp = run_temp[r];
	  arr[r].npages = run_npages[r];
	  /* every shard walks its own slice of this run, so it needs its own page lookup position */
	  file_find_nth_cursor_reset (&arr[r].cursor);
	  if (s == 0)
	    {
	      arr[r].range.start_page = 0;
	      arr[r].range.start_slot = 0;
	    }
	  else
	    {
	      arr[r].range.start_page = bp_page[r * m + s - 1];
	      arr[r].range.start_slot = bp_slot[r * m + s - 1];
	    }
	  if (s == n_shards - 1)
	    {
	      arr[r].range.end_page = run_npages[r];
	      arr[r].range.end_slot = 0;
	    }
	  else
	    {
	      arr[r].range.end_page = bp_page[r * m + s];
	      arr[r].range.end_slot = bp_slot[r * m + s];
	    }
	}
      shard_inputs[s] = arr;
    }
  *n_shards_out = n_shards;

end:
  for (int i = 0; i < parallel_num; i++)
    {
      pr_clear_value (&splitters[i]);
    }
  if (bp_page != NULL)
    {
      db_private_free_and_init (thread_p, bp_page);
    }
  if (bp_slot != NULL)
    {
      db_private_free_and_init (thread_p, bp_slot);
    }
  return error;
}

/*
 * merge-put cursor primitives for btsort_put_result_index_leaf.  A slice is the half-open coordinate interval
 * [start, end); end_slot == 0 means the slice ends at the last record of end_page - 1.
 */
static bool
btsort_px_merge_cursor_done (const BTSORT_PX_MERGE_INPUT * input, int page, int slot)
{
  return page > input->range.end_page || (page == input->range.end_page && slot >= input->range.end_slot);
}

/*
 * btsort_px_merge_cursor_less () - Whether the current record of input a sorts before that of input b
 *   return: true when it does
 *   compare(in), compare_arg(in): the comparison function and its argument
 *   cur_rec(in), long_rec(in): current records of the inputs, and the long records behind BIGONE placeholders
 *   a(in), b(in): input indexes
 */
static bool
btsort_px_merge_cursor_less (BTSORT_CMP_FUNC * compare, void *compare_arg, RECDES * cur_rec, RECDES * long_rec,
			     int a, int b)
{
  return (*compare) (btsort_merge_resolve_rec (&cur_rec[a], &long_rec[a])->data,
		     btsort_merge_resolve_rec (&cur_rec[b], &long_rec[b])->data, compare_arg) < 0;
}

static void
btsort_px_merge_heap_sift_down (int *heap, int heap_n, int pos, BTSORT_CMP_FUNC * compare, void *compare_arg,
				RECDES * cur_rec, RECDES * long_rec)
{
  for (;;)
    {
      int smallest = pos;
      int l = 2 * pos + 1;
      int r = 2 * pos + 2;
      int tmp;
      if (l < heap_n && btsort_px_merge_cursor_less (compare, compare_arg, cur_rec, long_rec, heap[l], heap[smallest]))
	{
	  smallest = l;
	}
      if (r < heap_n && btsort_px_merge_cursor_less (compare, compare_arg, cur_rec, long_rec, heap[r], heap[smallest]))
	{
	  smallest = r;
	}
      if (smallest == pos)
	{
	  break;
	}
      tmp = heap[pos];
      heap[pos] = heap[smallest];
      heap[smallest] = tmp;
      pos = smallest;
    }
}

static void
btsort_put_result_index_leaf (cubthread::entry & thread_ref, BTSORT_PARAM * sort_param)
{
  THREAD_ENTRY *thread_p = &thread_ref;
  workmem_worker_guard mem_guard (thread_ref.private_heap_id,
				  (sort_param->qctx != NULL) ? workmem_qctx_get_account (sort_param->qctx) : nullptr);
  LOAD_ARGS *load_args = (LOAD_ARGS *) sort_param->put_arg;
  BTSORT_PX_MERGE_INPUT *inputs = sort_param->px_merge_inputs;
  const int n_inputs = sort_param->px_merge_n_inputs;
  BTSORT_CMP_FUNC *compare = sort_param->cmp_fn;
  void *compare_arg = sort_param->cmp_arg;
  char *buffers = NULL;
  int *heap = NULL;
  int *cur_page = NULL;
  int *cur_slot = NULL;
  int *nrecs = NULL;
  RECDES *cur_rec = NULL;
  RECDES *long_rec = NULL;
  int heap_n = 0;
  int c;
  int error = NO_ERROR;

  thread_ref.tran_index = sort_param->px_orig_thread_p->tran_index;
  thread_ref.m_px_orig_thread_entry = sort_param->px_orig_thread_p;
  thread_ref.conn_entry = sort_param->px_orig_thread_p->conn_entry;
  thread_ref.on_trace = sort_param->px_orig_thread_p->on_trace;
  thread_p->push_resource_tracks ();
  btsort_px_initialize_stats (thread_p);

  assert (inputs != NULL && n_inputs > 0);

  buffers = (char *) db_private_alloc (thread_p, (size_t) n_inputs * DB_PAGESIZE);
  heap = (int *) db_private_alloc (thread_p, (size_t) n_inputs * sizeof (int));
  cur_page = (int *) db_private_alloc (thread_p, (size_t) n_inputs * sizeof (int));
  cur_slot = (int *) db_private_alloc (thread_p, (size_t) n_inputs * sizeof (int));
  nrecs = (int *) db_private_alloc (thread_p, (size_t) n_inputs * sizeof (int));
  cur_rec = (RECDES *) db_private_alloc (thread_p, (size_t) n_inputs * sizeof (RECDES));
  long_rec = (RECDES *) db_private_alloc (thread_p, (size_t) n_inputs * sizeof (RECDES));
  if (cur_rec != NULL)
    {
      memset (cur_rec, 0, (size_t) n_inputs * sizeof (RECDES));
    }
  if (long_rec != NULL)
    {
      memset (long_rec, 0, (size_t) n_inputs * sizeof (RECDES));
    }
  if (buffers == NULL || heap == NULL || cur_page == NULL || cur_slot == NULL || nrecs == NULL || cur_rec == NULL
      || long_rec == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) n_inputs * (DB_PAGESIZE + 4 * sizeof (int) + 2 * sizeof (RECDES)));
      error = ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* open one cursor per non-empty slice and seed the min-heap */
  for (c = 0; c < n_inputs && error == NO_ERROR; c++)
    {
      char *pgbuf = buffers + (size_t) c * DB_PAGESIZE;

      cur_page[c] = inputs[c].range.start_page;
      cur_slot[c] = inputs[c].range.start_slot;
      if (btsort_px_merge_cursor_done (&inputs[c], cur_page[c], cur_slot[c]))
	{
	  continue;
	}
      error = btsort_read_area (thread_p, &inputs[c].temp, &inputs[c].cursor, cur_page[c], 1, pgbuf);
      if (error != NO_ERROR)
	{
	  break;
	}
      nrecs[c] = btsort_spage_get_numrecs (pgbuf);
      if (cur_slot[c] >= nrecs[c])
	{
	  assert (false);
	  error = ER_SORT_TEMP_PAGE_CORRUPTED;
	  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	  break;
	}
      error = btsort_merge_fetch_slot (thread_p, pgbuf, cur_slot[c], &cur_rec[c], &long_rec[c]);
      if (error != NO_ERROR)
	{
	  break;
	}
      heap[heap_n++] = c;
    }
  for (c = heap_n / 2 - 1; c >= 0 && error == NO_ERROR; c--)
    {
      btsort_px_merge_heap_sift_down (heap, heap_n, c, compare, compare_arg, cur_rec, long_rec);
    }

  /* merge-put: pop the global minimum, feed it to the shard loader, advance that cursor, restore the heap */
  while (heap_n > 0 && error == NO_ERROR)
    {
      char *pgbuf;

      c = heap[0];
      pgbuf = buffers + (size_t) c *DB_PAGESIZE;
      if (cur_rec[c].type == REC_BIGONE)
	{
	  error = bt_load_worker_put_range (thread_p, load_args, &long_rec[c]);
	}
      else
	{
	  error = bt_load_worker_put_range (thread_p, load_args, &cur_rec[c]);
	}
      if (error != NO_ERROR)
	{
	  break;
	}

      cur_slot[c]++;
      if (cur_slot[c] >= nrecs[c])
	{
	  cur_page[c]++;
	  cur_slot[c] = 0;
	}
      if (btsort_px_merge_cursor_done (&inputs[c], cur_page[c], cur_slot[c]))
	{
	  heap[0] = heap[--heap_n];
	}
      else
	{
	  if (cur_slot[c] == 0)
	    {
	      error = btsort_read_area (thread_p, &inputs[c].temp, &inputs[c].cursor, cur_page[c], 1, pgbuf);
	      if (error != NO_ERROR)
		{
		  break;
		}
	      nrecs[c] = btsort_spage_get_numrecs (pgbuf);
	      if (nrecs[c] <= 0)
		{
		  assert (false);
		  error = ER_SORT_TEMP_PAGE_CORRUPTED;
		  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
		  break;
		}
	    }
	  error = btsort_merge_fetch_slot (thread_p, pgbuf, cur_slot[c], &cur_rec[c], &long_rec[c]);
	  if (error != NO_ERROR)
	    {
	      break;
	    }
	}
      if (heap_n > 0)
	{
	  btsort_px_merge_heap_sift_down (heap, heap_n, 0, compare, compare_arg, cur_rec, long_rec);
	}
    }

  if (long_rec != NULL)
    {
      for (c = 0; c < n_inputs; c++)
	{
	  if (long_rec[c].data != NULL)
	    {
	      db_private_free_and_init (thread_p, long_rec[c].data);
	    }
	}
      db_private_free_and_init (thread_p, long_rec);
    }
  if (cur_rec != NULL)
    {
      db_private_free_and_init (thread_p, cur_rec);
    }
  if (nrecs != NULL)
    {
      db_private_free_and_init (thread_p, nrecs);
    }
  if (cur_slot != NULL)
    {
      db_private_free_and_init (thread_p, cur_slot);
    }
  if (cur_page != NULL)
    {
      db_private_free_and_init (thread_p, cur_page);
    }
  if (heap != NULL)
    {
      db_private_free_and_init (thread_p, heap);
    }
  if (buffers != NULL)
    {
      db_private_free_and_init (thread_p, buffers);
    }

  if (error == NO_ERROR)
    {
      error = bt_load_worker_close_shard (thread_p, load_args);
    }
  /* The build's first failure reaches the leader through the page provider: bt_load_worker_epilogue () keeps that
   * worker's error context, and the leader takes it in its own thread once every worker is done.  Writing it into the
   * leader's context from here would race with the leader, which serves page refills and may push and pop its error
   * stack meanwhile. */
  error = bt_load_worker_epilogue (thread_p, load_args, error);
  btsort_px_hand_over_stats (thread_p, sort_param);
  thread_p->pop_resource_tracks ();
  /* the pool recycles this entry without resetting on_trace or conn_entry, so a later unrelated task would
   * otherwise see thread_is_on_trace () as true and a conn_entry that may already be freed (both are cleared the
   * same way in px_task_manager.hpp) */
  thread_ref.on_trace = false;
  thread_ref.conn_entry = NULL;

  pthread_mutex_lock (sort_param->px_mtx);
  sort_param->px_status = error == NO_ERROR ? BTSORT_PX_DONE : BTSORT_PX_ERR_FAILED;
  thread_ref.m_px_orig_thread_entry = NULL;
  pthread_cond_signal (sort_param->complete_cond);
  pthread_mutex_unlock (sort_param->px_mtx);
}

static BT_LOAD_PX_OUTCOME
btsort_px_construct_index_leaf (THREAD_ENTRY * thread_p, BTSORT_PARAM * px_sort_param, BTSORT_PARAM * sort_param,
				int parallel_num)
{
  SORT_ARGS *sort_args = (SORT_ARGS *) sort_param->get_arg;
  LOAD_ARGS *main_load_args = (LOAD_ARGS *) sort_param->put_arg;
  LOAD_ARGS *shard_load_args[BTSORT_MAX_PARALLEL] = { NULL };
  BTSORT_PX_MERGE_INPUT *shard_inputs[BTSORT_MAX_PARALLEL] = { NULL };
  BT_LOAD_PROVIDER *provider = NULL;
  int n_shards = 0;
  int n_runs = 0;
  int error = NO_ERROR;
  bool file_sysop_open = false;
  INT64 total_pages_64 = 0;
  int total_pages, est_main_pages, est_ovf_pages = 0;
  INT64 ovf_upper = 0;

  if (parallel_num < 2 || !bt_load_parallel_enabled (main_load_args))
    {
      return BT_PX_NOT_ATTEMPTED;
    }

  /*
   * Key-partition every worker run into parallel_num shards.  Each shard worker k-way merges its slices
   * while putting, replacing the fan-in merge to a single temp run.  The put order is unchanged: the sort
   * comparator is a strict total order over (key, OID), so the per-shard merged stream is exactly the
   * subsequence a single merged run would have yielded for that key range, and no duplicate-key group is
   * split across shards (splitters are strictly increasing distinct keys chosen from global weighted
   * quantiles; records partition by key < / >= splitter, a property of the shared lower_bound cuts).
   * Splitter-selection errors fail the parallel build (BT_PX_ERROR) -- there is no serial fallback.
   */
  error = btsort_px_slice_runs_index_leaf (thread_p, px_sort_param, sort_param, parallel_num, shard_inputs,
					   &n_runs, &n_shards, &total_pages_64);
  if (error != NO_ERROR)
    {
      bt_load_set_px_outcome (main_load_args, BT_PX_ERROR);
      return BT_PX_ERROR;
    }
  if (n_shards < 2)
    {
      /*
       * the shard put is restricted to genuinely parallel construction.
       * btsort_px_slice_runs_index_leaf allocates shard_inputs only when it commits to n_shards >= 2, so
       * nothing needs freeing here.  Demote to the serial put now -- strictly before any file is
       * created -- so the legacy single-run path in btsort_merge_run_for_parallel_index_leaf_build() creates
       * the file itself, wrapped in the same sysop as the put: no window where a file is created and
       * attached to the outer transaction ahead of knowing whether the build that follows will actually
       * populate it.
       */
      bt_load_demote_to_serial (main_load_args);
      return BT_PX_NOT_ATTEMPTED;
    }

  /* Committed to the parallel shard path: create the main and overflow-key files, open the page provider
   * and allocate every shard's LOAD_ARGS inside one sysop that stays open until all of them exist, so a
   * failure in between aborts it and destroys the files with every span allocated in them. */
  log_sysop_start (thread_p);
  file_sysop_open = true;
  error = btree_create_file (thread_p, &sort_args->class_ids[0], sort_args->attr_ids[0], sort_args->btid->sys_btid);
  if (error != NO_ERROR)
    {
      ASSERT_ERROR ();
      log_sysop_abort (thread_p);
      btsort_px_free_shard_inputs (thread_p, shard_inputs, n_shards);
      bt_load_set_px_outcome (main_load_args, BT_PX_ERROR);
      return BT_PX_ERROR;
    }
  /* if loading is aborted or if transaction is aborted, vacuum must be notified before file is destoyed. */
  vacuum_log_add_dropped_file (thread_p, &sort_args->btid->sys_btid->vfid, NULL, VACUUM_LOG_ADD_DROPPED_FILE_UNDO);
  error = btree_create_overflow_key_file (thread_p, sort_args->btid);
  if (error != NO_ERROR)
    {
      log_sysop_abort (thread_p);
      btsort_px_free_shard_inputs (thread_p, shard_inputs, n_shards);
      bt_load_set_px_outcome (main_load_args, BT_PX_ERROR);
      return BT_PX_ERROR;
    }

  total_pages = (int) MIN ((INT64) INT_MAX, total_pages_64);
  est_main_pages = (int) MIN ((INT64) INT_MAX, (INT64) total_pages + MAX ((INT64) 64, (INT64) total_pages / 10));
  if (sort_args->sum_ovf_pages > 0)
    {
      ovf_upper = sort_args->sum_ovf_pages;
      INT64 cap = MAX ((INT64) DISK_SECTOR_NPAGES, ovf_upper / n_shards);
      est_ovf_pages = (int) MIN (ovf_upper, MIN (cap, (INT64) INT_MAX));
    }
  error = bt_load_provider_open (thread_p, &provider, sort_args->btid->sys_btid, n_shards, est_main_pages,
				 est_ovf_pages, true, sort_param->qctx_hid);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  for (int i = 0; i < n_shards; i++)
    {
      error = bt_load_alloc_shard_load_args (thread_p, main_load_args, provider, i, &shard_load_args[i]);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
      px_sort_param[i].put_arg = shard_load_args[i];
      px_sort_param[i].px_merge_inputs = shard_inputs[i];
      px_sort_param[i].px_merge_n_inputs = n_runs;
      px_sort_param[i].px_status = BTSORT_PX_PROGRESS;
    }

  /* Every resource exists: transfer ownership to the outer transaction, right before the workers start. */
  log_sysop_attach_to_outer (thread_p);
  file_sysop_open = false;
  assert (log_get_system_op_level (thread_p) < 0);

  if (prm_get_bool_value (PRM_ID_LOG_BTREE_OPS))
    {
      _er_log_debug (ARG_FILE_LINE, "DEBUG_BTREE: px construct btid(%d, (%d, %d)), workers==shards=%d runs=%d",
		     sort_args->btid->sys_btid->root_pageid, sort_args->btid->sys_btid->vfid.volid,
		     sort_args->btid->sys_btid->vfid.fileid, n_shards, n_runs);
    }

  BTSORT_EXECUTE_PARALLEL (n_shards, px_sort_param, btsort_put_result_index_leaf);
  error = bt_load_provider_service_loop (thread_p, provider);
  assert (log_get_system_op_level (thread_p) < 0);
  BTSORT_WAIT_PARALLEL (n_shards, sort_param, px_sort_param);
  if (error == NO_ERROR)
    {
      error = bt_load_px_join_finalize (thread_p, main_load_args, shard_load_args, n_shards);
    }
  assert (log_get_system_op_level (thread_p) < 0);

cleanup:
  for (int i = 0; i < n_shards; i++)
    {
      bt_load_free_shard_load_args (thread_p, shard_load_args[i]);
      px_sort_param[i].px_merge_inputs = NULL;
      px_sort_param[i].px_merge_n_inputs = 0;
    }
  btsort_px_free_shard_inputs (thread_p, shard_inputs, n_shards);
  bt_load_provider_close (provider);
  if (error != NO_ERROR)
    {
      if (file_sysop_open)
	{
	  /* Failed before ownership transferred: abort the sysop, destroying the files and every span
	   * allocated in them. */
	  log_sysop_abort (thread_p);
	}
      bt_load_set_px_outcome (main_load_args, BT_PX_ERROR);
      return BT_PX_ERROR;
    }
  bt_load_set_px_outcome (main_load_args, BT_PX_TREE_DONE);
  return BT_PX_TREE_DONE;
}
#endif /* SERVER_MODE */

/************************************************************************/
/* Temp file and run list section                                       */
/************************************************************************/

/*
 * btsort_alloc_temp_slots () - Allocate the per-temp-file arrays of a sort parameter
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 *   sort_param(in/out): sort parameters; tot_tempfiles says how many files, temp_slots is set to it
 *
 * Note: Every slot starts empty: a null file, a reset cursor and a zeroed run list with room for
 *       BTSORT_INITIAL_DYN_ARRAY_SIZE runs. A worker that receives no records makes no run, so its run lists stay
 *       empty. On failure whatever was allocated is freed again.
 */
static int
btsort_alloc_temp_slots (BTSORT_PARAM * sort_param)
{
  int n = sort_param->tot_tempfiles;
  int i;

  sort_param->temp = (VFID *) bt_load_alloc (sort_param->qctx_hid, (size_t) n * sizeof (VFID));
  sort_param->temp_cursor =
    (FILE_FIND_NTH_CURSOR *) bt_load_alloc (sort_param->qctx_hid, (size_t) n * sizeof (FILE_FIND_NTH_CURSOR));
  sort_param->file_contents =
    (BTSORT_FILE_CONTENTS *) bt_load_calloc (sort_param->qctx_hid, (size_t) n, sizeof (BTSORT_FILE_CONTENTS));
  sort_param->temp_slots = n;
  if (sort_param->temp == NULL || sort_param->temp_cursor == NULL || sort_param->file_contents == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      (size_t) n * (sizeof (VFID) + sizeof (FILE_FIND_NTH_CURSOR) + sizeof (BTSORT_FILE_CONTENTS)));
      btsort_free_temp_slots (sort_param);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  for (i = 0; i < n; i++)
    {
      /* the real file identifier is set by btsort_add_new_file () */
      VFID_SET_NULL (&sort_param->temp[i]);
      file_find_nth_cursor_reset (&sort_param->temp_cursor[i]);

      sort_param->file_contents[i].num_pages =
	(int *) bt_load_calloc (sort_param->qctx_hid, BTSORT_INITIAL_DYN_ARRAY_SIZE, sizeof (int));
      if (sort_param->file_contents[i].num_pages == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) (BTSORT_INITIAL_DYN_ARRAY_SIZE * sizeof (int)));
	  btsort_free_temp_slots (sort_param);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      sort_param->file_contents[i].num_slots = BTSORT_INITIAL_DYN_ARRAY_SIZE;
      sort_param->file_contents[i].first_run = -1;
      sort_param->file_contents[i].last_run = -1;
    }

  return NO_ERROR;
}

/*
 * btsort_free_temp_slots () - Free the per-temp-file arrays of a sort parameter and the run lists in them
 *   return: void
 *   sort_param(in/out): sort parameters
 */
static void
btsort_free_temp_slots (BTSORT_PARAM * sort_param)
{
  int i;

  if (sort_param->file_contents != NULL)
    {
      for (i = 0; i < sort_param->temp_slots; i++)
	{
	  if (sort_param->file_contents[i].num_pages != NULL)
	    {
	      bt_load_free (sort_param->qctx_hid, sort_param->file_contents[i].num_pages);
	      sort_param->file_contents[i].num_pages = NULL;
	    }
	}
      bt_load_free (sort_param->qctx_hid, sort_param->file_contents);
      sort_param->file_contents = NULL;
    }
  if (sort_param->temp != NULL)
    {
      bt_load_free (sort_param->qctx_hid, sort_param->temp);
      sort_param->temp = NULL;
    }
  if (sort_param->temp_cursor != NULL)
    {
      bt_load_free (sort_param->qctx_hid, sort_param->temp_cursor);
      sort_param->temp_cursor = NULL;
    }
  sort_param->temp_slots = 0;
}

/*
 * btsort_add_new_file () - Create a new temporary file for sorting purposes
 *   return: NO_ERROR
 *   vfid(in): Set to the created file identifier
 *   file_pg_cnt_est(in): Estimated file page count
 *   force_alloc(in): Allocate file pages now ?
 *   tde_encrypted(in): whether the file has to be encrypted or not for TDE
 */
static int
btsort_add_new_file (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int file_pg_cnt_est,
		     bool force_alloc, bool tde_encrypted)
{
  VPID new_vpid;
  TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;
  int ret = NO_ERROR;

  /* todo: sort file is a case I missed that seems to use file_find_nthpages. I don't know if it can be optimized to
   *       work without numerable files, that remains to be seen. */

  /* the slot is being handed a different file (a temporary file identifier is handed out again after the previous
   * one was retired), so a position remembered for the old occupant must not survive here. */
  file_find_nth_cursor_reset (cursor);

  ret = file_create_temp_numerable (thread_p, file_pg_cnt_est, vfid);
  if (ret != NO_ERROR)
    {
      ASSERT_ERROR ();
      return ret;
    }
  if (VFID_ISNULL (vfid))
    {
      assert_release (false);
      return ER_FAILED;
    }
  if (tde_encrypted)
    {
      tde_algo = (TDE_ALGORITHM) prm_get_integer_value (PRM_ID_TDE_DEFAULT_ALGORITHM);
      ret = file_apply_tde_algorithm (thread_p, vfid, tde_algo);
      if (ret != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  file_temp_retire (thread_p, vfid);
	  VFID_SET_NULL (vfid);
	  return ret;
	}
    }

  if (force_alloc == false)
    {
      return NO_ERROR;
    }

  /* page allocation force is specified, allocate pages for the file */
  /* todo: we don't have multiple page allocation, but allocation should be fast enough */
  for (; file_pg_cnt_est > 0; file_pg_cnt_est--)
    {
      ret = file_alloc (thread_p, vfid, NULL, NULL, &new_vpid, NULL);
      if (ret != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  file_temp_retire (thread_p, vfid);
	  VFID_SET_NULL (vfid);
	  return ret;
	}
    }

  return NO_ERROR;
}

/*
 * btsort_write_area () - Write memory area to disk
 *   return: NO_ERROR, or error code
 *   vfid(in): file identifier to write the pages contained in the area
 *   cursor(in/out): page lookup position in the file, kept across calls
 *   first_page(in): first page to be written on the file
 *   num_pages(in): size of the memory area in terms of number of pages it
 *                  accommodates
 *   area_start(in): beginning address of the area
 *
 * Note: This function writes the contents of the given memory area to the
 *       specified file starting from the given page. Before doing so, however,
 *       it checks the size of the file and, if necessary, allocates new pages.
 *       If new pages are needed but the disk is full, an error code is
 *       returned.
 */
static int
btsort_write_area (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int first_page,
		   INT32 num_pages, char *area_start, bool tde_encrypted)
{
  PAGE_PTR page_ptr = NULL;
  VPID vpid;
  INT32 page_no;
  int i;
  int ret = NO_ERROR;
  TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;

  if (tde_encrypted)
    {
      ret = file_get_tde_algorithm (thread_p, vfid, PGBUF_UNCONDITIONAL_LATCH, &tde_algo);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
    }

  /* initializations */
  page_no = first_page;

  /* Flush pages buffered in the given area to the specified file */

  page_ptr = (PAGE_PTR) area_start;

  for (i = 0; i < num_pages; i++)
    {
      /* file is automatically expanded if page is not allocated (as long as it is missing only one page) */
      ret = file_numerable_find_nth_cursor (thread_p, vfid, page_no++, true, NULL, NULL, cursor, &vpid);
      if (ret != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return ret;
	}
      if (pgbuf_copy_from_area (thread_p, &vpid, 0, DB_PAGESIZE, page_ptr, true, tde_algo) == NULL)
	{
	  ASSERT_ERROR_AND_SET (ret);
	  return ret;
	}

      page_ptr += DB_PAGESIZE;
    }

  return NO_ERROR;
}

/*
 * btsort_read_area () - Read memory area from disk
 *   return: NO_ERROR, or error code
 *   vfid(in): file identifier to read the pages from
 *   cursor(in/out): page lookup position in the file, kept across calls
 *   first_page(in): first page to be read from the file
 *   num_pages(in): size of the memory area in terms of number of pages it
 *                  accommodates
 *   area_start(in): beginning address of the area
 *
 * Note: This function reads in successive pages of the specified file into
 *       the given memory area until this area becomes full.
 */
static int
btsort_read_area (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int first_page,
		  INT32 num_pages, char *area_start)
{
  PAGE_PTR page_ptr = NULL;
  VPID vpid;
  INT32 page_no;
  int i;
  int ret = NO_ERROR;

  vpid.volid = vfid->volid;
  page_no = first_page;

  /* Flush pages buffered in the given area to the specified file */

  page_ptr = (PAGE_PTR) area_start;

  for (i = 0; i < num_pages; i++)
    {
      ret = file_numerable_find_nth_cursor (thread_p, vfid, page_no++, false, NULL, NULL, cursor, &vpid);
      if (ret != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return ret;
	}
      if (pgbuf_copy_to_area (thread_p, &vpid, 0, DB_PAGESIZE, page_ptr, true) == NULL)
	{
	  ASSERT_ERROR_AND_SET (ret);
	  return ret;
	}

      page_ptr += DB_PAGESIZE;
    }

  return NO_ERROR;
}

/*
 * btsort_get_num_data_sectors () - Data sectors of the heaps the sort reads
 *   return: NO_ERROR, or error code
 *   thread_p(in):
 *   sort_param(in): sort parameters; get_arg names the classes
 *   n_sects(out): the data sectors of the heaps of the classes together, with their OOS and overflow files; a class
 *                 without a heap adds none
 *
 * Note: A value that makes its record longer than about a quarter of a page lives in the OOS file of its heap, and a
 *       record longer than a page (a catalog row) in the overflow file, not in the heap file. A key longer than a page
 *       makes runs of its own and mostly comes from such a value, so both files are counted as well: without them a
 *       table of long keys would hold many runs in few heap sectors and merge them with a fan-in below 4. A function
 *       index can also lengthen a short value past a page (REPEAT, LPAD), and such keys are not counted.
 */
static int
btsort_get_num_data_sectors (THREAD_ENTRY * thread_p, const BTSORT_PARAM * sort_param, int *n_sects)
{
  const SORT_ARGS *sort_args_p = (const SORT_ARGS *) sort_param->get_arg;
  VFID oos_vfid;
  VFID ovf_vfid;
  int class_sects;
  int error;
  int i;

  *n_sects = 0;
  for (i = 0; i < sort_args_p->n_classes; i++)
    {
      if (HFID_IS_NULL (&sort_args_p->hfids[i]))
	{
	  continue;
	}

      error = file_get_num_data_sectors (thread_p, &sort_args_p->hfids[i].vfid, &class_sects);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error;
	}

      *n_sects += class_sects;

      /* heap_oos_find_vfid returns false only on an error, and a null VFID when the heap has no OOS file */
      if (!heap_oos_find_vfid (thread_p, &sort_args_p->hfids[i], &oos_vfid, false))
	{
	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}

      if (!VFID_ISNULL (&oos_vfid))
	{
	  error = file_get_num_data_sectors (thread_p, &oos_vfid, &class_sects);
	  if (error != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      return error;
	    }

	  *n_sects += class_sects;
	}

      /* heap_ovf_find_vfid returns NULL when the heap has no overflow file, and when it fails to read the heap header,
       * an interrupt among the failures. Only a failure sets an error, so the error of this call alone tells them
       * apart: an error left from before would fail a heap without an overflow file. */
      er_stack_push ();
      if (heap_ovf_find_vfid (thread_p, &sort_args_p->hfids[i], &ovf_vfid, false, PGBUF_UNCONDITIONAL_LATCH) == NULL)
	{
	  error = er_errid ();
	  if (error != NO_ERROR)
	    {
	      er_stack_pop_and_keep_error ();
	      return error;
	    }

	  /* the heap has no overflow file */
	  er_stack_pop ();
	  continue;
	}
      er_stack_pop ();

      error = file_get_num_data_sectors (thread_p, &ovf_vfid, &class_sects);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error;
	}

      *n_sects += class_sects;
    }

  return NO_ERROR;
}

/*
 * btsort_get_num_half_tmpfiles () - Determines the number of temporary files to be used
 *                        during the sorting process
 *   return: half of the number of temporary files (the number of input files of a merge pass, its fan-in)
 *   tot_buffers(in): total number of buffers in the sort buffer
 *   data_sects(in): data sectors of the heaps the sort reads, with their OOS and overflow files, or 0 if unknown
 *
 * Note: A merge pass reads from as many files as half the sort buffer holds pages, one page per input at full
 *       fan-in, but from at least BTSORT_MIN_HALF_FILES (fewer files cannot merge). In a sweep of one to eight pages
 *       per input, one page cost the fewest instructions; fan-ins above half the buffer were not measured, so the
 *       other half goes to the output section. The leader of a parallel sort has its own bound, BTSORT_PX_LEADER_FANIN.
 *
 *       index_build_merge_fanin caps the count, at 256 by default; 0 sets no cap. A cap changes nothing while the runs
 *       are no more than the cap. Beyond it, the merge takes one more pass, which writes and reads the sort data once
 *       more, and in exchange each input of the first pass reads more pages at a time. The default bounds the temp
 *       space of short runs: every file takes at least a sector, and keys longer than a page make runs of a page.
 *
 *       The data sectors bound the count as well: a file takes a sector however short its runs, so a sort that
 *       makes no more files than its input holds sectors reserves no more space for them than the heap and its OOS
 *       and overflow files take. The bound leaves a large input alone, whose runs fill their files, and stops the
 *       short runs of a small one from taking a sector each. The workers of a parallel sort read a share of the
 *       sectors each, so their files together stay within the same bound.
 */
static int
btsort_get_num_half_tmpfiles (int tot_buffers, int data_sects)
{
  int half_files = tot_buffers / 2;
  int fanin_limit = prm_get_integer_value (PRM_ID_INDEX_BUILD_MERGE_FANIN);

  if (fanin_limit > 0)
    {
      half_files = MIN (half_files, fanin_limit);
    }

  if (data_sects > 0)
    {
      half_files = MIN (half_files, data_sects);
    }

  return MAX (BTSORT_MIN_HALF_FILES, half_files);
}

/*
 * btsort_run_add_new () - Append a run to the run list of a temp file
 *   return: NO_ERROR, or ER_OUT_OF_VIRTUAL_MEMORY
 *   file_contents(in/out): run list of the file
 *   num_pages(in): pages of the new run
 */
static int
btsort_run_add_new (HL_HEAPID qctx_hid, BTSORT_FILE_CONTENTS * file_contents, int num_pages)
{
  int new_total_elements;
  int *new_num_pages;
  int new_run;			/* the array slot the run takes: an empty list starts over at 0 */

  new_run = (file_contents->first_run == -1) ? 0 : file_contents->last_run + 1;

  /* If there is no room in the dynamic array to keep the next element of the list; expand the dynamic array. */
  if (new_run >= file_contents->num_slots)
    {
      new_total_elements = ((int) (((float) file_contents->num_slots * BTSORT_EXPAND_DYN_ARRAY_RATIO) + 0.5));
      new_num_pages =
	(int *) bt_load_realloc (qctx_hid, file_contents->num_pages, (size_t) new_total_elements * sizeof (int));
      if (new_num_pages == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		  (size_t) new_total_elements * sizeof (int));
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      file_contents->num_pages = new_num_pages;
      file_contents->num_slots = new_total_elements;
    }

  if (file_contents->first_run == -1)
    {
      /* This is an empty list */
      file_contents->first_run = 0;
    }
  file_contents->last_run = new_run;

  /* Put the "num_pages" info to the "last_run" slot of the array */
  file_contents->num_pages[new_run] = num_pages;

  return NO_ERROR;
}

/*
 * btsort_run_remove_first () - Take the first run off the run list of a temp file
 *   return: void
 *   file_contents(in/out): run list of the file
 */
static void
btsort_run_remove_first (BTSORT_FILE_CONTENTS * file_contents)
{
  /* If the list is not empty */
  if (file_contents->first_run != -1)
    {
      /* remove the first element of the list */
      if (++file_contents->first_run > file_contents->last_run)
	{
	  /* the list is empty now; indicate so */
	  file_contents->first_run = -1;
	}
    }
}

/*
 * btsort_run_count () - Number of runs a temp file holds
 *   return: the count, 0 for an empty list
 *   file_contents(in): run list of the file
 */
static int
btsort_run_count (const BTSORT_FILE_CONTENTS * file_contents)
{
  /* If the list is not empty */
  if (file_contents->first_run != -1)
    {
      return (file_contents->last_run - file_contents->first_run + 1);
    }
  else
    {
      /* empty list */
      return (0);
    }
}
