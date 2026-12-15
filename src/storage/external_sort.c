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
 * external_sort.c - External sorting module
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
#include "external_sort.h"
#include "file_manager.h"
#include "heap_file.h"
#include "page_buffer.h"
#include "log_manager.h"
#include "disk_manager.h"
#include "slotted_page.h"
#include "overflow_file.h"
#include "boot_sr.h"
#if defined(ENABLE_SYSTEMTAP)
#include "probes.h"
#endif /* ENABLE_SYSTEMTAP */
#if defined(SERVER_MODE)
#include "connection_error.h"
#endif /* SERVER_MODE */
#include "server_support.h"
#include "thread_entry_task.hpp"
#include "thread_manager.hpp"	// for thread_get_thread_entry_info and thread_sleep
#include "list_file.h"
#include "query_manager.h"
#include "object_representation.h"
#include "px_worker_manager.hpp"
#include "px_callable_task.hpp"
#include "px_parallel.hpp"	/* parallel_query::compute_parallel_degree */
#include "px_sort.h"
#include "xasl.h"		/* GROUPBY_STATS / ANALYTIC_STATS — for GROUP_BY / ANALYTIC parallel trace */

#include <algorithm>
#include <functional>
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/* Estimate on number of pages in the multipage temporary file */
#define SORT_MULTIPAGE_FILE_SIZE_ESTIMATE  20

/* Upper limit on the half of the total number of the temporary files.
 * The exact upper limit on total number of temp files is twice this number.
 * (i.e., this number specifies the upper limit on the number of total input
 * or total output files at each stage of the merging process.
 */
#define SORT_MAX_HALF_FILES      8
#define SORT_MAX_TOT_FILES      SORT_MAX_HALF_FILES * 2

/* a parallel merge of SORT_PX_MERGE_FILES worker runs uses SORT_MAX_TOT_FILES temp file slots of a SORT_PARAM
 * (sort_merge_queue_setup_ctx) */
static_assert (SORT_PX_MERGE_FILES <= SORT_MAX_HALF_FILES, "SORT_PX_MERGE_FILES must not exceed SORT_MAX_HALF_FILES");

/* Lower limit on the half of the total number of the temporary files.
 * The exact lower limit on total number of temp files is twice this number.
 * (i.e., this number specifies the lower limit on the number of total input
 * or total output files at each stage of the merging process.
 */
#define SORT_MIN_HALF_FILES      2

/* The half of the temporary files a sort expected to make this few runs uses (SORT_MAX_HALF_FILES was this) */
#define SORT_FEW_HALF_FILES      4

/* Initial size of the dynamic array that keeps the file contents list */
#define SORT_INITIAL_DYN_ARRAY_SIZE 30

/* Expansion Ratio of the dynamic array that keeps the file contents list */
#define SORT_EXPAND_DYN_ARRAY_RATIO 1.5

#define SORT_MAXREC_LENGTH             \
        ((ssize_t)(DB_PAGESIZE - sizeof(SLOTTED_PAGE_HEADER) - sizeof(SLOT)))

#define SORT_SWAP_PTR(a,b) { char **temp; temp = a; a = b; b = temp; }

#define SORT_CHECK_DUPLICATE(a, b)  \
    do {                          \
        if (cmp == 0) {           \
            if (option == SORT_DUP) \
                sort_append(a, b);  \
            *(a) = NULL;          \
            dup_num++;            \
        }                         \
    } while (0)

typedef struct file_contents FILE_CONTENTS;
struct file_contents
{				/* node of the file_contents linked list */
  int *num_pages;		/* Dynamic array whose elements keep the sizes of the runs contained in the file in
				 * terms of number of slotted pages it occupies */
  int num_slots;		/* Total number of elements the array has */
  int first_run;		/* The index of the array element keeping the size of the first run of the file. */
  int last_run;			/* The index of the array element keeping the size of the last run of the file. */
  int start_index;		/* Used when splitting a run in parallel processing. */
};

typedef struct vol_info VOL_INFO;
struct vol_info
{				/* volume information */
  INT16 volid;			/* Volume identifier */
  int file_cnt;			/* Current number of files in the volume */
};

typedef struct vol_list VOL_LIST;
struct vol_list
{				/* temporary volume identifier list */
  INT16 volid;			/* main sorting disk volume */
  int vol_ent_cnt;		/* number of array entries */
  int vol_cnt;			/* number of temporary volumes */
  VOL_INFO *vol_info;		/* array of volume information */
};

typedef struct sort_param SORT_PARAM;
struct sort_param
{
  VFID temp[SORT_MAX_TOT_FILES];	/* Temporary file identifiers */
  /* Where the previous page lookup landed in each temp file's user page table. Sorting walks a temp file in page
   * order, so remembering the position turns each lookup into a single page access instead of a walk of the whole
   * table. This lives in SORT_PARAM because every parallel worker gets its own copy, which is what makes it usable
   * while several workers read the same file. Reset it whenever temp[i] changes. */
  FILE_FIND_NTH_CURSOR temp_cursor[SORT_MAX_TOT_FILES];
  VFID multipage_file;		/* Temporary file for multi page sorting records */
  FILE_CONTENTS file_contents[SORT_MAX_TOT_FILES];	/* Contents of each temporary file */

  bool tde_encrypted;		/* whether related temp files are encrypted (TDE) or not */
  bool nk_off;			/* the normalized key ordered almost nothing of a run: the later runs sort without it */
  /* the records of the runs carry offset-value codes (SORT_OVC) in place of their next links, and the merges pick the
   * next record with them: the sort has a normalized key */
  bool ovc_on;
  UINT64 *ovc_codes;		/* the codes sort_nk_run_sort () gave the slots of the last run, for sort_run_flush () */
  long ovc_cap;			/* how many ovc_codes holds */
  long ovc_n;			/* the slots ovc_codes is for, or -1 */
  bool ovc_want;		/* the run sort_run_sort () sorts next goes to a temp file (sort_run_flush ()) */
  bool ovc_tree;		/* the merges use the loser tree: a run went to a temp file with codes, or the comparator
				 * sorted the runs without the normalized key (nk_off) */
  bool ovc_early;		/* the input is expected to take more than two runs */

  VOL_LIST vol_list;		/* Temporary volume information list */
  char *internal_memory;	/* Internal_memory used for internal sorting phase and as input/output buffers for temp
				 * files during merging phase */
  int tot_runs;			/* Total number of runs */
  int tot_buffers;		/* Size of internal memory used in terms of number of buffers it occupies */
  int tot_tempfiles;		/* Total number of temporary files */
  int half_files;		/* Half number of temporary files */
  int in_half;			/* Which half of temp files is for input */

  void *out_arg;		/* Arguments to pass to the output function */

  /* Comparison function to use in the internal sorting and the merging phases */
  SORT_CMP_FUNC *cmp_fn;
  void *cmp_arg;
  SORT_DUP_OPTION option;

  /* input function to apply on temporary records */
  SORT_GET_FUNC *get_fn;
  void *get_arg;

  /* output function to apply on temporary records */
  SORT_PUT_FUNC *put_fn;
  void *put_arg;

  /* Estimated number of pages in each temp file (used in initialization) */
  int tmp_file_pgs;

  /* Details about the "limit" clause */
  int limit;

  /* total number of recordes */
  unsigned int total_numrecs;

  /* support parallelism */
  PX_STATUS px_status;
  int px_result_file_idx;
  THREAD_ENTRY *px_orig_thread_p;
  SORT_PARALLEL_TYPE px_type;
  SORT_PARAM *ori_sort_param;
  int px_parallel_num;
  RESULT_RUN *px_result_run;
    parallel_query::worker_manager * px_worker_manager;
  ORDERBY_STATS orderby_stats;
    cuberr::context * main_error_context;
  bool px_error_published;	/* first-error-wins guard: set (under px_mtx) by the first failing worker that
				 * publishes its error context into main_error_context; later failures keep quiet
				 * so the root cause is not overwritten (lives on the main SORT_PARAM only) */
  void *px_extra_arg;		/* extra parallel context; for SORT_GROUP_BY/SORT_ANALYTIC: SORT_LISTFILE_PX_ARG* */
  QFILE_LIST_SECTOR_SCAN_INFO *px_sector_scan;	/* shared sector scan for ORDER_BY/ORDER_WITH_LIMIT/GROUP_BY/ANALYTIC workers */
  UINT64 *px_stats;		/* a worker's statistics, handed over when it ends; sort_listfile () merges them into
				 * the main thread once all workers are done */

  /* a sort_stream_open () sort: sort_inphase_sort () leaves the records it sorted in memory to the stream instead of
   * giving them to put_fn, and sort_exphase_merge () stops before its last merge */
  bool stream_out;
  char **stream_recs;
  long stream_nrecs;
#if defined(SERVER_MODE)
  pthread_mutex_t *px_mtx;	/* px_status mutex */
  pthread_cond_t *complete_cond;	/* complete condition */
#endif
};

typedef struct sort_inphase_state SORT_INPHASE_STATE;
struct sort_inphase_state
{
  int out_curfile;		/* the temp file the next run goes to */
  char *output_buffer;
  int cur_page[SORT_MAX_HALF_FILES];
  RECDES temp_recdes;
  RECDES long_recdes;		/* a record too long for a slotted page, read here */
  char *item_ptr;		/* the first free byte of the records area of the sort buffer */
  long numrecs;			/* the records in the sort buffer */
  long sort_numrecs;		/* of those, the ones sorted already */
  bool once_flushed;
  long saved_numrecs;
  char **saved_index_area;
  char **index_area;		/* the addresses of the records, from the end of the sort buffer */
  char **index_buff;		/* the area to sort them */
  int nk_slots;
  unsigned int total_numrecs;
};

typedef struct sort_rec_list SORT_REC_LIST;
struct sort_rec_list
{
  struct sort_rec_list *next;	/* next sorted record item */
  int rec_pos;			/* record position */
  bool is_duplicated;		/* duplicated sort_key record flag */
};				/* Sort record list */

/*
 * The offset-value code of a record against a base record that is not greater than it (Graefe, "Implementing sorting
 * in database systems", 2006), on the normalized keys of the two:
 *   SORT_OVC_EQUAL: the keys are equal.
 *   exact (off, n, value): the normalized keys are equal before byte off, the record's byte there is greater (or the
 *     base's normalized key ends there), and value holds the n bytes of the record from off (n <= 6), big-endian in
 *     48 bits from the top, zeros past them.
 *   unknown (off): the normalized keys are equal at least before byte off; nothing more is known. Unknown (0) is true
 *     of any two records.
 * Two records coded against the same base are ordered by their codes alone when the codes tell: the one equal to the
 * base longer is smaller, and so is the smaller byte at the same offset. A merge keeps the code of each record against
 * the record it lost to (a loser tree), so a comparison of keys is needed only where the codes are equal as far as
 * they hold (Graefe's tree of losers with offset-value coding).
 * A run of a sort with a normalized key keeps the code of each record against the record before it in place of its
 * next link (sort_run_flush (), the merges).
 * A code is kept in a form that one integer comparison orders against another coded against the same base, as far as
 * their bytes go (the merges decide most matches so):
 *   bits 63-56: 0xFE - off of an exact or unknown code; SORT_OVC_EQUAL is 0 (the smallest), and the merge tree codes
 *               a head whose run has ended SORT_OVC_GONE (0xFF, the greatest)
 *   bits 55-8: the value of an exact code
 *   bit 7: unknown
 *   bit 6: SORT_OVC_FIRST
 *   bits 2-0: n of an exact code
 */
typedef UINT64 SORT_OVC;
#define SORT_OVC_KIND_UNKNOWN   0
#define SORT_OVC_KIND_EXACT     1
#define SORT_OVC_KIND_EQUAL     2
#define SORT_OVC_VALUE_BYTES    6
#define SORT_OVC_VALUE_MASK     ((((UINT64) 1) << (8 * SORT_OVC_VALUE_BYTES)) - 1)
#define SORT_OVC_UNKNOWN_BIT    ((UINT64) 0x80)
#define SORT_OVC_MAX_OFF        0xFD
#define SORT_OVC_KIND(c) \
  (((c) == 0) ? SORT_OVC_KIND_EQUAL : ((c) & SORT_OVC_UNKNOWN_BIT) ? SORT_OVC_KIND_UNKNOWN : SORT_OVC_KIND_EXACT)
#define SORT_OVC_OFF(c)         (0xFE - (int) ((c) >> 56))
#define SORT_OVC_NBYTES(c)      ((int) ((c) & 0x7))
#define SORT_OVC_VALUE(c)       (((c) >> 8) & SORT_OVC_VALUE_MASK)
#define SORT_OVC_UNKNOWN(off)   ((((UINT64) (0xFE - MIN ((off), SORT_OVC_MAX_OFF))) << 56) | SORT_OVC_UNKNOWN_BIT)
#define SORT_OVC_EQUAL          ((UINT64) 0)
#define SORT_OVC_GONE           (((UINT64) 0xFF) << 56)
#define SORT_OVC_MAKE(off, n, value) \
  ((((UINT64) (0xFE - (off))) << 56) | (((value) & SORT_OVC_VALUE_MASK) << 8) | (UINT64) (n))
/* a run gets codes when the input is expected to take more than two runs (a merge of two takes about one comparison a
 * record, which the codes do not save), or when it has taken more runs than one merge reads */
#define SORT_OVC_WANT(sp)       ((sp)->ovc_early || (sp)->tot_runs >= (sp)->half_files)
/* the first record of a run is coded against an empty normalized key, so the first matches of a merge are coded
 * against the same record; the code of a record read later from a run does not have it */
#define SORT_OVC_FIRST          ((UINT64) 0x40)
/* the value bits of the first n bytes */
#define SORT_OVC_TOP_BYTES(n)   ((SORT_OVC_VALUE_MASK >> (8 * (n))) ^ SORT_OVC_VALUE_MASK)

/*
 * sort_ovc_make () - the code of a record against the record before it, from the first bytes of their normalized keys
 *   pb, kp(in): kp bytes of the normalized key of the record before
 *   p_ends(in): its normalized key ends after the kp bytes
 *   hb, kh(in): kh bytes of the normalized key of the record (the rest of it, if any, is not known)
 *   hcap(in): the bytes at hb that can be read (kh or more)
 */
static SORT_OVC
sort_ovc_make (const unsigned char *pb, int kp, bool p_ends, const unsigned char *hb, int kh, int hcap)
{
  int m = MIN (kp, kh), lcp = 0, n, i;
  UINT64 v = 0;

#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
  /* 8 bytes at a time: the lowest differing byte of the words is the first one */
  for (; lcp + 8 <= m; lcp += 8)
    {
      UINT64 x, y;

      memcpy (&x, pb + lcp, sizeof (x));
      memcpy (&y, hb + lcp, sizeof (y));
      if (x != y)
	{
	  lcp += __builtin_ctzll (x ^ y) / 8;
	  m = lcp;
	  break;
	}
    }
#endif
  for (; lcp < m && pb[lcp] == hb[lcp]; lcp++)
    {
      ;
    }
  if (lcp < kh && (lcp < kp || p_ends))
    {
      assert (lcp == kp || hb[lcp] > pb[lcp]);
      n = MIN (SORT_OVC_VALUE_BYTES, kh - lcp);
#if defined(__GNUC__) && defined(__BYTE_ORDER__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
      if (lcp + 8 <= hcap)
	{
	  memcpy (&v, hb + lcp, sizeof (v));
	  return SORT_OVC_MAKE (lcp, n,
				(__builtin_bswap64 (v) >> (64 - 8 * SORT_OVC_VALUE_BYTES)) & SORT_OVC_TOP_BYTES (n));
	}
#endif
      for (i = 0; i < SORT_OVC_VALUE_BYTES; i++)
	{
	  v = (v << 8) | ((i < n) ? hb[lcp + i] : 0);
	}
      return SORT_OVC_MAKE (lcp, n, v);
    }
  return SORT_OVC_UNKNOWN (lcp);
}

/*
 * sort_ovc_cmp () - order two records by their codes against the same base
 *   return: < 0 or > 0 as the first record is smaller or greater; 0 when the codes cannot tell
 *   The codes tell when they differ in their offsets (top bytes) and the greater one is not unknown, or when two exact
 *   codes at the same offset differ in a byte both hold.
 */
static inline int
sort_ovc_cmp (SORT_OVC a, SORT_OVC b)
{
  UINT64 x = a ^ b;
  int i;

  if (x == 0)
    {
      /* both equal to the base (the same key), or the codes cannot tell */
      return (a == SORT_OVC_EQUAL) ? -1 : 0;
    }
#if defined(__GNUC__)
  i = __builtin_clzll (x) >> 3;
#else
  for (i = 0; !(x & (((UINT64) 0xFF) << (56 - 8 * i))); i++)
    {
      ;
    }
#endif
  if (i == 0)
    {
      if (MAX (a, b) & SORT_OVC_UNKNOWN_BIT)
	{
	  /* the greater one is equal to the base before its offset only (against SORT_OVC_EQUAL too: it may be equal
	   * to the base, and must then be found so, to be coded SORT_OVC_EQUAL) */
	  return 0;
	}
    }
  else if (((a | b) & SORT_OVC_UNKNOWN_BIT) || i > SORT_OVC_NBYTES (a) || i > SORT_OVC_NBYTES (b))
    {
      return 0;
    }
  return (a < b) ? -1 : 1;
}

/*
 * sort_ovc_rebase () - the code of a record against another not greater than it, from the codes of the two against
 *   the same base
 *   loser, winner(in): the codes against the base
 *   equal(in): a comparison of keys found the two equal
 */
static SORT_OVC
sort_ovc_rebase (SORT_OVC loser, SORT_OVC winner, bool equal)
{
  int kl = SORT_OVC_KIND (loser), kw = SORT_OVC_KIND (winner), ol = SORT_OVC_OFF (loser), ow = SORT_OVC_OFF (winner);

  if (equal)
    {
      return SORT_OVC_EQUAL;
    }
  if (kw == SORT_OVC_KIND_EQUAL)
    {
      /* the winner is the base */
      return loser;
    }
  if (kl == SORT_OVC_KIND_EQUAL)
    {
      /* the winner is not greater than the base it is not smaller than: it would be EQUAL */
      assert (false);
      return SORT_OVC_UNKNOWN (0);
    }
  if (kl == SORT_OVC_KIND_EXACT && kw == SORT_OVC_KIND_EXACT)
    {
      UINT64 diff;
      int m, i;

      if (ol < ow)
	{
	  /* the winner is equal to the base where the loser is greater */
	  return loser;
	}
      if (ol > ow)
	{
	  /* the loser would be smaller */
	  assert (false);
	  return SORT_OVC_UNKNOWN (ow);
	}
      m = MIN (SORT_OVC_NBYTES (loser), SORT_OVC_NBYTES (winner));
      diff = (SORT_OVC_VALUE (loser) ^ SORT_OVC_VALUE (winner)) & SORT_OVC_TOP_BYTES (m);
      if (diff == 0)
	{
	  return SORT_OVC_UNKNOWN (ol + m);
	}
#if defined(__GNUC__)
      /* the value bits are the low 48 of the 64 */
      i = (__builtin_clzll (diff) - (64 - 8 * SORT_OVC_VALUE_BYTES)) / 8;
#else
      for (i = 0; !(diff & (((UINT64) 0xFF) << (8 * (SORT_OVC_VALUE_BYTES - 1 - i)))); i++)
	{
	  ;
	}
#endif
      return SORT_OVC_MAKE (ol + i, SORT_OVC_NBYTES (loser) - i, (SORT_OVC_VALUE (loser) << (8 * i)));
    }
  if (kl == SORT_OVC_KIND_EXACT)
    {
      /* the winner is equal to the base before ow */
      return (ol < ow) ? loser : SORT_OVC_UNKNOWN (ow);
    }
  /* the loser is equal to the base before ol, and the winner before ow (or greater there, if exact: ow >= ol) */
  return SORT_OVC_UNKNOWN (MIN (ol, ow));
}

/*
 * sort_ovc_compose () - the code of a record against a base, from the code of the record before it against the base
 *   and its own code against the record before it
 */
static SORT_OVC
sort_ovc_compose (SORT_OVC prev, SORT_OVC cur)
{
  int kp = SORT_OVC_KIND (prev), kc = SORT_OVC_KIND (cur), op = SORT_OVC_OFF (prev), oc = SORT_OVC_OFF (cur), n;

  if (kc == SORT_OVC_KIND_EQUAL)
    {
      return prev;
    }
  if (kp == SORT_OVC_KIND_EQUAL)
    {
      return cur;
    }
  if (kc == SORT_OVC_KIND_EXACT && (kp != SORT_OVC_KIND_EXACT || oc <= op))
    {
      /* greater than the record before where that is equal to the base (or greater at the same byte): oc < op when
       * the record before is unknown past op */
      return (kp == SORT_OVC_KIND_EXACT || oc < op) ? cur : SORT_OVC_UNKNOWN (op);
    }
  if (kp == SORT_OVC_KIND_EXACT && oc > op)
    {
      /* equal to the record before through op and on: greater than the base where that is */
      n = MIN (SORT_OVC_NBYTES (prev), oc - op);
      return SORT_OVC_MAKE (op, n, SORT_OVC_VALUE (prev) & SORT_OVC_TOP_BYTES (n));
    }
  return SORT_OVC_UNKNOWN (MIN (op, oc));
}

/* the code a record of a run keeps in place of its next link */
static inline SORT_OVC
sort_ovc_get (const RECDES * rec)
{
  SORT_OVC c;

  if (rec->type != REC_HOME)
    {
      return SORT_OVC_UNKNOWN (0);
    }
  memcpy (&c, rec->data, sizeof (c));
  return c;
}

static inline void
sort_ovc_put (RECDES * rec, SORT_OVC c)
{
  if (rec->type == REC_HOME)
    {
      memcpy (rec->data, &c, sizeof (c));
    }
}

typedef struct slotted_pheader SLOTTED_PAGE_HEADER;
struct slotted_pheader
{
  INT16 nslots;			/* Number of allocated slots for the page */
  INT16 nrecs;			/* Number of records on page */
  INT16 anchor_flag;		/* Valid ANCHORED, ANCHORED_DONT_REUSE_SLOTS UNANCHORED_ANY_SEQUENCE,
				 * UNANCHORED_KEEP_SEQUENCE */
  INT16 alignment;		/* Alignment for records. */
  INT16 waste_align;		/* Number of bytes waste because of alignment */
  INT16 tfree;			/* Total free space on page */
  INT16 cfree;			/* Contiguous free space on page */
  INT16 foffset;		/* Byte offset from the beginning of the page to the first free byte area on the page. */
};

typedef struct slot SLOT;
struct slot
{
  INT16 roffset;		/* Byte Offset from the beginning of the page to the beginning of the record */
  INT16 rlength;		/* Length of record */
  INT16 rtype;			/* Record type described by slot. */
};

typedef struct run_struct RUN;
struct run_struct
{
  long start;
  long stop;
};

typedef struct srun SRUN;
struct srun
{
  char low_high;		/* location info LOW('L') : otherbase HIGH('H') : base */
  unsigned short tree_depth;	/* depth of this node : leaf is 1 */
  long start;
  long stop;
};

typedef struct sort_stack SORT_STACK;
struct sort_stack
{
  int top;
  SRUN *srun;
};

typedef void FIND_RUN_FN (char **, long *, SORT_STACK *, long, SORT_CMP_FUNC *, void *);
typedef void MERGE_RUN_FN (char **, char **, SORT_STACK *, SORT_CMP_FUNC *, void *);

#if !defined(NDEBUG)
static int sort_validate (char **vector, long size, SORT_CMP_FUNC * compare, void *comp_arg);
#endif

static int sort_listfile_internal (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param);
static int sort_listfile_merge (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param);
static bool sort_is_last_merge (SORT_PARAM * sort_param, int act_infiles);
static void sort_stream_set_shape (SORT_STREAM * stream);
static void sort_merge_iter_order (SORT_STREAM * stream, SORT_REC_LIST * from, bool only_first);
static int sort_merge_iter_check_last (THREAD_ENTRY * thread_p, SORT_STREAM * stream);
static void sort_inphase_begin (SORT_PARAM * sort_param, SORT_INPHASE_STATE * st);
static int sort_inphase_add (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_INPHASE_STATE * st,
			     SORT_GET_FUNC * get_fn, void *get_arg, bool one, bool * no_more);
static int sort_inphase_add_longrec (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_INPHASE_STATE * st,
				     SORT_GET_FUNC * get_fn, void *get_arg);
static int sort_inphase_end (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_INPHASE_STATE * st);
static void sort_inphase_clear (SORT_INPHASE_STATE * st);
static int sort_inphase_sort (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_GET_FUNC * get_next,
			      void *arguments, unsigned int *total_numrecs);
static int sort_exphase_merge_elim_dup (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param);
static int sort_exphase_merge (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param);
static int sort_get_avg_numpages_of_nonempty_tmpfile (SORT_PARAM * sort_param);
static void sort_return_used_resources (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, PARALLEL_TYPE parallel_type);
static int sort_add_new_file (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor,
			      int file_pg_cnt_est, bool force_alloc, bool tde_encrypted);

static int sort_write_area (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int first_page,
			    INT32 num_pages, char *area_start, bool tde_encrypted);
static int sort_read_area (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int first_page,
			   INT32 num_pages, char *area_start);

static int sort_get_num_half_tmpfiles (int tot_buffers, int input_pages);
static int sort_checkalloc_numpages_of_outfiles (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param);
static int sort_get_numpages_of_active_infiles (const SORT_PARAM * sort_param);
static int sort_find_inbuf_size (int tot_buffers, int in_sections);
static char *sort_retrieve_longrec (THREAD_ENTRY * thread_p, RECDES * address, RECDES * memory);
static char **sort_run_sort (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, char **base, long limit,
			     long sort_numrecs, char **otherbase, long *srun_limit);
static int sort_run_add_new (FILE_CONTENTS * file_contents, int num_pages);
static void sort_run_remove_first (FILE_CONTENTS * file_contents);
static void sort_run_flip (char **start, char **stop);
static void sort_run_find (char **source, long *top, SORT_STACK * st_p, long limit, SORT_CMP_FUNC * compare,
			   void *comp_arg, SORT_DUP_OPTION option);
static void sort_run_merge (char **low, char **high, SORT_STACK * st_p, SORT_CMP_FUNC * compare, void *comp_arg,
			    SORT_DUP_OPTION option);
static int sort_run_flush (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, int out_curfile, int *cur_page,
			   char *output_buffer, char **index_area, int numrecs, int rec_type);

static int sort_get_num_file_contents (FILE_CONTENTS * file_contents);
static int sort_put_only_longrec (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_PUT_FUNC * put_fn,
				  void *put_arg);
#if defined(CUBRID_DEBUG)
static void sort_print_file_contents (const FILE_CONTENTS * file_contents);
#endif /* CUBRID_DEBUG */

static void sort_spage_initialize (PAGE_PTR pgptr, INT16 slots_type, INT16 alignment);

static INT16 sort_spage_get_numrecs (PAGE_PTR pgptr);
static INT16 sort_spage_insert (PAGE_PTR pgptr, RECDES * recdes);
static SCAN_CODE sort_spage_get_record (PAGE_PTR pgptr, INT16 slotid, RECDES * recdes, bool peek_p);
static int sort_spage_offsetcmp (const void *s1, const void *s2);
static int sort_spage_compact (PAGE_PTR pgptr);
static INT16 sort_spage_find_free (PAGE_PTR pgptr, SLOT ** sptr, INT16 length, INT16 type, INT16 * space);
#if defined(CUBRID_DEBUG)
static INT16 sort_spage_dump_sptr (SLOT * sptr, INT16 nslots, INT16 alignment);
static void sort_spage_dump_hdr (SLOTTED_PAGE_HEADER * sphdr);
static void sort_spage_dump (PAGE_PTR pgptr, int rec_p);
#endif /* CUBRID_DEBUG */

static void sort_append (const void *pk0, const void *pk1);
static int sort_merge_worker_runs_for_put (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param,
					   SORT_PARAM * sort_param, int parallel_num);
static int sort_put_worker_runs (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param);
static void sort_retire_px_temp_files (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param, int parallel_num,
				       bool keep_result_run);
#if defined(SERVER_MODE)
static void sort_px_hand_over_stats (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param);
#endif /* SERVER_MODE */

/*
 * sort_spage_initialize () - Initialize a slotted page
 *   return: void
 *   pgptr(in): Pointer to slotted page
 *   slots_type(in): Flag which indicates the type of slots
 *   alignment(in): Type of alignment
 *
 * Note: A slotted page must be initialized before records are inserted on the
 *       page. The alignment indicates the valid offset where the records
 *       should be stored. This is a requirment for peeking records on pages
 *       according to their alignmnet restrictions.
 */
static void
sort_spage_initialize (PAGE_PTR pgptr, INT16 slots_type, INT16 alignment)
{
  SLOTTED_PAGE_HEADER *sphdr;

  sphdr = (SLOTTED_PAGE_HEADER *) pgptr;

  sphdr->nslots = 0;
  sphdr->nrecs = 0;

#if defined(CUBRID_DEBUG)
  if (!spage_is_valid_anchor_type (slots_type))
    {
      (void) fprintf (stderr,
		      "sort_spage_initialize: **INTERFACE SYSTEM ERROR BAD value for slots_type = %d.\n"
		      " UNANCHORED_KEEP_SEQUENCE was assumed **\n", slots_type);
      slots_type = UNANCHORED_KEEP_SEQUENCE;
    }
  if (!(alignment == CHAR_ALIGNMENT || alignment == SHORT_ALIGNMENT || alignment == INT_ALIGNMENT
	|| alignment == LONG_ALIGNMENT || alignment == FLOAT_ALIGNMENT || alignment == DOUBLE_ALIGNMENT))
    {
      (void) fprintf (stderr,
		      "sort_spage_initialize: **INTERFACE SYSTEM ERROR BAD value = %d"
		      " for alignment. %d was assumed\n. Alignment must be"
		      " either SIZEOF char, short, int, long, float, or double", alignment, MAX_ALIGNMENT);
      alignment = MAX_ALIGNMENT;
    }
#endif /* CUBRID_DEBUG */

  sphdr->anchor_flag = slots_type;
  sphdr->tfree = DB_PAGESIZE - sizeof (SLOTTED_PAGE_HEADER);
  sphdr->cfree = sphdr->tfree;
  sphdr->foffset = sizeof (SLOTTED_PAGE_HEADER);
  sphdr->alignment = alignment;
  sphdr->waste_align = DB_WASTED_ALIGN (sphdr->foffset, alignment);

  if (sphdr->waste_align != 0)
    {
      sphdr->foffset += sphdr->waste_align;
      sphdr->cfree -= sphdr->waste_align;
      sphdr->tfree -= sphdr->waste_align;
    }
}

/*
 * sort_spage_get_numrecs () - Return the total number of records on the slotted page
 *   return:
 *   pgptr(in): Pointer to slotted page
 */
static INT16
sort_spage_get_numrecs (PAGE_PTR pgptr)
{
  SLOTTED_PAGE_HEADER *sphdr;

  sphdr = (SLOTTED_PAGE_HEADER *) pgptr;

  return sphdr->nrecs;
}

/*
 * sort_spage_offsetcmp () - Compare the location (offset) of slots
 *   return: sp1 - sp2
 *   sp1(in): slot 1
 *   sp2(in): slot 2
 */
static int
sort_spage_offsetcmp (const void *sp1, const void *sp2)
{
  SLOT *s1, *s2;
  INT16 l1, l2;

  s1 = *(SLOT **) sp1;
  s2 = *(SLOT **) sp2;

  l1 = s1->roffset;
  l2 = s2->roffset;

  return (l1 < l2) ? -1 : (l1 == l2) ? 0 : 1;
}

/*
 * sort_spage_compact () - Compact an slotted page
 *   return: NO_ERROR
 *   pgptr(in): Pointer to slotted page
 *
 * Note: Only the records are compacted, the slots are not compacted.
 */
static int
sort_spage_compact (PAGE_PTR pgptr)
{
  int i, j;
  SLOTTED_PAGE_HEADER *sphdr;
  SLOT *sptr;
  SLOT **sortptr;
  INT16 to_offset;
  int ret = NO_ERROR;

  sphdr = (SLOTTED_PAGE_HEADER *) pgptr;

  sortptr = (SLOT **) calloc ((unsigned) sphdr->nrecs, sizeof (SLOT *));
  if (sortptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sphdr->nrecs * sizeof (SLOT *));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  /* Populate the array to sort and then sort it */
  sptr = (SLOT *) ((char *) pgptr + DB_PAGESIZE - sizeof (SLOT));
  for (j = 0, i = 0; i < sphdr->nslots; sptr--, i++)
    {
      if (sptr->roffset != NULL_OFFSET)
	{
	  sortptr[j++] = sptr;
	}
    }

  qsort ((void *) sortptr, (size_t) sphdr->nrecs, (size_t) sizeof (SLOT *), sort_spage_offsetcmp);

  to_offset = sizeof (SLOTTED_PAGE_HEADER);
  for (i = 0; i < sphdr->nrecs; i++)
    {
      /* Make sure that the offset is aligned */
      to_offset = DB_ALIGN (to_offset, sphdr->alignment);
      if (to_offset == sortptr[i]->roffset)
	{
	  /* Record slot is already in place */
	  to_offset += sortptr[i]->rlength;
	}
      else
	{
	  /* Move the record */
	  memmove ((char *) pgptr + to_offset, (char *) pgptr + sortptr[i]->roffset, sortptr[i]->rlength);
	  sortptr[i]->roffset = to_offset;
	  to_offset += sortptr[i]->rlength;
	}
    }

  /* Make sure that the next inserted record will be aligned */
  to_offset = DB_ALIGN (to_offset, sphdr->alignment);

  sphdr->cfree = sphdr->tfree = (DB_PAGESIZE - to_offset - sphdr->nslots * sizeof (SLOT));
  sphdr->foffset = to_offset;
  free_and_init (sortptr);

  /* The page is set dirty somewhere else */

  return ret;
}

/*
 * sort_spage_find_free () - Find a free area/slot where a record of the given length
 *                  can be inserted onto the given slotted page
 *   return: A slot identifier or NULL_SLOTID
 *   pgptr(in): Pointer to slotted page
 *   sptr(out): Pointer to slotted page array pointer
 *   length(in): Length of area/record
 *   type(in): Type of record to be inserted
 *   space(out): Space used/defined
 *
 * Note: If there is not enough space on the page, an error condition is
 *       indicated and NULLSLOTID is returned.
 */
static INT16
sort_spage_find_free (PAGE_PTR pgptr, SLOT ** sptr, INT16 length, INT16 type, INT16 * space)
{
  SLOTTED_PAGE_HEADER *sphdr;
  INT16 slotid;
  INT16 waste;

  sphdr = (SLOTTED_PAGE_HEADER *) pgptr;

  /* Calculate the wasting space that this record will introduce. We need to take in consideration the wasting space
   * when there is space saved */
  waste = DB_WASTED_ALIGN (length, sphdr->alignment);
  *space = length + waste;

  /* Quickly check for available space. We may need to check again if a slot is created (instead of reused) */
  if (*space > sphdr->tfree)
    {
      *sptr = NULL;
      *space = 0;
      return NULL_SLOTID;
    }

  /* Find a free slot. Try to reuse an unused slotid, instead of allocating a new one */

  *sptr = (SLOT *) ((char *) pgptr + DB_PAGESIZE - sizeof (SLOT));

  if (sphdr->nslots == sphdr->nrecs)
    {
      slotid = sphdr->nslots;
      *sptr -= slotid;
    }
  else
    {
      for (slotid = 0; slotid < sphdr->nslots; (*sptr)--, slotid++)
	{
	  if ((*sptr)->rtype == REC_HOME || (*sptr)->rtype == REC_BIGONE)
	    {
	      ;			/* go ahead */
	    }
	  else
	    {			/* impossible case */
	      assert (false);
	      break;
	    }
	}
    }

  /* Make sure that there is enough space for the record and the slot */

  assert (slotid <= sphdr->nslots);

  if (slotid >= sphdr->nslots)
    {
      *space += sizeof (SLOT);
      /* We are allocating a new slotid. Check for available space again */
      if (*space > sphdr->tfree)
	{
	  *sptr = NULL;
	  *space = 0;
	  return NULL_SLOTID;
	}
      else if (*space > sphdr->cfree && sort_spage_compact (pgptr) != NO_ERROR)
	{
	  *sptr = NULL;
	  *space = 0;
	  return NULL_SLOTID;
	}
      /* Adjust the number of slots */
      sphdr->nslots++;
    }
  else
    {
      /* We already know that there is total space available since the slot is reused and the space was check above */
      if (*space > sphdr->cfree && sort_spage_compact (pgptr) != NO_ERROR)
	{
	  *sptr = NULL;
	  *space = 0;
	  return NULL_SLOTID;
	}
    }

  /* Now separate an empty area for the record */
  (*sptr)->roffset = sphdr->foffset;
  (*sptr)->rlength = length;
  (*sptr)->rtype = type;

  /* Adjust the header */
  sphdr->nrecs++;
  sphdr->tfree -= *space;
  sphdr->cfree -= *space;
  sphdr->foffset += length + waste;
  sphdr->waste_align += waste;

  /* The page is set dirty somewhere else */

  return slotid;
}

/*
 * sort_spage_insert () - Insert a record onto the given slotted page
 *   return: A slot identifier
 *   pgptr(in): Pointer to slotted page
 *   recdes(in): Pointer to a record descriptor
 *
 * Note: If the record does not fit on the page, an error condition is
 *       indicated and NULL_SLOTID is returned.
 */
static INT16
sort_spage_insert (PAGE_PTR pgptr, RECDES * recdes)
{
  SLOTTED_PAGE_HEADER *sphdr;
  SLOT *sptr;
  INT16 slotid;
  INT16 used_space;

  if (recdes->length > SORT_MAXREC_LENGTH)
    {
      return NULL_SLOTID;
    }

  assert (recdes->type == REC_HOME || recdes->type == REC_BIGONE);

  slotid = sort_spage_find_free (pgptr, &sptr, recdes->length, recdes->type, &used_space);
  if (slotid != NULL_SLOTID)
    {
      /* Find the free slot and insert the record */
      memcpy (((char *) pgptr + sptr->roffset), recdes->data, recdes->length);

      /* Indicate that we are spending our savings */
      sphdr = (SLOTTED_PAGE_HEADER *) pgptr;
    }

  return slotid;
}

/*
 * sort_spage_get_record () - Get specific record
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
sort_spage_get_record (PAGE_PTR pgptr, INT16 slotid, RECDES * recdes, bool peek_p)
{
  SLOTTED_PAGE_HEADER *sphdr;
  SLOT *sptr;

  sphdr = (SLOTTED_PAGE_HEADER *) pgptr;

  sptr = (SLOT *) ((char *) pgptr + DB_PAGESIZE - sizeof (SLOT));

  sptr -= slotid;

  if (slotid < 0 || slotid >= sphdr->nslots || sptr->roffset == NULL_OFFSET)
    {
      recdes->length = 0;
      return S_DOESNT_EXIST;
    }

  /*
   * If peeking, the address of the data in the descriptor is set to the
   * address of the record in the buffer. Otherwise, the record is copied
   * onto the area specified by the descriptor
   */
  if (peek_p == PEEK)
    {
      recdes->area_size = -1;
      recdes->data = (char *) pgptr + sptr->roffset;
    }
  else
    {
      /* copy the record */

      if (sptr->rlength > recdes->area_size)
	{
	  /*
	   * DOES NOT FIT
	   * Give a hint to the user of the needed length. Hint is given as a
	   * negative value
	   */
	  recdes->length = -sptr->rlength;
	  return S_DOESNT_FIT;
	}

      memcpy (recdes->data, (char *) pgptr + sptr->roffset, sptr->rlength);
    }

  recdes->length = sptr->rlength;
  recdes->type = sptr->rtype;

  return S_SUCCESS;
}

#if defined(CUBRID_DEBUG)
/*
 * sort_spage_dump_sptr () - Dump the slotted page array
 *   return: Total length of records
 *   sptr(in): Pointer to slotted page pointer array
 *   nslots(in): Number of slots
 *   alignment(in): Alignment for records
 *
 * Note: The content of the record is not dumped by this function.
 *       This function is used for debugging purposes.
 */
static INT16
sort_spage_dump_sptr (SLOT * sptr, INT16 nslots, INT16 alignment)
{
  int i;
  INT16 waste;
  INT16 total_length_records = 0;

  for (i = 0; i < nslots; sptr--, i++)
    {
      assert (sptr->rtype == REC_HOME || sptr->rtype == REC_BIGONE);
      (void) fprintf (stdout, "\nSlot-id = %2d, offset = %4d, type = %s", i, sptr->roffset,
		      ((sptr->rtype == REC_HOME) ? "HOME" : (sptr->rtype ==
							     REC_BIGONE) ? "BIGONE" : "UNKNOWN-BY-CURRENT-MODULE"));

      if (sptr->roffset != NULL_OFFSET)
	{
	  total_length_records += sptr->rlength;
	  waste = DB_WASTED_ALIGN (sptr->rlength, alignment);
	  (void) fprintf (stdout, ", length = %4d, waste = %d", sptr->rlength, waste);
	}
      (void) fprintf (stdout, "\n");
    }

  return total_length_records;
}

/*
 * sort_spage_dump_hdr () - Dump an slotted page header
 *   return: void
 *   sphdr(in): Pointer to header of slotted page
 *
 * Note:  This function is used for debugging purposes.
 */
static void
sort_spage_dump_hdr (SLOTTED_PAGE_HEADER * sphdr)
{
  (void) fprintf (stdout, "NUM SLOTS = %d, NUM RECS = %d, TYPE OF SLOTS = %s,\n", sphdr->nslots, sphdr->nrecs,
		  spage_anchor_flag_string (sphdr->anchor_flag));

  (void) fprintf (stdout, "ALIGNMENT-TO = %s, WASTED AREA FOR ALIGNMENT = %d,\n",
		  spage_alignment_string (sphdr->alignment), spage_waste_align);

  (void) fprintf (stdout, "TOTAL FREE AREA = %d, CONTIGUOUS FREE AREA = %d, FREE SPACE OFFSET = %d,\n", sphdr->tfree,
		  sphdr->cfree, sphdr->foffset);
}

/*
 * sort_spage_dump () - Dump an slotted page
 *   return: void
 *   pgptr(in): Pointer to slotted page
 *   rec_p(in): If true, records are printed in ascii format, otherwise, the
 *              records are not printed
 *
 * Note: The records are printed only when the value of rec_p is true.
 *       This function is used for debugging purposes.
 */
static void
sort_spage_dump (PAGE_PTR pgptr, int rec_p)
{
  int i, j;
  SLOTTED_PAGE_HEADER *sphdr;
  SLOT *sptr;
  char *rec;
  int used_length = 0;

  sphdr = (SLOTTED_PAGE_HEADER *) pgptr;

  sort_spage_dump_hdr (sphdr);

  sptr = (SLOT *) ((char *) pgptr + DB_PAGESIZE - sizeof (SLOT));

  used_length = (sizeof (SLOTTED_PAGE_HEADER) + sphdr->waste_align + sizeof (SLOT) * sphdr->nslots);
  used_length += sort_spage_dump_sptr (sptr, sphdr->nslots, sphdr->alignment);

  if (rec_p)
    {
      (void) fprintf (stdout, "\nRecords in ascii follow ...\n");
      for (i = 0; i < sphdr->nslots; sptr--, i++)
	{
	  if (sptr->roffset != NULL_OFFSET)
	    {
	      (void) fprintf (stdout, "\nSlot-id = %2d\n", i);
	      rec = (char *) pgptr + sptr->roffset;

	      for (j = 0; j < sptr->rlength; j++)
		{
		  (void) fputc (*rec++, stdout);
		}

	      (void) fprintf (stdout, "\n");
	    }
	  else
	    {
	      (void) fprintf (stdout, "\nSlot-id = %2d has been deleted\n", i);
	    }
	}
    }

  if (used_length + sphdr->tfree > DB_PAGESIZE)
    {
      (void) fprintf (stdout,
		      "sort_spage_dump: Inconsistent page \n (Used_space + tfree > DB_PAGESIZE\n (%d + %d) > %d \n "
		      " %d > %d\n", used_length, sphdr->tfree, DB_PAGESIZE, used_length + sphdr->tfree, DB_PAGESIZE);
    }

  if ((sphdr->cfree + sphdr->foffset + sizeof (SLOT) * sphdr->nslots) > DB_PAGESIZE)
    {
      (void) fprintf (stdout,
		      "sort_spage_dump: Inconsistent page\n (cfree + foffset + SIZEOF(SLOT) * nslots) > "
		      " DB_PAGESIZE\n (%d + %d + (%d * %d)) > %d\n %d > %d\n", sphdr->cfree, sphdr->foffset,
		      sizeof (SLOT), sphdr->nslots, DB_PAGESIZE,
		      (sphdr->cfree + sphdr->foffset + sizeof (SLOT) * sphdr->nslots), DB_PAGESIZE);
    }

  if (sphdr->cfree <= -(sphdr->alignment - 1))
    {
      (void) fprintf (stdout, "sort_spage_dump: Cfree %d is inconsistent in page. Cannot be < -%d\n", sphdr->cfree,
		      sphdr->alignment);
    }
}
#endif /* CUBRID_DEBUG */

/* Sorting module functions */

/*
 * sort_run_flip () - Flip a run in place
 *   return: void
 *   start(in):
 *   stop(in):
 *
 * Note: Odd runs will have middle pointer undisturbed.
 */
static void
sort_run_flip (char **start, char **stop)
{
  char *temp;

  while (start < stop)
    {
      temp = *start;
      *start = *stop;
      *stop = temp;
      start++;
      stop--;
    }

  return;
}

/*
 * sort_append () -
 *   return: void
 *   pk0(in):
 *   pk1(in):
 */
static void
sort_append (const void *pk0, const void *pk1)
{
  SORT_REC *node, *list;

  node = *(SORT_REC **) pk0;
  list = *(SORT_REC **) pk1;

  while (list->next)
    {
      list = list->next;
    }
  list->next = node;

  return;
}

/*
 * sort_run_find () - Finds the longest ascending or descending run it can
 *   return:
 *   source(in):
 *   top(in):
 *   st_p(in):
 *   limit(in):
 *   compare(in):
 *   comp_arg(in):
 *   option(in):
 *
 * Note: Flip descending run, and assign RUN start and stop
 */
static void
sort_run_find (char **source, long *top, SORT_STACK * st_p, long limit, SORT_CMP_FUNC * compare, void *comp_arg,
	       SORT_DUP_OPTION option)
{
  char **start;
  char **stop;
  char **next_stop;
  char **limit_p;
  SRUN *srun_p;

  char **dup;
  char **non_dup;
  int dup_num;
  int cmp;
  bool increasing_order;

  /* init new SRUN */
  st_p->top++;
  srun_p = &(st_p->srun[st_p->top]);
  srun_p->tree_depth = 1;
  srun_p->low_high = 'H';
  srun_p->start = *top;

  if (*top >= (limit - 1))
    {
      /* degenerate run length 1. Must go ahead and compare with length 2, because we may need to flip them */
      srun_p->stop = limit - 1;
      *top = limit;

      return;
    }

  start = &source[*top];
  stop = start + 1;
  next_stop = stop + 1;
  limit_p = &source[limit];

  dup_num = 0;

  /* have a non-trivial run of length 2 or more */
  cmp = (*compare) (start, stop, comp_arg);
  if (cmp > 0)
    {
      increasing_order = false;	/* mark as non-increasing order run */

      while (next_stop < limit_p && ((cmp = (*compare) (stop, next_stop, comp_arg)) >= 0))
	{
	  /* mark duplicate as NULL */
	  SORT_CHECK_DUPLICATE (stop, next_stop);	/* increase dup_num */

	  stop = next_stop;
	  next_stop = next_stop + 1;
	}
    }
  else
    {
      increasing_order = true;	/* mark as increasing order run */

      /* mark duplicate as NULL */
      SORT_CHECK_DUPLICATE (start, stop);	/* increase dup_num */

      /* build increasing order run */
      while (next_stop < limit_p && ((cmp = (*compare) (stop, next_stop, comp_arg)) <= 0))
	{
	  /* mark duplicate as NULL */
	  SORT_CHECK_DUPLICATE (stop, next_stop);	/* increase dup_num */

	  stop = next_stop;
	  next_stop = next_stop + 1;
	}
    }

  /* eliminate duplicates; right-shift slots */
  if (dup_num)
    {
      dup = stop - 1;
      for (non_dup = dup - 1; non_dup >= start; dup--, non_dup--)
	{
	  /* find duplicated value slot */
	  if (*dup == NULL)
	    {
	      /* find previous non-duplicated value slot */
	      for (; non_dup >= start; non_dup--)
		{
		  /* move non-duplicated value slot to duplicated value slot */
		  if (*non_dup != NULL)
		    {
		      *dup = *non_dup;
		      *non_dup = NULL;
		      break;
		    }
		}
	    }
	}
    }

  /* change non-increasing order run to increasing order run */
  if (increasing_order != true)
    {
      sort_run_flip (start + dup_num, stop);
    }

  *top += CAST_BUFLEN (stop - start);	/* advance to last visited */
  srun_p->start += dup_num;
  srun_p->stop = *top;

  (*top)++;			/* advance to next unvisited element */

  return;
}

/*
 * sort_run_merge () - Merges two runs from source to dest, updateing dest_top
 *   return:
 *   low(in):
 *   high(in):
 *   st_p(in):
 *   compare(in):
 *   comp_arg(in):
 *   option(in):
 */
static void
sort_run_merge (char **low, char **high, SORT_STACK * st_p, SORT_CMP_FUNC * compare, void *comp_arg,
		SORT_DUP_OPTION option)
{
  char dest_low_high;
  char **left_start, **right_start;
  char **left_stop, **right_stop;
  char **dest_ptr;
  SRUN *left_srun_p, *right_srun_p;
  int cmp;
  int dup_num;

  do
    {
      /* STEP 1: initialize */
      left_srun_p = &(st_p->srun[st_p->top - 1]);
      right_srun_p = &(st_p->srun[st_p->top]);

      left_srun_p->tree_depth++;

      if (left_srun_p->low_high == 'L')
	{
	  left_start = &low[left_srun_p->start];
	  left_stop = &low[left_srun_p->stop];
	}
      else
	{
	  left_start = &high[left_srun_p->start];
	  left_stop = &high[left_srun_p->stop];
	}

      if (right_srun_p->low_high == 'L')
	{
	  right_start = &low[right_srun_p->start];
	  right_stop = &low[right_srun_p->stop];
	}
      else
	{
	  right_start = &high[right_srun_p->start];
	  right_stop = &high[right_srun_p->stop];
	}

      dup_num = 0;

      /* STEP 2: check CON conditions srun follows ascending order. if (left_max < right_min) do FORWARD-CON. we use
       * '<' instead of '<=' */
      cmp = (*compare) (left_stop, right_start, comp_arg);
      if (cmp < 0)
	{
	  /* con == TRUE */
	  dest_low_high = right_srun_p->low_high;

	  if (left_srun_p->low_high == right_srun_p->low_high && left_srun_p->stop + 1 == right_srun_p->start)
	    {
	      ;
	    }
	  else
	    {
	      /* move LEFT to RIGHT's current PART */
	      if (right_srun_p->low_high == 'L')
		{
		  dest_ptr = &low[right_srun_p->start - 1];
		}
	      else
		{
		  dest_ptr = &high[right_srun_p->start - 1];
		}

	      while (left_stop >= left_start)
		{
		  /* copy LEFT */
		  *dest_ptr-- = *left_stop--;
		}
	    }
	}
      else
	{
	  /* con == FALSE do the actual merge; right-shift merge slots */
	  if (right_srun_p->low_high == 'L')
	    {
	      dest_low_high = 'H';
	      dest_ptr = &high[right_srun_p->stop];
	    }
	  else
	    {
	      dest_low_high = 'L';
	      dest_ptr = &low[right_srun_p->stop];
	    }

	  while (left_stop >= left_start && right_stop >= right_start)
	    {
	      cmp = (*compare) (left_stop, right_stop, comp_arg);
	      if (cmp == 0)
		{
		  /* eliminate duplicate */
		  if (option == SORT_DUP)
		    {
		      sort_append (left_stop, right_stop);
		    }
		  dup_num++;

		  *dest_ptr-- = *right_stop--;
		  left_stop--;
		}
	      else if (cmp > 0)
		{
		  *dest_ptr-- = *left_stop--;
		}
	      else
		{
		  *dest_ptr-- = *right_stop--;
		}
	    }

	  while (left_stop >= left_start)
	    {
	      /* copy the rest of LEFT */
	      *dest_ptr-- = *left_stop--;
	    }
	  while (right_stop >= right_start)
	    {
	      /* copy the rest of RIGHT */
	      *dest_ptr-- = *right_stop--;
	    }
	}

      /* STEP 3: reconfig SORT_STACK */
      st_p->top--;
      left_srun_p->low_high = dest_low_high;
      left_srun_p->start = right_srun_p->start - (left_srun_p->stop - left_srun_p->start + 1) + dup_num;
      left_srun_p->stop = right_srun_p->stop;

    }
  while ((st_p->top >= 1)	/* may need to merge */
	 && (st_p->srun[st_p->top - 1].tree_depth == st_p->srun[st_p->top].tree_depth));

  return;
}

/*
 * The in-buffer sort of records with a normalized key (CBRD-28358)
 *
 * When the keys of a list sort have a normalized key (qfile_sort_nk_key_info), sort_run_sort () sorts the slots on it
 * instead of merging runs with the comparator:
 *   - each slot becomes an entry holding 8 bytes of the normalized key as one integer (the key prefix), built from the
 *     record's key columns (qfile_sort_rec_nk); the entries of a group share their bytes before the prefix, and when a
 *     group has used up its 8 bytes, the next 8 are built for it;
 *   - a large group is distributed in place into 256 buckets on its next byte (no comparison at all) after skipping
 *     the bytes all its entries share, a smaller one is split in three on the key prefix;
 *   - small groups, and entries whose normalized key ends in the group, are ordered with a whole comparison: the key
 *     prefix and the length, and the comparator where those cannot tell.
 * Input already in order (or in reverse order) is found with one pass and not sorted. The same pass finds records whose
 * keys equal those of the record before them (the rows of a GROUP BY that a join gives one after another, for one):
 * only the first of each such run is sorted, and the others are put back after it.
 *
 * Two entries that end in different groups differ in their normalized keys, so the keys of two records can only be
 * equal within a group ordered with a whole comparison; that group marks them (SORT_NK_EQ_PREV).
 *
 * The result has the form sort_run_sort () gives: the slots in strictly ascending key order and the records of equal
 * keys chained in one slot. The order of the records of equal keys, and so the one record of them kept when eliminating
 * duplicates, may differ from what sort_run_sort () gives, even within one run (SQL does not define either).
 */

#define SORT_NK_INSERTION_MAX   16	/* a group of at most this many entries is sorted by insertion */
#define SORT_NK_RADIX_MIN       1024	/* a group of at least this many entries is distributed on its next byte */
#define SORT_NK_BUCKETS         257	/* bucket 0: the normalized key ends before the byte; then one per byte value */
#define SORT_NK_PFX_SIZE        ((int) sizeof (UINT64))
#define SORT_NK_LEN_LONGER      0xFF	/* len: the normalized key goes on past the key prefix */
#define SORT_NK_EQ_PREV         0x01	/* flags: its keys equal those of the entry before it */
#define SORT_NK_RUN_MAX         UINT8_MAX	/* the most records a run of equal keys in a row stands for (run) */
#define SORT_NK_PROBE_MIN       64	/* comparator calls before the pass for equal neighbours may stop calling it */
#define SORT_NK_SAMPLE          16	/* entries sort_nk_probe () and sort_nk_reload () build to see how far keys share bytes */
/* how far sort_nk_reload () builds the key prefixes of a group that shared all the bytes of its last ones: the next 8
 * bytes, then 64, then up to the end of what a normalized key is read to */
#define SORT_NK_SPAN_MAX        (QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE)
#define SORT_NK_SPAN_NEXT(span) (((span) == 0) ? SORT_NK_PFX_SIZE : ((span) <= SORT_NK_PFX_SIZE) ? 64 : SORT_NK_SPAN_MAX)
/* how far past the bytes a smaller group shares sort_nk_wide () builds its normalized keys at first */
#define SORT_NK_WIDE_FIRST      32

#if defined(__GNUC__)
#define SORT_NK_NOINLINE        __attribute__ ((noinline))
#define SORT_MT_INLINE          inline __attribute__ ((always_inline))
#else
#define SORT_NK_NOINLINE
#define SORT_MT_INLINE          inline
#endif

typedef struct sort_nk_ent SORT_NK_ENT;
struct sort_nk_ent
{
  UINT64 pfx;			/* bytes [win, win + 8) of the normalized key, big-endian, zero past its end */
  INT32 idx;			/* the slot */
  UINT8 win;			/* where pfx starts in the normalized key */
  UINT8 len;			/* the length of the normalized key when it ends by win + 8, else SORT_NK_LEN_LONGER */
  UINT8 flags;			/* SORT_NK_EQ_PREV */
  UINT8 run;			/* while sorting the first entries of runs of equal keys in a row: the records the run has */
};

/* The entries come out of the sort buffer, so the sort keeps to its size: they take the slots of otherbase and
 * sort_inphase_sort () sets this many pointer slots aside for every record besides the two it takes anyway. */
#define SORT_NK_RESERVED_SLOTS  ((int) (sizeof (SORT_NK_ENT) / sizeof (char *)) - 1)

static_assert (QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE < SORT_NK_LEN_LONGER, "len must fit in UINT8");
static_assert (SORT_NK_SPAN_MAX <= SORT_OVC_MAX_OFF + 1,
	       "the offset of an exact offset-value code must leave the top byte of the code above that of SORT_OVC_EQUAL");

/* the areas sort_nk_wide () builds the normalized keys of a group in, kept for the run and grown as needed */
typedef struct sort_nk_wide SORT_NK_WIDE;
struct sort_nk_wide
{
  THREAD_ENTRY *thread_p;
  unsigned char *rows;		/* SORT_NK_SPAN_MAX bytes per entry */
  int *len;			/* what qfile_sort_rec_nk () returned for the row */
  QFILE_SORT_NK_RESUME *res;	/* where the build of the row goes on from */
  UINT8 *cap;			/* how far the row was built */
  INT32 *perm;			/* the order of the rows */
  SORT_NK_ENT *tmp;
  long room;			/* entries the areas hold */
};

typedef struct sort_nk_ctx SORT_NK_CTX;
struct sort_nk_ctx
{
  SORTKEY_INFO *key_info;
  char **base;			/* the slots */
  SORT_CMP_FUNC *cmp_fn;
  void *cmp_arg;
  bool complete;		/* the normalized key holds every key: equal normalized keys are equal keys */
  SORT_NK_WIDE *wide;
  long *n_cmp_only;		/* entries ordered with the comparator alone, their normalized keys equal as far as read */
  unsigned char *arena;		/* when not NULL: the normalized key of each slot built once, acap bytes per slot */
  UINT8 *alen;			/* the length of the normalized key of each slot in arena, SORT_NK_LEN_LONGER past acap */
  QFILE_SORT_NK_RESUME *ares;	/* where the build of the normalized key of each slot in arena goes on from (only
				 * with a string key: before or after other keys, a build goes on from where they start) */
  int acap;
};

/* the build of a normalized key from its start (qfile_sort_rec_nk_from ()) */
static const QFILE_SORT_NK_RESUME SORT_NK_RESUME_START = { 0, 0, -1 };

/* the key prefixes from byte depth on can be taken from the normalized keys built once */
#define SORT_NK_ARENA_COVERS(ctx, depth) ((ctx)->arena != NULL && (depth) + SORT_NK_PFX_SIZE <= (ctx)->acap)
#define SORT_NK_ARENA_ROW(ctx, idx) ((ctx)->arena + (size_t) (idx) * (ctx)->acap)

/* the byte at depth of an entry's key prefix (win <= depth < win + 8) */
#define SORT_NK_BYTE(e, depth)  ((int) (((e)->pfx >> (8 * (SORT_NK_PFX_SIZE - 1 - ((depth) - (e)->win)))) & 0xFF))

/* the bucket of an entry for the byte at depth */
#define SORT_NK_BUCKET(e, depth) (((e)->len <= (depth)) ? 0 : 1 + SORT_NK_BYTE ((e), (depth)))

/*
 * sort_nk_load () - build the key prefix of the entries from byte win of their normalized keys
 *   The entries share the bytes before win, so their keys start at the same places there: the bytes from the key
 *   that win falls in are built for each entry, not those before it.
 *   same_prev(in): an entry marked SORT_NK_EQ_PREV has the keys of the one before it and takes its key prefix
 */
static SORT_NK_NOINLINE int
sort_nk_load (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n, int win, bool same_prev)
{
  unsigned char buf[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE];
  int key_start[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE + 1];
  int cap = win + SORT_NK_PFX_SIZE;
  int nstart = MIN (ctx->key_info->nk_nkeys, (int) (sizeof (key_start) / sizeof (key_start[0])));
  int key = 0, pos = 0;
  long i;
  int len, k;
  UINT64 v;

  assert (cap <= (int) sizeof (buf));
  if (SORT_NK_ARENA_COVERS (ctx, win))
    {
      /* the bytes were built once (zeros past the end of a normalized key) */
      for (i = 0; i < n; i++)
	{
	  if (same_prev && i > 0 && (e[i].flags & SORT_NK_EQ_PREV))
	    {
	      e[i].pfx = e[i - 1].pfx;
	      e[i].win = e[i - 1].win;
	      e[i].len = e[i - 1].len;
	      continue;
	    }
	  const unsigned char *row = SORT_NK_ARENA_ROW (ctx, e[i].idx);

	  len = ctx->alen[e[i].idx];
	  v = 0;
	  for (k = win; k < cap; k++)
	    {
	      v = (v << 8) | row[k];
	    }
	  e[i].pfx = v;
	  e[i].win = (UINT8) win;
	  e[i].len = (UINT8) ((len <= cap) ? len : SORT_NK_LEN_LONGER);
#if !defined(NDEBUG)
	  {
	    unsigned char whole[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE];
	    int whole_len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], 0, 0, NULL, whole, cap);
	    UINT64 w = 0;

	    for (k = win; k < cap; k++)
	      {
		w = (w << 8) | ((k < whole_len) ? whole[k] : 0);
	      }
	    assert (w == v && e[i].len == ((whole_len <= cap) ? whole_len : SORT_NK_LEN_LONGER));
	  }
#endif
	}
      return NO_ERROR;
    }
  for (i = 0; i < n; i++)
    {
      if (same_prev && i > 0 && (e[i].flags & SORT_NK_EQ_PREV))
	{
	  e[i].pfx = e[i - 1].pfx;
	  e[i].win = e[i - 1].win;
	  e[i].len = e[i - 1].len;
	  continue;
	}
      if (i == 0)
	{
	  /* a key that starts at pos is started before cap, and pos >= the index of the key */
	  for (k = 0; k < nstart; k++)
	    {
	      key_start[k] = INT_MAX;
	    }
	  len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], 0, 0, key_start, buf, cap);
	  for (k = 0; k < nstart && key_start[k] <= win; k++)
	    {
	      key = k;
	      pos = key_start[k];
	    }
	}
      else
	{
	  len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], key, pos, NULL, buf, cap);
	}
      if (len < 0)
	{
	  return ER_FAILED;
	}
#if !defined(NDEBUG)
      {
	unsigned char whole[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE];
	int whole_len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], 0, 0, NULL, whole, cap);

	/* the bytes from win are those of the whole key */
	assert (whole_len == len);
	assert (len <= win || memcmp (whole + win, buf + win, MIN (len, cap) - win) == 0);
      }
#endif
      v = 0;
      for (k = win; k < cap; k++)
	{
	  v = (v << 8) | ((k < len) ? buf[k] : 0);
	}
      e[i].pfx = v;
      e[i].win = (UINT8) win;
      e[i].len = (UINT8) ((len <= cap) ? len : SORT_NK_LEN_LONGER);
    }
  return NO_ERROR;
}

/*
 * sort_nk_reload () - build the key prefixes of a group that has used up its key prefixes, from the first byte where
 *   its normalized keys differ
 *   With span 8 or less, the 8 bytes from depth are built. Otherwise (the entries shared all the bytes of their key prefixes),
 *   each entry is built up to span bytes past depth and compared with the first entry: the key prefixes start at the
 *   first byte where an entry differs from it (at most 8 bytes before what was built). The caller grows span while the
 *   entries keep matching, so keys with a long common prefix (URLs, paths) are not built from the start of their key
 *   again for every 8 bytes, and keys that differ soon are not built far.
 *   depth(in/out): the byte the normalized keys of the group are equal before; out: where the key prefixes start
 *   span(in): 8 or less, or how far past depth to build (up to the end of what a normalized key is read to)
 *   matched(out): every entry matched the first one through what was built; when that is the end of what a normalized
 *                 key is read to, it may be told from a sample of the entries (then their key prefixes are left as they
 *                 were: the group is sorted with the comparator, which needs no more than that)
 */
static SORT_NK_NOINLINE int
sort_nk_reload (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n, int *depth, int span, bool * matched)
{
  unsigned char ref[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE], buf[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE];
  int key_start[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE + 1];
  int d = *depth, cap, nstart, key = 0, pos = 0, ref_len, ref_end, end, lcp, win, len, j, k;
  long i;
  UINT64 v;

  assert (d < QFILE_SORT_NK_MAX_SIZE);
  if (span <= SORT_NK_PFX_SIZE)
    {
      /* the next 8 bytes: they start at depth */
      if (sort_nk_load (ctx, e, n, d, false) != NO_ERROR)
	{
	  return ER_FAILED;
	}
      *matched = true;
      for (i = 0; i < n && *matched; i++)
	{
	  *matched = (e[i].pfx == e[0].pfx && e[i].len == SORT_NK_LEN_LONGER);
	}
      return NO_ERROR;
    }

  cap = MIN (d + span, QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE);
  nstart = MIN (ctx->key_info->nk_nkeys, (int) (sizeof (key_start) / sizeof (key_start[0])));

  /* the first entry: the whole key up to cap, and the key that depth falls in (it starts at the same place in all) */
  for (k = 0; k < nstart; k++)
    {
      key_start[k] = INT_MAX;
    }
  len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[0].idx], 0, 0, key_start, ref, cap);
  if (len < 0)
    {
      return ER_FAILED;
    }
  for (k = 0; k < nstart && key_start[k] <= d; k++)
    {
      key = k;
      pos = key_start[k];
    }
  ref_len = len;
  ref_end = MIN (ref_len, cap);
  win = ref_end;

  /* keys that a sample finds equal through all of it (a common prefix longer than what a normalized key is read to):
   * the comparator sorts them, without building the others */
  if (ref_end >= cap && cap == QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE)
    {
      long step = MAX (n / SORT_NK_SAMPLE, 1);

      *matched = true;
      for (i = step; i < n && *matched; i += step)
	{
	  len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], key, pos, NULL, buf, cap);
	  if (len < 0)
	    {
	      return ER_FAILED;
	    }
	  *matched = (len >= cap && memcmp (buf + d, ref + d, cap - d) == 0);
	}
      if (*matched)
	{
	  return NO_ERROR;
	}
    }

  /* each entry: where it differs from the first one (lcp), kept in win, and its 8 bytes from there in pfx */
  for (i = 0; i < n; i++)
    {
      if (i == 0)
	{
	  len = ref_len;
	  lcp = ref_end;
	  memcpy (buf, ref, ref_end);
	}
      else
	{
	  len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], key, pos, NULL, buf, cap);
	  if (len < 0)
	    {
	      return ER_FAILED;
	    }
	  end = MIN (MIN (len, cap), ref_end);
	  for (lcp = d; lcp < end && buf[lcp] == ref[lcp]; lcp++)
	    {
	      ;
	    }
	}
      end = MIN (len, cap);
      v = 0;
      for (j = lcp; j < lcp + SORT_NK_PFX_SIZE; j++)
	{
	  v = (v << 8) | ((j < end) ? buf[j] : 0);
	}
      e[i].pfx = v;
      e[i].win = (UINT8) lcp;
      e[i].len = (UINT8) ((len <= cap) ? len : SORT_NK_LEN_LONGER);
      win = MIN (win, lcp);
    }
  /* the key prefixes take 8 bytes that were built */
  *matched = (win >= cap);
  win = MIN (win, cap - SORT_NK_PFX_SIZE);
  assert (win >= d);

  /* the bytes [win, win + 8) of each entry: those of the first entry before its lcp, its own from there */
  for (i = 0; i < n; i++)
    {
      lcp = e[i].win;
      v = 0;
      for (j = win; j < win + SORT_NK_PFX_SIZE; j++)
	{
	  v = (v << 8) | ((j < lcp) ? ref[j] : (unsigned char) (e[i].pfx >> (8 * (SORT_NK_PFX_SIZE - 1 - (j - lcp)))));
	}
      e[i].pfx = v;
      e[i].win = (UINT8) win;
      if (e[i].len != SORT_NK_LEN_LONGER && e[i].len > win + SORT_NK_PFX_SIZE)
	{
	  e[i].len = SORT_NK_LEN_LONGER;
	}
#if !defined(NDEBUG)
      {
	unsigned char all[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE];
	int wcap = win + SORT_NK_PFX_SIZE;
	int all_len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], 0, 0, NULL, all, wcap);
	UINT64 w = 0;

	for (j = win; j < wcap; j++)
	  {
	    w = (w << 8) | ((j < all_len) ? all[j] : 0);
	  }
	/* the bytes from win are those of the whole key, and the bytes before it those of the first entry */
	assert (w == e[i].pfx);
	assert (e[i].len == ((all_len <= wcap) ? all_len : SORT_NK_LEN_LONGER));
	assert (memcmp (all + d, ref + d, win - d) == 0);
      }
#endif
    }

  *depth = win;
  return NO_ERROR;
}

/*
 * sort_nk_arena_fill () - build the normalized key of each entry once, acap bytes of it, zeros past its end
 *   An entry marked SORT_NK_EQ_PREV has the keys of the one before it (in slot order) and takes its row.
 */
static SORT_NK_NOINLINE int
sort_nk_arena_fill (const SORT_NK_CTX * ctx, const SORT_NK_ENT * e, long n)
{
  long i;
  int len;

  for (i = 0; i < n; i++)
    {
      unsigned char *row;

      row = SORT_NK_ARENA_ROW (ctx, e[i].idx);
      if (i > 0 && (e[i].flags & SORT_NK_EQ_PREV))
	{
	  /* the keys of the one before it: its row, for the codes of the run (sort_nk_ovc ()); a build of its own goes
	   * on from the start (its strings may differ from those of the other where they compare equal) */
	  memcpy (row, SORT_NK_ARENA_ROW (ctx, e[i - 1].idx), ctx->acap);
	  ctx->alen[e[i].idx] = ctx->alen[e[i - 1].idx];
	  if (ctx->ares != NULL)
	    {
	      ctx->ares[e[i].idx] = SORT_NK_RESUME_START;
	    }
	  continue;
	}
      if (ctx->ares != NULL)
	{
	  ctx->ares[e[i].idx] = SORT_NK_RESUME_START;
	  len = qfile_sort_rec_nk_from (ctx->key_info, ctx->base[e[i].idx], &ctx->ares[e[i].idx], NULL, row, ctx->acap);
	}
      else
	{
	  len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], 0, 0, NULL, row, ctx->acap);
	}
      if (len < 0)
	{
	  return ER_FAILED;
	}
      if (len < ctx->acap)
	{
	  memset (row + len, 0, ctx->acap - len);
	}
      ctx->alen[e[i].idx] = (UINT8) ((len <= ctx->acap) ? len : SORT_NK_LEN_LONGER);
    }
  return NO_ERROR;
}

/*
 * sort_nk_arena_reload () - sort_nk_reload () of a group whose bytes from depth were built once: the key prefixes
 *   start at the first byte where an entry differs from the first one, or 8 bytes before the end of what was built
 *   depth(in/out): the byte the normalized keys of the group are equal before; out: where the key prefixes start
 */
static SORT_NK_NOINLINE int
sort_nk_arena_reload (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n, int *depth)
{
  const unsigned char *ref = SORT_NK_ARENA_ROW (ctx, e[0].idx);
  int d = *depth, win = ctx->acap, ref_end, end, lcp;
  long i;

  assert (SORT_NK_ARENA_COVERS (ctx, d));
  ref_end = MIN ((int) ctx->alen[e[0].idx], ctx->acap);
  win = ref_end;
  for (i = 1; i < n && win > d; i++)
    {
      const unsigned char *row = SORT_NK_ARENA_ROW (ctx, e[i].idx);

      end = MIN (MIN ((int) ctx->alen[e[i].idx], ctx->acap), win);
      for (lcp = d; lcp < end && row[lcp] == ref[lcp]; lcp++)
	{
	  ;
	}
      win = lcp;
    }
  win = MAX (MIN (win, ctx->acap - SORT_NK_PFX_SIZE), d);
  *depth = win;
  return sort_nk_load (ctx, e, n, win, false);
}

/*
 * sort_nk_ovc () - the offset-value code of an entry against the one before it in key order (p; NULL: an empty
 *   normalized key), from their normalized keys built once, or from key prefixes still at the start of the normalized
 *   key; unknown (0) otherwise
 */
static SORT_OVC
sort_nk_ovc (const SORT_NK_CTX * ctx, const SORT_NK_ENT * p, const SORT_NK_ENT * h)
{
  static const unsigned char empty[1] = { 0 };
  int lp, lh, kp, kh, lcp, n;
  UINT64 x;

  if (ctx->arena != NULL)
    {
      lh = ctx->alen[h->idx];
      kh = (lh == SORT_NK_LEN_LONGER) ? ctx->acap : lh;
      if (p == NULL)
	{
	  /* against an empty normalized key */
	  return sort_ovc_make (empty, 0, true, SORT_NK_ARENA_ROW (ctx, h->idx), kh, ctx->acap);
	}
      lp = ctx->alen[p->idx];
      return sort_ovc_make (SORT_NK_ARENA_ROW (ctx, p->idx), (lp == SORT_NK_LEN_LONGER) ? ctx->acap : lp,
			    lp != SORT_NK_LEN_LONGER, SORT_NK_ARENA_ROW (ctx, h->idx), kh, ctx->acap);
    }
  if (h->win != 0 || (p != NULL && p->win != 0))
    {
      return SORT_OVC_UNKNOWN (0);
    }

  /* both key prefixes are the first bytes of the normalized keys, the first byte the highest */
  kh = (h->len == SORT_NK_LEN_LONGER) ? SORT_NK_PFX_SIZE : h->len;
  if (p == NULL)
    {
      kp = 0;
      lcp = 0;
    }
  else
    {
      kp = (p->len == SORT_NK_LEN_LONGER) ? SORT_NK_PFX_SIZE : p->len;
      x = p->pfx ^ h->pfx;
      lcp = (x == 0) ? SORT_NK_PFX_SIZE : __builtin_clzll (x) / 8;
      lcp = MIN (lcp, MIN (kp, kh));
    }
  if (lcp < kh && (lcp < kp || p == NULL || p->len != SORT_NK_LEN_LONGER))
    {
      n = MIN (SORT_OVC_VALUE_BYTES, kh - lcp);
      return SORT_OVC_MAKE (lcp, n,
			    ((h->pfx << (8 * lcp)) >> (64 - 8 * SORT_OVC_VALUE_BYTES)) & SORT_OVC_TOP_BYTES (n));
    }
  return SORT_OVC_UNKNOWN (lcp);
}

/*
 * sort_nk_probe () - for a large group that shares all the bytes of its key prefixes: build a sample of its entries up
 *   to the end of what a normalized key is read to, to find how far they share their bytes
 *   return: NO_ERROR, or ER_FAILED
 *   depth(in): the byte the normalized keys of the group are equal before
 *   span(out): how far past depth sort_nk_reload () is to build (8 past where the sample differs first)
 *   equal_end(out): the sample is equal through the end (the comparator is to sort the group)
 */
static SORT_NK_NOINLINE int
sort_nk_probe (const SORT_NK_CTX * ctx, const SORT_NK_ENT * e, long n, int depth, int *span, bool * equal_end)
{
  unsigned char ref[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE], buf[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE];
  int key_start[QFILE_SORT_NK_MAX_SIZE + SORT_NK_PFX_SIZE + 1];
  int cap = SORT_NK_SPAN_MAX, nstart, key = 0, pos = 0, len, ref_end, lcp, end, k;
  long i, step = MAX (n / SORT_NK_SAMPLE, 1);

  nstart = MIN (ctx->key_info->nk_nkeys, (int) (sizeof (key_start) / sizeof (key_start[0])));
  for (k = 0; k < nstart; k++)
    {
      key_start[k] = INT_MAX;
    }
  len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[0].idx], 0, 0, key_start, ref, cap);
  if (len < 0)
    {
      return ER_FAILED;
    }
  for (k = 0; k < nstart && key_start[k] <= depth; k++)
    {
      key = k;
      pos = key_start[k];
    }
  ref_end = MIN (len, cap);
  lcp = ref_end;
  *equal_end = (len >= cap);
  for (i = step; i < n && lcp > depth; i += step)
    {
      int j;

      len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[i].idx], key, pos, NULL, buf, cap);
      if (len < 0)
	{
	  return ER_FAILED;
	}
      end = MIN (MIN (len, cap), lcp);
      for (j = depth; j < end && buf[j] == ref[j]; j++)
	{
	  ;
	}
      lcp = j;
      if (len < cap)
	{
	  *equal_end = false;
	}
    }
  *equal_end = *equal_end && lcp >= cap;
  *span = MAX (MIN (lcp + SORT_NK_PFX_SIZE, cap) - depth, SORT_NK_PFX_SIZE);
  return NO_ERROR;
}

/*
 * sort_nk_cmp_key () - compare the keys of two entries of one group (their key prefixes start at the same byte and
 *   the bytes before it are equal)
 */
static int
sort_nk_cmp_key (const SORT_NK_CTX * ctx, const SORT_NK_ENT * a, const SORT_NK_ENT * b)
{
  assert (a->win == b->win);

  if (a->pfx != b->pfx)
    {
      return (a->pfx < b->pfx) ? -1 : 1;
    }
  if (a->len != SORT_NK_LEN_LONGER || b->len != SORT_NK_LEN_LONGER)
    {
      /* one ends here: the shorter is a prefix of the longer */
      if (a->len != b->len)
	{
	  return (a->len < b->len) ? -1 : 1;
	}
      if (ctx->complete)
	{
	  return 0;
	}
    }
  return (*ctx->cmp_fn) (&ctx->base[a->idx], &ctx->base[b->idx], ctx->cmp_arg);
}

/* whether sort_nk_cmp_key () of two entries calls the comparator */
static inline bool
sort_nk_needs_cmp (const SORT_NK_CTX * ctx, const SORT_NK_ENT * a, const SORT_NK_ENT * b)
{
  if (a->pfx != b->pfx)
    {
      return false;
    }
  if (a->len == SORT_NK_LEN_LONGER && b->len == SORT_NK_LEN_LONGER)
    {
      return true;
    }
  return (a->len == b->len && !ctx->complete);
}

/* the order of the sort: the keys, then the later slot first */
static inline int
sort_nk_cmp (const SORT_NK_CTX * ctx, const SORT_NK_ENT * a, const SORT_NK_ENT * b)
{
  int c = sort_nk_cmp_key (ctx, a, b);

  if (c != 0)
    {
      return c;
    }
  return (a->idx > b->idx) ? -1 : (a->idx < b->idx) ? 1 : 0;
}

static void
sort_nk_insertion (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n)
{
  long i, j;
  SORT_NK_ENT x;

  for (i = 1; i < n; i++)
    {
      x = e[i];
      for (j = i; j > 0 && sort_nk_cmp (ctx, &x, &e[j - 1]) < 0; j--)
	{
	  e[j] = e[j - 1];
	}
      e[j] = x;
    }
}

/* the order of sort_nk_cmp () as far as it goes without the comparator: the key prefix, the length, the later slot */
static inline bool
sort_nk_less_nocmp (const SORT_NK_ENT * a, const SORT_NK_ENT * b)
{
  if (a->pfx != b->pfx)
    {
      return a->pfx < b->pfx;
    }
  if (a->len != b->len)
    {
      return a->len < b->len;
    }
  return a->idx > b->idx;
}

static void
sort_nk_sift_down (SORT_NK_ENT * e, long root, long n)
{
  long child;
  SORT_NK_ENT x = e[root];

  while ((child = 2 * root + 1) < n)
    {
      if (child + 1 < n && sort_nk_less_nocmp (&e[child], &e[child + 1]))
	{
	  child++;
	}
      if (!sort_nk_less_nocmp (&x, &e[child]))
	{
	  break;
	}
      e[root] = e[child];
      root = child;
    }
  e[root] = x;
}

/* A range of entries that only the comparator orders is sorted as 8-byte items (the slot, the run, and whether its keys
 * equal those of the item before it) with a merge sort, in the place of its entries: the first half of it holds the
 * items, the second half the merge sort's work. */
#define SORT_NK_ITEM(e)         ((((UINT64) (UINT32) (e)->idx) << 16) | (e)->run)
#define SORT_NK_ITEM_IDX(v)     ((INT32) ((v) >> 16))
#define SORT_NK_ITEM_RUN(v)     ((UINT8) ((v) & 0xFF))
#define SORT_NK_ITEM_EQ         ((UINT64) 0x100)

/*
 * sort_nk_cmp_recs () - the comparator on two slots; from > 0: their keys before key from are known to be equal, and
 *   only the keys from it on are compared
 */
static inline int
sort_nk_cmp_recs (const SORT_NK_CTX * ctx, int from, INT32 a, INT32 b)
{
  int c;

  if (from == 0)
    {
      return (*ctx->cmp_fn) (&ctx->base[a], &ctx->base[b], ctx->cmp_arg);
    }
  c = qfile_sort_rec_cmp_from (ctx->key_info, ctx->base[a], ctx->base[b], from);
#if !defined(NDEBUG)
  {
    int f = (*ctx->cmp_fn) (&ctx->base[a], &ctx->base[b], ctx->cmp_arg);

    assert ((c < 0) == (f < 0) && (c > 0) == (f > 0));
  }
#endif
  return c;
}

/* the first item of a run of sort_nk_merge_sort () */
#define SORT_NK_ITEM_START      ((UINT64) 0x200)

/* the comparator on two items */
#define SORT_NK_ITEM_CMP(ctx, from, x, y) sort_nk_cmp_recs ((ctx), (from), SORT_NK_ITEM_IDX (x), SORT_NK_ITEM_IDX (y))

/*
 * sort_nk_block_end () - the end of the block of items that starts at i (an item marked SORT_NK_ITEM_EQ belongs to the
 *   block of the item before it)
 */
static inline long
sort_nk_block_end (const UINT64 * p, long i, long m)
{
  for (i++; i < m && (p[i] & SORT_NK_ITEM_EQ); i++)
    {
      ;
    }
  return i;
}

/*
 * sort_nk_merge_runs () - merge the runs p[a, b) and p[b, c) of blocks in place
 *   w(in): work area of b - a items at least
 */
static void
sort_nk_merge_runs (const SORT_NK_CTX * ctx, int from, UINT64 * p, UINT64 * w, long a, long b, long c)
{
  long lh, i, j, k, e;
  int cmp;

  p[a] &= ~SORT_NK_ITEM_START;
  p[b] &= ~SORT_NK_ITEM_START;

  /* the first run before the second: one comparison of the last block of the first with the second */
  for (lh = b - 1; p[lh] & SORT_NK_ITEM_EQ; lh--)
    {
      ;
    }
  cmp = SORT_NK_ITEM_CMP (ctx, from, p[lh], p[b]);
  if (cmp <= 0)
    {
      if (cmp == 0)
	{
	  p[b] |= SORT_NK_ITEM_EQ;
	}
      p[a] |= SORT_NK_ITEM_START;
      return;
    }

  /* the first run to w, then merged back from the front, a block at a time (the write never passes the next item of
   * the second run); blocks of equal keys become one, so each block is compared once in a merge */
  memcpy (w, p + a, (b - a) * sizeof (UINT64));
  i = 0;
  j = b;
  k = a;
  while (i < b - a && j < c)
    {
      cmp = SORT_NK_ITEM_CMP (ctx, from, p[j], w[i]);
      if (cmp >= 0)
	{
	  for (e = sort_nk_block_end (w, i, b - a); i < e;)
	    {
	      p[k++] = w[i++];
	    }
	}
      if (cmp <= 0)
	{
	  if (cmp == 0)
	    {
	      p[j] |= SORT_NK_ITEM_EQ;
	    }
	  for (e = sort_nk_block_end (p, j, c); j < e;)
	    {
	      p[k++] = p[j++];
	    }
	}
    }
  while (i < b - a)
    {
      p[k++] = w[i++];
    }
  p[a] &= ~SORT_NK_ITEM_EQ;
  p[a] |= SORT_NK_ITEM_START;
}

/*
 * sort_nk_merge_sort () - sort m items with the comparator, and mark each item whose keys equal those of the one before
 *   it (SORT_NK_ITEM_EQ; not the first), as sort_run_sort () does: the runs the items are in already (in order, or in
 *   reverse order) are found first, the items of equal keys in a row become one block there, and the runs are merged
 *   a pair at a time, a block compared once in a merge. Items in order cost m - 1 comparisons, and many equal keys
 *   few.
 *   from(in): see sort_nk_cmp_recs ()
 *   w(in): work area of m items
 */
static void
sort_nk_merge_sort (const SORT_NK_CTX * ctx, int from, UINT64 * p, UINT64 * w, long m)
{
  long i, j, h, a, b, c, x, y;
  int cmp, dir;
  UINT64 v;

  if (m <= 1)
    {
      return;
    }

  /* the runs: each item is compared with the first item of the last block */
  for (i = 0; i < m; i = j)
    {
      p[i] = (p[i] & ~SORT_NK_ITEM_EQ) | SORT_NK_ITEM_START;
      h = i;
      dir = 0;
      for (j = i + 1; j < m; j++)
	{
	  cmp = SORT_NK_ITEM_CMP (ctx, from, p[h], p[j]);
	  if (cmp == 0)
	    {
	      p[j] = (p[j] & ~SORT_NK_ITEM_START) | SORT_NK_ITEM_EQ;
	      continue;
	    }
	  if (dir == 0)
	    {
	      dir = (cmp < 0) ? 1 : -1;
	    }
	  else if ((cmp < 0) != (dir > 0))
	    {
	      break;
	    }
	  p[j] &= ~(SORT_NK_ITEM_START | SORT_NK_ITEM_EQ);
	  h = j;
	}
      if (dir < 0)
	{
	  /* a run in reverse order: its blocks reversed, each block kept with its first item first */
	  std::reverse (p + i, p + j);
	  for (x = i; x < j; x = y + 1)
	    {
	      for (y = x; p[y] & SORT_NK_ITEM_EQ; y++)
		{
		  ;
		}
	      std::reverse (p + x, p + y + 1);
	    }
	  p[i] |= SORT_NK_ITEM_START;
	  for (x = i + 1; x < j; x++)
	    {
	      p[x] &= ~SORT_NK_ITEM_START;
	    }
	}
    }

  /* merge the runs a pair at a time until one is left */
  for (;;)
    {
      bool merged = false;

      for (a = 0; a < m; a = c)
	{
	  for (b = a + 1; b < m && !(p[b] & SORT_NK_ITEM_START); b++)
	    {
	      ;
	    }
	  if (b >= m)
	    {
	      break;
	    }
	  for (c = b + 1; c < m && !(p[c] & SORT_NK_ITEM_START); c++)
	    {
	      ;
	    }
	  sort_nk_merge_runs (ctx, from, p, w, a, b, c);
	  merged = true;
	}
      if (!merged)
	{
	  break;
	}
    }

  for (i = 0; i < m; i++)
    {
      v = p[i] & ~SORT_NK_ITEM_START;
      p[i] = v;
    }
}

/*
 * sort_nk_cmp_range () - sort entries that have the same key prefix and length, and that only the comparator orders,
 *   and mark those whose keys equal the previous one's (not the first)
 */
static void
sort_nk_cmp_range (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long m)
{
  SORT_NK_ENT h = e[0], x;
  char *area = (char *) e;
  UINT64 *p = (UINT64 *) area;
  UINT64 v;
  long j;
  int from;

  /* item j takes bytes [8j, 8j + 8), of entry j / 2, read already */
  for (j = 0; j < m; j++)
    {
      x = e[j];
      v = SORT_NK_ITEM (&x);
      memcpy (area + j * sizeof (UINT64), &v, sizeof (UINT64));
    }
  /* a normalized key that ends here holds its keys whole: equal ones, so the comparator starts past them */
  from = (h.len != SORT_NK_LEN_LONGER && ctx->key_info->use_original
	  && ctx->cmp_fn == &qfile_compare_partial_sort_record) ? ctx->key_info->nk_nkeys : 0;
  if (h.len == SORT_NK_LEN_LONGER)
    {
      *ctx->n_cmp_only += m;
    }
  sort_nk_merge_sort (ctx, from, p, p + m, m);
  /* backwards: entry j takes items 2j and 2j + 1, not read any more */
  for (j = m - 1; j >= 0; j--)
    {
      memcpy (&v, area + j * sizeof (UINT64), sizeof (UINT64));
      x = h;
      x.idx = SORT_NK_ITEM_IDX (v);
      x.run = SORT_NK_ITEM_RUN (v);
      x.flags = (j > 0 && (v & SORT_NK_ITEM_EQ)) ? SORT_NK_EQ_PREV : 0;
      e[j] = x;
    }
}

/*
 * sort_nk_leaf () - order a group with whole comparisons, and mark the entries whose keys equal the previous one's
 *   A small group is sorted by insertion. A larger one is sorted in place with a heap sort on the key prefixes and
 *   lengths, and then each range of entries that only the comparator orders with a
 *   merge sort (sort_nk_cmp_range), so the comparator is called about as often as sort_run_sort () calls it.
 */
static void
sort_nk_leaf (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n)
{
  long i, t, r;
  SORT_NK_ENT x;

  if (n <= SORT_NK_INSERTION_MAX)
    {
      sort_nk_insertion (ctx, e, n);
      e[0].flags &= ~SORT_NK_EQ_PREV;
      for (i = 1; i < n; i++)
	{
	  if (sort_nk_cmp_key (ctx, &e[i - 1], &e[i]) == 0)
	    {
	      e[i].flags |= SORT_NK_EQ_PREV;
	    }
	  else
	    {
	      e[i].flags &= ~SORT_NK_EQ_PREV;
	    }
	}
      return;
    }

  /* (a group of one key prefix and length that only the comparator orders needs no heap sort) */
  for (i = 1; i < n && e[i].pfx == e[0].pfx && e[i].len == e[0].len; i++)
    {
      ;
    }
  if (i < n || !sort_nk_needs_cmp (ctx, &e[0], &e[1]))
    {
      for (i = n / 2 - 1; i >= 0; i--)
	{
	  sort_nk_sift_down (e, i, n);
	}
      for (i = n - 1; i > 0; i--)
	{
	  x = e[0];
	  e[0] = e[i];
	  e[i] = x;
	  sort_nk_sift_down (e, 0, i);
	}
    }

  /* each range of the same key prefix and length: it differs from the entry before it */
  for (i = 0; i < n; i = t)
    {
      for (t = i + 1; t < n && e[t].pfx == e[i].pfx && e[t].len == e[i].len; t++)
	{
	  ;
	}
      if (t - i > 1 && sort_nk_needs_cmp (ctx, &e[i], &e[i + 1]))
	{
	  if (t - i <= SORT_NK_INSERTION_MAX)
	    {
	      sort_nk_insertion (ctx, e + i, t - i);
	      for (r = i + 1; r < t; r++)
		{
		  if (sort_nk_cmp_key (ctx, &e[r - 1], &e[r]) == 0)
		    {
		      e[r].flags |= SORT_NK_EQ_PREV;
		    }
		  else
		    {
		      e[r].flags &= ~SORT_NK_EQ_PREV;
		    }
		}
	    }
	  else
	    {
	      sort_nk_cmp_range (ctx, e + i, t - i);
	    }
	}
      else
	{
	  /* the normalized keys tell: the same ones are equal keys (in descending slot order from the heap sort) */
	  for (r = i + 1; r < t; r++)
	    {
	      e[r].flags |= SORT_NK_EQ_PREV;
	    }
	}
      e[i].flags &= ~SORT_NK_EQ_PREV;
    }
}

/* the row of entry i in sort_nk_wide () */
#define SORT_NK_WIDE_ROW(w, i)  ((w)->rows + (size_t) (i) * SORT_NK_SPAN_MAX)

static void
sort_nk_wide_free (SORT_NK_WIDE * w)
{
  if (w->tmp != NULL)
    {
      db_private_free_and_init (w->thread_p, w->tmp);
    }
  w->rows = NULL;
  w->len = NULL;
  w->res = NULL;
  w->cap = NULL;
  w->perm = NULL;
  w->room = 0;
}

/* make the areas hold n entries (one allocation: tmp, len, perm, res, cap, rows) */
static int
sort_nk_wide_grow (SORT_NK_WIDE * w, long n)
{
  long room = MAX (n, MIN (2 * w->room, (long) SORT_NK_RADIX_MIN));
  size_t per = sizeof (SORT_NK_ENT) + sizeof (int) + sizeof (INT32) + sizeof (QFILE_SORT_NK_RESUME) + sizeof (UINT8)
    + SORT_NK_SPAN_MAX;
  char *area;

  sort_nk_wide_free (w);
  area = (char *) db_private_alloc (w->thread_p, room * per);
  if (area == NULL)
    {
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  w->tmp = (SORT_NK_ENT *) area;
  w->len = (int *) (w->tmp + room);
  w->perm = (INT32 *) (w->len + room);
  w->res = (QFILE_SORT_NK_RESUME *) (w->perm + room);
  w->cap = (UINT8 *) (w->res + room);
  w->rows = (unsigned char *) (w->cap + room);
  w->room = room;
  return NO_ERROR;
}

/*
 * sort_nk_wide_cmp () - compare the rows of entries a and b of sort_nk_wide () from byte from, both built to cap
 *   return: < 0 or > 0, or 0 when they are equal through cap
 *   ended(out): with 0, both normalized keys end there (they are equal); else both go on past cap
 */
static inline int
sort_nk_wide_cmp (const SORT_NK_WIDE * w, INT32 a, INT32 b, int from, int cap, bool * ended)
{
  int la = w->len[a], lb = w->len[b];
  int m = MIN (MIN (la, lb), cap), c;

  if (m > from)
    {
      c = memcmp (SORT_NK_WIDE_ROW (w, a) + from, SORT_NK_WIDE_ROW (w, b) + from, m - from);
      if (c != 0)
	{
	  return c;
	}
    }
  if (la <= cap || lb <= cap)
    {
      /* one ends first: it is a prefix of the other */
      if (la != lb)
	{
	  return (la < lb) ? -1 : 1;
	}
      *ended = true;
      return 0;
    }
  *ended = false;
  return 0;
}

/*
 * sort_nk_wide_less () - the order of two rows of sort_nk_wide (): their bytes from from to cap, then the later slot
 *   first, as sort_nk_cmp ()
 */
static inline bool
sort_nk_wide_less (const SORT_NK_WIDE * w, const SORT_NK_ENT * e, INT32 a, INT32 b, int from, int cap)
{
  bool eq_end;
  int c = sort_nk_wide_cmp (w, a, b, from, cap, &eq_end);

  return (c != 0) ? (c < 0) : (e[a].idx > e[b].idx);
}

/*
 * sort_nk_wide_sort () - sort n rows of sort_nk_wide () (sort_nk_wide_less ()) with a merge sort
 *   tmp(in): work area of n rows
 */
static void
sort_nk_wide_sort (const SORT_NK_WIDE * w, const SORT_NK_ENT * e, INT32 * p, INT32 * tmp, long n, int from, int cap)
{
  INT32 *src = p, *dst = tmp, *x;
  long i, j, k, a, b, c, run;
  INT32 v;

  /* runs of SORT_NK_INSERTION_MAX rows by insertion */
  for (a = 0; a < n; a += SORT_NK_INSERTION_MAX)
    {
      c = MIN (a + SORT_NK_INSERTION_MAX, n);
      for (i = a + 1; i < c; i++)
	{
	  v = p[i];
	  for (j = i; j > a && sort_nk_wide_less (w, e, v, p[j - 1], from, cap); j--)
	    {
	      p[j] = p[j - 1];
	    }
	  p[j] = v;
	}
    }

  /* then merged a pair at a time, from one area to the other */
  for (run = SORT_NK_INSERTION_MAX; run < n; run *= 2)
    {
      for (a = 0; a < n; a += 2 * run)
	{
	  b = MIN (a + run, n);
	  c = MIN (a + 2 * run, n);
	  i = a;
	  j = b;
	  k = a;
	  while (i < b && j < c)
	    {
	      dst[k++] = sort_nk_wide_less (w, e, src[j], src[i], from, cap) ? src[j++] : src[i++];
	    }
	  while (i < b)
	    {
	      dst[k++] = src[i++];
	    }
	  while (j < c)
	    {
	      dst[k++] = src[j++];
	    }
	}
      x = src;
      src = dst;
      dst = x;
    }
  if (src != p)
    {
      memcpy (p, src, n * sizeof (INT32));
    }
}

/*
 * sort_nk_wide_build () - build row r of sort_nk_wide () up to cap, on from where its build stopped (w->res[r])
 */
static inline int
sort_nk_wide_build (const SORT_NK_CTX * ctx, const SORT_NK_ENT * e, INT32 r, int cap)
{
  SORT_NK_WIDE *w = ctx->wide;

  w->len[r] = qfile_sort_rec_nk_from (ctx->key_info, ctx->base[e[r].idx], &w->res[r], NULL, SORT_NK_WIDE_ROW (w, r),
				      cap);
  if (w->len[r] < 0)
    {
      return ER_FAILED;
    }
  w->cap[r] = (UINT8) cap;
  return NO_ERROR;
}

/*
 * sort_nk_wide_order () - order the rows perm[lo, hi), equal before byte from and built to cap; the runs of them
 *   that are equal through cap and go on past it are built on up to the end of what a normalized key is read to, and
 *   ordered from cap on
 */
static int
sort_nk_wide_order (const SORT_NK_CTX * ctx, const SORT_NK_ENT * e, long lo, long hi, int from, int cap)
{
  SORT_NK_WIDE *w = ctx->wide;
  INT32 *perm = w->perm;
  long s, t, k;
  bool ended;
  int error;

  /* equal rows: the later slot first, as sort_nk_cmp () (w->tmp is not used until the rows are ordered) */
  sort_nk_wide_sort (w, e, perm + lo, (INT32 *) w->tmp, hi - lo, from, cap);
  if (cap >= SORT_NK_SPAN_MAX)
    {
      return NO_ERROR;
    }

  for (s = lo; s < hi; s = t)
    {
      for (t = s + 1; t < hi && sort_nk_wide_cmp (w, perm[s], perm[t], from, cap, &ended) == 0 && !ended; t++)
	{
	  ;
	}
      if (t - s < 2)
	{
	  continue;
	}

      for (k = s; k < t; k++)
	{
	  error = sort_nk_wide_build (ctx, e, perm[k], SORT_NK_SPAN_MAX);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
      error = sort_nk_wide_order (ctx, e, s, t, cap, SORT_NK_SPAN_MAX);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  return NO_ERROR;
}

/*
 * sort_nk_wide () - sort a group of fewer than SORT_NK_RADIX_MIN entries that has used up its key prefixes
 *   The normalized keys of its entries are built SORT_NK_WIDE_FIRST bytes past depth (and those still equal there and
 *   longer, on up to the end of what a normalized key is read to), and ordered with memcmp. A build goes on from where
 *   the normalized key built once (arena) stopped, or else from the key that depth falls in, and a later one from where
 *   the one before it stopped. The entries whose normalized keys are equal through what was built are then ordered
 *   with the comparator, or marked equal when their normalized keys end there and hold every key. So a group whose
 *   keys share a long prefix (URLs or paths after their first bytes, the categories of a GROUP BY result) is not built
 *   from the start of its key again for every 8 bytes.
 *   return: NO_ERROR, or an error
 *   depth(in): the byte the normalized keys of the group are equal before
 */
static SORT_NK_NOINLINE int
sort_nk_wide (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n, int depth)
{
  SORT_NK_WIDE *w = ctx->wide;
  QFILE_SORT_NK_RESUME at = SORT_NK_RESUME_START;
  int cap, k, error;
  long i, s, t;
  UINT64 cls;
  bool ended = false;

  assert (n > 1 && n < SORT_NK_RADIX_MIN && depth < QFILE_SORT_NK_MAX_SIZE);
  if (n > w->room)
    {
      error = sort_nk_wide_grow (w, n);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }
  cap = MIN (depth + SORT_NK_WIDE_FIRST, SORT_NK_SPAN_MAX);

  if (ctx->ares == NULL)
    {
      /* the key that depth falls in, from the whole key of the first entry (it starts at the same place in all) */
      int key_start[SORT_NK_SPAN_MAX + 1];
      int nstart = MIN (ctx->key_info->nk_nkeys, (int) (sizeof (key_start) / sizeof (key_start[0])));

      for (k = 0; k < nstart; k++)
	{
	  key_start[k] = INT_MAX;
	}
      w->res[0] = SORT_NK_RESUME_START;
      w->len[0] = qfile_sort_rec_nk_from (ctx->key_info, ctx->base[e[0].idx], &w->res[0], key_start,
					  SORT_NK_WIDE_ROW (w, 0), cap);
      if (w->len[0] < 0)
	{
	  return ER_FAILED;
	}
      w->cap[0] = (UINT8) cap;
      for (k = 0; k < nstart && key_start[k] <= depth; k++)
	{
	  at.key = k;
	  at.pos = key_start[k];
	}
    }

  /* each entry from where its build goes on, through cap */
  for (i = 0; i < n; i++)
    {
      w->perm[i] = (INT32) i;
      if (ctx->arena == NULL || (ctx->ares == NULL && ctx->alen[e[i].idx] == SORT_NK_LEN_LONGER))
	{
	  if (i == 0)
	    {
	      continue;
	    }
	  w->res[i] = at;
	}
      else
	{
	  const unsigned char *row = SORT_NK_ARENA_ROW (ctx, e[i].idx);
	  int alen = ctx->alen[e[i].idx];

	  if (alen != SORT_NK_LEN_LONGER)
	    {
	      /* the whole normalized key was built once */
	      assert (alen < cap);
	      if (alen > depth)
		{
		  memcpy (SORT_NK_WIDE_ROW (w, i) + depth, row + depth, alen - depth);
		}
	      w->len[i] = alen;
	      w->cap[i] = (UINT8) cap;
	      w->res[i] = SORT_NK_RESUME_START;
	      continue;
	    }
	  w->res[i] = ctx->ares[e[i].idx];
	  if (w->res[i].pos > depth)
	    {
	      memcpy (SORT_NK_WIDE_ROW (w, i) + depth, row + depth, w->res[i].pos - depth);
	    }
	}
      error = sort_nk_wide_build (ctx, e, (INT32) i, cap);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  /* a sample of three: when they are equal through cap and go on, the group shares more than that (a long common
   * prefix), and all are built on 8 past where the sample, built through the end, differs first */
  if (cap < SORT_NK_SPAN_MAX
      && sort_nk_wide_cmp (w, 0, (INT32) (n / 2), depth, cap, &ended) == 0 && !ended
      && sort_nk_wide_cmp (w, 0, (INT32) (n - 1), depth, cap, &ended) == 0 && !ended)
    {
      long smp[3] = { 0, n / 2, n - 1 };
      int lcp = SORT_NK_SPAN_MAX, j, end, next;

      for (j = 0; j < 3; j++)
	{
	  if (j > 0 && smp[j] == smp[j - 1])
	    {
	      continue;
	    }
	  error = sort_nk_wide_build (ctx, e, (INT32) smp[j], SORT_NK_SPAN_MAX);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	}
      for (j = 1; j < 3; j++)
	{
	  end = MIN (MIN (w->len[0], w->len[smp[j]]), lcp);
	  for (k = cap; k < end && SORT_NK_WIDE_ROW (w, 0)[k] == SORT_NK_WIDE_ROW (w, smp[j])[k]; k++)
	    {
	      ;
	    }
	  lcp = MIN (lcp, k);
	}
      next = MIN (lcp + SORT_NK_PFX_SIZE, SORT_NK_SPAN_MAX);
      for (i = 0; i < n; i++)
	{
	  if (w->cap[i] < next && w->len[i] > w->cap[i])
	    {
	      error = sort_nk_wide_build (ctx, e, (INT32) i, next);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	    }
	  else
	    {
	      /* (the sample was built further: its bytes through next are those built for all) */
	      w->cap[i] = (UINT8) next;
	    }
	}
      cap = next;
    }

  error = sort_nk_wide_order (ctx, e, 0, n, depth, cap);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* the entries in the order of their rows; the rows equal through what was built of them share a class (in pfx) */
  cls = 0;
  for (i = 0; i < n; i++)
    {
      INT32 r = w->perm[i];

      if (i > 0)
	{
	  INT32 q = w->perm[i - 1];

	  if (w->cap[q] != w->cap[r] || sort_nk_wide_cmp (w, q, r, depth, w->cap[r], &ended) != 0)
	    {
	      cls++;
	    }
	}
#if !defined(NDEBUG)
      {
	unsigned char whole[SORT_NK_SPAN_MAX];
	int whole_len = qfile_sort_rec_nk (ctx->key_info, ctx->base[e[r].idx], 0, 0, NULL, whole, w->cap[r]);

	/* the bytes from depth are those of the whole key (a length past cap tells only that it goes on) */
	assert ((whole_len <= w->cap[r]) ? (whole_len == w->len[r]) : (w->len[r] > w->cap[r]));
	assert (MIN (whole_len, (int) w->cap[r]) <= depth
		|| memcmp (whole + depth, SORT_NK_WIDE_ROW (w, r) + depth,
			   MIN (whole_len, (int) w->cap[r]) - depth) == 0);
      }
#endif
      w->tmp[i] = e[r];
      w->tmp[i].pfx = cls;
      w->tmp[i].win = (UINT8) depth;
      w->tmp[i].len = (UINT8) ((w->len[r] <= w->cap[r]) ? w->len[r] : SORT_NK_LEN_LONGER);
      w->tmp[i].flags = 0;
    }
  memcpy (e, w->tmp, n * sizeof (SORT_NK_ENT));

  /* each class: equal normalized keys that hold every key are equal keys, the others need the comparator */
  for (s = 0; s < n; s = t)
    {
      for (t = s + 1; t < n && e[t].pfx == e[s].pfx; t++)
	{
	  ;
	}
      if (t - s < 2)
	{
	  continue;
	}
      if (e[s].len != SORT_NK_LEN_LONGER && ctx->complete)
	{
	  for (i = s + 1; i < t; i++)
	    {
	      e[i].flags = SORT_NK_EQ_PREV;
	    }
	}
      else
	{
	  sort_nk_cmp_range (ctx, e + s, t - s);
	  e[s].flags &= ~SORT_NK_EQ_PREV;
	}
    }
  return NO_ERROR;
}

/*
 * sort_nk_distribute () - distribute a group in place on its next byte that not all of its entries share
 *   return: false when the group shares every byte of its key prefixes from depth (depth is then past them)
 *   depth(in/out): the byte the group starts at; out: the byte it is distributed on
 */
static SORT_NK_NOINLINE bool
sort_nk_distribute (SORT_NK_ENT * e, long n, int *depth)
{
  long count[SORT_NK_BUCKETS], next[SORT_NK_BUCKETS], end[SORT_NK_BUCKETS];
  int win = e[0].win, d = *depth, skip, min_len = SORT_NK_LEN_LONGER, b, nb;
  UINT64 diff = 0, rest;
  long i, off;
  SORT_NK_ENT x;

  /* the bytes from d every entry shares, up to the shortest normalized key (an entry that ends sorts first) */
  for (i = 0; i < n; i++)
    {
      diff |= e[i].pfx ^ e[0].pfx;
      min_len = MIN (min_len, (int) e[i].len);
    }
  rest = diff << (8 * (d - win));
  skip = (rest == 0) ? (win + SORT_NK_PFX_SIZE - d) : (__builtin_clzll (rest) / 8);
  if (min_len < d + skip)
    {
      skip = MAX (min_len - d, 0);
    }
  d += skip;
  *depth = d;
  if (d >= win + SORT_NK_PFX_SIZE)
    {
      return false;
    }

  memset (count, 0, sizeof (count));
  for (i = 0; i < n; i++)
    {
      count[SORT_NK_BUCKET (&e[i], d)]++;
    }
  for (off = 0, b = 0; b < SORT_NK_BUCKETS; b++)
    {
      next[b] = off;
      off += count[b];
      end[b] = off;
    }

  /* each entry to its bucket: the one at the next free place of a bucket goes on to its own bucket */
  for (b = 0; b < SORT_NK_BUCKETS; b++)
    {
      while (next[b] < end[b])
	{
	  x = e[next[b]];
	  nb = SORT_NK_BUCKET (&x, d);
	  while (nb != b)
	    {
	      SORT_NK_ENT y = e[next[nb]];

	      e[next[nb]++] = x;
	      x = y;
	      nb = SORT_NK_BUCKET (&x, d);
	    }
	  e[next[b]++] = x;
	}
    }
  return true;
}

static int sort_nk_sort (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n, int depth, int span);

/*
 * sort_nk_bucket () - sort bucket b of a group distributed on the byte at depth
 */
static int
sort_nk_bucket (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n, int b, int depth)
{
  if (n <= 0)
    {
      return NO_ERROR;
    }
  if (b == 0)
    {
      /* the normalized keys end at depth: equal */
      sort_nk_leaf (ctx, e, n);
      return NO_ERROR;
    }
  return sort_nk_sort (ctx, e, n, depth + 1, 0);
}

/*
 * sort_nk_sort () - sort a group: entries whose key prefixes start at the same byte and whose normalized keys are
 *   equal before depth
 *   span(in): 0, or how far sort_nk_reload () builds the next key prefixes (the entries shared all the bytes of theirs)
 */
static int
sort_nk_sort (const SORT_NK_CTX * ctx, SORT_NK_ENT * e, long n, int depth, int span)
{
  int error;
  bool matched;

  while (n > 1)
    {
      int win = e[0].win;

      if (n <= SORT_NK_INSERTION_MAX)
	{
	  sort_nk_leaf (ctx, e, n);
	  return NO_ERROR;
	}

      if (depth >= win + SORT_NK_PFX_SIZE)
	{
	  /* the key prefixes are used up: the next 8 bytes, up to the most a normalized key is read */
	  if (depth >= QFILE_SORT_NK_MAX_SIZE)
	    {
	      sort_nk_leaf (ctx, e, n);
	      return NO_ERROR;
	    }
	  if (SORT_NK_ARENA_COVERS (ctx, depth))
	    {
	      /* the bytes were built once: taken from there, from the first one where the entries differ */
	      error = sort_nk_arena_reload (ctx, e, n, &depth);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	      span = 0;
	      continue;
	    }
	  if (n < SORT_NK_RADIX_MIN)
	    {
	      /* a smaller group: its normalized keys built once, far enough */
	      return sort_nk_wide (ctx, e, n, depth);
	    }
	  if (span == 0)
	    {
	      /* a larger one: a sample tells how far its entries share their bytes (see below) */
	      bool equal_end;

	      error = sort_nk_probe (ctx, e, n, depth, &span, &equal_end);
	      if (error != NO_ERROR)
		{
		  return error;
		}
	      if (equal_end)
		{
		  sort_nk_leaf (ctx, e, n);
		  return NO_ERROR;
		}
	    }
	  int from = depth;

	  error = sort_nk_reload (ctx, e, n, &depth, span, &matched);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }
	  if (matched && span > SORT_NK_PFX_SIZE && from + span >= SORT_NK_SPAN_MAX)
	    {
	      /* equal through the end of what a normalized key is read to */
	      sort_nk_leaf (ctx, e, n);
	      return NO_ERROR;
	    }
	  /* the entries matched through all that was built: a long common prefix, built farther the next time */
	  span = matched ? SORT_NK_SPAN_NEXT (span) : 0;
	  continue;
	}

      if (n >= SORT_NK_RADIX_MIN)
	{
	  long s, t, big_s = 0, big_n = 0;
	  int big_b = 0, b;

	  if (!sort_nk_distribute (e, n, &depth))
	    {
	      /* every byte of the key prefixes is shared: a sample tells how far, or that they are equal through the
	       * end of what a normalized key is read to (keys with a long common prefix are not built again and again) */
	      if (span == 0 && depth < QFILE_SORT_NK_MAX_SIZE && !SORT_NK_ARENA_COVERS (ctx, depth))
		{
		  bool equal_end;

		  error = sort_nk_probe (ctx, e, n, depth, &span, &equal_end);
		  if (error != NO_ERROR)
		    {
		      return error;
		    }
		  if (equal_end)
		    {
		      sort_nk_leaf (ctx, e, n);
		      return NO_ERROR;
		    }
		  continue;
		}
	      span = SORT_NK_SPAN_NEXT (span);
	      continue;
	    }

	  /* every bucket but the largest one now (it holds at most half of the group, so the recursion stays shallow),
	   * then the largest one in this loop */
	  for (s = 0; s < n; s = t)
	    {
	      b = SORT_NK_BUCKET (&e[s], depth);
	      for (t = s + 1; t < n && SORT_NK_BUCKET (&e[t], depth) == b; t++)
		{
		  ;
		}
	      if (t - s > big_n)
		{
		  /* the one that was the largest so far */
		  error = sort_nk_bucket (ctx, e + big_s, big_n, big_b, depth);
		  if (error != NO_ERROR)
		    {
		      return error;
		    }
		  big_s = s;
		  big_n = t - s;
		  big_b = b;
		}
	      else
		{
		  error = sort_nk_bucket (ctx, e + s, t - s, b, depth);
		  if (error != NO_ERROR)
		    {
		      return error;
		    }
		}
	    }
	  if (big_b == 0)
	    {
	      sort_nk_leaf (ctx, e + big_s, big_n);
	      return NO_ERROR;
	    }
	  e += big_s;
	  n = big_n;
	  depth++;
	  span = 0;
	  continue;
	}

      /* split in three on the key prefix; the entries with the pivot's prefix that end in it are ordered as a leaf,
       * the others with it go on past it; the largest of the parts in this loop, the others by recursion */
      {
	long i, lt, gt, k, part_s[3], part_n[3], big;
	int part_d[3], p;
	UINT64 p0, p1, p2, pivot;
	SORT_NK_ENT x;

	p0 = e[0].pfx;
	p1 = e[n / 2].pfx;
	p2 = e[n - 1].pfx;
	pivot = (p0 < p1) ? ((p1 < p2) ? p1 : (p0 < p2) ? p2 : p0) : ((p0 < p2) ? p0 : (p1 < p2) ? p2 : p1);

	lt = 0;
	i = 0;
	gt = n;
	while (i < gt)
	  {
	    if (e[i].pfx < pivot)
	      {
		x = e[lt];
		e[lt] = e[i];
		e[i] = x;
		lt++;
		i++;
	      }
	    else if (e[i].pfx > pivot)
	      {
		gt--;
		x = e[gt];
		e[gt] = e[i];
		e[i] = x;
	      }
	    else
	      {
		i++;
	      }
	  }

	/* the equal part: those that end in the prefix first */
	for (k = lt, i = lt; i < gt; i++)
	  {
	    if (e[i].len != SORT_NK_LEN_LONGER)
	      {
		x = e[k];
		e[k] = e[i];
		e[i] = x;
		k++;
	      }
	  }
	if (k - lt > 1)
	  {
	    sort_nk_leaf (ctx, e + lt, k - lt);
	  }
	else if (k - lt == 1)
	  {
	    e[lt].flags &= ~SORT_NK_EQ_PREV;
	  }

	part_s[0] = 0;
	part_n[0] = lt;
	part_d[0] = depth;
	part_s[1] = k;
	part_n[1] = gt - k;
	part_d[1] = win + SORT_NK_PFX_SIZE;
	part_s[2] = gt;
	part_n[2] = n - gt;
	part_d[2] = depth;

	big = 0;
	for (p = 1; p < 3; p++)
	  {
	    if (part_n[p] > part_n[big])
	      {
		big = p;
	      }
	  }
	for (p = 0; p < 3; p++)
	  {
	    if (p == big)
	      {
		continue;
	      }
	    if (part_n[p] == 1)
	      {
		e[part_s[p]].flags &= ~SORT_NK_EQ_PREV;
	      }
	    else if (part_n[p] > 1)
	      {
		error = sort_nk_sort (ctx, e + part_s[p], part_n[p], part_d[p], 0);
		if (error != NO_ERROR)
		  {
		    return error;
		  }
	      }
	  }
	if (part_n[big] == 1)
	  {
	    e[part_s[big]].flags &= ~SORT_NK_EQ_PREV;
	  }
	e += part_s[big];
	n = part_n[big];
	depth = part_d[big];
	span = 0;
      }
    }

  if (n == 1)
    {
      e[0].flags &= ~SORT_NK_EQ_PREV;
    }
  return NO_ERROR;
}

/* records sort_nk_survey () builds whole normalized keys for */
#define SORT_NK_SURVEY          64
/* bytes past those that tell the sample apart that the normalized keys of a run are built once to */
#define SORT_NK_ARENA_SLACK     2

/*
 * sort_nk_survey () - tell from a sample of the records of a run whether their normalized keys can order them at all
 *   return: NO_ERROR, or ER_FAILED
 *   useless(out): the normalized keys of nine in ten neighbours of the sample in key order are equal as far as they
 *                 are read, and the comparator is still to order them (a common prefix longer than that, or keys after
 *                 those the normalized key holds that most records differ in): building them for the run would only
 *                 cost, so the run sorts with the comparator alone
 *   need(out): how many bytes of their normalized keys tell nine in ten of those neighbours apart (or equal, when
 *              the normalized key holds every key)
 */
static int
sort_nk_survey (THREAD_ENTRY * thread_p, const SORT_NK_CTX * ctx, long n, bool * useless, int *need)
{
  unsigned char *rows;
  int len[SORT_NK_SURVEY], order[SORT_NK_SURVEY], at[SORT_NK_SURVEY];
  int s, i, k, cant = 0, n_at = 0;

  *useless = false;
  *need = 0;
  s = (int) MIN (n, (long) SORT_NK_SURVEY);
  if (s < SORT_NK_SURVEY)
    {
      return NO_ERROR;
    }
  rows = (unsigned char *) db_private_alloc (thread_p, (size_t) s * SORT_NK_SPAN_MAX);
  if (rows == NULL)
    {
      return ER_FAILED;
    }
  for (i = 0; i < s; i++)
    {
      len[i] = qfile_sort_rec_nk (ctx->key_info, ctx->base[(long) i * (n / s)], 0, 0, NULL,
				  rows + (size_t) i * SORT_NK_SPAN_MAX, SORT_NK_SPAN_MAX);
      if (len[i] < 0)
	{
	  db_private_free_and_init (thread_p, rows);
	  return ER_FAILED;
	}
      order[i] = i;
    }
  for (i = 0; i < s; i++)
    {
      len[i] = MIN (len[i], SORT_NK_SPAN_MAX);
    }
  /* the sample in the order of its normalized keys, by insertion */
  for (i = 1; i < s; i++)
    {
      int v = order[i], j, c;

      for (j = i; j > 0; j--)
	{
	  c = memcmp (rows + (size_t) v * SORT_NK_SPAN_MAX, rows + (size_t) order[j - 1] * SORT_NK_SPAN_MAX,
		      MIN (len[v], len[order[j - 1]]));
	  if (c > 0 || (c == 0 && len[v] >= len[order[j - 1]]))
	    {
	      break;
	    }
	  order[j] = order[j - 1];
	}
      order[j] = v;
    }
  for (i = 1; i < s; i++)
    {
      int a = order[i - 1], b = order[i];

      /* equal as far as read, and the comparator to order them: read to the end, or keys left out */
      const unsigned char *ra = rows + a * (size_t) SORT_NK_SPAN_MAX;
      const unsigned char *rb = rows + b * (size_t) SORT_NK_SPAN_MAX;

      for (k = 0; k < MIN (len[a], len[b]) && ra[k] == rb[k]; k++)
	{
	  ;
	}
      if (k < MIN (len[a], len[b]) || len[a] != len[b])
	{
	  /* told apart at byte k */
	  at[n_at++] = k + 1;
	}
      else if (len[a] >= SORT_NK_SPAN_MAX || !ctx->complete)
	{
	  /* equal as far as read, and the comparator to order them: read to the end, or keys left out */
	  cant++;
	}
      else
	{
	  /* equal keys, told by their whole normalized keys */
	  at[n_at++] = len[a];
	}
    }
  db_private_free_and_init (thread_p, rows);
  *useless = (cant * 10 >= (s - 1) * 9);
  if (n_at > 0)
    {
      std::sort (at, at + n_at);
      *need = at[(n_at * 9 + 9) / 10 - 1];
    }
  return NO_ERROR;
}

/*
 * sort_nk_runs_collapse () - keep the first entry of each run of entries marked SORT_NK_EQ_PREV in a row, in slot
 *   order at the front, with the number of records of the run (at most SORT_NK_RUN_MAX, a longer run is split)
 *   return: the number of entries kept
 *   e(in/out): the entries in slot order (e[i].idx == i), SORT_NK_EQ_PREV marking the equal neighbours
 */
static long
sort_nk_runs_collapse (SORT_NK_ENT * e, long n)
{
  long i, k = 0;

  for (i = 0; i < n; i++)
    {
      if ((e[i].flags & SORT_NK_EQ_PREV) && k > 0 && e[k - 1].run < SORT_NK_RUN_MAX)
	{
	  assert (e[k - 1].idx + e[k - 1].run == e[i].idx);
	  e[k - 1].run++;
	  continue;
	}
      e[k] = e[i];
      e[k].flags = 0;
      e[k].run = 1;
      k++;
    }
  return k;
}

/*
 * sort_nk_runs_expand () - put back the records of each sorted run entry: the later slot first, the first of them in
 *   the run entry's place in the order (with its SORT_NK_EQ_PREV), the others marked equal to the one before
 *   e(in/out): k sorted run entries at the front; out: n entries
 */
static void
sort_nk_runs_expand (SORT_NK_ENT * e, long k, long n)
{
  long j, w = n;
  int r;
  SORT_NK_ENT h;

  /* backwards: the records of entry j go to [w - run, w), and w - run >= j, so no entry is written over before it is
   * read */
  for (j = k - 1; j >= 0; j--)
    {
      h = e[j];
      for (r = 0; r < h.run; r++)
	{
	  w--;
	  e[w] = h;
	  e[w].idx = h.idx + r;
	  e[w].flags = (r == h.run - 1) ? h.flags : (UINT8) (h.flags | SORT_NK_EQ_PREV);
	  e[w].run = 1;
	}
    }
  assert (w == 0);
}

/*
 * sort_nk_run_sort () - sort_run_sort () of the records of a list sort with a normalized key
 *   return: pointer to the sorted slots (the last *srun_limit slots of base), or NULL on error
 *   base(in/out): the slots; the last sort_numrecs of them are sorted already
 *   limit(in): number of slots
 *   otherbase(in): an area of limit slots, followed by SORT_NK_RESERVED_SLOTS slots per record (sort_inphase_sort)
 *   srun_limit(out): number of slots in the result
 */
static char **
sort_nk_run_sort (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORTKEY_INFO * key_info_p, char **base,
		  long limit, char **otherbase, long *srun_limit, bool * declined)
{
  SORT_NK_CTX ctx;
  SORT_NK_WIDE wide;
  SORT_NK_ENT *ents;
  long n = limit, i, s, t, m, k, n_cmp = 0, n_cmp_eq = 0, first, n_cmp_only = 0, n_eq = 0;
  bool asc = true, desc = true, reversed_groups, codes_on = false;
  char *head, *tail;
  int c, error, acap;
  SORT_NK_ENT prev_rep = { 0, 0, 0, 0, 0, 0 };

  ents = (SORT_NK_ENT *) otherbase;
  assert ((char *) (ents + n) <= (char *) base);
  ctx.key_info = key_info_p;
  ctx.base = base;
  ctx.cmp_fn = sort_param->cmp_fn;
  ctx.cmp_arg = sort_param->cmp_arg;
  ctx.complete = (key_info_p->nk_nkeys == key_info_p->nkeys);
  wide.thread_p = thread_p;
  wide.rows = NULL;
  wide.len = NULL;
  wide.res = NULL;
  wide.cap = NULL;
  wide.perm = NULL;
  wide.tmp = NULL;
  wide.room = 0;
  ctx.wide = &wide;
  ctx.n_cmp_only = &n_cmp_only;
  ctx.arena = NULL;
  ctx.alen = NULL;
  ctx.ares = NULL;
  ctx.acap = 0;

  for (i = 0; i < n; i++)
    {
      ents[i].idx = (INT32) i;
      ents[i].flags = 0;
      ents[i].run = 1;
    }

  /* input in order (or in reverse order) is told by the comparator alone, as sort_run_find () tells it: the key
   * prefixes are built only from the first neighbours out of order */
  for (first = 1; first < n; first++)
    {
      c = (*ctx.cmp_fn) (&base[first - 1], &base[first], ctx.cmp_arg);
      if (c > 0)
	{
	  asc = false;
	}
      else if (c < 0)
	{
	  desc = false;
	}
      else
	{
	  ents[first].flags = SORT_NK_EQ_PREV;
	  n_eq++;
	}
      if (!asc && !desc)
	{
	  break;
	}
    }
  if (first >= n)
    {
      if (n_eq == 0)
	{
	  /* every key differs from the one before it: the slots are the run as they are (or reversed), as
	   * sort_run_find () finds it */
	  if (desc)
	    {
	      std::reverse (base, base + n);
	    }
	  *srun_limit = n;
	  return base;
	}
      goto in_order;
    }

  /* a run its normalized keys cannot order sorts with the comparator, and so do the runs after it */
  *declined = false;
  if (n >= SORT_NK_RADIX_MIN)
    {
      bool useless;
      int need;
      size_t size;
      long nres;

      if (sort_nk_survey (thread_p, &ctx, n, &useless, &need) != NO_ERROR)
	{
	  goto fail;
	}
      if (useless)
	{
	  sort_param->nk_off = true;
	  *declined = true;
	  return NULL;
	}
      /* keys that a run of this size tells apart past their first 8 bytes: built once that far, within the size of the
       * sort buffer */
      for (acap = need + SORT_NK_ARENA_SLACK, k = n / SORT_NK_SURVEY; k >= 16; k /= 16)
	{
	  /* a run of more records than the sample has closer neighbours, which share more bytes: about one more byte
	   * for every 16 times as many (keys of text) */
	  acap++;
	}
      acap = MIN (acap, SORT_NK_SPAN_MAX);
      size = DB_ALIGN ((size_t) n * (acap + 1), MAX_ALIGNMENT);
      for (k = 0, nres = 0; k < key_info_p->nk_nkeys; k++)
	{
	  if (key_info_p->key[k].nk_coll != NULL)
	    {
	      nres = n;
	    }
	}
      if (acap > SORT_NK_PFX_SIZE
	  && (INT64) (size + nres * sizeof (QFILE_SORT_NK_RESUME)) <= (INT64) sort_param->tot_buffers * DB_PAGESIZE)
	{
	  /* the rows, then alen, then ares */
	  ctx.arena = (unsigned char *) db_private_alloc (thread_p, size + nres * sizeof (QFILE_SORT_NK_RESUME));
	  if (ctx.arena == NULL)
	    {
	      goto fail;
	    }
	  ctx.alen = ctx.arena + n * (size_t) acap;
	  ctx.ares = (nres > 0) ? (QFILE_SORT_NK_RESUME *) (ctx.arena + size) : NULL;
	  ctx.acap = acap;
	}
    }

  for (i = first + 1; i < n; i++)
    {
      if (qfile_sort_rec_same_keys (key_info_p, base[i - 1], base[i]))
	{
	  assert ((*ctx.cmp_fn) (&base[i - 1], &base[i], ctx.cmp_arg) == 0);
	  ents[i].flags = SORT_NK_EQ_PREV;
	}
    }
  if (ctx.arena != NULL && sort_nk_arena_fill (&ctx, ents, n) != NO_ERROR)
    {
      goto fail;
    }
  if (sort_nk_load (&ctx, ents, n, 0, true) != NO_ERROR)
    {
      goto fail;
    }

  /* the records whose keys equal those of the record before them; for the neighbours whose key prefixes cannot tell
   * them apart, the comparator is called only while it finds equal keys often enough to pay for itself */
  for (i = first + 1; i < n; i++)
    {
      bool by_cmp;

      if (ents[i].flags & SORT_NK_EQ_PREV)
	{
	  continue;
	}
      by_cmp = sort_nk_needs_cmp (&ctx, &ents[i - 1], &ents[i]);

      if (by_cmp)
	{
	  if (n_cmp >= SORT_NK_PROBE_MIN && n_cmp_eq * 4 < n_cmp)
	    {
	      continue;
	    }
	  n_cmp++;
	}
      if (sort_nk_cmp_key (&ctx, &ents[i - 1], &ents[i]) == 0)
	{
	  ents[i].flags |= SORT_NK_EQ_PREV;
	  n_cmp_eq += (by_cmp ? 1 : 0);
	}
    }

in_order:
  reversed_groups = false;
  if (asc)
    {
      /* equal keys are in ascending slot order */
      reversed_groups = true;
    }
  else if (desc)
    {
      /* reversed: ascending keys, equal keys in descending slot order; the entry that was before one is after it */
      std::reverse (ents, ents + n);
      for (i = n - 1; i > 0; i--)
	{
	  ents[i].flags = ents[i - 1].flags;
	}
      ents[0].flags = 0;
    }
  else
    {
      /* sort the first record of each run of equal keys in a row, then put the others back after it */
      k = sort_nk_runs_collapse (ents, n);
      error = sort_nk_sort (&ctx, ents, k, 0, 0);
      sort_nk_wide_free (&wide);
      if (error != NO_ERROR)
	{
	  goto fail;
	}
      if (k >= SORT_NK_RADIX_MIN && n_cmp_only * 10 >= k * 9)
	{
	  /* the normalized keys were equal as far as they are read (a common prefix longer than that, for one) and only
	   * cost: the later runs of the sort sort without them, as before */
	  sort_param->nk_off = true;
	}
      sort_nk_runs_expand (ents, k, n);
      if (sort_param->ovc_on && sort_param->ovc_want)
	{
	  /* the code of each slot against the one before it, for sort_run_flush () */
	  if (sort_param->ovc_cap < n)
	    {
	      UINT64 *codes = (UINT64 *) realloc (sort_param->ovc_codes, n * sizeof (UINT64));

	      if (codes != NULL)
		{
		  sort_param->ovc_codes = codes;
		  sort_param->ovc_cap = n;
		}
	    }
	  codes_on = (sort_param->ovc_cap >= n);
	}
    }

  /* one slot per key: the records of equal keys chained from the last slot back; the slots are written over the
   * entries already read (slot m of otherbase is in entry m / 2, and m <= s) */
  m = 0;
  for (s = 0; s < n; s = t)
    {
      for (t = s + 1; t < n && (ents[t].flags & SORT_NK_EQ_PREV); t++)
	{
	  ;
	}

      if (codes_on)
	{
	  /* the entries of a group have equal keys, so equal normalized keys; entry m / 2 is written over below */
	  sort_param->ovc_codes[m] = (m == 0) ? sort_nk_ovc (&ctx, NULL, &ents[s]) | SORT_OVC_FIRST
	    : sort_nk_ovc (&ctx, &prev_rep, &ents[s]);
	  prev_rep = ents[s];
	}
      head = base[ents[reversed_groups ? t - 1 : s].idx];
      if (sort_param->option == SORT_DUP && t - s > 1)
	{
	  for (tail = head; ((SORT_REC *) tail)->next != NULL; tail = (char *) ((SORT_REC *) tail)->next)
	    {
	      ;
	    }
	  for (i = 1; i < t - s; i++)
	    {
	      char *rec = base[ents[reversed_groups ? t - 1 - i : s + i].idx];

	      ((SORT_REC *) tail)->next = (SORT_REC *) rec;
	      for (tail = rec; ((SORT_REC *) tail)->next != NULL; tail = (char *) ((SORT_REC *) tail)->next)
		{
		  ;
		}
	    }
	}
      otherbase[m++] = head;
    }

  memcpy (base + (n - m), otherbase, m * sizeof (char *));
  *srun_limit = m;
  if (codes_on)
    {
      sort_param->ovc_n = m;
    }
  if (ctx.arena != NULL)
    {
      db_private_free_and_init (thread_p, ctx.arena);
    }
  return base + (n - m);

fail:
  sort_nk_wide_free (&wide);
  if (ctx.arena != NULL)
    {
      db_private_free_and_init (thread_p, ctx.arena);
    }
  return NULL;
}

/*
 * sort_run_sort () - An implementation of a run-sort algorithm
 *   return: pointer to the sorted area
 *   thread_p(in):
 *   sort_param(in): sort parameters
 *   base(in): pointer to the element at the base of the table
 *   limit(in): numrecs of before current sort
 *   sort_numrecs(in): numrecs of after privious sort
 *   otherbase(in): pointer to alternate area suffecient to store base-limit
 *   srun_limit(in): numrecs of after current sort
 *
 * Note: This sorts files by successive merging of runs.
 *
 *       This has the advantage of being liner on sorted or reversed data,
 *       and being order N log base k N, where k is the average length of a
 *       run. Note that k must be at least 2, so the worst case is N log2 N.
 *
 *       Overall, since long runs are common, this beats the pants off
 *       quick-sort.
 *
 *       This could be sped up a bit by looking for N runs, and sorting these
 *       into lists of concatennatable runs.
 */
static char **
sort_run_sort (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, char **base, long limit, long sort_numrecs,
	       char **otherbase, long *srun_limit)
{
  SORT_CMP_FUNC *compare;
  void *comp_arg;
  SORT_DUP_OPTION option;
  char **src, **dest, **result;
  SORT_STACK sr_stack, *st_p;
  long src_top = 0;
  int cnt;

  assert_release (limit == *srun_limit);

  /* exclude already sorted items */
  limit -= sort_numrecs;
  /* the codes of the slots are given only by the normalized key sort below, for the run it sorts */
  sort_param->ovc_n = -1;

  if (limit == 0 || (limit == 1 && sort_numrecs == 0))
    {
      return base;
    }

  /* records with a normalized key sort on it (CBRD-28358), in the slots sort_inphase_sort () set aside for it; the
   * already sorted slots are sorted with the others */
  {
    SORTKEY_INFO *nk_key_info = qfile_sort_nk_key_info (sort_param->cmp_fn, sort_param->cmp_arg);

    if (nk_key_info != NULL && !sort_param->nk_off)
      {
	bool declined = false;

	result =
	  sort_nk_run_sort (thread_p, sort_param, nk_key_info, base, limit + sort_numrecs, otherbase, srun_limit,
			    &declined);
	if (!declined)
	  {
#if !defined(NDEBUG)
	    /* sort_validate () checks nothing (it returns at once): the slots are in strictly ascending key order, the
	     * records of equal keys chained in one slot */
	    if (result != NULL && nk_key_info->error == NO_ERROR)
	      {
		long i;

		/* (a comparator that fails, as the interpolation key of MEDIAN, sets key_info->error and returns 0; the
		 * caller reports the error) */
		for (i = 1; i < *srun_limit; i++)
		  {
		    assert ((*sort_param->cmp_fn) (&result[i - 1], &result[i], sort_param->cmp_arg) < 0);
		  }
	      }
#endif
	    return result;
	  }
	/* (the run sorts with the comparator) */
      }
  }

  /* init */
  compare = sort_param->cmp_fn;
  comp_arg = sort_param->cmp_arg;
  option = sort_param->option;

  src = base;
  dest = otherbase;
  result = NULL;

  st_p = &sr_stack;
  st_p->top = -1;

  cnt = (int) (log10 (ceil ((double) limit / 2.0)) / log10 (2.0)) + 2;
  if (sort_numrecs)
    {
      /* reserve space for already found srun */
      cnt += 1;
    }

  st_p->srun = (SRUN *) db_private_alloc (NULL, cnt * sizeof (SRUN));
  if (st_p->srun == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, cnt * sizeof (SRUN));
      return NULL;
    }

  do
    {
      sort_run_find (src, &src_top, st_p, limit, compare, comp_arg, option);
      if (src_top < limit)
	{
	  sort_run_find (src, &src_top, st_p, limit, compare, comp_arg, option);
	}

      while ((st_p->top >= 1)	/* may need to merge */
	     && ((src_top >= limit)	/* case 1: final merge stage */
		 || ((src_top < limit)	/* case 2: non-final merge stage */
		     && (st_p->srun[st_p->top - 1].tree_depth == st_p->srun[st_p->top].tree_depth))))
	{
	  sort_run_merge (dest, src, st_p, compare, comp_arg, option);
	}
    }
  while (src_top < limit);

  if (sort_numrecs > 0)
    {
      /* finally, merge with already found srun */
      SRUN *srun_p;

      srun_p = &(st_p->srun[++(st_p->top)]);
      srun_p->tree_depth = 1;
      srun_p->low_high = 'H';
      srun_p->start = limit;
      srun_p->stop = limit + sort_numrecs - 1;

      sort_run_merge (dest, src, st_p, compare, comp_arg, option);
    }

#if defined(CUBRID_DEBUG)
  if (limit != src_top)
    {
      printf ("Inconsistent sort test d), %ld %ld\n", limit, src_top);
    }
#endif /* CUBRID_DEBUG */

  /* include already sorted items */
  limit += sort_numrecs;

  /* save limit of non-duplicated value slot */
  *srun_limit = limit - st_p->srun[0].start;

  /* move base pointer */
  result = base + st_p->srun[0].start;

  if (st_p->srun[0].low_high == 'L')
    {
      if (option == SORT_ELIM_DUP)
	{
	  memcpy (result, otherbase + st_p->srun[0].start, (*srun_limit) * sizeof (char *));
	}
      else
	{
	  result = otherbase + st_p->srun[0].start;
	}
    }

  assert (result != NULL);

#if defined(CUBRID_DEBUG)
  src_top = 0;
  src = result;
  sort_run_find (src, &src_top, st_p, *srun_limit, compare, comp_arg, option);
  if (st_p->srun[st_p->top].stop != *srun_limit - 1)
    {
      printf ("Inconsistent sort, %ld %ld %ld\n", st_p->srun[st_p->top].start, st_p->srun[st_p->top].stop, *srun_limit);
      result = NULL;
    }
#endif /* CUBRID_DEBUG */

  db_private_free_and_init (NULL, st_p->srun);

#if !defined(NDEBUG)
  if (sort_validate (result, *srun_limit, compare, comp_arg) != NO_ERROR)
    {
      result = NULL;
    }
#endif

  return result;
}

/*
 * sort_param_init () - set up the parameters, the sort buffer and the temp file bookkeeping of a sort
 *   return: NO_ERROR or error code; on error the caller returns what was set up with sort_return_used_resources ()
 */
static int
sort_param_init (SORT_PARAM * sort_param, INT16 volid, int est_inp_pg_cnt, SORT_GET_FUNC * get_fn, void *get_arg,
		 SORT_PUT_FUNC * put_fn, void *put_arg, SORT_CMP_FUNC * cmp_fn, void *cmp_arg, SORT_DUP_OPTION option,
		 int limit, bool includes_tde_class, SORT_PARALLEL_TYPE parallel_type, void *px_extra_arg)
{
  int error = NO_ERROR;
  INT32 input_pages;
  int i;

  sort_param->stream_out = false;
  sort_param->stream_recs = NULL;
  sort_param->stream_nrecs = 0;
  sort_param->cmp_fn = cmp_fn;
  sort_param->cmp_arg = cmp_arg;
  sort_param->option = option;
  sort_param->nk_off = false;
  sort_param->ovc_on = (qfile_sort_nk_key_info (cmp_fn, cmp_arg) != NULL);
  sort_param->ovc_codes = NULL;
  sort_param->ovc_cap = 0;
  sort_param->ovc_n = -1;
  sort_param->ovc_want = false;
  sort_param->ovc_tree = false;
  sort_param->ovc_early = false;

  sort_param->get_fn = get_fn;
  sort_param->get_arg = get_arg;

  sort_param->put_fn = put_fn;
  sort_param->put_arg = put_arg;

  sort_param->limit = limit;
  sort_param->tot_tempfiles = 0;

  /* the cleanup path reads these, and the allocations below can jump to it */
  sort_param->px_type = parallel_type;
  sort_param->px_extra_arg = px_extra_arg;
  sort_param->px_sector_scan = NULL;
  sort_param->px_error_published = false;
  sort_param->px_stats = NULL;
  sort_param->px_parallel_num = 1;
  sort_param->px_worker_manager = NULL;

  /* initialize memory allocable fields */
  for (i = 0; i < SORT_MAX_TOT_FILES; i++)
    {
      sort_param->temp[i].volid = NULL_VOLID;
      file_find_nth_cursor_reset (&sort_param->temp_cursor[i]);
      sort_param->file_contents[i].num_pages = NULL;
    }
  sort_param->internal_memory = NULL;

  /* initialize temp. overflow file. Real value will be assigned in sort_inphase_sort function, if long size sorting
   * records are encountered. */
  sort_param->multipage_file.volid = NULL_VOLID;
  sort_param->multipage_file.fileid = NULL_FILEID;

  /* NOTE: This volume list will not be used any more. */
  /* initialize temporary volume list */
  sort_param->vol_list.volid = volid;
  sort_param->vol_list.vol_ent_cnt = 0;
  sort_param->vol_list.vol_cnt = 0;
  sort_param->vol_list.vol_info = NULL;

  if (est_inp_pg_cnt > 0)
    {
      /* 10% of overhead and fragmentation */
      input_pages = est_inp_pg_cnt + MAX ((int) (est_inp_pg_cnt * 0.1), 2);
    }
  else
    {
      input_pages = prm_get_integer_value (PRM_ID_SR_NBUFFERS);
    }

  /* The size of a sort buffer is limited to PRM_SR_NBUFFERS. */
  sort_param->tot_buffers = MIN (prm_get_integer_value (PRM_ID_SR_NBUFFERS), input_pages);
  sort_param->tot_buffers = MAX (4, sort_param->tot_buffers);

  sort_param->internal_memory = (char *) malloc ((size_t) sort_param->tot_buffers * (size_t) DB_PAGESIZE);
  if (sort_param->internal_memory == NULL)
    {
      sort_param->tot_buffers = 4;

      sort_param->internal_memory = (char *) malloc (sort_param->tot_buffers * DB_PAGESIZE);
      if (sort_param->internal_memory == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) (sort_param->tot_buffers * DB_PAGESIZE));
	  return error;
	}
    }

  sort_param->half_files = sort_get_num_half_tmpfiles (sort_param->tot_buffers, input_pages);
  sort_param->tot_tempfiles = sort_param->half_files << 1;
  sort_param->in_half = 0;

  sort_param->ovc_early = (est_inp_pg_cnt > 0 && input_pages > 2 * sort_param->tot_buffers);

  for (i = 0; i < SORT_MAX_TOT_FILES; i++)
    {
      /* Initilize temporary file identifier; real value will be set in "sort_add_new_file () */
      sort_param->temp[i].volid = NULL_VOLID;
      file_find_nth_cursor_reset (&sort_param->temp_cursor[i]);

      /* Initilize file contents list */
      sort_param->file_contents[i].num_pages = (int *) malloc (SORT_INITIAL_DYN_ARRAY_SIZE * sizeof (int));
      if (sort_param->file_contents[i].num_pages == NULL)
	{
	  sort_param->tot_tempfiles = i;
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) (SORT_INITIAL_DYN_ARRAY_SIZE * sizeof (int)));
	  return error;
	}

      sort_param->file_contents[i].num_slots = SORT_INITIAL_DYN_ARRAY_SIZE;
      sort_param->file_contents[i].first_run = -1;
      sort_param->file_contents[i].last_run = -1;
    }

  /* Create only input temporary files make file and temporary volume page count estimates */
  sort_param->tmp_file_pgs = CEIL_PTVDIV (input_pages, sort_param->half_files);
  sort_param->tmp_file_pgs = MAX (1, sort_param->tmp_file_pgs);

  sort_param->tde_encrypted = includes_tde_class;

  /* keeps the name the TDE log has always had for a list file sort */
  tde_er_log ("sort_listfile(): tde_encrypted = %d\n", sort_param->tde_encrypted);
  return NO_ERROR;
}

/*
 * sort_listfile () - Perform sorting
 *   return:
 *   volid(in):  volume to keep the temporary files
 *   est_inp_pg_cnt(in): estimated number of input pages, or -1
 *   get_fn(in): user-supplied function: provides the next sort item (or,
 *               temporary record) every time it is called. This function
 *               should put the next sort item to the area pointed by the
 *               record descriptor "temp_recdes" and should return SORT_SUCCESS
 *               to acknowledge that everything is fine. However, if there is
 *               a problem it should return a corresponding code.
 *               For example, if the sort item does not fit into the
 *               "temp_recdes" area it should return SORT_REC_DOESNT_FIT; and
 *               if there are no more sort items then it should return
 *               SORT_NOMORE_RECS. In case of an error, it should return
 *               SORT_ERROR_OCCURRED,in addition to setting the corresponding
 *               error code. (Note that in this case, the sorting process
 *               will be aborted.)
 *   get_arg(in): arguments to the get_fn function
 *   put_fn(in): user-supplied function: provides the output operation to be
 *               applied on the sorted items. This function should process
 *               (in any way it chooses so) the sort item passed via the
 *               record descriptor "temp_recdes" and return NO_ERROR to be
 *               called again with the next item on the sorted order. If it
 *               returns any error code then the sorting process is aborted.
 *   put_arg(in): arguments to the put_fn function
 *   cmp_fn(in): user-supplied function for comparing records to be sorted.
 *               This function is expected to follow the strcmp() protocol
 *               for return results: -1 means the first arg precedes the
 *               second, 1 means the second precedes the first, and 0 means
 *               neither precedes the other.
 *   cmp_arg(in): arguments to the cmp_fn function
 *   option(in):
 *   limit(in):  optional arg, can represent the limit clause. If we only want
 *               the top K elements of a processed list, it makes sense to use
 *               special optimizations instead of sorting the entire list and
 *               returning the first K elements.
 *               Parameter: -1 if not to be used, > 0 if it should be taken
 *               into account. Zero is a reserved value.
 *   includes_tde_class(in): whether tde-configured class data is included or not,
 *                           it determines whehter internal temp files are
 *                           encrypted or not.
 */
int
sort_listfile (THREAD_ENTRY * thread_p, INT16 volid, int est_inp_pg_cnt, SORT_GET_FUNC * get_fn, void *get_arg,
	       SORT_PUT_FUNC * put_fn, void *put_arg, SORT_CMP_FUNC * cmp_fn, void *cmp_arg, SORT_DUP_OPTION option,
	       int limit, bool includes_tde_class, SORT_PARALLEL_TYPE parallel_type, void *px_extra_arg)
{

  int error = NO_ERROR;
  SORT_PARAM ori_sort_param;
  SORT_PARAM *sort_param = &ori_sort_param;

  /* for parallel sort */
  SORT_PARAM *px_sort_param = NULL;
  bool px_runs_handed_over = false;
#if defined(SERVER_MODE)
  pthread_mutex_t px_mtx;	/* px_status mutex */
  pthread_cond_t complete_cond;	/* complete condition */
#endif

  thread_set_sort_stats_active (thread_p, true);

#if defined(ENABLE_SYSTEMTAP)
  CUBRID_SORT_START ();
#endif /* ENABLE_SYSTEMTAP */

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
      return error;
    }
  sort_param->px_mtx = &px_mtx;
  sort_param->complete_cond = &complete_cond;
#endif /* SERVER_MODE */

  error = sort_param_init (sort_param, volid, est_inp_pg_cnt, get_fn, get_arg, put_fn, put_arg, cmp_fn, cmp_arg, option,
			   limit, includes_tde_class, parallel_type, px_extra_arg);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

#if defined(SERVER_MODE)
  /* check the number of parallel process */
  sort_param->px_parallel_num = sort_check_parallelism (thread_p, sort_param);

  if (sort_param->px_parallel_num <= 1)
    {
      /* single process */
      sort_param->px_parallel_num = 1;
      error = sort_listfile_internal (thread_p, sort_param);
    }
  else
    {
      px_sort_param = (SORT_PARAM *) malloc (sizeof (SORT_PARAM) * sort_param->px_parallel_num);
      if (px_sort_param == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, sizeof (SORT_PARAM));
	  goto cleanup;
	}

      /* parallel process */
      error = sort_start_parallelism (thread_p, px_sort_param, sort_param);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}

      /* execute parallel sort */
      SORT_EXECUTE_PARALLEL (sort_param->px_parallel_num, px_sort_param, sort_listfile_execute);

      /* wait for threads */
      SORT_WAIT_PARALLEL (sort_param->px_parallel_num, sort_param, px_sort_param);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}

      /* every merge of the worker runs from here on picks the same way (a run another merge wrote keeps the codes of
       * its input when that merge did not use the loser tree) */
      for (int i = 0; i < sort_param->px_parallel_num; i++)
	{
	  sort_param->ovc_tree = (sort_param->ovc_tree || px_sort_param[i].ovc_tree || px_sort_param[i].nk_off);
	}
      for (int i = 0; i < sort_param->px_parallel_num; i++)
	{
	  px_sort_param[i].ovc_tree = sort_param->ovc_tree;
	}

      /* the workers are joined and every file but their result runs is dead. Retire before
       * sort_merge_queue_setup_ctx () reuses the worker parameters and overwrites temp[]. */
      sort_retire_px_temp_files (thread_p, px_sort_param, sort_param->px_parallel_num, true);

      /* the merge queue / shard build own (and retire) the worker runs from here on */
      px_runs_handed_over = true;
      error = sort_end_parallelism (thread_p, px_sort_param, sort_param);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
    }

#else
  /* single process for stand alone mode */
  sort_param->px_parallel_num = 1;
  error = sort_listfile_internal (thread_p, sort_param);
#endif

cleanup:
#if defined(ENABLE_SYSTEMTAP)
  CUBRID_SORT_END (sort_param->total_numrecs, error);
#endif /* ENABLE_SYSTEMTAP */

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
	  sort_retire_px_temp_files (thread_p, px_sort_param, sort_param->px_parallel_num, false);
	}

      if (px_sort_param != NULL)
	{
	  for (int i = 0; i < sort_param->px_parallel_num; i++)
	    {
	      sort_return_used_resources (thread_p, &px_sort_param[i], PX_THREAD_IN_PARALLEL);
	    }
	}

      sort_return_used_resources (thread_p, sort_param, PX_MAIN_IN_PARALLEL);
      sort_param->px_worker_manager->release_workers ();

      if (px_sort_param != NULL)
	{
	  /* everything the workers counted (sort pages, page fixes, ...), merged once now that they are all done */
	  for (int i = 0; i < sort_param->px_parallel_num; i++)
	    {
	      if (px_sort_param[i].px_stats != NULL)
		{
		  perfmon_add_values_to_local (thread_p, px_sort_param[i].px_stats);
		  free_and_init (px_sort_param[i].px_stats);
		}
	    }
	}
      free_and_init (px_sort_param);
    }
  else
#endif
    {
      sort_return_used_resources (thread_p, sort_param, PX_SINGLE);
    }

  thread_set_sort_stats_active (thread_p, false);

  return error;
}

#if defined(SERVER_MODE)
void
sort_listfile_execute (cubthread::entry & thread_ref, SORT_PARAM * sort_param)
{
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;
  THREAD_ENTRY *thread_p = &thread_ref;
  PX_STATUS px_status;

  thread_p->push_resource_tracks ();

  thread_ref.tran_index = sort_param->px_orig_thread_p->tran_index;
  thread_ref.m_px_orig_thread_entry = sort_param->px_orig_thread_p;
  thread_ref.conn_entry = sort_param->px_orig_thread_p->conn_entry;
  thread_ref.on_trace = sort_param->px_orig_thread_p->on_trace;
  /* sort pages count as they do on the main thread, which sorts with this flag set */
  thread_set_sort_stats_active (thread_p, true);
  if (perfmon_parallel_stats_needed (&thread_ref))
    {
      perfmon_initialize_parallel_stats (&thread_ref);
    }

  if (sort_param->px_type == SORT_ORDER_BY || sort_param->px_type == SORT_ORDER_WITH_LIMIT
      || sort_param->px_type == SORT_GROUP_BY || sort_param->px_type == SORT_ANALYTIC)
    {
      if (thread_is_on_trace (sort_param->px_orig_thread_p))
	{
	  tsc_getticks (&start_tick);
	}
    }
  else
    {
      /* Not implemented yet */
      px_status = PX_ERR_FAILED;
      goto cleanup;
    }

  if (sort_listfile_internal (&thread_ref, sort_param) != NO_ERROR)
    {
      px_status = PX_ERR_FAILED;
      goto cleanup;
    }
  else
    {
      px_status = PX_DONE;
    }

cleanup:
  if (sort_param->px_type == SORT_ORDER_BY || sort_param->px_type == SORT_ORDER_WITH_LIMIT)
    {
      if (thread_is_on_trace (sort_param->px_orig_thread_p))
	{
	  tsc_getticks (&end_tick);
	  tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
	  TSC_ADD_TIMEVAL (sort_param->orderby_stats.orderby_time, tv_diff);

	  sort_param->orderby_stats.orderby_pages += (perfmon_get_from_statistic (thread_p, PSTAT_SORT_NUM_DATA_PAGES));
	  sort_param->orderby_stats.orderby_ioreads += (perfmon_get_from_statistic (thread_p, PSTAT_SORT_NUM_IO_PAGES));
	}

      /* Worker-thread-only cleanup: unfix the active page (latch held by this
       * thread) and free tplrec.tpl (allocated from this thread's private heap).
       * On the early-termination path curr_page may still be fixed; the main
       * thread cannot release either resource correctly. */
      if (sort_param->get_arg != NULL)
	{
	  SORT_INFO *sort_info_p = (SORT_INFO *) sort_param->get_arg;
	  if (sort_info_p->px_state != NULL)
	    {
	      sort_px_list_state *state = (sort_px_list_state *) sort_info_p->px_state;
	      if (state->curr_page != NULL)
		{
		  qmgr_free_old_page_and_init (thread_p, state->curr_page, state->curr_tfile);
		  state->curr_tfile = NULL;
		}
	      if (state->tplrec.tpl != NULL)
		{
		  db_private_free_and_init (thread_p, state->tplrec.tpl);
		}
	    }
	}
    }
  else if (sort_param->px_type == SORT_GROUP_BY || sort_param->px_type == SORT_ANALYTIC)
    {
      if (thread_is_on_trace (sort_param->px_orig_thread_p))
	{
	  tsc_getticks (&end_tick);
	  tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
	  TSC_ADD_TIMEVAL (sort_param->orderby_stats.orderby_time, tv_diff);

	  sort_param->orderby_stats.orderby_pages += (perfmon_get_from_statistic (thread_p, PSTAT_SORT_NUM_DATA_PAGES));
	  sort_param->orderby_stats.orderby_ioreads += (perfmon_get_from_statistic (thread_p, PSTAT_SORT_NUM_IO_PAGES));
	}

      /* Worker-thread-only cleanup: unfix the active page (latch held by this
       * thread) and free tplrec.tpl (worker-private heap). On the
       * early-termination path curr_page may still be fixed. */
      if (sort_param->get_arg != NULL)
	{
	  SORT_INFO *sort_info_p = (SORT_INFO *) sort_param->get_arg;
	  if (sort_info_p->px_state != NULL)
	    {
	      sort_px_list_state *state = (sort_px_list_state *) sort_info_p->px_state;
	      if (state->curr_page != NULL)
		{
		  qmgr_free_old_page_and_init (thread_p, state->curr_page, state->curr_tfile);
		  state->curr_tfile = NULL;
		}
	      if (state->tplrec.tpl != NULL)
		{
		  db_private_free_and_init (thread_p, state->tplrec.tpl);
		}
	    }
	}
    }

  thread_set_sort_stats_active (thread_p, false);
  sort_px_hand_over_stats (thread_p, sort_param);

  thread_p->pop_resource_tracks ();

  /* done */
  pthread_mutex_lock (sort_param->px_mtx);
  sort_param->px_status = px_status;
  if (px_status == PX_ERR_FAILED)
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
#endif

/*
 * sort_listfile_internal () - Perform sorting
 *   return:
 */
int
sort_listfile_internal (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param)
{
  int error = NO_ERROR;

  /*
   * Don't allocate any temp files yet, since we may not need them.
   * We'll allocate them on the fly as the need arises.
   *
   * However, indicate to file/disk manager of the approximate temporary
   * space that is going to be needed.
   */
  error = sort_inphase_sort (thread_p, sort_param, sort_param->get_fn, sort_param->get_arg, &sort_param->total_numrecs);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (sort_param->tot_runs > 1)
    {
      error = sort_listfile_merge (thread_p, sort_param);
    }

  return error;
}

/*
 * sort_listfile_merge () - merge the runs the input phase wrote to the temp files
 *   return: NO_ERROR or error code
 */
static int
sort_listfile_merge (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param)
{
  int error = NO_ERROR;
  int file_pg_cnt_est;
  int i;

  assert (sort_param->tot_runs > 1);
  /* Create output temporary files make file and temporary volume page count estimates */
  file_pg_cnt_est = sort_get_avg_numpages_of_nonempty_tmpfile (sort_param);
  file_pg_cnt_est = MAX (1, file_pg_cnt_est);

  for (i = sort_param->half_files; i < sort_param->tot_tempfiles; i++)
    {
      error =
	sort_add_new_file (thread_p, &(sort_param->temp[i]), &sort_param->temp_cursor[i], file_pg_cnt_est, true,
			   sort_param->tde_encrypted);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  if (sort_param->option == SORT_ELIM_DUP)
    {
      error = sort_exphase_merge_elim_dup (thread_p, sort_param);
    }
  else
    {
      /* SORT_DUP */
      error = sort_exphase_merge (thread_p, sort_param);
    }

  return error;
}

#if !defined(NDEBUG)
/*
 * sort_validate() -
 *   return:
 *   vector(in):
 *   size(in):
 *   compare(in):
 *   comp_arg(in):
 *
 * NOTE: debugging function
 */
static int
sort_validate (char **vector, long size, SORT_CMP_FUNC * compare, void *comp_arg)
{
  long k;
  int cmp;

  assert (vector != NULL);
  assert (size >= 1);
  assert (compare != NULL);

#if 1				/* TODO - for QAF, do not delete me */
  return NO_ERROR;
#endif

  for (k = 0; k < size - 1; k++)
    {
      cmp = (*compare) (&(vector[k]), &(vector[k + 1]), comp_arg);
      if (cmp != DB_LT)
	{
	  assert (false);
	  return ER_FAILED;
	}
    }

  return NO_ERROR;
}
#endif

/*
 * sort_inphase_begin () - get the sort buffer ready for the input phase
 *   return: none
 */
static void
sort_inphase_begin (SORT_PARAM * sort_param, SORT_INPHASE_STATE * st)
{
  int i;

  assert (sort_param->half_files <= SORT_MAX_HALF_FILES);

  for (i = 0; i < sort_param->half_files; i++)
    {
      st->cur_page[i] = 0;
    }

  sort_param->tot_runs = 0;
  st->out_curfile = sort_param->in_half;

  st->output_buffer = sort_param->internal_memory + ((long) (sort_param->tot_buffers - 1) * DB_PAGESIZE);
  assert (st->output_buffer > sort_param->internal_memory);

  st->numrecs = 0;
  st->sort_numrecs = 0;
  st->once_flushed = false;
  st->saved_numrecs = 0;
  st->total_numrecs = 0;
  st->saved_index_area = NULL;
  st->item_ptr = sort_param->internal_memory + SORT_RECORD_LENGTH_SIZE;
  st->index_area = (char **) (st->output_buffer - sizeof (char *));
  st->index_buff = st->index_area - 1;
  st->temp_recdes.area_size = SORT_MAXREC_LENGTH;
  st->temp_recdes.length = 0;

  st->long_recdes.area_size = 0;
  st->long_recdes.data = NULL;

  /* pointer slots set aside per record for the normalized key sort of sort_run_sort (), so its entries stay in the
   * sort buffer: index_buff is always index_area - 1 - numrecs * (1 + nk_slots) */
  st->nk_slots = (qfile_sort_nk_key_info (sort_param->cmp_fn, sort_param->cmp_arg) != NULL
		  && !sort_param->nk_off) ? SORT_NK_RESERVED_SLOTS : 0;
}

/*
 * sort_inphase_add () - take input records into the sort buffer, writing the buffer as a run when it is full
 *   return: NO_ERROR or error code
 *   get_fn(in): builds the record; called again for the same record when it did not fit
 *   one(in): return after one record; otherwise after a long record, or when get_fn has no more
 *   no_more(out): get_fn has no more records
 */
static int
sort_inphase_add (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_INPHASE_STATE * st, SORT_GET_FUNC * get_fn,
		  void *get_arg, bool one, bool * no_more)
{
  SORT_STATUS status;
  int i;
  int error = NO_ERROR;
  /* the state of the records taken, in locals for the loop: st is written back before anything else reads it */
  char *item_ptr = st->item_ptr;
  char **index_area = st->index_area;
  char **index_buff = st->index_buff;
  long numrecs = st->numrecs;
  int nk_slots = st->nk_slots;

  *no_more = false;

  for (;;)
    {
      if ((char *) index_buff < item_ptr)
	{
	  /* Internal memory is already full */
	  status = SORT_REC_DOESNT_FIT;
	}
      else
	{
	  /* Internal memory is not full; try to get the next item */
	  st->temp_recdes.data = item_ptr;
	  /* keep room for the slots this record takes besides its bytes, the normalized key sort's share included */
	  if (((int) ((char *) index_buff - item_ptr))
	      < SORT_MAXREC_LENGTH + ((nk_slots > 0) ? (4 + nk_slots) * (int) sizeof (char *) : 0))
	    {
	      st->temp_recdes.area_size = (int) ((char *) index_buff - item_ptr) - ((4 + nk_slots) * sizeof (char *));
	    }

	  if (st->temp_recdes.area_size <= SSIZEOF (SORT_REC))
	    {
	      /* internal memory is not enough */
	      status = SORT_REC_DOESNT_FIT;
	    }
	  else
	    {
	      status = (*get_fn) (thread_p, &st->temp_recdes, get_arg);
	    }
	}

      if (status == SORT_SUCCESS)
	{
	  /* Proceed the pointers */
	  SORT_RECORD_LENGTH (item_ptr) = st->temp_recdes.length;
	  *index_area = item_ptr;
	  numrecs++;

	  index_area--;
	  index_buff--;		/* decrease once for pointer, once for pointer buffer */
	  index_buff--;		/* must keep track because index_buff is used to detect when sort buffer is full */
	  index_buff -= nk_slots;	/* the normalized key sort's share */

	  item_ptr += DB_ALIGN (st->temp_recdes.length, MAX_ALIGNMENT) + SORT_RECORD_LENGTH_SIZE;
	  if (!one)
	    {
	      continue;
	    }
	}

      st->item_ptr = item_ptr;
      st->index_area = index_area;
      st->index_buff = index_buff;
      st->numrecs = numrecs;

      switch (status)
	{
	case SORT_SUCCESS:
	  return NO_ERROR;

	case SORT_NOMORE_RECS:
	  *no_more = true;
	  return NO_ERROR;

	case SORT_ERROR_OCCURRED:
	  error = er_errid ();
	  assert (error != NO_ERROR);
	  return error;

	case SORT_REC_DOESNT_FIT:
	  if (st->numrecs > 0)
	    {
	      /* Perform internal sorting and flush the run */

	      st->index_area++;

	      sort_param->ovc_want = SORT_OVC_WANT (sort_param);
	      st->index_area =
		sort_run_sort (thread_p, sort_param, st->index_area, st->numrecs, st->sort_numrecs, st->index_buff,
			       &st->numrecs);
	      st->total_numrecs += st->numrecs;

	      if (st->index_area == NULL || st->numrecs < 0)
		{
		  return ER_FAILED;
		}

	      if (sort_param->option == SORT_ELIM_DUP)
		{
		  /* reset item_ptr */
		  st->item_ptr = st->index_area[0];
		  for (i = 1; i < st->numrecs; i++)
		    {
		      if (st->index_area[i] > st->item_ptr)
			{
			  st->item_ptr = st->index_area[i];
			}
		    }

		  st->item_ptr += DB_ALIGN (SORT_RECORD_LENGTH (st->item_ptr), MAX_ALIGNMENT) + SORT_RECORD_LENGTH_SIZE;
		}

	      if (sort_param->option == SORT_ELIM_DUP
		  && ((st->item_ptr - sort_param->internal_memory) + st->numrecs * SSIZEOF (SLOT) < DB_PAGESIZE)
		  && st->temp_recdes.length <= SORT_MAXREC_LENGTH)
		{
		  /* still, remaining key area enough; do not flush, go on internal sorting */
		  st->index_buff = st->index_area - st->numrecs * (1 + st->nk_slots);
		  st->index_area--;
		  st->index_buff--;	/* decrement once for pointer, */
		  st->index_buff--;	/* once for pointer buffer */

		  /* must keep track because index_buff is used */
		  /* to detect when sort buffer is full */
		  st->temp_recdes.area_size = SORT_MAXREC_LENGTH;

		  assert ((char *) st->index_buff >= st->item_ptr);
		}
	      else
		{
		  error =
		    sort_run_flush (thread_p, sort_param, st->out_curfile, st->cur_page, st->output_buffer,
				    st->index_area, st->numrecs, REC_HOME);
		  if (error != NO_ERROR)
		    {
		      return error;
		    }

		  /* Prepare for the next internal sorting run */

		  if (sort_param->tot_runs == 1)
		    {
		      st->once_flushed = true;
		      st->saved_numrecs = st->numrecs;
		      st->saved_index_area = st->index_area;
		    }

		  st->numrecs = 0;
		  st->item_ptr = sort_param->internal_memory + SORT_RECORD_LENGTH_SIZE;
		  st->index_area = (char **) (st->output_buffer - sizeof (char *));
		  st->index_buff = st->index_area - 1;
		  if (sort_param->nk_off)
		    {
		      /* the next runs sort without the normalized key: their records need no share for it */
		      st->nk_slots = 0;
		    }
		  st->temp_recdes.area_size = SORT_MAXREC_LENGTH;

		  /* Switch to the next Temp file */
		  if (++st->out_curfile >= sort_param->half_files)
		    {
		      st->out_curfile = sort_param->in_half;
		    }
		}

	      /* save sorted record number at this stage */
	      st->sort_numrecs = st->numrecs;
	    }

	  /* Check if the record would fit into a single slotted page. If not, take special action for this record. */
	  if (st->temp_recdes.length > SORT_MAXREC_LENGTH)
	    {
	      return sort_inphase_add_longrec (thread_p, sort_param, st, get_fn, get_arg);
	    }
	  /* get_fn builds the same record again, in the room made for it */
	  item_ptr = st->item_ptr;
	  index_area = st->index_area;
	  index_buff = st->index_buff;
	  numrecs = st->numrecs;
	  nk_slots = st->nk_slots;
	  break;

	default:
	  /* This should never happen */
	  error = ER_GENERIC_ERROR;
	  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	  return error;
	}
    }
}

/*
 * sort_inphase_add_longrec () - write a record too long for a slotted page as a run of its own
 *   return: NO_ERROR or error code
 */
static int
sort_inphase_add_longrec (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_INPHASE_STATE * st,
			  SORT_GET_FUNC * get_fn, void *get_arg)
{
  SORT_STATUS status;
  int error = NO_ERROR;

  if (st->long_recdes.area_size < st->temp_recdes.length)
    {
      /* read in the long record to a dynamic memory area */
      if (st->long_recdes.data)
	{
	  free_and_init (st->long_recdes.data);
	}

      st->long_recdes.area_size = st->temp_recdes.length;
      st->long_recdes.data = (char *) malloc (st->long_recdes.area_size);

      if (st->long_recdes.data == NULL)
	{
	  st->long_recdes.area_size = 0;
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) st->temp_recdes.length);
	  return error;
	}
    }

  /* Obtain the long record */
  status = (*get_fn) (thread_p, &st->long_recdes, get_arg);

  if (status != SORT_SUCCESS)
    {
      /* Obtaining the long record has failed */
      if (status == SORT_REC_DOESNT_FIT || status == SORT_NOMORE_RECS)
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
      return error;
    }

  /* Put the record to the multipage area & put the pointer to internal memory area */

  /* If necessary create the multipage_file */
  if (sort_param->multipage_file.volid == NULL_VOLID)
    {
      TDE_ALGORITHM tde_algo = TDE_ALGORITHM_NONE;
      /* Create the multipage file */
      sort_param->multipage_file.volid = sort_param->temp[0].volid;

      error = file_create_temp (thread_p, 1, &sort_param->multipage_file);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error;
	}
      if (sort_param->tde_encrypted)
	{
	  tde_algo = (TDE_ALGORITHM) prm_get_integer_value (PRM_ID_TDE_DEFAULT_ALGORITHM);
	  if (file_apply_tde_algorithm (thread_p, &sort_param->multipage_file, tde_algo) != NO_ERROR)
	    {
	      file_temp_retire (thread_p, &sort_param->multipage_file);
	      ASSERT_ERROR_AND_SET (error);
	      return error;
	    }
	}
    }

  /* Create a multipage record for this long record : insert to multipage_file and put the pointer as the first record
   * in this run */
  if (overflow_insert (thread_p, &sort_param->multipage_file, (VPID *) st->item_ptr, &st->long_recdes, FILE_TEMP)
      != NO_ERROR)
    {
      ASSERT_ERROR_AND_SET (error);
      return error;
    }

  /* Update the pointers */
  SORT_RECORD_LENGTH (st->item_ptr) = sizeof (VPID);
  *st->index_area = st->item_ptr;
  st->numrecs++;

  error =
    sort_run_flush (thread_p, sort_param, st->out_curfile, st->cur_page, st->output_buffer, st->index_area,
		    st->numrecs, REC_BIGONE);
  if (error != NO_ERROR)
    {
      return error;
    }

  /* Prepare for the next internal sorting run */
  st->numrecs = 0;
  st->item_ptr = sort_param->internal_memory + SORT_RECORD_LENGTH_SIZE;
  st->index_area = (char **) (st->output_buffer - sizeof (char *));
  st->index_buff = st->index_area - 1;
  st->temp_recdes.area_size = SORT_MAXREC_LENGTH;

  /* Switch to the next Temp file */
  if (++st->out_curfile >= sort_param->half_files)
    {
      st->out_curfile = sort_param->in_half;
    }

  /* save sorted record number at this stage */
  st->sort_numrecs = st->numrecs;
  return NO_ERROR;
}

/*
 * sort_inphase_end () - the input has ended: sort what the buffer holds, and write it as a run or give it to put_fn
 *   (or leave it to the stream)
 *   return: NO_ERROR or error code
 */
static int
sort_inphase_end (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_INPHASE_STATE * st)
{
  RECDES temp_recdes;
  long i;
  int error = NO_ERROR;

  if (st->numrecs > 0)
    {
      /* The input file has finished; process whatever is left over in the internal memory */

      st->index_area++;

      /* the records of a sort that produced no run go to put_fn () as they are: no codes for them */
      sort_param->ovc_want = ((sort_param->tot_runs > 0 || SORT_IS_PARALLEL (sort_param))
			      && SORT_OVC_WANT (sort_param));
      st->index_area =
	sort_run_sort (thread_p, sort_param, st->index_area, st->numrecs, st->sort_numrecs, st->index_buff,
		       &st->numrecs);
      st->total_numrecs += st->numrecs;

      if (st->index_area == NULL || st->numrecs < 0)
	{
	  return ER_FAILED;
	}

      if (sort_param->tot_runs > 0 || SORT_IS_PARALLEL (sort_param))
	{
	  /* There has been other runs produced already */

	  error =
	    sort_run_flush (thread_p, sort_param, st->out_curfile, st->cur_page, st->output_buffer, st->index_area,
			    st->numrecs, REC_HOME);
	}
      else if (sort_param->stream_out)
	{
	  sort_param->stream_recs = st->index_area;
	  sort_param->stream_nrecs = st->numrecs;
	}
      else
	{
	  /* No run has been produced yet There is no need for the merging phase; directly output the sorted temp
	   * records. */

	  for (i = 0; i < st->numrecs; i++)
	    {
	      /* Obtain the output record for this temporary record */
	      temp_recdes.data = st->index_area[i];
	      temp_recdes.length = SORT_RECORD_LENGTH (st->index_area[i]);

	      error = (*sort_param->put_fn) (thread_p, &temp_recdes, sort_param->put_arg);
	      if (error != NO_ERROR)
		{
		  return (error == SORT_PUT_STOP) ? NO_ERROR : error;
		}
	    }
	}
    }
  else if (sort_param->tot_runs == 1 && !SORT_IS_PARALLEL (sort_param))
    {
      if (sort_param->stream_out)
	{
	  /* when the only record is a long one, sort_stream_drain () reads it back */
	  sort_param->stream_recs = st->once_flushed ? st->saved_index_area : NULL;
	  sort_param->stream_nrecs = st->once_flushed ? st->saved_numrecs : 0;
	}
      else if (st->once_flushed)
	{
	  for (i = 0; i < st->saved_numrecs; i++)
	    {
	      /* Obtain the output record for this temporary record */
	      temp_recdes.data = st->saved_index_area[i];
	      temp_recdes.length = SORT_RECORD_LENGTH (st->saved_index_area[i]);

	      error = (*sort_param->put_fn) (thread_p, &temp_recdes, sort_param->put_arg);
	      if (error != NO_ERROR)
		{
		  return (error == SORT_PUT_STOP) ? NO_ERROR : error;
		}
	    }
	}
      else
	{
	  /* the only record of the sort is a long one */
	  error = sort_put_only_longrec (thread_p, sort_param, sort_param->put_fn, sort_param->put_arg);
	}
    }

  return error;
}

/*
 * sort_inphase_clear () - free what the input phase allocated besides the sort buffer
 *   return: none
 */
static void
sort_inphase_clear (SORT_INPHASE_STATE * st)
{
  if (st->long_recdes.data != NULL)
    {
      free_and_init (st->long_recdes.data);
    }
  st->long_recdes.area_size = 0;
}

/*
 * sort_inphase_sort () - Internal sorting phase
 *   return:
 *   sort_param(in): sort parameters
 *   get_fn(in): user-supplied function: provides the temporary record for
 *               the given input record
 *   get_arg(in): arguments for get_fn
 *   total_numrecs(out): records sorted
 *
 */
static int
sort_inphase_sort (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_GET_FUNC * get_fn, void *get_arg,
		   unsigned int *total_numrecs)
{
  SORT_INPHASE_STATE st;
  bool no_more = false;
  int error;

  sort_inphase_begin (sort_param, &st);
  do
    {
      error = sort_inphase_add (thread_p, sort_param, &st, get_fn, get_arg, false, &no_more);
    }
  while (error == NO_ERROR && !no_more);

  if (error == NO_ERROR)
    {
      error = sort_inphase_end (thread_p, sort_param, &st);
    }

  *total_numrecs = st.total_numrecs;
  sort_inphase_clear (&st);
  return error;
}

/*
 * sort_put_only_longrec () - give put_fn the only record of a sort, a long one that went to the first temp file
 *   return: NO_ERROR or error code
 */
static int
sort_put_only_longrec (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, SORT_PUT_FUNC * put_fn, void *put_arg)
{
  char *output_buffer = sort_param->internal_memory + ((long) (sort_param->tot_buffers - 1) * DB_PAGESIZE);
  RECDES temp_recdes;
  RECDES long_recdes;
  int error;

  temp_recdes.data = NULL;
  long_recdes.data = NULL;
  long_recdes.area_size = 0;

  if (sort_read_area (thread_p, &sort_param->temp[0], &sort_param->temp_cursor[0], 0, 1, output_buffer) != NO_ERROR
      || sort_spage_get_record (output_buffer, 0, &temp_recdes, PEEK) != S_SUCCESS
      || sort_retrieve_longrec (thread_p, &temp_recdes, &long_recdes) == NULL)
    {
      ASSERT_ERROR_AND_SET (error);
    }
  else
    {
      error = (*put_fn) (thread_p, &long_recdes, put_arg);
      if (error == SORT_PUT_STOP)
	{
	  error = NO_ERROR;
	}
      assert (error == NO_ERROR || er_errid () != NO_ERROR);
    }

  if (long_recdes.data != NULL)
    {
      free_and_init (long_recdes.data);
    }
  return error;
}

/*
 * sort_run_flush () - Flush run
 *   return:
 *   sort_param(in): sort parameters
 *   out_file(in): index of output file to flush the run
 *   cur_page(in): current page of each temp file (used to determine
 *                 where, within the file, the run should be flushed)
 *   output_buffer(in): output buffer to use for flushing the records
 *   index_area(in): index area keeping ordered pointers to the records
 *   numrecs(in): number of records the run includes
 *   rec_type(in): type of records; Assume that all the records of this
 *                 run has the same type. This may need to be changed
 *                 to allow individual records have different types.
 *
 * Note: This function flushes a run to the specified output file. The records
 *       of the run are loaded to the output buffer in the order imposed by
 *       the index area (i.e., on the order of pointers to these records).
 *       This buffer is written to the successive pages of the specified file
 *       when it is full.
 */
static int
sort_run_flush (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, int out_file, int *cur_page, char *output_buffer,
		char **index_area, int numrecs, int rec_type)
{
  int error = NO_ERROR;
  int run_size;
  RECDES out_recdes;
  int i;
  SORT_REC *key, *next;
  int flushed_items = 0;
  int should_continue = true;
  bool ovc = (sort_param->ovc_on && rec_type == REC_HOME);
  const UINT64 *codes = (ovc && sort_param->ovc_n == numrecs) ? sort_param->ovc_codes : NULL;
  SORT_OVC code;

  if (codes != NULL)
    {
      sort_param->ovc_tree = true;
    }

  /* Make sure the the temp file indexed by out_file has been created; if not, create it now. */
  if (sort_param->temp[out_file].volid == NULL_VOLID)
    {
      error =
	sort_add_new_file (thread_p, &sort_param->temp[out_file], &sort_param->temp_cursor[out_file],
			   sort_param->tmp_file_pgs, false, sort_param->tde_encrypted);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  /* Store the record type; used for REC_BIGONE record types */
  out_recdes.type = rec_type;

  run_size = 0;
  sort_spage_initialize (output_buffer, UNANCHORED_KEEP_SEQUENCE, MAX_ALIGNMENT);

  /* Insert each record to the output buffer and flush the buffer when it is full */
  for (i = 0; i < numrecs && should_continue; i++)
    {
      /* Traverse next link */
      for (code = (codes != NULL) ? codes[i] : SORT_OVC_UNKNOWN (0), key = (SORT_REC *) index_area[i]; key;
	   key = next, code = SORT_OVC_EQUAL)
	{
	  /* If we've already flushed the required number, stop. */
	  if (sort_param->limit > 0 && flushed_items >= sort_param->limit)
	    {
	      should_continue = false;
	      break;
	    }

	  /* cut-off and save duplicate sort_key value link */
	  if (rec_type == REC_HOME)
	    {
	      next = key->next;
	    }
	  else
	    {
	      /* REC_BIGONE */
	      next = NULL;
	    }

	  out_recdes.data = (char *) key;
	  out_recdes.length = SORT_RECORD_LENGTH ((char *) key);
	  if (ovc)
	    {
	      /* the code against the record before it in place of the link in the page (the records of a slot have
	       * equal keys); the link is put back below, as the record may be output from the sort buffer yet */
	      sort_ovc_put (&out_recdes, code);
	    }

	  if (sort_spage_insert (output_buffer, &out_recdes) == NULL_SLOTID)
	    {
	      /* Output buffer is full */
	      error =
		sort_write_area (thread_p, &sort_param->temp[out_file], &sort_param->temp_cursor[out_file],
				 cur_page[out_file], 1, output_buffer, sort_param->tde_encrypted);
	      if (error != NO_ERROR)
		{
		  return error;
		}

	      cur_page[out_file]++;
	      run_size++;
	      sort_spage_initialize (output_buffer, UNANCHORED_KEEP_SEQUENCE, MAX_ALIGNMENT);

	      if (sort_spage_insert (output_buffer, &out_recdes) == NULL_SLOTID)
		{
		  /* Slotted page module refuses to insert a short size record to an empty page. This should never
		   * happen. */
		  error = ER_GENERIC_ERROR;
		  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
		  return error;
		}
	    }
	  if (ovc)
	    {
	      key->next = next;
	    }
	  flushed_items++;
	}
    }

  if (sort_spage_get_numrecs (output_buffer))
    {
      /* Flush the partially full output page */
      error =
	sort_write_area (thread_p, &sort_param->temp[out_file], &sort_param->temp_cursor[out_file], cur_page[out_file],
			 1, output_buffer, sort_param->tde_encrypted);
      if (error != NO_ERROR)
	{
	  return error;
	}

      /* Update sort parameters */
      cur_page[out_file]++;
      run_size++;
    }

  sort_param->ovc_n = -1;

  /* Record the insertion of the new pages of the file to global parameters */
  error = sort_run_add_new (&sort_param->file_contents[out_file], run_size);
  if (error != NO_ERROR)
    {
      return error;
    }

  sort_param->tot_runs++;

  return NO_ERROR;
}

/*
 * sort_retrieve_longrec () -
 *   return:
 *   address(in):
 *   memory(in):
 */
static char *
sort_retrieve_longrec (THREAD_ENTRY * thread_p, RECDES * address, RECDES * memory)
{
  int needed_area_size;

  /* Find the required area for the long record */
  needed_area_size = overflow_get_length (thread_p, (VPID *) address->data);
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
	  free_and_init (memory->data);
	}

      /* Allocate dynamic area for this long record */
      memory->area_size = needed_area_size;
      memory->data = (char *) malloc (memory->area_size);
      if (memory->data == NULL)
	{
	  return NULL;
	}
    }

  /* Retrieve the long record */
  if (overflow_get (thread_p, (VPID *) address->data, memory, NULL) != S_SUCCESS)
    {
      return NULL;
    }

  return memory->data;
}

/*
 * The merges of a sort whose runs carry offset-value codes (sort_param->ovc_on) pick the next record with a tree of
 * losers: node[0] is the input whose head is the smallest, node[1 .. k - 1] the input that lost the match there (the
 * inputs are the leaves k .. 2k - 1, the parent of node n is n / 2), and ovc[] the code of each head against the head
 * it lost to (of the winner: against the record output before it). When the
 * winner's run gives its next record, that record is coded against the record output before it, and so are the losers
 * on the way from its leaf to the top: the codes order them, and keys are compared only where the codes cannot tell. A
 * head that lost keeps its code against the one it lost to (sort_ovc_rebase ()).
 * As the merges did, when the head of the winner is the first record of its page and the last record of the page is
 * not greater than any other head, the records of the page are output without a match (stream).
 */
typedef struct sort_merge_tree SORT_MERGE_TREE;
struct sort_merge_tree
{
  THREAD_ENTRY *thread_p;
  int k;			/* inputs */
  int node[SORT_MAX_HALF_FILES];
  SORT_OVC ovc[SORT_MAX_HALF_FILES];	/* SORT_OVC_GONE when the run of the input has ended */
  bool gone[SORT_MAX_HALF_FILES];	/* the run of the input has ended */
  bool use_ovc;			/* the records carry codes */
  bool dedup;			/* the merge drops a record coded SORT_OVC_EQUAL against the one output before it */
  bool stream;			/* the winner's records through the end of its page are not greater than the others */
  SORT_OVC stream_ovc;		/* while stream: the code of the winner's head against its head when stream was set */
  RECDES *elem;			/* the heads */
  RECDES *longrec;		/* the heads that are long records */
  char **page;			/* the page of the head of each input */
  int *act_slot;		/* the slot of the head in the page */
  int *last_slot;		/* the records in the page */
  RECDES *last_elem;		/* where to read the last record of a page */
  RECDES *last_long;
  SORT_CMP_FUNC *cmp;
  void *cmp_arg;
};

#define SORT_MT_DATA(t, i) \
  (((t)->elem[i].type == REC_BIGONE) ? &(t)->longrec[i].data : &(t)->elem[i].data)

/*
 * sort_mt_keys () - the match of two heads coded against the same record that their codes cannot tell
 *   return: the winner; the loser is coded against it
 */
static SORT_MT_INLINE int
sort_mt_keys (SORT_MERGE_TREE * t, int a, int b)
{
  int c, winner, loser;

  if (t->gone[a] || t->gone[b])
    {
      /* against a head that is not unknown would have been told */
      return t->gone[a] ? b : a;
    }
  c = (*t->cmp) (SORT_MT_DATA (t, a), SORT_MT_DATA (t, b), t->cmp_arg);
  if (c == 0)
    {
      /* equal keys: the one coded SORT_OVC_EQUAL wins, so that the record output next is not taken for a new key */
      c = (t->ovc[a] <= t->ovc[b]) ? -1 : 1;
      winner = (c < 0) ? a : b;
      loser = (c < 0) ? b : a;
      t->ovc[loser] = SORT_OVC_EQUAL;
      return winner;
    }
  winner = (c < 0) ? a : b;
  loser = (c < 0) ? b : a;
  t->ovc[loser] = sort_ovc_rebase (t->ovc[loser], t->ovc[winner], false);
  return winner;
}

/*
 * sort_mt_tie () - the match of two heads with the same code (not SORT_OVC_EQUAL), on their keys
 *   return: the winner; the loser is coded against it: equal, or unknown past the bytes the code holds (as
 *   sort_ovc_rebase () codes it)
 */
static SORT_MT_INLINE int
sort_mt_tie (SORT_MERGE_TREE * t, int a, int b)
{
  SORT_OVC r = t->ovc[a];
  int c, loser;

  assert (r == t->ovc[b] && r != SORT_OVC_EQUAL && r != SORT_OVC_GONE && !t->gone[a] && !t->gone[b]);
  c = (*t->cmp) (SORT_MT_DATA (t, a), SORT_MT_DATA (t, b), t->cmp_arg);
  loser = (c <= 0) ? b : a;
  if (c == 0)
    {
      t->ovc[loser] = SORT_OVC_EQUAL;
    }
  else if (!(r & SORT_OVC_UNKNOWN_BIT))
    {
      t->ovc[loser] = SORT_OVC_UNKNOWN (SORT_OVC_OFF (r) + SORT_OVC_NBYTES (r));
    }
  assert (c == 0 || t->ovc[loser] == sort_ovc_rebase (r, r, false));
  return (c <= 0) ? a : b;
}

/*
 * sort_mt_play () - the match of two heads coded against the same record: decided on their codes when they tell
 *   (sort_ovc_cmp (); the loser is then coded against the winner from its code alone), else on their keys
 *   return: the winner
 */
static inline int
sort_mt_play (SORT_MERGE_TREE * t, int a, int b)
{
  SORT_OVC ra = t->ovc[a], rb = t->ovc[b], r, x = ra ^ rb;
  int i, d, w, l;

  if (x == 0)
    {
      if (ra == SORT_OVC_EQUAL || ra == SORT_OVC_GONE)
	{
	  /* both equal to the record (the one that loses stays so against the winner), or both runs ended */
	  return a;
	}
      return sort_mt_tie (t, a, b);
    }
#if defined(__GNUC__)
  i = __builtin_clzll (x) >> 3;
#else
  for (i = 0; !(x & (((UINT64) 0xFF) << (56 - 8 * i))); i++)
    {
      ;
    }
#endif
  if (i == 0)
    {
      if ((MAX (ra, rb) & SORT_OVC_UNKNOWN_BIT) && (t->dedup || MIN (ra, rb) != SORT_OVC_EQUAL))
	{
	  /* the greater one is equal to the record before its offset only. Against SORT_OVC_EQUAL it loses, and is
	   * coded so against the winner (sort_ovc_rebase ()), but it may be equal to the record: a merge that drops
	   * duplicates finds it out, to code it SORT_OVC_EQUAL */
	  return sort_mt_keys (t, a, b);
	}
    }
  else if (((ra | rb) & SORT_OVC_UNKNOWN_BIT) || i > SORT_OVC_NBYTES (ra) || i > SORT_OVC_NBYTES (rb))
    {
      return sort_mt_keys (t, a, b);
    }
#if !defined(NDEBUG)
  if (!t->gone[a] && !t->gone[b])
    {
      /* the codes order the two as their keys do (a long record carries no code, so one equal to the record before
       * it is not coded SORT_OVC_EQUAL; a comparator that failed, as for an interpolation key, returns 0 with its
       * error) */
      SORTKEY_INFO *key_info = qfile_sort_nk_key_info (t->cmp, t->cmp_arg);
      int k = (*t->cmp) (SORT_MT_DATA (t, a), SORT_MT_DATA (t, b), t->cmp_arg);
      bool long_rec = (t->elem[a].type == REC_BIGONE || t->elem[b].type == REC_BIGONE);
      bool equal_unknown = (MIN (ra, rb) == SORT_OVC_EQUAL && (MAX (ra, rb) & SORT_OVC_UNKNOWN_BIT) && !t->dedup);

      assert ((key_info != NULL && key_info->error != NO_ERROR)
	      || ((k == 0) ? (long_rec || equal_unknown) : ((k < 0) == (ra < rb))));
    }
#endif
  if (ra < rb)
    {
      w = a;
      l = b;
      r = rb;
    }
  else
    {
      w = b;
      l = a;
      r = ra;
    }
  if (i > 1)
    {
      /* two exact codes at the same offset that differ in byte i - 1 of their values: the loser is coded from there
       * against the winner (sort_ovc_rebase ()) */
      d = i - 1;
      t->ovc[l] = SORT_OVC_MAKE (SORT_OVC_OFF (r) + d, SORT_OVC_NBYTES (r) - d, SORT_OVC_VALUE (r) << (8 * d));
      assert (t->ovc[l] == sort_ovc_rebase (r, (w == a) ? ra : rb, false));
    }
  /* else the loser is greater than the record where the winner is equal to it (or the winner is the record, or they
   * differ in the first byte of their values): its code stands */
  return w;
}

/*
 * sort_mt_check_stream () - when the head of the winner is the first record of its page: whether the last record of
 *   the page is not greater than the smallest of the other heads (those on the way from its leaf to the top, coded
 *   against it)
 */
static int
sort_mt_check_stream (SORT_MERGE_TREE * t)
{
  int w = t->node[0], s = -1, n, l, c;
  char **last;

  t->stream = false;
  if (t->gone[w] || t->act_slot[w] != 0 || t->last_slot[w] <= 1)
    {
      return NO_ERROR;
    }
  for (n = (w + t->k) >> 1; n > 0; n >>= 1)
    {
      l = t->node[n];
      if (t->gone[l])
	{
	  continue;
	}
      if (s >= 0)
	{
	  c = sort_ovc_cmp (t->ovc[l], t->ovc[s]);
	  if (c == 0)
	    {
	      c = (*t->cmp) (SORT_MT_DATA (t, l), SORT_MT_DATA (t, s), t->cmp_arg);
	    }
	  if (c >= 0)
	    {
	      continue;
	    }
	}
      s = l;
    }
  if (s < 0)
    {
      /* the only run left */
      return NO_ERROR;
    }

  if (sort_spage_get_record (t->page[w], (INT16) (t->last_slot[w] - 1), t->last_elem, PEEK) != S_SUCCESS)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
      return ER_SORT_TEMP_PAGE_CORRUPTED;
    }
  if (t->last_elem->type == REC_BIGONE)
    {
      if (sort_retrieve_longrec (t->thread_p, t->last_elem, t->last_long) == NULL)
	{
	  ASSERT_ERROR_AND_SET (c);
	  return c;
	}
      last = &t->last_long->data;
    }
  else
    {
      last = &t->last_elem->data;
    }
  if ((*t->cmp) (last, SORT_MT_DATA (t, s), t->cmp_arg) <= 0)
    {
      t->stream = true;
      t->stream_ovc = SORT_OVC_EQUAL;
    }
  return NO_ERROR;
}

/*
 * sort_mt_init () - the first matches of the heads of the runs being merged
 */
static int
sort_mt_init (SORT_MERGE_TREE * t, int k)
{
  int win[2 * SORT_MAX_HALF_FILES];
  int i, n, w;
  SORT_OVC c;

  assert (k >= 1 && k <= SORT_MAX_HALF_FILES);
  t->k = k;
  t->stream = false;
  for (i = 0; i < k; i++)
    {
      /* the first record of a run is coded against an empty key, as the other first records are (or unknown) */
      c = t->use_ovc ? sort_ovc_get (&t->elem[i]) : SORT_OVC_UNKNOWN (0);
      t->ovc[i] = (c & SORT_OVC_FIRST) ? (c & ~SORT_OVC_FIRST) : SORT_OVC_UNKNOWN (0);
      t->gone[i] = false;
      win[k + i] = i;
    }
  for (n = k - 1; n > 0; n--)
    {
      w = sort_mt_play (t, win[2 * n], win[2 * n + 1]);
      t->node[n] = (w == win[2 * n]) ? win[2 * n + 1] : win[2 * n];
      win[n] = w;
    }
  t->node[0] = (k > 1) ? win[1] : 0;
  return sort_mt_check_stream (t);
}

/*
 * sort_mt_stream_end () - the last record of the winner's page, just output while stream: code the other heads on the
 *   way from its leaf to the top against it (they are coded against its head when stream was set)
 */
static void
sort_mt_stream_end (SORT_MERGE_TREE * t)
{
  int w = t->node[0], n, l, c;
  bool equal;

  assert (t->stream);
  t->stream = false;
  for (n = (w + t->k) >> 1; n > 0; n >>= 1)
    {
      l = t->node[n];
      if (t->gone[l])
	{
	  continue;
	}
      equal = false;
      c = sort_ovc_cmp (t->stream_ovc, t->ovc[l]);
      if (c == 0)
	{
	  c = (*t->cmp) (SORT_MT_DATA (t, w), SORT_MT_DATA (t, l), t->cmp_arg);
	  equal = (c == 0);
	}
      if (c > 0)
	{
	  /* the check of the page said otherwise */
	  assert (false);
	  t->ovc[l] = SORT_OVC_UNKNOWN (0);
	  continue;
	}
      t->ovc[l] = sort_ovc_rebase (t->ovc[l], t->stream_ovc, equal);
    }
}

/*
 * sort_mt_next () - the winner's run gave its next record (in elem[w]), or ended: find the winner
 *   The caller ends a stream (sort_mt_stream_end ()) when it outputs the last record of the page.
 */
static int
sort_mt_next (SORT_MERGE_TREE * t, bool ended)
{
  int w = t->node[0], cand, n, l, x;
  SORT_OVC c;

  if (ended)
    {
      assert (!t->stream);
      t->gone[w] = true;
      t->ovc[w] = SORT_OVC_GONE;
    }
  else
    {
      c = t->use_ovc ? sort_ovc_get (&t->elem[w]) : SORT_OVC_UNKNOWN (0);
      if (c & SORT_OVC_FIRST)
	{
	  /* the first record of a run read after others (a parallel merge starts within a run) */
	  c = SORT_OVC_UNKNOWN (0);
	}
      if (t->stream)
	{
	  /* not greater than the others, as the head when stream was set */
	  t->ovc[w] = c;
	  t->stream_ovc = sort_ovc_compose (t->stream_ovc, c);
	  return NO_ERROR;
	}
      t->ovc[w] = c;
    }
  for (cand = w, n = (w + t->k) >> 1; n > 0; n >>= 1)
    {
      l = t->node[n];
      x = sort_mt_play (t, cand, l);
      t->node[n] = (x == cand) ? l : cand;
      cand = x;
    }
  t->node[0] = cand;
  if (t->act_slot[cand] != 0)
    {
      /* not the first record of its page */
      return NO_ERROR;
    }
  return sort_mt_check_stream (t);
}

/*
 * sort_exphase_merge_elim_dup () -
 *   return:
 *   sort_param(in):
 */
static int
sort_exphase_merge_elim_dup (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param)
{
  /* Variables for input files */
  int act_infiles;		/* How many of input files are active */
  int pre_act_infiles;		/* Number of active input files in the previous iteration */
  int in_sectsize;		/* Size of section allocated to each active input file (in terms of number of buffers
				 * it contains) */
  int read_pages;		/* Number of pages read in to fill the input buffer */
  int in_act_bufno[SORT_MAX_HALF_FILES];	/* Active buffer in the input section */
  int in_last_buf[SORT_MAX_HALF_FILES];	/* Last full buffer of the input section */
  int act_slot[SORT_MAX_HALF_FILES];	/* Active slot of the active buffer of input section */
  int last_slot[SORT_MAX_HALF_FILES];	/* Last slot of the active buffer of the input section */

  char *in_sectaddr[SORT_MAX_HALF_FILES];	/* Beginning address of each input section */
  char *in_cur_bufaddr[SORT_MAX_HALF_FILES];	/* Address of the current buffer in each input section */

  /* Variables for output file */
  int out_half;			/* Which half of temp files is for output */
  int cur_outfile;		/* Index for output file recieving new run */
  int out_sectsize;		/* Size of the output section (in terms of number of buffer it contains) */
  int out_act_bufno;		/* Active buffer in the output section */
  int out_runsize;		/* Total pages output for the run being produced */
  char *out_sectaddr;		/* Beginning address of the output section */
  char *out_cur_bufaddr;	/* Address of the current buffer in the output section */

  /* Smallest element pointers (one for each active input file) pointing to the active temp records. If the input file
   * becomes inactive (all input is exhausted), its smallest element pointer is set to NULL */
  RECDES smallest_elem_ptr[SORT_MAX_HALF_FILES];
  RECDES long_recdes[SORT_MAX_HALF_FILES];

  int cur_page[2 * SORT_MAX_HALF_FILES];	/* Current page of each temp file */
  int num_runs;			/* Number of output runs to be produced in this stage of the merging phase; */
  int big_index;
  int error;
  int i, j;
  int temp;
  int min;
  int len;
  bool very_last_run = false;
  int act;
  int cp_pages;
  int cmp;

  SORT_CMP_FUNC *compare;
  void *compare_arg;

  /* the runs carry offset-value codes: the records are picked with a tree of losers */
  bool use_tree = (sort_param->ovc_on && (sort_param->ovc_tree || sort_param->nk_off));
  SORT_MERGE_TREE mt;
  long out_nrecs = 0;		/* the records output to the run */

  SORT_REC_LIST sr_list[SORT_MAX_HALF_FILES], *min_p = NULL, *s, *p;
  int tmp_var;
  RECDES last_elem_ptr;		/* last element pointer in one page of input section */
  RECDES last_long_recdes;

  /* >0 : must find minimum record <0 : last element in the current input section is minimum record. no need to find
   * min record =0 : last element in the current input section is duplicated min record. no need to find min record
   * except last element */
  int last_elem_cmp;

  char **data1, **data2;
  SORT_REC *sort_rec;
  int first_run;

  error = NO_ERROR;

  compare = sort_param->cmp_fn;
  compare_arg = sort_param->cmp_arg;

  memset (&mt, 0, sizeof (mt));
  mt.thread_p = thread_p;
  mt.use_ovc = use_tree;
  mt.dedup = true;
  mt.elem = smallest_elem_ptr;
  mt.longrec = long_recdes;
  mt.page = in_cur_bufaddr;
  mt.act_slot = act_slot;
  mt.last_slot = last_slot;
  mt.last_elem = &last_elem_ptr;
  mt.last_long = &last_long_recdes;
  mt.cmp = compare;
  mt.cmp_arg = compare_arg;

  for (i = 0; i < SORT_MAX_HALF_FILES; i++)
    {
      in_act_bufno[i] = 0;
      in_last_buf[i] = 0;
      act_slot[i] = 0;
      last_slot[i] = 0;
      in_sectaddr[i] = NULL;
      in_cur_bufaddr[i] = NULL;

      smallest_elem_ptr[i].data = NULL;
      smallest_elem_ptr[i].area_size = 0;

      long_recdes[i].data = NULL;
      long_recdes[i].area_size = 0;
    }

  last_elem_ptr.data = NULL;
  last_elem_ptr.area_size = 0;

  last_long_recdes.data = NULL;
  last_long_recdes.area_size = 0;

  for (i = 0; i < (int) DIM (cur_page); i++)
    {
      cur_page[i] = 0;
    }

  if (sort_param->in_half == 0)
    {
      out_half = sort_param->half_files;
    }
  else
    {
      out_half = 0;
    }

  /* OUTER LOOP */
  /* While there are more than one input files with different runs to merge */
  while ((act_infiles = sort_get_numpages_of_active_infiles (sort_param)) > 1)
    {
      /* Check if output files has enough pages; if not allocate new pages */
      error = sort_checkalloc_numpages_of_outfiles (thread_p, sort_param);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto bailout;
	}

      /* Initialize the current pages of all temp files to 0 */
      for (i = 0; i < sort_param->tot_tempfiles; i++)
	{
	  cur_page[i] = 0;
	}

      /* Distribute the internal memory to the input and output sections */
      in_sectsize = sort_find_inbuf_size (sort_param->tot_buffers, act_infiles);
      out_sectsize = sort_param->tot_buffers - in_sectsize * act_infiles;

      /* Set the address of each input section */
      for (i = 0; i < act_infiles; i++)
	{
	  in_sectaddr[i] = sort_param->internal_memory + (i * in_sectsize * DB_PAGESIZE);
	}

      /* Set the address of output section */
      out_sectaddr = sort_param->internal_memory + (act_infiles * in_sectsize * DB_PAGESIZE);

      cur_outfile = out_half;

      /* Find how many runs will be produced in this iteration */
      num_runs = 0;
      for (i = sort_param->in_half; i < sort_param->in_half + act_infiles; i++)
	{
	  len = sort_get_num_file_contents (&sort_param->file_contents[i]);
	  if (len > num_runs)
	    {
	      num_runs = len;
	    }
	}

      if (num_runs == 1)
	{
	  very_last_run = true;
	}

      /* PRODUCE RUNS */

      for (j = num_runs; j > 0; j--)
	{
	  if (!very_last_run && (j == 1))
	    {
	      /* Last iteration of the outer loop ; some of the input files might have become empty. */

	      pre_act_infiles = act_infiles;
	      act_infiles = sort_get_numpages_of_active_infiles (sort_param);
	      if (act_infiles != pre_act_infiles)
		{
		  /* Some of the active input files became inactive */

		  if (act_infiles == 1)
		    {
		      /*
		       * There is only one active input file (i.e. there is
		       * only one input run to produce the output run). So,
		       * there is no need to perform the merging actions. All
		       * needed is to copy this input run to the current output
		       * file.
		       */

		      act = -1;

		      /* Find which input file contains this last input run */
		      for (i = sort_param->in_half; i < (sort_param->in_half + pre_act_infiles); i++)
			{
			  if (sort_param->file_contents[i].first_run != -1)
			    {
			      act = i;
			      break;
			    }
			}

		      if (act == -1)
			{
			  goto bailout;
			}

		      first_run = sort_param->file_contents[act].first_run;
		      cp_pages = sort_param->file_contents[act].num_pages[first_run];

		      error = sort_run_add_new (&sort_param->file_contents[cur_outfile], cp_pages);
		      if (error != NO_ERROR)
			{
			  goto bailout;
			}

		      sort_run_remove_first (&sort_param->file_contents[act]);

		      /* Use the whole internal_memory area as both the input and output buffer areas. */
		      while (cp_pages > 0)
			{
			  if (cp_pages > sort_param->tot_buffers)
			    {
			      read_pages = sort_param->tot_buffers;
			    }
			  else
			    {
			      read_pages = cp_pages;
			    }

			  error =
			    sort_read_area (thread_p, &sort_param->temp[act], &sort_param->temp_cursor[act],
					    cur_page[act], read_pages, sort_param->internal_memory);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }

			  cur_page[act] += read_pages;
			  error =
			    sort_write_area (thread_p, &sort_param->temp[cur_outfile],
					     &sort_param->temp_cursor[cur_outfile], cur_page[cur_outfile], read_pages,
					     sort_param->internal_memory, sort_param->tde_encrypted);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }

			  cur_page[cur_outfile] += read_pages;
			  cp_pages -= read_pages;
			}

		      /* Skip the remaining operations of the PRODUCE RUNS loop */
		      continue;
		    }
		  else
		    {
		      /* There are more than one active input files; redistribute buffers */
		      in_sectsize = sort_find_inbuf_size (sort_param->tot_buffers, act_infiles);
		      out_sectsize = sort_param->tot_buffers - in_sectsize * act_infiles;

		      /* Set the address of each input section */
		      for (i = 0; i < act_infiles; i++)
			{
			  in_sectaddr[i] = sort_param->internal_memory + (i * in_sectsize * DB_PAGESIZE);
			}

		      /* Set the address of output section */
		      out_sectaddr = sort_param->internal_memory + (act_infiles * in_sectsize * DB_PAGESIZE);
		    }
		}
	    }

	  /* PRODUCE A NEW RUN */

	  /* INITIALIZE INPUT SECTIONS AND INPUT VARIABLES */
	  for (i = 0; i < act_infiles; i++)
	    {
	      big_index = sort_param->in_half + i;
	      first_run = sort_param->file_contents[big_index].first_run;
	      read_pages = sort_param->file_contents[big_index].num_pages[first_run];

	      if (in_sectsize < read_pages)
		{
		  read_pages = in_sectsize;
		}

	      error =
		sort_read_area (thread_p, &sort_param->temp[big_index], &sort_param->temp_cursor[big_index],
				cur_page[big_index], read_pages, in_sectaddr[i]);
	      if (error != NO_ERROR)
		{
		  goto bailout;
		}

	      /* Increment the current page of this input_file */
	      cur_page[big_index] += read_pages;

	      first_run = sort_param->file_contents[big_index].first_run;
	      sort_param->file_contents[big_index].num_pages[first_run] -= read_pages;

	      /* Initialize input variables */
	      in_cur_bufaddr[i] = in_sectaddr[i];
	      in_act_bufno[i] = 0;
	      in_last_buf[i] = read_pages;
	      act_slot[i] = 0;
	      last_slot[i] = sort_spage_get_numrecs (in_cur_bufaddr[i]);

	      if (sort_spage_get_record (in_cur_bufaddr[i], act_slot[i], &smallest_elem_ptr[i], PEEK) != S_SUCCESS)
		{
		  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
		  error = ER_SORT_TEMP_PAGE_CORRUPTED;
		  goto bailout;
		}

	      /* If this is a long record retrieve it */
	      if (smallest_elem_ptr[i].type == REC_BIGONE)
		{
		  if (sort_retrieve_longrec (thread_p, &smallest_elem_ptr[i], &long_recdes[i]) == NULL)
		    {
		      ASSERT_ERROR ();
		      error = er_errid ();
		      goto bailout;
		    }
		}
	    }

	  if (use_tree)
	    {
	      error = sort_mt_init (&mt, act_infiles);
	      if (error != NO_ERROR)
		{
		  goto bailout;
		}
	    }
	  else
	    {
	      /* linkage & init nodes */
	      for (i = 0, p = sr_list; i < (act_infiles - 1); p = p->next)
		{
		  p->next = (SORT_REC_LIST *) ((char *) p + sizeof (SORT_REC_LIST));
		  p->rec_pos = i++;
		  p->is_duplicated = false;
		}

	      p->next = NULL;
	      p->rec_pos = i;
	      p->is_duplicated = false;

	      /* sort sr_list */
	      for (s = sr_list; s; s = s->next)
		{
		  for (p = s->next; p; p = p->next)
		    {
		      /* compare s, p */
		      data1 = ((smallest_elem_ptr[s->rec_pos].type == REC_BIGONE)
			       ? &(long_recdes[s->rec_pos].data) : &(smallest_elem_ptr[s->rec_pos].data));

		      data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
			       ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

		      cmp = (*compare) (data1, data2, compare_arg);
		      if (cmp > 0)
			{
			  /* swap s, p's rec_pos */
			  tmp_var = s->rec_pos;
			  s->rec_pos = p->rec_pos;
			  p->rec_pos = tmp_var;
			}
		    }
		}

	      /* find duplicate */
	      for (s = sr_list; s && s->next; s = s->next)
		{
		  p = s->next;

		  data1 = ((smallest_elem_ptr[s->rec_pos].type == REC_BIGONE)
			   ? &(long_recdes[s->rec_pos].data) : &(smallest_elem_ptr[s->rec_pos].data));

		  data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
			   ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

		  cmp = (*compare) (data1, data2, compare_arg);
		  if (cmp == 0)
		    {
		      p->is_duplicated = true;
		    }
		}

	      /* set min_p to point the minimum record */
	      min_p = sr_list;	/* min_p->rec_pos is the min record */

	      /* last element comparison */
	      last_elem_cmp = 1;
	      p = min_p->next;	/* second smallest element */

	      if (p)
		{
		  /* STEP 1: get last_elem */
		  if (sort_spage_get_record (in_cur_bufaddr[min_p->rec_pos], (last_slot[min_p->rec_pos] - 1),
					     &last_elem_ptr, PEEK) != S_SUCCESS)
		    {
		      error = ER_SORT_TEMP_PAGE_CORRUPTED;
		      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
		      goto bailout;
		    }

		  /* if this is a long record, retrieve it */
		  if (last_elem_ptr.type == REC_BIGONE)
		    {
		      if (sort_retrieve_longrec (thread_p, &last_elem_ptr, &last_long_recdes) == NULL)
			{
			  ASSERT_ERROR ();
			  error = er_errid ();
			  goto bailout;
			}
		    }

		  /* STEP 2: compare last, p */
		  data1 = ((last_elem_ptr.type == REC_BIGONE) ? &(last_long_recdes.data) : &(last_elem_ptr.data));

		  data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
			   ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

		  last_elem_cmp = (*compare) (data1, data2, compare_arg);
		}
	    }

	  /* INITIALIZE OUTPUT SECTION AND OUTPUT VARIABLES */
	  out_act_bufno = 0;
	  out_cur_bufaddr = out_sectaddr;
	  for (i = 0; i < out_sectsize; i++)
	    {
	      /* Initialize each buffer to contain a slotted page */
	      sort_spage_initialize (out_sectaddr + (i * DB_PAGESIZE), UNANCHORED_KEEP_SEQUENCE, MAX_ALIGNMENT);
	    }

	  /* Initialize the size of next run to zero */
	  out_runsize = 0;
	  out_nrecs = 0;

	  /* In parallel sort, put_fn will be performed by the parent thread. save last file index. */
	  if (very_last_run && SORT_IS_PARALLEL (sort_param))
	    {
	      sort_param->px_result_file_idx = cur_outfile;
	    }

	  for (;;)
	    {
	      /* OUTPUT A RECORD */

	      /* FIND MINIMUM RECORD IN THE INPUT AREA */
	      min = use_tree ? mt.node[0] : min_p->rec_pos;

	      /* min_p->is_duplicated == 1 then skip duplicated sort_key record; with the tree, a record equal to the one
	       * output before it is coded SORT_OVC_EQUAL against it (the codes of the runs, the matches) */
	      if (use_tree ? !(out_nrecs > 0 && SORT_OVC_KIND (mt.ovc[min]) == SORT_OVC_KIND_EQUAL) :
		  min_p->is_duplicated == false)
		{
		  /* we found first unique sort_key record */

		  if (very_last_run && !SORT_IS_PARALLEL (sort_param))
		    {
		      /* OUTPUT THE RECORD */
		      /* Obtain the output record for this temporary record */
		      if (smallest_elem_ptr[min].type == REC_BIGONE)
			{
			  error = (*sort_param->put_fn) (thread_p, &long_recdes[min], sort_param->put_arg);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }
			}
		      else
			{
			  sort_rec = (SORT_REC *) (smallest_elem_ptr[min].data);
			  /* cut-off link used in Internal Sort */
			  sort_rec->next = NULL;
			  error = (*sort_param->put_fn) (thread_p, &smallest_elem_ptr[min], sort_param->put_arg);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }
			}
		    }
		  else
		    {
		      /* OUTPUT THE MINIMUM RECORD TO THE OUTPUT AREA */

		      /* Insert this record to the output area */
		      if (use_tree)
			{
			  /* its code against the record output before it */
			  sort_ovc_put (&smallest_elem_ptr[min],
					(out_nrecs == 0) ? (mt.ovc[min] | SORT_OVC_FIRST) : mt.ovc[min]);
			}
		      if (sort_spage_insert (out_cur_bufaddr, &smallest_elem_ptr[min]) == NULL_SLOTID)
			{
			  /* Current output buffer is full */

			  if (++out_act_bufno < out_sectsize)
			    {
			      /* There is another buffer in the output section; so insert the new record there */
			      out_cur_bufaddr += DB_PAGESIZE;

			      if (sort_spage_insert (out_cur_bufaddr, &smallest_elem_ptr[min]) == NULL_SLOTID)
				{
				  /*
				   * Slotted page module refuses to insert a
				   * short size record (a temporary record that
				   * was already in a slotted page) to an empty
				   * page. This should never happen.
				   */
				  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
				  error = ER_GENERIC_ERROR;
				  goto bailout;
				}
			    }
			  else
			    {
			      /* Output section is full */

			      /* Flush output section */
			      error =
				sort_write_area (thread_p, &sort_param->temp[cur_outfile],
						 &sort_param->temp_cursor[cur_outfile], cur_page[cur_outfile],
						 out_sectsize, out_sectaddr, sort_param->tde_encrypted);
			      if (error != NO_ERROR)
				{
				  goto bailout;
				}
			      cur_page[cur_outfile] += out_sectsize;
			      out_runsize += out_sectsize;

			      /* Initialize output section and output variables */
			      out_act_bufno = 0;
			      out_cur_bufaddr = out_sectaddr;
			      for (i = 0; i < out_sectsize; i++)
				{
				  /* Initialize each buffer to contain a slotted page */
				  sort_spage_initialize (out_sectaddr + (i * DB_PAGESIZE), UNANCHORED_KEEP_SEQUENCE,
							 MAX_ALIGNMENT);
				}

			      if (sort_spage_insert (out_cur_bufaddr, &smallest_elem_ptr[min]) == NULL_SLOTID)
				{
				  /*
				   * Slotted page module refuses to insert a
				   * short size record (a temporary record that
				   * was already in a slotted page) to an empty
				   * page. This should never happen.
				   */
				  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
				  error = ER_GENERIC_ERROR;
				  goto bailout;
				}
			    }
			}
		    }
		  out_nrecs++;
		}
	      else
		{
		  /* skip output the duplicated record to the output area */
		  ;
		}

	      if (use_tree && mt.stream && act_slot[min] + 1 >= last_slot[min])
		{
		  /* the last record of the page that was not greater than the other heads */
		  sort_mt_stream_end (&mt);
		}

	      /* PROCEED THE smallest_elem_ptr[min] TO NEXT RECORD */
	      if (++act_slot[min] >= last_slot[min])
		{
		  /* The current input page is finished */

		  last_elem_cmp = 1;

		  if (++in_act_bufno[min] < in_last_buf[min])
		    {
		      /* Switch to the next page in the input buffer */
		      in_cur_bufaddr[min] = in_sectaddr[min] + in_act_bufno[min] * DB_PAGESIZE;
		    }
		  else
		    {		/* The input section is finished */
		      int frun;

		      big_index = sort_param->in_half + min;
		      frun = sort_param->file_contents[big_index].first_run;

		      if (sort_param->file_contents[big_index].num_pages[frun])
			{
			  /* There are still some pages in the current input run */

			  in_cur_bufaddr[min] = in_sectaddr[min];

			  read_pages = sort_param->file_contents[big_index].num_pages[frun];
			  if (in_sectsize < read_pages)
			    {
			      read_pages = in_sectsize;
			    }

			  in_last_buf[min] = read_pages;

			  error =
			    sort_read_area (thread_p, &sort_param->temp[big_index], &sort_param->temp_cursor[big_index],
					    cur_page[big_index], read_pages, in_cur_bufaddr[min]);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }

			  /* Increment the current page of this input_file */
			  cur_page[big_index] += read_pages;

			  in_act_bufno[min] = 0;

			  frun = sort_param->file_contents[big_index].first_run;
			  sort_param->file_contents[big_index].num_pages[frun] -= read_pages;
			}
		      else
			{
			  /* Current input run on this input file has finished */
			  if (use_tree)
			    {
			      error = sort_mt_next (&mt, true);
			      if (error != NO_ERROR)
				{
				  goto bailout;
				}
			      if (mt.gone[mt.node[0]])
				{
				  break;
				}
			      continue;
			    }
			  min_p = min_p->next;

			  if (min_p == NULL)
			    {
			      /* all "smallest_elem_ptr" are NULL; so break */
			      break;
			    }
			  else
			    {
			      /* Don't try to get the next record on this input section */
			      continue;
			    }
			}
		    }

		  act_slot[min] = 0;
		  last_slot[min] = sort_spage_get_numrecs (in_cur_bufaddr[min]);
		}

	      if (sort_spage_get_record (in_cur_bufaddr[min], act_slot[min], &smallest_elem_ptr[min], PEEK) !=
		  S_SUCCESS)
		{
		  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
		  error = ER_SORT_TEMP_PAGE_CORRUPTED;
		  goto bailout;
		}

	      /* If this is a long record retrieve it */
	      if (smallest_elem_ptr[min].type == REC_BIGONE)
		{
		  if (sort_retrieve_longrec (thread_p, &smallest_elem_ptr[min], &long_recdes[min]) == NULL)
		    {
		      ASSERT_ERROR ();
		      error = er_errid ();
		      goto bailout;
		    }
		}

	      if (use_tree)
		{
		  ;
		}
	      else if ((act_slot[min_p->rec_pos] == last_slot[min_p->rec_pos] - 1) && (last_elem_cmp == 0))
		{
		  /* last duplicated element in input section page enters */
		  min_p->is_duplicated = true;
		}
	      else
		{
		  min_p->is_duplicated = false;
		}

	      /* find minimum */
	      if (use_tree)
		{
		  error = sort_mt_next (&mt, false);
		  if (error != NO_ERROR)
		    {
		      goto bailout;
		    }
		}
	      else if (last_elem_cmp <= 0)
		{
		  /* already found min */
		  ;
		}
	      else
		{
		  for (s = min_p; s; s = s->next)
		    {
		      p = s->next;
		      if (p == NULL)
			{
			  /* there is only one record */
			  break;
			}

		      /* compare s, p */
		      data1 = ((smallest_elem_ptr[s->rec_pos].type == REC_BIGONE)
			       ? &(long_recdes[s->rec_pos].data) : &(smallest_elem_ptr[s->rec_pos].data));

		      data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
			       ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

		      cmp = (*compare) (data1, data2, compare_arg);
		      if (cmp > 0)
			{
			  /* swap s, p's rec_pos */
			  tmp_var = s->rec_pos;
			  s->rec_pos = p->rec_pos;
			  p->rec_pos = tmp_var;

			  /* swap s, p's is_duplicated */
			  tmp_var = (int) s->is_duplicated;
			  s->is_duplicated = p->is_duplicated;
			  p->is_duplicated = (bool) tmp_var;
			}
		      else
			{
			  if (cmp == 0)
			    {
			      p->is_duplicated = true;	/* duplicated */
			    }

			  /* sr_list is completely sorted */
			  break;
			}
		    }

		  /* new input page is entered */
		  if (act_slot[min_p->rec_pos] == 0)
		    {
		      /* last element comparison */
		      p = min_p->next;	/* second smallest element */
		      if (p)
			{
			  /* STEP 1: get last_elem */
			  if (sort_spage_get_record (in_cur_bufaddr[min_p->rec_pos], (last_slot[min_p->rec_pos] - 1),
						     &last_elem_ptr, PEEK) != S_SUCCESS)
			    {
			      error = ER_SORT_TEMP_PAGE_CORRUPTED;
			      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
			      goto bailout;
			    }

			  /* if this is a long record, retrieve it */
			  if (last_elem_ptr.type == REC_BIGONE)
			    {
			      if (sort_retrieve_longrec (thread_p, &last_elem_ptr, &last_long_recdes) == NULL)
				{
				  ASSERT_ERROR ();
				  error = er_errid ();
				  goto bailout;
				}
			    }

			  /* STEP 2: compare last, p */
			  data1 = ((last_elem_ptr.type == REC_BIGONE)
				   ? &(last_long_recdes.data) : &(last_elem_ptr.data));

			  data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
				   ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

			  last_elem_cmp = (*compare) (data1, data2, compare_arg);
			}
		    }
		}
	    }

	  if (!(very_last_run && !SORT_IS_PARALLEL (sort_param)))
	    {
	      /* Flush whatever is left on the output section */
	      out_act_bufno++;	/* Since 0 refers to the first active buffer */

	      error =
		sort_write_area (thread_p, &sort_param->temp[cur_outfile], &sort_param->temp_cursor[cur_outfile],
				 cur_page[cur_outfile], out_act_bufno, out_sectaddr, sort_param->tde_encrypted);
	      if (error != NO_ERROR)
		{
		  goto bailout;
		}

	      cur_page[cur_outfile] += out_act_bufno;
	      out_runsize += out_act_bufno;
	    }

	  /* END UP THIS RUN */

	  /* Remove previous first_run nodes of the file_contents lists of the input files */
	  for (i = sort_param->in_half; i < sort_param->in_half + sort_param->half_files; i++)
	    {
	      sort_run_remove_first (&sort_param->file_contents[i]);
	    }

	  /* Add a new node to the file_contents list of the current output file */
	  error = sort_run_add_new (&sort_param->file_contents[cur_outfile], out_runsize);
	  if (error != NO_ERROR)
	    {
	      goto bailout;
	    }

	  /* Produce a new run */

	  /* Switch to the next out file */
	  if (++cur_outfile >= sort_param->half_files + out_half)
	    {
	      cur_outfile = out_half;
	    }
	}

      /* Exchange input and output file indices */
      temp = sort_param->in_half;
      sort_param->in_half = out_half;
      out_half = temp;
    }

bailout:

  for (i = 0; i < sort_param->half_files; i++)
    {
      if (long_recdes[i].data != NULL)
	{
	  free_and_init (long_recdes[i].data);
	}
    }

  if (last_long_recdes.data)
    {
      free_and_init (last_long_recdes.data);
    }

  return (error == SORT_PUT_STOP) ? NO_ERROR : error;
}

/*
 * sort_put_result_from_tmpfile () - put result from last temp file
 *   return:
 *   sort_param(in): sort parameters
 *
 */
int
sort_put_result_from_tmpfile (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, int start_pagenum)
{
  int tot_pages;
  int current_pages = start_pagenum, read_pages = 0, cur_read_pages = 0;
  int slot_num = 0;
  char *cur_pgptr;
  int result_file_idx = sort_param->px_result_file_idx;
  RECDES record = RECDES_INITIALIZER;
  RECDES long_record = RECDES_INITIALIZER;
  int error = NO_ERROR;
  SORT_REC *sort_rec;
  int tot_rows = 0;

  tot_pages = sort_param->file_contents[result_file_idx].num_pages[0];
  while (tot_pages > 0)
    {
      read_pages = (tot_pages > sort_param->tot_buffers) ? sort_param->tot_buffers : tot_pages;

      error =
	sort_read_area (thread_p, &sort_param->temp[result_file_idx], &sort_param->temp_cursor[result_file_idx],
			current_pages, read_pages, sort_param->internal_memory);
      if (error != NO_ERROR)
	{
	  goto bailout;
	}

      cur_pgptr = sort_param->internal_memory;
      cur_read_pages = read_pages;
      while (cur_read_pages > 0)
	{
	  /* read record from sort temp file */
	  slot_num = sort_spage_get_numrecs (cur_pgptr);
	  tot_rows += slot_num;
	  for (int i = 0; i < slot_num; i++)
	    {
	      if (sort_spage_get_record (cur_pgptr, i, &record, PEEK) != S_SUCCESS)
		{
		  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
		  error = ER_SORT_TEMP_PAGE_CORRUPTED;
		  goto bailout;
		}

	      /* If this is a long record retrieve it */
	      if (record.type == REC_BIGONE)
		{
		  if (sort_retrieve_longrec (thread_p, &record, &long_record) == NULL)
		    {
		      ASSERT_ERROR ();
		      error = er_errid ();
		      goto bailout;
		    }
		}
	      /* write data by put_fn */
	      if (record.type == REC_BIGONE)
		{
		  error = (*sort_param->put_fn) (thread_p, &long_record, sort_param->put_arg);
		  if (error != NO_ERROR)
		    {
		      goto bailout;
		    }
		}
	      else
		{
		  sort_rec = (SORT_REC *) (record.data);
		  /* cut-off link used in Internal Sort */
		  sort_rec->next = NULL;
		  error = (*sort_param->put_fn) (thread_p, &record, sort_param->put_arg);
		  if (error != NO_ERROR)
		    {
		      goto bailout;
		    }
		}
	    }

	  /* Switch to the next page */
	  cur_pgptr += DB_PAGESIZE;

	  cur_read_pages--;
	  current_pages++;
	}
      tot_pages -= read_pages;
    }

bailout:
  if (long_record.data != NULL)
    {
      free_and_init (long_record.data);
    }
  return (error == SORT_PUT_STOP) ? NO_ERROR : error;
}

/*
 * sort_split_last_run () - split last run for parallel works.
 *   return:
 *   px_sort_param(in): px_sort_param
 *   sort_param(in): sort_param
 *
 */
void
sort_split_last_run (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param, SORT_PARAM * sort_param, int parallel_num)
{
  int result_file_idx, total_pages, pages_per_thread, remaining_pages;
  int start_index = 0;
  int cp_pages, read_pages;

  result_file_idx = sort_param->px_result_file_idx = px_sort_param[0].px_result_file_idx;
  total_pages = sort_param->file_contents[result_file_idx].num_pages[0] =
    px_sort_param[0].file_contents[result_file_idx].num_pages[0];
  sort_param->temp[result_file_idx] = px_sort_param[0].temp[result_file_idx];
  file_find_nth_cursor_reset (&sort_param->temp_cursor[result_file_idx]);
  pages_per_thread = total_pages / parallel_num;
  remaining_pages = total_pages % parallel_num;

  for (int i = 0; i < parallel_num; i++)
    {
      px_sort_param[i].px_result_file_idx = 0;
      px_sort_param[i].file_contents[0].num_pages[0] = pages_per_thread + (i < remaining_pages ? 1 : 0);
      px_sort_param[i].file_contents[0].first_run = 0;
      px_sort_param[i].file_contents[0].last_run = 0;
      px_sort_param[i].temp[0] = sort_param->temp[result_file_idx];
      file_find_nth_cursor_reset (&px_sort_param[i].temp_cursor[0]);

      start_index += (i == 0) ? 0 : px_sort_param[i - 1].file_contents[0].num_pages[0];
      px_sort_param[i].file_contents[0].start_index = start_index;

      /* init px_status */
      px_sort_param[i].px_status = PX_PROGRESS;
    }
}

/*
 * sort_exphase_merge () - Merge phase
 *   return:
 *   sort_param(in): sort parameters
 *
 */
static int
sort_exphase_merge (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param)
{
  /* Variables for input files */
  int act_infiles;		/* How many of input files are active */
  int pre_act_infiles;		/* Number of active input files in the previous iteration */
  int in_sectsize;		/* Size of section allocated to each active input file (in terms of number of buffers
				 * it contains) */
  int read_pages;		/* Number of pages read in to fill the input buffer */
  int in_act_bufno[SORT_MAX_HALF_FILES];	/* Active buffer in the input section */
  int in_last_buf[SORT_MAX_HALF_FILES];	/* Last full buffer of the input section */
  int act_slot[SORT_MAX_HALF_FILES];	/* Active slot of the active buffer of input section */
  int last_slot[SORT_MAX_HALF_FILES];	/* Last slot of the active buffer of the input section */

  char *in_sectaddr[SORT_MAX_HALF_FILES];	/* Beginning address of each input section */
  char *in_cur_bufaddr[SORT_MAX_HALF_FILES];	/* Address of the current buffer in each input section */

  /* Variables for output file */
  int out_half;			/* Which half of temp files is for output */
  int cur_outfile;		/* Index for output file recieving new run */
  int out_sectsize;		/* Size of the output section (in terms of number of buffer it contains) */
  int out_act_bufno;		/* Active buffer in the output section */
  int out_runsize;		/* Total pages output for the run being produced */
  char *out_sectaddr;		/* Beginning address of the output section */
  char *out_cur_bufaddr;	/* Address of the current buffer in the output section */

  /* Smallest element pointers (one for each active input file) pointing to the active temp records. If the input file
   * becomes inactive (all input is exhausted), its smallest element pointer is set to NULL */
  RECDES smallest_elem_ptr[SORT_MAX_HALF_FILES];
  RECDES long_recdes[SORT_MAX_HALF_FILES];

  int cur_page[2 * SORT_MAX_HALF_FILES];	/* Current page of each temp file */
  int num_runs;			/* Number of output runs to be produced in this stage of the merging phase; */
  int big_index;
  int error;
  int i, j;
  int temp;
  int min;
  int len;
  bool very_last_run = false;
  int act;
  int cp_pages;

  SORT_CMP_FUNC *compare;
  void *compare_arg;

  /* the runs carry offset-value codes: the records are picked with a tree of losers */
  bool use_tree = (sort_param->ovc_on && (sort_param->ovc_tree || sort_param->nk_off));
  SORT_MERGE_TREE mt;
  long out_nrecs = 0;		/* the records output to the run */

  SORT_REC_LIST sr_list[SORT_MAX_HALF_FILES], *min_p = NULL, *s, *p;
  int tmp_pos;			/* temporary value for rec_pos swapping */
  bool do_swap;			/* rec_pos swapping indicator */

  RECDES last_elem_ptr;		/* last element pointers in one page of input section */
  RECDES last_long_recdes;
  bool last_elem_is_min;	/* false: must find min record true: last element in the current input section is min
				 * record. no need to find min */
  char **data1, **data2;
  SORT_REC *sort_rec;
  int first_run;
  int cmp;

  error = NO_ERROR;

  compare = sort_param->cmp_fn;
  compare_arg = sort_param->cmp_arg;

  memset (&mt, 0, sizeof (mt));
  mt.thread_p = thread_p;
  mt.use_ovc = use_tree;
  mt.dedup = false;
  mt.elem = smallest_elem_ptr;
  mt.longrec = long_recdes;
  mt.page = in_cur_bufaddr;
  mt.act_slot = act_slot;
  mt.last_slot = last_slot;
  mt.last_elem = &last_elem_ptr;
  mt.last_long = &last_long_recdes;
  mt.cmp = compare;
  mt.cmp_arg = compare_arg;

  for (i = 0; i < SORT_MAX_HALF_FILES; i++)
    {
      in_act_bufno[i] = 0;
      in_last_buf[i] = 0;
      act_slot[i] = 0;
      last_slot[i] = 0;
      in_sectaddr[i] = NULL;
      in_cur_bufaddr[i] = NULL;

      smallest_elem_ptr[i].data = NULL;
      smallest_elem_ptr[i].area_size = 0;

      long_recdes[i].data = NULL;
      long_recdes[i].area_size = 0;
    }

  last_elem_ptr.data = NULL;
  last_elem_ptr.area_size = 0;

  last_long_recdes.data = NULL;
  last_long_recdes.area_size = 0;

  for (i = 0; i < (int) DIM (cur_page); i++)
    {
      cur_page[i] = 0;
    }

  if (sort_param->in_half == 0)
    {
      out_half = sort_param->half_files;
    }
  else
    {
      out_half = 0;
    }

  /* OUTER LOOP */

  /* While there are more than one input files with different runs to merge */
  while ((act_infiles = sort_get_numpages_of_active_infiles (sort_param)) > 1)
    {
      if (sort_param->stream_out && sort_is_last_merge (sort_param, act_infiles))
	{
	  /* the stream does the last merge (sort_merge_iter_open ()) */
	  break;
	}

      /* Check if output files has enough pages; if not allocate new pages */
      error = sort_checkalloc_numpages_of_outfiles (thread_p, sort_param);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto bailout;
	}

      /* Initialize the current pages of all temp files to 0 */
      for (i = 0; i < sort_param->tot_tempfiles; i++)
	{
	  cur_page[i] = 0;
	}

      /* Distribute the internal memory to the input and output sections */
      in_sectsize = sort_find_inbuf_size (sort_param->tot_buffers, act_infiles);
      out_sectsize = sort_param->tot_buffers - in_sectsize * act_infiles;

      /* Set the address of each input section */
      for (i = 0; i < act_infiles; i++)
	{
	  in_sectaddr[i] = sort_param->internal_memory + (i * in_sectsize * DB_PAGESIZE);
	}

      /* Set the address of output section */
      out_sectaddr = sort_param->internal_memory + (act_infiles * in_sectsize * DB_PAGESIZE);

      cur_outfile = out_half;

      /* Find how many runs will be produced in this iteration */
      num_runs = 0;
      for (i = sort_param->in_half; i < sort_param->in_half + act_infiles; i++)
	{
	  len = sort_get_num_file_contents (&sort_param->file_contents[i]);
	  if (len > num_runs)
	    {
	      num_runs = len;
	    }
	}

      if (num_runs == 1)
	{
	  very_last_run = true;
	}

      /* PRODUCE RUNS */

      for (j = num_runs; j > 0; j--)
	{
	  if (!very_last_run && (j == 1))
	    {
	      /* LAST RUN OF THIS ITERATION */

	      /* Last iteration of the outer loop ; some of the input files might have become empty. */

	      pre_act_infiles = act_infiles;
	      act_infiles = sort_get_numpages_of_active_infiles (sort_param);
	      if (act_infiles != pre_act_infiles)
		{
		  /* Some of the active input files became inactive */

		  if (act_infiles == 1)
		    {
		      /* ONE ACTIVE INFILE */

		      /*
		       * There is only one active input file (i.e. there is
		       * only one input run to produce the output run). So,
		       * there is no need to perform the merging actions. All
		       * needed is to copy this input run to the current output
		       * file.
		       */
		      act = -1;

		      /* Find which input file contains this last input run */
		      for (i = sort_param->in_half; i < (sort_param->in_half + pre_act_infiles); i++)
			{
			  if (sort_param->file_contents[i].first_run != -1)
			    {
			      act = i;
			      break;
			    }
			}

		      if (act == -1)
			{
			  goto bailout;
			}

		      first_run = sort_param->file_contents[act].first_run;
		      cp_pages = sort_param->file_contents[act].num_pages[first_run];

		      error = sort_run_add_new (&sort_param->file_contents[cur_outfile], cp_pages);
		      if (error != NO_ERROR)
			{
			  goto bailout;
			}
		      sort_run_remove_first (&sort_param->file_contents[act]);

		      /* Use the whole internal_memory area as both the input and output buffer areas. */
		      while (cp_pages > 0)
			{
			  if (cp_pages > sort_param->tot_buffers)
			    {
			      read_pages = sort_param->tot_buffers;
			    }
			  else
			    {
			      read_pages = cp_pages;
			    }

			  error =
			    sort_read_area (thread_p, &sort_param->temp[act], &sort_param->temp_cursor[act],
					    cur_page[act], read_pages, sort_param->internal_memory);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }

			  cur_page[act] += read_pages;
			  error =
			    sort_write_area (thread_p, &sort_param->temp[cur_outfile],
					     &sort_param->temp_cursor[cur_outfile], cur_page[cur_outfile], read_pages,
					     sort_param->internal_memory, sort_param->tde_encrypted);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }

			  cur_page[cur_outfile] += read_pages;
			  cp_pages -= read_pages;
			}

		      /* Skip the remaining operations of the PRODUCE RUNS loop */
		      continue;
		    }
		  else
		    {
		      /* There are more than one active input files; redistribute buffers */
		      in_sectsize = sort_find_inbuf_size (sort_param->tot_buffers, act_infiles);
		      out_sectsize = sort_param->tot_buffers - in_sectsize * act_infiles;

		      /* Set the address of each input section */
		      for (i = 0; i < act_infiles; i++)
			{
			  in_sectaddr[i] = sort_param->internal_memory + (i * in_sectsize * DB_PAGESIZE);
			}

		      /* Set the address of output section */
		      out_sectaddr = sort_param->internal_memory + (act_infiles * in_sectsize * DB_PAGESIZE);
		    }
		}
	    }

	  /* PRODUCE A NEW RUN */

	  /* INITIALIZE INPUT SECTIONS AND INPUT VARIABLES */
	  for (i = 0; i < act_infiles; i++)
	    {
	      big_index = sort_param->in_half + i;
	      first_run = sort_param->file_contents[big_index].first_run;
	      read_pages = sort_param->file_contents[big_index].num_pages[first_run];

	      if (in_sectsize < read_pages)
		{
		  read_pages = in_sectsize;
		}

	      error =
		sort_read_area (thread_p, &sort_param->temp[big_index], &sort_param->temp_cursor[big_index],
				cur_page[big_index], read_pages, in_sectaddr[i]);
	      if (error != NO_ERROR)
		{
		  goto bailout;
		}

	      /* Increment the current page of this input_file */
	      cur_page[big_index] += read_pages;

	      first_run = sort_param->file_contents[big_index].first_run;
	      sort_param->file_contents[big_index].num_pages[first_run] -= read_pages;

	      /* Initialize input variables */
	      in_cur_bufaddr[i] = in_sectaddr[i];
	      in_act_bufno[i] = 0;
	      in_last_buf[i] = read_pages;
	      act_slot[i] = 0;
	      last_slot[i] = sort_spage_get_numrecs (in_cur_bufaddr[i]);

	      if (sort_spage_get_record (in_cur_bufaddr[i], act_slot[i], &smallest_elem_ptr[i], PEEK) != S_SUCCESS)
		{
		  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
		  error = ER_SORT_TEMP_PAGE_CORRUPTED;
		  goto bailout;
		}

	      /* If this is a long record retrieve it */
	      if (smallest_elem_ptr[i].type == REC_BIGONE)
		{
		  if (sort_retrieve_longrec (thread_p, &smallest_elem_ptr[i], &long_recdes[i]) == NULL)
		    {
		      ASSERT_ERROR ();
		      error = er_errid ();
		      goto bailout;
		    }
		}
	    }

	  if (use_tree)
	    {
	      error = sort_mt_init (&mt, act_infiles);
	      if (error != NO_ERROR)
		{
		  goto bailout;
		}
	    }
	  else
	    {
	      for (i = 0, p = sr_list; i < (act_infiles - 1); p = p->next)
		{
		  p->next = (SORT_REC_LIST *) ((char *) p + sizeof (SORT_REC_LIST));
		  p->rec_pos = i++;
		}
	      p->next = NULL;
	      p->rec_pos = i;

	      for (s = sr_list; s; s = s->next)
		{
		  for (p = s->next; p; p = p->next)
		    {
		      do_swap = false;

		      data1 = ((smallest_elem_ptr[s->rec_pos].type == REC_BIGONE)
			       ? &(long_recdes[s->rec_pos].data) : &(smallest_elem_ptr[s->rec_pos].data));

		      data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
			       ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

		      cmp = (*compare) (data1, data2, compare_arg);
		      if (cmp > 0)
			{
			  do_swap = true;
			}

		      if (do_swap)
			{
			  tmp_pos = s->rec_pos;
			  s->rec_pos = p->rec_pos;
			  p->rec_pos = tmp_pos;
			}
		    }
		}

	      /* set min_p to point minimum record */
	      min_p = sr_list;	/* min_p->rec_pos is min record */

	      /* last element comparison */
	      last_elem_is_min = false;
	      p = min_p->next;	/* second smallest element */

	      if (p)
		{
		  /* STEP 1: get last_elem */
		  if (sort_spage_get_record (in_cur_bufaddr[min_p->rec_pos], (last_slot[min_p->rec_pos] - 1),
					     &last_elem_ptr, PEEK) != S_SUCCESS)
		    {
		      error = ER_SORT_TEMP_PAGE_CORRUPTED;
		      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
		      goto bailout;
		    }

		  /* if this is a long record then retrieve it */
		  if (last_elem_ptr.type == REC_BIGONE)
		    {
		      if (sort_retrieve_longrec (thread_p, &last_elem_ptr, &last_long_recdes) == NULL)
			{
			  ASSERT_ERROR ();
			  error = er_errid ();
			  goto bailout;
			}
		    }

		  /* STEP 2: compare last, p */
		  data1 = ((last_elem_ptr.type == REC_BIGONE) ? &(last_long_recdes.data) : &(last_elem_ptr.data));

		  data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
			   ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

		  cmp = (*compare) (data1, data2, compare_arg);
		  if (cmp <= 0)
		    {
		      last_elem_is_min = true;
		    }
		}
	    }

	  /* INITIALIZE OUTPUT SECTION AND OUTPUT VARIABLES */
	  out_act_bufno = 0;
	  out_cur_bufaddr = out_sectaddr;
	  for (i = 0; i < out_sectsize; i++)
	    {
	      /* Initialize each buffer to contain a slotted page */
	      sort_spage_initialize (out_sectaddr + (i * DB_PAGESIZE), UNANCHORED_KEEP_SEQUENCE, MAX_ALIGNMENT);
	    }

	  /* Initialize the size of next run to zero */
	  out_runsize = 0;
	  out_nrecs = 0;

	  /* In parallel sort, put_fn will be performed by the parent thread. save last file index. */
	  if (very_last_run && SORT_IS_PARALLEL (sort_param))
	    {
	      sort_param->px_result_file_idx = cur_outfile;
	    }

	  for (;;)
	    {
	      /* OUTPUT A RECORD */

	      /* FIND MINIMUM RECORD IN THE INPUT AREA */
	      min = use_tree ? mt.node[0] : min_p->rec_pos;

	      if (very_last_run && !SORT_IS_PARALLEL (sort_param))
		{
		  /* OUTPUT THE RECORD */
		  /* Obtain the output record for this temporary record */
		  if (smallest_elem_ptr[min].type == REC_BIGONE)
		    {
		      error = (*sort_param->put_fn) (thread_p, &long_recdes[min], sort_param->put_arg);
		      if (error != NO_ERROR)
			{
			  goto bailout;
			}
		    }
		  else
		    {
		      sort_rec = (SORT_REC *) (smallest_elem_ptr[min].data);
		      /* cut-off link used in Internal Sort */
		      sort_rec->next = NULL;
		      error = (*sort_param->put_fn) (thread_p, &smallest_elem_ptr[min], sort_param->put_arg);
		      if (error != NO_ERROR)
			{
			  goto bailout;
			}
		    }
		}
	      else
		{
		  /* OUTPUT THE MINIMUM RECORD TO THE OUTPUT AREA */

		  /* Insert this record to the output area */
		  if (use_tree)
		    {
		      /* its code against the record output before it */
		      sort_ovc_put (&smallest_elem_ptr[min],
				    (out_nrecs == 0) ? (mt.ovc[min] | SORT_OVC_FIRST) : mt.ovc[min]);
		    }
		  if (sort_spage_insert (out_cur_bufaddr, &smallest_elem_ptr[min]) == NULL_SLOTID)
		    {
		      /* Current output buffer is full */

		      if (++out_act_bufno < out_sectsize)
			{
			  /* There is another buffer in the output section; so insert the new record there */
			  out_cur_bufaddr += DB_PAGESIZE;

			  if (sort_spage_insert (out_cur_bufaddr, &smallest_elem_ptr[min]) == NULL_SLOTID)
			    {
			      /*
			       * Slotted page module refuses to insert a short
			       * size record (a temporary record that was
			       * already in a slotted page) to an empty page.
			       * This should never happen.
			       */
			      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
			      error = ER_GENERIC_ERROR;
			      goto bailout;
			    }
			}
		      else
			{
			  /* Output section is full */
			  /* Flush output section */
			  error =
			    sort_write_area (thread_p, &sort_param->temp[cur_outfile],
					     &sort_param->temp_cursor[cur_outfile], cur_page[cur_outfile], out_sectsize,
					     out_sectaddr, sort_param->tde_encrypted);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }
			  cur_page[cur_outfile] += out_sectsize;
			  out_runsize += out_sectsize;

			  /* Initialize output section and output variables */
			  out_act_bufno = 0;
			  out_cur_bufaddr = out_sectaddr;
			  for (i = 0; i < out_sectsize; i++)
			    {
			      /* Initialize each buffer to contain a slotted page */
			      sort_spage_initialize (out_sectaddr + (i * DB_PAGESIZE), UNANCHORED_KEEP_SEQUENCE,
						     MAX_ALIGNMENT);
			    }

			  if (sort_spage_insert (out_cur_bufaddr, &smallest_elem_ptr[min]) == NULL_SLOTID)
			    {
			      /*
			       * Slotted page module refuses to insert a short
			       * size record (a temporary record that was
			       * already in a slotted page) to an empty page.
			       * This should never happen.
			       */
			      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
			      error = ER_GENERIC_ERROR;
			      goto bailout;
			    }
			}
		    }
		}
	      out_nrecs++;

	      if (use_tree && mt.stream && act_slot[min] + 1 >= last_slot[min])
		{
		  /* the last record of the page that was not greater than the other heads */
		  sort_mt_stream_end (&mt);
		}

	      /* PROCEED THE smallest_elem_ptr[min] TO NEXT RECORD */
	      if (++act_slot[min] >= last_slot[min])
		{
		  /* The current input page is finished */

		  last_elem_is_min = false;

		  if (++in_act_bufno[min] < in_last_buf[min])
		    {
		      /* Switch to the next page in the input buffer */
		      in_cur_bufaddr[min] = in_sectaddr[min] + in_act_bufno[min] * DB_PAGESIZE;
		    }
		  else
		    {
		      /* The input section is finished */
		      big_index = sort_param->in_half + min;
		      first_run = sort_param->file_contents[big_index].first_run;
		      if (sort_param->file_contents[big_index].num_pages[first_run])
			{
			  /* There are still some pages in the current input run */

			  in_cur_bufaddr[min] = in_sectaddr[min];

			  read_pages = sort_param->file_contents[big_index].num_pages[first_run];
			  if (in_sectsize < read_pages)
			    {
			      read_pages = in_sectsize;
			    }

			  in_last_buf[min] = read_pages;

			  error =
			    sort_read_area (thread_p, &sort_param->temp[big_index], &sort_param->temp_cursor[big_index],
					    cur_page[big_index], read_pages, in_cur_bufaddr[min]);
			  if (error != NO_ERROR)
			    {
			      goto bailout;
			    }

			  /* Increment the current page of this input_file */
			  cur_page[big_index] += read_pages;

			  in_act_bufno[min] = 0;
			  first_run = sort_param->file_contents[big_index].first_run;
			  sort_param->file_contents[big_index].num_pages[first_run] -= read_pages;
			}
		      else
			{
			  /* Current input run on this input file has finished */

			  /* remove current input run in input section. proceed to next minimum record. */
			  if (use_tree)
			    {
			      error = sort_mt_next (&mt, true);
			      if (error != NO_ERROR)
				{
				  goto bailout;
				}
			      if (mt.gone[mt.node[0]])
				{
				  break;
				}
			      continue;
			    }
			  min_p = min_p->next;

			  if (min_p == NULL)
			    {
			      /* all "smallest_elem_ptr" are NULL; so break */
			      break;
			    }
			  else
			    {
			      /* Don't try to get the next record on this input section */
			      continue;
			    }
			}
		    }

		  act_slot[min] = 0;
		  last_slot[min] = sort_spage_get_numrecs (in_cur_bufaddr[min]);
		}

	      if (sort_spage_get_record (in_cur_bufaddr[min], act_slot[min], &smallest_elem_ptr[min], PEEK) !=
		  S_SUCCESS)
		{
		  er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
		  error = ER_SORT_TEMP_PAGE_CORRUPTED;
		  goto bailout;
		}

	      /* If this is a long record retrieve it */
	      if (smallest_elem_ptr[min].type == REC_BIGONE)
		{
		  if (sort_retrieve_longrec (thread_p, &smallest_elem_ptr[min], &long_recdes[min]) == NULL)
		    {
		      ASSERT_ERROR ();
		      error = er_errid ();
		      goto bailout;
		    }
		}

	      /* find minimum */
	      if (use_tree)
		{
		  error = sort_mt_next (&mt, false);
		  if (error != NO_ERROR)
		    {
		      goto bailout;
		    }
		}
	      else if (last_elem_is_min == true)
		{
		  /* already find min */
		  ;
		}
	      else
		{
		  for (s = min_p; s; s = s->next)
		    {
		      p = s->next;
		      if (p == NULL)
			{
			  /* there is only one record */
			  break;
			}

		      do_swap = false;

		      data1 = ((smallest_elem_ptr[s->rec_pos].type == REC_BIGONE)
			       ? &(long_recdes[s->rec_pos].data) : &(smallest_elem_ptr[s->rec_pos].data));

		      data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
			       ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

		      cmp = (*compare) (data1, data2, compare_arg);
		      if (cmp > 0)
			{
			  do_swap = true;
			}

		      if (do_swap)
			{
			  /* swap s, p */
			  tmp_pos = s->rec_pos;
			  s->rec_pos = p->rec_pos;
			  p->rec_pos = tmp_pos;
			}
		      else
			{
			  /* sr_list is completely sorted */
			  break;
			}
		    }

		  /* new input page is entered */
		  if (act_slot[min_p->rec_pos] == 0)
		    {
		      /* last element comparison */
		      p = min_p->next;	/* second smallest element */
		      if (p)
			{
			  /* STEP 1: get last_elem */
			  if (sort_spage_get_record (in_cur_bufaddr[min_p->rec_pos], (last_slot[min_p->rec_pos] - 1),
						     &last_elem_ptr, PEEK) != S_SUCCESS)
			    {
			      error = ER_SORT_TEMP_PAGE_CORRUPTED;
			      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
			      goto bailout;
			    }

			  /* if this is a long record retrieve it */
			  if (last_elem_ptr.type == REC_BIGONE)
			    {
			      if (sort_retrieve_longrec (thread_p, &last_elem_ptr, &last_long_recdes) == NULL)
				{
				  ASSERT_ERROR ();
				  error = er_errid ();
				  goto bailout;
				}
			    }

			  /* STEP 2: compare last, p */
			  data1 =
			    ((last_elem_ptr.type == REC_BIGONE) ? &(last_long_recdes.data) : &(last_elem_ptr.data));

			  data2 = ((smallest_elem_ptr[p->rec_pos].type == REC_BIGONE)
				   ? &(long_recdes[p->rec_pos].data) : &(smallest_elem_ptr[p->rec_pos].data));

			  cmp = (*compare) (data1, data2, compare_arg);
			  if (cmp <= 0)
			    {
			      last_elem_is_min = true;
			    }
			}
		    }
		}
	    }

	  if (!(very_last_run && !SORT_IS_PARALLEL (sort_param)))
	    {
	      /* Flush whatever is left on the output section */

	      out_act_bufno++;	/* Since 0 refers to the first active buffer */
	      error =
		sort_write_area (thread_p, &sort_param->temp[cur_outfile], &sort_param->temp_cursor[cur_outfile],
				 cur_page[cur_outfile], out_act_bufno, out_sectaddr, sort_param->tde_encrypted);
	      if (error != NO_ERROR)
		{
		  goto bailout;
		}
	      cur_page[cur_outfile] += out_act_bufno;
	      out_runsize += out_act_bufno;
	    }

	  /* END UP THIS RUN */

	  /* Remove previous first_run nodes of the file_contents lists of the input files */
	  for (i = sort_param->in_half; i < sort_param->in_half + sort_param->half_files; i++)
	    {
	      sort_run_remove_first (&sort_param->file_contents[i]);
	    }

	  /* Add a new node to the file_contents list of the current output file */
	  error = sort_run_add_new (&sort_param->file_contents[cur_outfile], out_runsize);
	  if (error != NO_ERROR)
	    {
	      goto bailout;
	    }

	  /* PRODUCE A NEW RUN */

	  /* Switch to the next out file */
	  if (++cur_outfile >= sort_param->half_files + out_half)
	    {
	      cur_outfile = out_half;
	    }
	}

      /* Exchange input and output file indices */
      temp = sort_param->in_half;
      sort_param->in_half = out_half;
      out_half = temp;
    }

bailout:

  for (i = 0; i < sort_param->half_files; i++)
    {
      if (long_recdes[i].data != NULL)
	{
	  free_and_init (long_recdes[i].data);
	}
    }

  if (last_long_recdes.data)
    {
      free_and_init (last_long_recdes.data);
    }

  return (error == SORT_PUT_STOP) ? NO_ERROR : error;
}

/* A serial sort read one record at a time: from the sort buffer, or from its last merge (the merges before it run
 * whole). The shapes sort_stream_next () cannot give go to put_fn (sort_stream_drain ()). */
typedef enum
{
  SORT_STREAM_MEMORY,		/* the records are in the sort buffer: no run, or the only run still there */
  SORT_STREAM_LONGREC,		/* the only record is a long one, in a temp file */
  SORT_STREAM_MERGE,		/* the runs are merged */
  SORT_STREAM_OTHER		/* the runs are merged dropping duplicates */
} SORT_STREAM_SHAPE;

#define SORT_STREAM_HEAD(stream, i) \
  (((stream)->elem[i].type == REC_BIGONE) ? &(stream)->longrec[i].data : &(stream)->elem[i].data)

struct sort_stream
{
  SORT_PARAM param;
  SORT_STREAM_SHAPE shape;
  bool ended;

  bool taking_input;		/* sort_stream_begin (): the records come with sort_stream_add () */
  SORT_INPHASE_STATE inphase;

  long pos;			/* SORT_STREAM_MEMORY: the record to give next */

  /* SORT_STREAM_MERGE: the last merge, as sort_exphase_merge () keeps it */
  bool use_tree;		/* with the loser tree; else with the list of the heads in order */
  SORT_MERGE_TREE mt;
  SORT_REC_LIST sr_list[SORT_MAX_HALF_FILES];
  SORT_REC_LIST *min_p;
  bool last_elem_is_min;	/* the last record of the page of the smallest head is not greater than the next head */
  int act_infiles;
  int in_sectsize;
  int pending;			/* the input of the record given last: it moves on when the next one is asked for */
  RECDES elem[SORT_MAX_HALF_FILES];
  RECDES longrec[SORT_MAX_HALF_FILES];
  char *in_sectaddr[SORT_MAX_HALF_FILES];
  char *in_cur_bufaddr[SORT_MAX_HALF_FILES];
  int in_act_bufno[SORT_MAX_HALF_FILES];
  int in_last_buf[SORT_MAX_HALF_FILES];
  int act_slot[SORT_MAX_HALF_FILES];
  int last_slot[SORT_MAX_HALF_FILES];
  int cur_page[SORT_MAX_TOT_FILES];
  RECDES last_elem;
  RECDES last_long;
};

/*
 * sort_is_last_merge () - whether the merge of the active input files is the last one: they hold one run each
 *   return: true or false
 *   act_infiles(in): the active input files
 */
static bool
sort_is_last_merge (SORT_PARAM * sort_param, int act_infiles)
{
  int i;

  for (i = sort_param->in_half; i < sort_param->in_half + act_infiles; i++)
    {
      if (sort_get_num_file_contents (&sort_param->file_contents[i]) > 1)
	{
	  return false;
	}
    }
  return true;
}

/*
 * sort_merge_iter_read () - the head of input i at its active slot, read in its page
 *   return: NO_ERROR or error code
 */
static int
sort_merge_iter_read (THREAD_ENTRY * thread_p, SORT_STREAM * stream, int i)
{
  if (sort_spage_get_record (stream->in_cur_bufaddr[i], stream->act_slot[i], &stream->elem[i], PEEK) != S_SUCCESS)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
      return ER_SORT_TEMP_PAGE_CORRUPTED;
    }
  if (stream->elem[i].type == REC_BIGONE && sort_retrieve_longrec (thread_p, &stream->elem[i], &stream->longrec[i])
      == NULL)
    {
      int error;

      ASSERT_ERROR_AND_SET (error);
      return error;
    }
  return NO_ERROR;
}

/*
 * sort_merge_iter_fill () - read the next pages of the run of input i into its input section
 *   return: NO_ERROR or error code
 */
static int
sort_merge_iter_fill (THREAD_ENTRY * thread_p, SORT_STREAM * stream, int i)
{
  SORT_PARAM *sort_param = &stream->param;
  int big_index = sort_param->in_half + i;
  int first_run = sort_param->file_contents[big_index].first_run;
  int read_pages = MIN (sort_param->file_contents[big_index].num_pages[first_run], stream->in_sectsize);
  int error;

  error = sort_read_area (thread_p, &sort_param->temp[big_index], &sort_param->temp_cursor[big_index],
			  stream->cur_page[big_index], read_pages, stream->in_sectaddr[i]);
  if (error != NO_ERROR)
    {
      return error;
    }
  stream->cur_page[big_index] += read_pages;
  sort_param->file_contents[big_index].num_pages[first_run] -= read_pages;

  stream->in_cur_bufaddr[i] = stream->in_sectaddr[i];
  stream->in_act_bufno[i] = 0;
  stream->in_last_buf[i] = read_pages;
  stream->act_slot[i] = 0;
  stream->last_slot[i] = sort_spage_get_numrecs (stream->in_cur_bufaddr[i]);
  return NO_ERROR;
}

/*
 * sort_merge_iter_open () - start the last merge of the runs: the first pages of each and the first matches
 *   return: NO_ERROR or error code
 */
static int
sort_merge_iter_open (THREAD_ENTRY * thread_p, SORT_STREAM * stream)
{
  SORT_PARAM *sort_param = &stream->param;
  int i, error;

  stream->act_infiles = sort_get_numpages_of_active_infiles (sort_param);
  assert (stream->act_infiles > 1 && stream->act_infiles <= sort_param->half_files);
  assert (sort_is_last_merge (sort_param, stream->act_infiles));

  stream->in_sectsize = sort_find_inbuf_size (sort_param->tot_buffers, stream->act_infiles);
  for (i = 0; i < stream->act_infiles; i++)
    {
      stream->in_sectaddr[i] = sort_param->internal_memory + (i * stream->in_sectsize * DB_PAGESIZE);
      error = sort_merge_iter_fill (thread_p, stream, i);
      if (error == NO_ERROR)
	{
	  error = sort_merge_iter_read (thread_p, stream, i);
	}
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  stream->pending = -1;
  if (stream->use_tree)
    {
      memset (&stream->mt, 0, sizeof (stream->mt));
      stream->mt.thread_p = thread_p;
      stream->mt.use_ovc = true;
      stream->mt.dedup = false;
      stream->mt.elem = stream->elem;
      stream->mt.longrec = stream->longrec;
      stream->mt.page = stream->in_cur_bufaddr;
      stream->mt.act_slot = stream->act_slot;
      stream->mt.last_slot = stream->last_slot;
      stream->mt.last_elem = &stream->last_elem;
      stream->mt.last_long = &stream->last_long;
      stream->mt.cmp = sort_param->cmp_fn;
      stream->mt.cmp_arg = sort_param->cmp_arg;
      return sort_mt_init (&stream->mt, stream->act_infiles);
    }

  for (i = 0; i < stream->act_infiles; i++)
    {
      stream->sr_list[i].next = (i + 1 < stream->act_infiles) ? &stream->sr_list[i + 1] : NULL;
      stream->sr_list[i].rec_pos = i;
    }
  stream->min_p = stream->sr_list;
  sort_merge_iter_order (stream, stream->min_p, false);
  return sort_merge_iter_check_last (thread_p, stream);
}

/*
 * sort_merge_iter_order () - put the heads of the list in order, as sort_exphase_merge () does
 *   from(in): where to start
 *   only_first(in): only the head at from is out of order
 */
static void
sort_merge_iter_order (SORT_STREAM * stream, SORT_REC_LIST * from, bool only_first)
{
  SORT_REC_LIST *s, *p;
  int tmp_pos;

  for (s = from; s; s = s->next)
    {
      for (p = s->next; p; p = p->next)
	{
	  if ((*stream->param.cmp_fn) (SORT_STREAM_HEAD (stream, s->rec_pos), SORT_STREAM_HEAD (stream, p->rec_pos),
				       stream->param.cmp_arg) > 0)
	    {
	      tmp_pos = s->rec_pos;
	      s->rec_pos = p->rec_pos;
	      p->rec_pos = tmp_pos;
	    }
	  else if (only_first)
	    {
	      /* the list is in order */
	      return;
	    }
	  if (only_first)
	    {
	      break;
	    }
	}
    }
}

/*
 * sort_merge_iter_check_last () - whether the last record of the page of the smallest head is not greater than the
 *   second smallest head: then the records up to it come out without comparing
 *   return: NO_ERROR or error code
 */
static int
sort_merge_iter_check_last (THREAD_ENTRY * thread_p, SORT_STREAM * stream)
{
  SORT_REC_LIST *min_p = stream->min_p;
  SORT_REC_LIST *p = min_p->next;
  char **last;

  stream->last_elem_is_min = false;
  if (p == NULL)
    {
      return NO_ERROR;
    }

  if (sort_spage_get_record (stream->in_cur_bufaddr[min_p->rec_pos], (stream->last_slot[min_p->rec_pos] - 1),
			     &stream->last_elem, PEEK) != S_SUCCESS)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_SORT_TEMP_PAGE_CORRUPTED, 0);
      return ER_SORT_TEMP_PAGE_CORRUPTED;
    }
  if (stream->last_elem.type == REC_BIGONE)
    {
      if (sort_retrieve_longrec (thread_p, &stream->last_elem, &stream->last_long) == NULL)
	{
	  int error;

	  ASSERT_ERROR_AND_SET (error);
	  return error;
	}
      last = &stream->last_long.data;
    }
  else
    {
      last = &stream->last_elem.data;
    }

  if ((*stream->param.cmp_fn) (last, SORT_STREAM_HEAD (stream, p->rec_pos), stream->param.cmp_arg) <= 0)
    {
      stream->last_elem_is_min = true;
    }
  return NO_ERROR;
}

/*
 * sort_merge_iter_next () - the next record of the last merge
 *   return: SORT_SUCCESS, SORT_NOMORE_RECS or SORT_ERROR_OCCURRED
 *   rec(out): the record, valid until the next call
 *
 * Note: the record given last stays where it is until this is called again, so its input moves on here, in the order
 *       sort_exphase_merge () moves the input of the record it gave put_fn.
 */
static SORT_STATUS
sort_merge_iter_next (THREAD_ENTRY * thread_p, SORT_STREAM * stream, RECDES * rec)
{
  SORT_PARAM *sort_param = &stream->param;
  SORT_MERGE_TREE *mt = &stream->mt;
  int min = stream->pending;
  int big_index, first_run;

  if (min >= 0)
    {
      stream->pending = -1;

      if (stream->use_tree && mt->stream && stream->act_slot[min] + 1 >= stream->last_slot[min])
	{
	  /* the last record of the page that was not greater than the other heads */
	  sort_mt_stream_end (mt);
	}

      if (++stream->act_slot[min] >= stream->last_slot[min])
	{
	  stream->last_elem_is_min = false;
	  if (++stream->in_act_bufno[min] < stream->in_last_buf[min])
	    {
	      stream->in_cur_bufaddr[min] = stream->in_sectaddr[min] + stream->in_act_bufno[min] * DB_PAGESIZE;
	      stream->act_slot[min] = 0;
	      stream->last_slot[min] = sort_spage_get_numrecs (stream->in_cur_bufaddr[min]);
	    }
	  else
	    {
	      big_index = sort_param->in_half + min;
	      first_run = sort_param->file_contents[big_index].first_run;
	      if (sort_param->file_contents[big_index].num_pages[first_run] == 0)
		{
		  /* the run of this input has ended */
		  if (stream->use_tree)
		    {
		      if (sort_mt_next (mt, true) != NO_ERROR)
			{
			  return SORT_ERROR_OCCURRED;
			}
		      if (mt->gone[mt->node[0]])
			{
			  stream->ended = true;
			  return SORT_NOMORE_RECS;
			}
		    }
		  else
		    {
		      stream->min_p = stream->min_p->next;
		      if (stream->min_p == NULL)
			{
			  stream->ended = true;
			  return SORT_NOMORE_RECS;
			}
		    }
		  goto give;
		}
	      if (sort_merge_iter_fill (thread_p, stream, min) != NO_ERROR)
		{
		  return SORT_ERROR_OCCURRED;
		}
	    }
	}

      if (sort_merge_iter_read (thread_p, stream, min) != NO_ERROR)
	{
	  return SORT_ERROR_OCCURRED;
	}

      if (stream->use_tree)
	{
	  if (sort_mt_next (mt, false) != NO_ERROR)
	    {
	      return SORT_ERROR_OCCURRED;
	    }
	}
      else if (!stream->last_elem_is_min)
	{
	  sort_merge_iter_order (stream, stream->min_p, true);
	  if (stream->act_slot[stream->min_p->rec_pos] == 0
	      && sort_merge_iter_check_last (thread_p, stream) != NO_ERROR)
	    {
	      return SORT_ERROR_OCCURRED;
	    }
	}
    }

give:
  min = stream->use_tree ? mt->node[0] : stream->min_p->rec_pos;
  if (stream->elem[min].type == REC_BIGONE)
    {
      *rec = stream->longrec[min];
    }
  else
    {
      /* the offset-value code takes the place of the link in a run */
      ((SORT_REC *) stream->elem[min].data)->next = NULL;
      *rec = stream->elem[min];
    }
  stream->pending = min;
  return SORT_SUCCESS;
}

/*
 * sort_stream_open () - run the input phase of a serial sort whose output the caller reads with sort_stream_next ()
 *   or gives to a put function with sort_stream_drain ()
 *   return: NO_ERROR or error code; on error nothing is left to close
 *   stream_p(out): the stream, closed with sort_stream_close ()
 *
 * Note: the other arguments are those of sort_listfile ().
 */
int
sort_stream_open (THREAD_ENTRY * thread_p, INT16 volid, int est_inp_pg_cnt, SORT_GET_FUNC * get_fn, void *get_arg,
		  SORT_CMP_FUNC * cmp_fn, void *cmp_arg, SORT_DUP_OPTION option, int limit, bool includes_tde_class,
		  SORT_STREAM ** stream_p)
{
  SORT_STREAM *stream;
  SORT_PARAM *sort_param;
  bool old_stats_active;
  int error;

  *stream_p = NULL;

  stream = (SORT_STREAM *) malloc (sizeof (SORT_STREAM));
  if (stream == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SORT_STREAM));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (stream, 0, sizeof (SORT_STREAM));
  stream->pending = -1;
  sort_param = &stream->param;

  old_stats_active = thread_set_sort_stats_active (thread_p, true);

  /* a serial sort: no worker waits on the parallel mutex (px_mtx, complete_cond stay NULL) */
  error = sort_param_init (sort_param, volid, est_inp_pg_cnt, get_fn, get_arg, NULL, NULL, cmp_fn, cmp_arg, option,
			   limit, includes_tde_class, SORT_ORDER_BY, NULL);
  if (error == NO_ERROR)
    {
      sort_param->stream_out = true;
      error = sort_inphase_sort (thread_p, sort_param, get_fn, get_arg, &sort_param->total_numrecs);
    }

  (void) thread_set_sort_stats_active (thread_p, old_stats_active);

  if (error != NO_ERROR)
    {
      sort_return_used_resources (thread_p, sort_param, PX_SINGLE);
      free_and_init (stream);
      return error;
    }

  sort_stream_set_shape (stream);
  *stream_p = stream;
  return NO_ERROR;
}

/*
 * sort_stream_set_shape () - how the records of a sort whose input phase has ended come out
 *   return: none
 */
static void
sort_stream_set_shape (SORT_STREAM * stream)
{
  SORT_PARAM *sort_param = &stream->param;

  if (sort_param->tot_runs == 0 || (sort_param->tot_runs == 1 && sort_param->stream_recs != NULL))
    {
      stream->shape = SORT_STREAM_MEMORY;
    }
  else if (sort_param->tot_runs == 1)
    {
      stream->shape = SORT_STREAM_LONGREC;
    }
  else if (sort_param->option == SORT_DUP)
    {
      stream->shape = SORT_STREAM_MERGE;
      stream->use_tree = (sort_param->ovc_on && (sort_param->ovc_tree || sort_param->nk_off));
    }
  else
    {
      stream->shape = SORT_STREAM_OTHER;
    }
}

/*
 * sort_stream_begin () - start a serial sort whose records the caller gives one at a time with sort_stream_add ()
 *   return: NO_ERROR or error code; on error nothing is left to close
 *   stream_p(out): the stream; sort_stream_end_input () ends its input, sort_stream_close () closes it
 *
 * Note: the other arguments are those of sort_listfile ().
 */
int
sort_stream_begin (THREAD_ENTRY * thread_p, SORT_CMP_FUNC * cmp_fn, void *cmp_arg, SORT_DUP_OPTION option, int limit,
		   bool includes_tde_class, SORT_STREAM ** stream_p)
{
  SORT_STREAM *stream;
  int est_inp_pg_cnt, error;

  *stream_p = NULL;

  stream = (SORT_STREAM *) malloc (sizeof (SORT_STREAM));
  if (stream == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (SORT_STREAM));
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }
  memset (stream, 0, sizeof (SORT_STREAM));
  stream->pending = -1;

  /* the input size is not known: as many temp files as a large input gets, and the whole sort buffer */
  est_inp_pg_cnt = SORT_MAX_HALF_FILES * prm_get_integer_value (PRM_ID_SR_NBUFFERS);
  error = sort_param_init (&stream->param, NULL_VOLID, est_inp_pg_cnt, NULL, NULL, NULL, NULL, cmp_fn, cmp_arg, option,
			   limit, includes_tde_class, SORT_ORDER_BY, NULL);
  if (error != NO_ERROR)
    {
      sort_return_used_resources (thread_p, &stream->param, PX_SINGLE);
      free_and_init (stream);
      return error;
    }

  stream->param.stream_out = true;
  sort_inphase_begin (&stream->param, &stream->inphase);
  stream->taking_input = true;

  *stream_p = stream;
  return NO_ERROR;
}

/*
 * sort_stream_add () - give the sort one record
 *   return: NO_ERROR or error code
 *   build_fn(in): builds the record into the RECDES it is given, as a SORT_GET_FUNC does, and builds the same record
 *                 when it is called again because the record did not fit; it never returns SORT_NOMORE_RECS
 */
int
sort_stream_add (THREAD_ENTRY * thread_p, SORT_STREAM * stream, SORT_GET_FUNC * build_fn, void *build_arg)
{
  bool no_more, old_stats_active;
  int error;

  assert (stream->taking_input);

  old_stats_active = thread_set_sort_stats_active (thread_p, true);
  error = sort_inphase_add (thread_p, &stream->param, &stream->inphase, build_fn, build_arg, true, &no_more);
  (void) thread_set_sort_stats_active (thread_p, old_stats_active);
  assert (error != NO_ERROR || !no_more);
  return error;
}

/*
 * sort_stream_end_input () - the records have all been given: sort what the sort buffer holds
 *   return: NO_ERROR or error code
 *
 * Note: then the stream is read as one sort_stream_open () opened.
 */
int
sort_stream_end_input (THREAD_ENTRY * thread_p, SORT_STREAM * stream)
{
  bool old_stats_active;
  int error;

  assert (stream->taking_input);
  stream->taking_input = false;

  old_stats_active = thread_set_sort_stats_active (thread_p, true);
  error = sort_inphase_end (thread_p, &stream->param, &stream->inphase);
  (void) thread_set_sort_stats_active (thread_p, old_stats_active);

  stream->param.total_numrecs = stream->inphase.total_numrecs;
  sort_inphase_clear (&stream->inphase);
  if (error != NO_ERROR)
    {
      return error;
    }

  sort_stream_set_shape (stream);
  return NO_ERROR;
}

/*
 * sort_stream_is_iterable () - whether sort_stream_next () can give the records of the sort
 *   return: true or false
 */
bool
sort_stream_is_iterable (const SORT_STREAM * stream)
{
  return stream->shape == SORT_STREAM_MEMORY || stream->shape == SORT_STREAM_MERGE;
}

/*
 * sort_stream_start_output () - run the merges before the last one, and start the last one
 *   return: NO_ERROR or error code
 */
int
sort_stream_start_output (THREAD_ENTRY * thread_p, SORT_STREAM * stream)
{
  SORT_PARAM *sort_param = &stream->param;
  bool old_stats_active;
  int error = NO_ERROR;

  assert (sort_stream_is_iterable (stream));

  if (stream->shape != SORT_STREAM_MERGE)
    {
      return NO_ERROR;
    }

  old_stats_active = thread_set_sort_stats_active (thread_p, true);
  if (!sort_is_last_merge (sort_param, sort_get_numpages_of_active_infiles (sort_param)))
    {
      /* stops before the last merge */
      error = sort_listfile_merge (thread_p, sort_param);
    }
  if (error == NO_ERROR)
    {
      error = sort_merge_iter_open (thread_p, stream);
    }
  (void) thread_set_sort_stats_active (thread_p, old_stats_active);

  return error;
}

/*
 * sort_stream_next () - the next record of the sort
 *   return: SORT_SUCCESS, SORT_NOMORE_RECS or SORT_ERROR_OCCURRED
 *   rec(out): the record (its data only), valid until the next call; the records with the same key behind it in the
 *             sort buffer follow its next link, as put_fn finds them
 */
SORT_STATUS
sort_stream_next (THREAD_ENTRY * thread_p, SORT_STREAM * stream, RECDES * rec)
{
  SORT_STATUS status;
  bool old_stats_active;

  if (stream->ended)
    {
      return SORT_NOMORE_RECS;
    }

  if (stream->shape == SORT_STREAM_MEMORY)
    {
      if (stream->pos >= stream->param.stream_nrecs)
	{
	  stream->ended = true;
	  return SORT_NOMORE_RECS;
	}
      rec->data = stream->param.stream_recs[stream->pos++];
      rec->length = SORT_RECORD_LENGTH (rec->data);
      return SORT_SUCCESS;
    }

  assert (stream->shape == SORT_STREAM_MERGE);
  old_stats_active = thread_set_sort_stats_active (thread_p, true);
  status = sort_merge_iter_next (thread_p, stream, rec);
  (void) thread_set_sort_stats_active (thread_p, old_stats_active);

  return status;
}

/*
 * sort_stream_drain () - give the records of the sort to put_fn, as sort_listfile () does
 *   return: NO_ERROR or error code
 *
 * Note: called instead of sort_stream_start_output ().
 */
int
sort_stream_drain (THREAD_ENTRY * thread_p, SORT_STREAM * stream, SORT_PUT_FUNC * put_fn, void *put_arg)
{
  SORT_PARAM *sort_param = &stream->param;
  RECDES rec;
  bool old_stats_active;
  int error = NO_ERROR;

  old_stats_active = thread_set_sort_stats_active (thread_p, true);

  switch (stream->shape)
    {
    case SORT_STREAM_MEMORY:
      for (; stream->pos < sort_param->stream_nrecs; stream->pos++)
	{
	  rec.data = sort_param->stream_recs[stream->pos];
	  rec.length = SORT_RECORD_LENGTH (rec.data);
	  error = (*put_fn) (thread_p, &rec, put_arg);
	  if (error != NO_ERROR)
	    {
	      error = (error == SORT_PUT_STOP) ? NO_ERROR : error;
	      break;
	    }
	}
      break;

    case SORT_STREAM_LONGREC:
      error = sort_put_only_longrec (thread_p, sort_param, put_fn, put_arg);
      break;

    default:
      sort_param->stream_out = false;
      sort_param->put_fn = put_fn;
      sort_param->put_arg = put_arg;
      error = sort_listfile_merge (thread_p, sort_param);
      break;
    }

  (void) thread_set_sort_stats_active (thread_p, old_stats_active);
  stream->ended = true;

  return error;
}

/*
 * sort_stream_close () - free the sort buffer and the temp files of a stream
 *   return: none
 */
void
sort_stream_close (THREAD_ENTRY * thread_p, SORT_STREAM * stream)
{
  int i;

  if (stream == NULL)
    {
      return;
    }

  sort_inphase_clear (&stream->inphase);
  for (i = 0; i < SORT_MAX_HALF_FILES; i++)
    {
      if (stream->longrec[i].data != NULL)
	{
	  free_and_init (stream->longrec[i].data);
	}
    }
  if (stream->last_long.data != NULL)
    {
      free_and_init (stream->last_long.data);
    }

  sort_return_used_resources (thread_p, &stream->param, PX_SINGLE);
  free_and_init (stream);
}

/* AUXILIARY FUNCTIONS */

/*
 * sort_get_avg_numpages_of_nonempty_tmpfile () - Return average number of pages
 *                                       currently occupied by nonempty
 *                                       temporary file
 *   return:
 *   sort_param(in): Sort paramater
 */
static int
sort_get_avg_numpages_of_nonempty_tmpfile (SORT_PARAM * sort_param)
{
  int f;
  int sum, i;
  int nonempty_temp_file_num = 0;

  sum = 0;
  for (i = 0; i < sort_param->tot_tempfiles; i++)
    {
      /* If the list is not empty */
      f = sort_param->file_contents[i].first_run;
      if (f > -1)
	{
	  nonempty_temp_file_num++;
	  for (; f <= sort_param->file_contents[i].last_run; f++)
	    {
	      sum += sort_param->file_contents[i].num_pages[f];
	    }
	}
    }

  return (sum / MAX (1, nonempty_temp_file_num));
}

/*
 * sort_return_used_resources () - Return system resource used for sorting
 *   return: void
 *   sort_param(in): Sort paramater
 *
 * Note: Clear the sort parameter structure by deallocating any allocated
 *       memory areas and destroying any temporary files and volumes.
 */
static void
sort_return_used_resources (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param, PARALLEL_TYPE parallel_type)
{
  int k;
#if defined(SERVER_MODE)
  int rv;
#endif /* SERVER_MODE */

  if (sort_param == NULL)
    {
      return;			/* nop */
    }

  if (sort_param->internal_memory)
    {
      free_and_init (sort_param->internal_memory);
    }
  if (sort_param->ovc_codes != NULL)
    {
      free_and_init (sort_param->ovc_codes);
    }
  sort_param->ovc_cap = 0;
  sort_param->ovc_n = -1;
  sort_param->ovc_want = false;

  if (parallel_type == PX_SINGLE || parallel_type == PX_MAIN_IN_PARALLEL)
    {
      for (k = 0; k < sort_param->tot_tempfiles; k++)
	{
	  if (sort_param->temp[k].volid != NULL_VOLID)
	    {
	      (void) file_temp_retire (thread_p, &sort_param->temp[k]);
	      file_find_nth_cursor_reset (&sort_param->temp_cursor[k]);
	    }
	}

      /* Safety net: free shared sector scan if sort_end_parallelism was skipped due to error */
      if (sort_param->px_sector_scan != NULL)
	{
	  qfile_close_list_sector_scan (thread_p, sort_param->px_sector_scan);
	  sort_param->px_sector_scan->~qfile_list_sector_scan_info ();
	  db_private_free_and_init (thread_p, sort_param->px_sector_scan);
	}
    }

  if (sort_param->multipage_file.volid != NULL_VOLID)
    {
      (void) file_temp_retire (thread_p, &(sort_param->multipage_file));
    }

  for (k = 0; k < SORT_MAX_TOT_FILES; k++)
    {
      if (sort_param->file_contents[k].num_pages != NULL)
	{
	  free_and_init (sort_param->file_contents[k].num_pages);
	}
    }

  if (parallel_type == PX_THREAD_IN_PARALLEL)
    {
#if defined (SERVER_MODE)
      if (sort_param->px_type == SORT_ORDER_BY || sort_param->px_type == SORT_ORDER_WITH_LIMIT)
	{
	  if (sort_param->get_arg != NULL)
	    {
	      SORT_INFO *sort_info_p = (SORT_INFO *) sort_param->get_arg;
	      qfile_sort_carry_end (&sort_info_p->key_info);
	      if (sort_info_p->px_state != NULL)
		{
		  qfile_sort_px_state_free (thread_p, (sort_px_list_state *) sort_info_p->px_state);
		  sort_info_p->px_state = NULL;
		}
	      if (sort_info_p->input_file)
		{
		  qfile_free_list_id (sort_info_p->input_file);
		}
	      db_private_free_and_init (thread_p, sort_param->get_arg);
	    }
	  /* ORDER_WITH_LIMIT workers have put_arg=NULL (serial put by main thread) */
	  if (sort_param->put_arg != NULL)
	    {
	      SORT_INFO *sort_info_p = (SORT_INFO *) sort_param->put_arg;
	      SORT_INFO *ori_sort_info_p = (SORT_INFO *) sort_param->ori_sort_param->put_arg;
	      if (sort_info_p->output_file && sort_info_p->output_file != ori_sort_info_p->output_file)
		{
		  qfile_free_list_id (sort_info_p->output_file);
		}
	      if (sort_info_p->s_id != NULL)
		{
		  if (sort_info_p->s_id->s_id != NULL)
		    {
		      db_private_free_and_init (thread_p, sort_info_p->s_id->s_id);
		    }
		  db_private_free_and_init (thread_p, sort_info_p->s_id);
		}
	      db_private_free_and_init (thread_p, sort_param->put_arg);
	    }
	}
      else if (sort_param->px_type == SORT_GROUP_BY || sort_param->px_type == SORT_ANALYTIC)
	{
	  if (sort_param->get_arg != NULL)
	    {
	      SORT_INFO *sort_info_p = (SORT_INFO *) sort_param->get_arg;
	      qfile_sort_carry_end (&sort_info_p->key_info);
	      if (sort_info_p->px_state != NULL)
		{
		  qfile_sort_px_state_free (thread_p, (sort_px_list_state *) sort_info_p->px_state);
		  sort_info_p->px_state = NULL;
		}
	      if (sort_info_p->input_file != NULL)
		{
		  qfile_free_list_id (sort_info_p->input_file);
		}
	      db_private_free_and_init (thread_p, sort_param->get_arg);
	    }
	  /* put_arg is NULL for GROUP_BY / ANALYTIC parallel workers */
	}
      else
	{
	  assert (false);
	  return;
	}
#endif /* SERVER_MODE */
    }
}

/*
 * sort_add_new_file () - Create a new temporary file for sorting purposes
 *   return: NO_ERROR
 *   vfid(in): Set to the created file identifier
 *   file_pg_cnt_est(in): Estimated file page count
 *   force_alloc(in): Allocate file pages now ?
 *   tde_encrypted(in): whether the file has to be encrypted or not for TDE
 */
static int
sort_add_new_file (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int file_pg_cnt_est,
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

/* Minimum tuple count required to attempt parallel ORDER_WITH_LIMIT.
 * When the input is a mergeable list built by a parallel topN scan, per-worker
 * tuple distribution is decided by an atomic sector-steal
 * (sector_page_iterator::next_sector_index.fetch_add). On tiny inputs this race
 * makes the parallel-vs-serial decision non-deterministic, which surfaces as
 * flaky scan-trace lines in the test suite. Below this threshold, force serial.
 * Only applied to SORT_ORDER_WITH_LIMIT — SORT_ORDER_BY has no observed
 * flakiness and is left untouched to keep behavior change minimal. */
#define MIN_TUPLES_FOR_PARALLEL_SORT 500

/*
 * sort_listfile_parallel_degree () - how many workers the sort of a list file for ORDER BY would take
 *   return: the degree; 1: the sort is serial
 *   sort_info(in): the sort's SORT_INFO, with its input list file and parallelism hint
 *   px_type(in): SORT_ORDER_BY or SORT_ORDER_WITH_LIMIT
 *
 * Note: the workers are not reserved; a reservation that fails makes the sort serial.
 */
int
sort_listfile_parallel_degree (const SORT_INFO * sort_info, SORT_PARALLEL_TYPE px_type)
{
#if defined (SERVER_MODE)
  int parallel_num;

  parallel_num = parallel_query::compute_parallel_degree (parallel_query::parallel_type::SORT,
							  sort_info->input_file->page_cnt, sort_info->parallelism);
  if (parallel_num < 2 || sort_info->input_file->tuple_cnt <= parallel_num)
    {
      return 1;
    }
  if (px_type == SORT_ORDER_WITH_LIMIT && sort_info->input_file->tuple_cnt < MIN_TUPLES_FOR_PARALLEL_SORT)
    {
      /* tiny input: sector-steal race makes parallel decision non-deterministic; force serial */
      return 1;
    }
  return parallel_num;
#else
  return 1;
#endif
}

#if defined(SERVER_MODE)
/*
 * sort_copy_sort_param () - copy sort param from src_param to dest_param
 *   return: NO_ERROR
 *   dest_param(in):
 *   src_param(in):
 *   parallel_num(in):
 */
int
sort_copy_sort_param (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param, SORT_PARAM * sort_param, int parallel_num)
{
  int error = NO_ERROR;
  int i, j;

  /* init stats */
  sort_param->ori_sort_param = NULL;
  memset (&sort_param->orderby_stats, 0, sizeof (sort_param->orderby_stats));

  /* copy from origin sort param */
  for (i = 0; i < parallel_num; i++)
    {
      memcpy (&px_sort_param[i], sort_param, sizeof (SORT_PARAM));
    }

  /* init */
  for (i = 0; i < parallel_num; i++)
    {
      px_sort_param[i].internal_memory = NULL;
      px_sort_param[i].ovc_codes = NULL;
      px_sort_param[i].ovc_cap = 0;
      px_sort_param[i].ovc_n = -1;
      px_sort_param[i].ovc_want = false;
      px_sort_param[i].ovc_tree = false;
      /* The memcpy above shallow-copies main's caller-owned pointers into
       * every worker slot. If a later alloc in this function fails, cleanup
       * runs sort_return_used_resources(PX_THREAD_IN_PARALLEL) which would
       * then free those pointers (e.g. main's stack-allocated GROUPBY_STATE)
       * as if they belonged to the worker. Null them out up front so the
       * cleanup short-circuits on the failure path. */
      px_sort_param[i].get_arg = NULL;
      px_sort_param[i].put_arg = NULL;
      px_sort_param[i].ori_sort_param = NULL;
      for (j = 0; j < SORT_MAX_TOT_FILES; j++)
	{
	  px_sort_param[i].file_contents[j].num_pages = NULL;
	  /* the copy above brought main's page lookup positions along. workers sort into their own files. */
	  file_find_nth_cursor_reset (&px_sort_param[i].temp_cursor[j]);
	}
    }

  /* For parallel sort, tot_buffers must be at least 8 (bump up if currently < 8) */
  if (sort_param->tot_buffers < 8)
    {
      char *new_internal_memory;
      int saved_tot_buffers = sort_param->tot_buffers;

      sort_param->tot_buffers = 8;
      new_internal_memory =
	(char *) realloc (sort_param->internal_memory, (size_t) sort_param->tot_buffers * (size_t) DB_PAGESIZE);
      if (new_internal_memory == NULL)
	{
	  sort_param->tot_buffers = saved_tot_buffers;
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) (8 * DB_PAGESIZE));
	  goto clear;
	}
      sort_param->internal_memory = new_internal_memory;
    }

  /* alloc new memory */
  for (i = 0; i < parallel_num; i++)
    {
      px_sort_param[i].internal_memory = (char *) malloc ((size_t) sort_param->tot_buffers * (size_t) DB_PAGESIZE);
      if (px_sort_param[i].internal_memory == NULL)
	{
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) (sort_param->tot_buffers * DB_PAGESIZE));
	  goto clear;
	}
      px_sort_param[i].tot_buffers = sort_param->tot_buffers;	/* match allocated size (may be 8 for parallel) */
      for (j = 0; j < SORT_MAX_TOT_FILES; j++)
	{
	  /* Initilize file contents list */
	  px_sort_param[i].file_contents[j].num_pages = (int *) calloc (SORT_INITIAL_DYN_ARRAY_SIZE, sizeof (int));
	  if (px_sort_param[i].file_contents[j].num_pages == NULL)
	    {
	      error = ER_OUT_OF_VIRTUAL_MEMORY;
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1,
		      (size_t) (SORT_INITIAL_DYN_ARRAY_SIZE * sizeof (int)));
	      goto clear;
	    }

	  px_sort_param[i].file_contents[j].num_slots = SORT_INITIAL_DYN_ARRAY_SIZE;
	  px_sort_param[i].file_contents[j].first_run = -1;
	  px_sort_param[i].file_contents[j].last_run = -1;
	}

      /* init px variable */
      px_sort_param[i].px_status = PX_PROGRESS;
      px_sort_param[i].px_parallel_num = parallel_num;
      px_sort_param[i].px_result_file_idx = 0;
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
	  if (px_sort_param[i].internal_memory != NULL)
	    {
	      free_and_init (px_sort_param[i].internal_memory);
	    }
	  for (j = 0; j < SORT_MAX_TOT_FILES; j++)
	    {
	      if (px_sort_param[i].file_contents[j].num_pages != NULL)
		{
		  free_and_init (px_sort_param[i].file_contents[j].num_pages);
		}
	    }
	}
    }

  return error;
}


/*
 * sort_merge_run_for_parallel () - merge run for parallel using async k-way queue
 *   return: NO_ERROR
 *   px_sort_param(in):
 *   sort_param(in):
 *   parallel_num(in):
 *
 *   Each dispatched merge consumes up to SORT_PX_MERGE_FILES runs from the
 *   shared queue and pushes a single merged result back. Using k > 2 reduces
 *   merge-tree depth (and total fan-in I/O) at the cost of more state per
 *   in-flight merge.
 */

typedef struct sort_merge_queue_ctx SORT_MERGE_QUEUE_CTX;
struct sort_merge_queue_ctx
{
  RESULT_RUN run_queue[SORT_MAX_PARALLEL];
  int queue_head;
  int queue_tail;
  int queue_size;
  int in_flight;
  bool has_error;
  pthread_mutex_t mtx;
  pthread_cond_t done_cond;
  SORT_PARAM *sort_param;
  SORT_PARAM *px_sort_param;
  int pool_size;
  int target_runs;		/* stop merging once this many runs are left */
  bool ctx_in_use[SORT_MAX_PARALLEL / 2 + 1];
  RESULT_RUN ctx_results[SORT_MAX_PARALLEL / 2 + 1];
};

static void
sort_merge_queue_enqueue (SORT_MERGE_QUEUE_CTX * qctx, RESULT_RUN run)
{
  qctx->run_queue[qctx->queue_tail] = run;
  qctx->queue_tail = (qctx->queue_tail + 1) % SORT_MAX_PARALLEL;
  qctx->queue_size++;
}

static RESULT_RUN
sort_merge_queue_dequeue (SORT_MERGE_QUEUE_CTX * qctx)
{
  RESULT_RUN run = qctx->run_queue[qctx->queue_head];
  qctx->queue_head = (qctx->queue_head + 1) % SORT_MAX_PARALLEL;
  qctx->queue_size--;
  return run;
}

static int
sort_merge_queue_acquire_ctx (SORT_MERGE_QUEUE_CTX * qctx)
{
  int i;
  for (i = 0; i < qctx->pool_size; i++)
    {
      if (!qctx->ctx_in_use[i])
	{
	  qctx->ctx_in_use[i] = true;
	  return i;
	}
    }
  return -1;
}

static void
sort_merge_queue_release_ctx (SORT_MERGE_QUEUE_CTX * qctx, int idx)
{
  qctx->ctx_in_use[idx] = false;
}

static void
sort_merge_queue_setup_ctx (int pool_idx, SORT_MERGE_QUEUE_CTX * qctx, const RESULT_RUN * runs, int k)
{
  int j;
  SORT_PARAM *ctx = &qctx->px_sort_param[pool_idx];

  assert (k >= 2 && k <= SORT_PX_MERGE_FILES);
  ctx->half_files = k;
  ctx->tot_tempfiles = k * 2;
  ctx->in_half = 0;
  ctx->px_result_file_idx = 0;
  for (j = 0; j < k; j++)
    {
      ctx->temp[j] = runs[j].temp_file;
      file_find_nth_cursor_reset (&ctx->temp_cursor[j]);
      ctx->file_contents[j].num_pages[0] = runs[j].num_pages;
      ctx->file_contents[j].first_run = 0;
      ctx->file_contents[j].last_run = 0;
    }
  for (j = k; j < k * 2; j++)
    {
      ctx->temp[j].volid = NULL_VOLID;
      file_find_nth_cursor_reset (&ctx->temp_cursor[j]);
      ctx->file_contents[j].first_run = -1;
      ctx->file_contents[j].last_run = -1;
    }
  ctx->px_result_run = &qctx->ctx_results[pool_idx];
  /* Clear stale value from a previous merge that reused this pool slot, so the
   * callback error branch can reliably detect whether sort_merge_nruns produced
   * an output run that needs to be retired. */
  VFID_SET_NULL (&ctx->px_result_run->temp_file);
  ctx->px_result_run->num_pages = 0;
}

static void sort_merge_nruns_queue_cb (cubthread::entry & thread_ref, SORT_PARAM * ctx, SORT_MERGE_QUEUE_CTX * qctx);
static void sort_merge_queue_try_dispatch (SORT_MERGE_QUEUE_CTX * qctx);

static void
sort_merge_queue_ctx_init (SORT_MERGE_QUEUE_CTX * qctx, SORT_PARAM * sort_param,
			   SORT_PARAM * px_sort_param, int parallel_num)
{
  memset (qctx, 0, sizeof (*qctx));
  pthread_mutex_init (&qctx->mtx, NULL);
  pthread_cond_init (&qctx->done_cond, NULL);
  qctx->sort_param = sort_param;
  qctx->px_sort_param = px_sort_param;
  qctx->pool_size = parallel_num / SORT_PX_MERGE_FILES + 1;
  qctx->target_runs = 1;
}

static void
sort_merge_queue_ctx_destroy (SORT_MERGE_QUEUE_CTX * qctx)
{
  pthread_mutex_destroy (&qctx->mtx);
  pthread_cond_destroy (&qctx->done_cond);
}

static int
sort_merge_queue_enqueue_initial_runs (SORT_MERGE_QUEUE_CTX * qctx, SORT_PARAM * px_sort_param, int parallel_num)
{
  int i, enqueued = 0;
  for (i = 0; i < parallel_num; i++)
    {
      int npages = px_sort_param[i].file_contents[px_sort_param[i].px_result_file_idx].num_pages[0];
      if (npages > 0)
	{
	  RESULT_RUN run;
	  run.temp_file = px_sort_param[i].temp[px_sort_param[i].px_result_file_idx];
	  run.num_pages = npages;
	  sort_merge_queue_enqueue (qctx, run);
	  enqueued++;
	}
    }
  return enqueued;
}

/*
 * sort_merge_queue_run () - drive the dispatcher + wait loop until all merges
 *   complete. On return the queue holds at most target_runs runs;
 *   the caller stages them.
 *
 *   On error, the queue is fully drained and every remaining run's temp file
 *   is retired. Workers do not retire temp[k] for PX_THREAD_IN_PARALLEL, so the
 *   queue is the sole owner of every enqueued run (initial or intermediate)
 *   once dispatch begins.
 */
static int
sort_merge_queue_run (THREAD_ENTRY * thread_p, SORT_MERGE_QUEUE_CTX * qctx)
{
  pthread_mutex_lock (&qctx->mtx);
  while (qctx->queue_size >= 2 && qctx->queue_size + qctx->in_flight > qctx->target_runs)
    {
      sort_merge_queue_try_dispatch (qctx);
    }
  /* On error path workers may still enqueue successful results, so queue_size > target_runs
   * can persist after in_flight reaches 0. Drain in-flight only and ignore the
   * queue when has_error is set to avoid deadlock. */
  while (qctx->in_flight > 0 || (!qctx->has_error && qctx->queue_size > qctx->target_runs))
    {
      pthread_cond_wait (&qctx->done_cond, &qctx->mtx);
    }

  if (qctx->has_error)
    {
      /* Drain the queue and retire each remaining run's temp file. */
      while (qctx->queue_size > 0)
	{
	  RESULT_RUN run = sort_merge_queue_dequeue (qctx);
	  if (run.temp_file.volid != NULL_VOLID)
	    {
	      (void) file_temp_retire (thread_p, &run.temp_file);
	    }
	}
    }
  pthread_mutex_unlock (&qctx->mtx);

  /* Match SORT_WAIT_PARALLEL: ensure the worker pool drains any task accounting
   * that may still be pending after the callback returned. in_flight reaches 0
   * the moment a callback unlocks qctx->mtx, before the worker_manager fully
   * retires the task. */
  qctx->sort_param->px_worker_manager->wait_workers ();

  return qctx->has_error ? ER_FAILED : NO_ERROR;
}

static void
sort_merge_queue_stage_final_run (SORT_MERGE_QUEUE_CTX * qctx, SORT_PARAM * dst)
{
  RESULT_RUN final_run = sort_merge_queue_dequeue (qctx);
  dst->px_result_file_idx = 0;
  dst->temp[0] = final_run.temp_file;
  file_find_nth_cursor_reset (&dst->temp_cursor[0]);
  dst->file_contents[0].num_pages[0] = final_run.num_pages;
  dst->file_contents[0].first_run = 0;
  dst->file_contents[0].last_run = 0;
}

static void
sort_merge_free_worker_input_files (SORT_PARAM * px_sort_param, int parallel_num)
{
  int i;
  SORT_INFO *sort_info_p;
  for (i = 0; i < parallel_num; i++)
    {
      sort_info_p = (SORT_INFO *) px_sort_param[i].get_arg;
      if (sort_info_p != NULL && sort_info_p->input_file != NULL)
	{
	  qfile_free_list_id (sort_info_p->input_file);
	  sort_info_p->input_file = NULL;
	}
    }
}

static void
sort_merge_queue_try_dispatch (SORT_MERGE_QUEUE_CTX * qctx)
{
  RESULT_RUN runs[SORT_PX_MERGE_FILES];
  int k, j;
  int pool_idx;
  SORT_PARAM *ctx;
  parallel_query::callable_task * task;

  if (qctx->has_error)
    {
      if (qctx->in_flight == 0)
	{
	  pthread_cond_signal (&qctx->done_cond);
	}
      return;
    }

  if (qctx->queue_size >= 2 && qctx->queue_size + qctx->in_flight > qctx->target_runs)
    {
      /* Greedy k-way: consume up to SORT_PX_MERGE_FILES runs per merge to
       * minimize merge-tree depth (= fan-in I/O). k=2 is the smallest valid
       * merge and is used whenever the queue currently holds fewer than K.
       * Never merge below target_runs: each merge leaves k - 1 fewer runs. */
      k = MIN (qctx->queue_size, SORT_PX_MERGE_FILES);
      k = MIN (k, qctx->queue_size + qctx->in_flight - qctx->target_runs + 1);
      for (j = 0; j < k; j++)
	{
	  runs[j] = sort_merge_queue_dequeue (qctx);
	}
      pool_idx = sort_merge_queue_acquire_ctx (qctx);
      /* pool_size = parallel_num/SORT_PX_MERGE_FILES + 1 bounds simultaneous
       * merges, so acquire_ctx should never fail under the current invariant. */
      assert (pool_idx >= 0);
      sort_merge_queue_setup_ctx (pool_idx, qctx, runs, k);
      qctx->in_flight++;
      ctx = &qctx->px_sort_param[pool_idx];
      task = new parallel_query::callable_task (qctx->sort_param->px_worker_manager,
						std::bind (sort_merge_nruns_queue_cb,
							   std::placeholders::_1, ctx, qctx));
      qctx->sort_param->px_worker_manager->push_task (task);
    }
  else if (qctx->in_flight == 0)
    {
      pthread_cond_signal (&qctx->done_cond);
    }
}

static void
sort_merge_nruns_queue_cb (cubthread::entry & thread_ref, SORT_PARAM * ctx, SORT_MERGE_QUEUE_CTX * qctx)
{
  THREAD_ENTRY *thread_p = &thread_ref;
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;
  int error;
  int pool_idx;

  thread_ref.tran_index = ctx->px_orig_thread_p->tran_index;
  thread_ref.m_px_orig_thread_entry = ctx->px_orig_thread_p;
  thread_ref.conn_entry = ctx->px_orig_thread_p->conn_entry;

  thread_p->push_resource_tracks ();

  thread_ref.on_trace = ctx->px_orig_thread_p->on_trace;
  thread_set_sort_stats_active (thread_p, true);
  if (perfmon_parallel_stats_needed (&thread_ref))
    {
      perfmon_initialize_parallel_stats (&thread_ref);
    }
  if (thread_is_on_trace (ctx->px_orig_thread_p))
    {
      tsc_getticks (&start_tick);
    }

  error = sort_merge_nruns (thread_p, ctx);

  if (thread_is_on_trace (ctx->px_orig_thread_p))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
      TSC_ADD_TIMEVAL (ctx->orderby_stats.orderby_time, tv_diff);
      ctx->orderby_stats.orderby_pages += (perfmon_get_from_statistic (thread_p, PSTAT_SORT_NUM_DATA_PAGES));
      ctx->orderby_stats.orderby_ioreads += (perfmon_get_from_statistic (thread_p, PSTAT_SORT_NUM_IO_PAGES));
    }
  thread_set_sort_stats_active (thread_p, false);
  sort_px_hand_over_stats (thread_p, ctx);
  thread_p->pop_resource_tracks ();

  pthread_mutex_lock (&qctx->mtx);
  if (error != NO_ERROR)
    {
      if (!qctx->has_error)
	{
	  qctx->has_error = true;
	  ctx->main_error_context->get_current_error_level ().swap (cuberr::context::get_thread_local_error ());
	}
      /* The failed merge's result run is not enqueued; queue drain on error
       * will not see it. Retire it here to avoid leaking the temp file. */
      if (ctx->px_result_run->temp_file.volid != NULL_VOLID)
	{
	  (void) file_temp_retire (thread_p, &ctx->px_result_run->temp_file);
	  VFID_SET_NULL (&ctx->px_result_run->temp_file);
	}
    }
  else
    {
      RESULT_RUN result = *ctx->px_result_run;
      sort_merge_queue_enqueue (qctx, result);
    }
  pool_idx = (int) (ctx - qctx->px_sort_param);
  sort_merge_queue_release_ctx (qctx, pool_idx);
  thread_ref.m_px_orig_thread_entry = NULL;
  qctx->in_flight--;
  sort_merge_queue_try_dispatch (qctx);
  pthread_mutex_unlock (&qctx->mtx);
}

int
sort_merge_run_for_parallel (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param, SORT_PARAM * sort_param,
			     int parallel_num)
{
  int error = NO_ERROR;
  int i;
  SORT_MERGE_QUEUE_CTX qctx;
  QFILE_LIST_ID *origin_list_id;
  SORT_INFO *sort_info_p;

  if (parallel_num > SORT_MAX_PARALLEL)
    {
      return ER_FAILED;
    }

  sort_merge_queue_ctx_init (&qctx, sort_param, px_sort_param, parallel_num);
  {
    /* sort_check_parallelism guarantees at least one non-empty worker run for SORT_ORDER_BY;
     * stage_final_run below would dequeue garbage from an empty queue otherwise. */
    int enqueued = sort_merge_queue_enqueue_initial_runs (&qctx, px_sort_param, parallel_num);
    assert (enqueued > 0);
    (void) enqueued;
  }

  error = sort_merge_queue_run (thread_p, &qctx);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  sort_merge_queue_stage_final_run (&qctx, &px_sort_param[0]);

  sort_split_last_run (thread_p, px_sort_param, sort_param, parallel_num);

  SORT_EXECUTE_PARALLEL (parallel_num, px_sort_param, sort_put_result_for_parallel);
  SORT_WAIT_PARALLEL (parallel_num, sort_param, px_sort_param);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

  /* merge last output file */
  origin_list_id = ((SORT_INFO *) px_sort_param[0].put_arg)->output_file;

  /* merge lists */
  for (i = 1; i < parallel_num; i++)
    {
      sort_info_p = (SORT_INFO *) px_sort_param[i].put_arg;
      /* check NULL list id */
      if (VPID_ISNULL (&sort_info_p->output_file->first_vpid))
	{
	  /* skip the empty list */
	  continue;
	}

      /* If QUERY_CACHE(FILE_QUERY_AREA), Merged list not possible. */
      if (origin_list_id->tfile_vfid->temp_file_type == FILE_QUERY_AREA)
	{
	  error = qfile_append_list (thread_p, origin_list_id, sort_info_p->output_file);
	  if (error != NO_ERROR)
	    {
	      goto cleanup;
	    }
	  qfile_destroy_list (thread_p, sort_info_p->output_file);
	  QFILE_FREE_AND_INIT_LIST_ID (sort_info_p->output_file);
	}
      else
	{
	  error = qfile_connect_list (thread_p, origin_list_id, sort_info_p->output_file);
	  if (error != NO_ERROR)
	    {
	      goto cleanup;
	    }
	  sort_info_p->output_file = NULL;
	}
    }
  /* reopen final output file */
  error = qfile_reopen_list_as_append_mode (thread_p, origin_list_id);
  if (error != NO_ERROR)
    {
      goto cleanup;
    }

cleanup:
  sort_merge_free_worker_input_files (px_sort_param, parallel_num);

  /* clear output_file for px (index 0 is origin output file, freed in qfile_sort_list_with_func) */
  for (i = 1; i < parallel_num; i++)
    {
      sort_info_p = (SORT_INFO *) px_sort_param[i].put_arg;
      if (sort_info_p->output_file)
	{
	  qfile_free_list_id (sort_info_p->output_file);
	  sort_info_p->output_file = NULL;
	}
    }

  sort_merge_queue_ctx_destroy (&qctx);

  return error;
}

/*
 * sort_merge_nruns () - merge n run
 *   return: NO_ERROR
 *   px_sort_param(in):
 *   sort_param(in):
 *   parallel_num(in):
 */
int
sort_merge_nruns (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param)
{
  int error = NO_ERROR;
  int i = 0, idx = 0, file_pg_cnt_est;

  /* Create output temporary files make file and temporary volume page count estimates */
  file_pg_cnt_est = sort_get_avg_numpages_of_nonempty_tmpfile (sort_param);
  file_pg_cnt_est = MAX (1, file_pg_cnt_est);

  for (i = sort_param->half_files; i < sort_param->tot_tempfiles; i++)
    {
      error =
	sort_add_new_file (thread_p, &(sort_param->temp[i]), &sort_param->temp_cursor[i], file_pg_cnt_est, true,
			   sort_param->tde_encrypted);
      if (error != NO_ERROR)
	{
	  goto retire_all_on_error;
	}
    }

  /* Merge the parallel processed results. */
  if (sort_param->option == SORT_ELIM_DUP)
    {
      error = sort_exphase_merge_elim_dup (thread_p, sort_param);
    }
  else
    {
      /* SORT_DUP */
      error = sort_exphase_merge (thread_p, sort_param);
    }

  if (error != NO_ERROR)
    {
      goto retire_all_on_error;
    }

  /* save result run */
  sort_param->px_result_run->temp_file = sort_param->temp[sort_param->px_result_file_idx];
  sort_param->px_result_run->num_pages = sort_param->file_contents[sort_param->px_result_file_idx].num_pages[0];

  /* retire temp file */
  for (i = 0; i < sort_param->tot_tempfiles; i++)
    {
      if (sort_param->temp[i].volid != NULL_VOLID && i != sort_param->px_result_file_idx)
	{
	  (void) file_temp_retire (thread_p, &sort_param->temp[i]);
	  VFID_SET_NULL (&sort_param->temp[i]);
	  file_find_nth_cursor_reset (&sort_param->temp_cursor[i]);
	}
    }
  return NO_ERROR;

retire_all_on_error:
  /* On error: retire every allocated temp file — both the dequeued inputs
   * (temp[0..half_files-1], already removed from the queue and no longer
   * tracked there) and any output files allocated before the failure. The
   * caller (sort_merge_nruns_queue_cb) leaves px_result_run at its
   * setup_ctx-initialized NULL_VOLID, so no separate result-file retire is
   * needed here. */
  for (i = 0; i < sort_param->tot_tempfiles; i++)
    {
      if (sort_param->temp[i].volid != NULL_VOLID)
	{
	  (void) file_temp_retire (thread_p, &sort_param->temp[i]);
	  VFID_SET_NULL (&sort_param->temp[i]);
	  file_find_nth_cursor_reset (&sort_param->temp_cursor[i]);
	}
    }
  return error;
}

/*
 * sort_check_parallelism () - check the number of parallel processes
 *   return: parallel_num
 *   sort_parallel_type(in):
 *   sort_param(in):
 */
int
sort_check_parallelism (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param)
{
  int parallel_num = 1;

  if (sort_param->px_type == SORT_ORDER_BY || sort_param->px_type == SORT_ORDER_WITH_LIMIT)
    {
      SORT_INFO *sort_info_p;
      /* get scan id of input file */
      sort_info_p = (SORT_INFO *) sort_param->get_arg;

      parallel_num = sort_listfile_parallel_degree (sort_info_p, sort_param->px_type);
      if (parallel_num < 2)
	{
	  /* single process */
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
	  /* clamp to the number of workers actually reserved: try_reserve_workers () may grant a partial reservation under worker-pool contention. Pushing parallel_num tasks when fewer were reserved over-subscribes the shared pool. Same pattern as parallel scan / hash join. */
	  return sort_param->px_worker_manager->get_reserved_workers ();
	}
    }
  else if (sort_param->px_type == SORT_GROUP_BY || sort_param->px_type == SORT_ANALYTIC)
    {
      SORT_LISTFILE_PX_ARG *px = (SORT_LISTFILE_PX_ARG *) sort_param->px_extra_arg;
      if (px == NULL)
	{
	  return 1;
	}
      QFILE_LIST_ID *input_list = px->input_list;
      parallel_num =
	parallel_query::compute_parallel_degree (parallel_query::parallel_type::SORT, input_list->page_cnt,
						 px->parallelism /* hint */ );
      if (parallel_num < 2 || input_list->tuple_cnt < parallel_num || input_list->page_cnt < parallel_num)
	{
	  return 1;
	}
      sort_param->px_worker_manager = parallel_query::worker_manager::try_reserve_workers (parallel_num);
      /* clamp to the actual reservation (same as the ORDER_BY branch). */
      return (sort_param->px_worker_manager == NULL) ? 1 : sort_param->px_worker_manager->get_reserved_workers ();
    }
  else
    {
      /* Not implemented yet */
      return 1;
    }

  /* single process */
  return 1;
}

/*
 * sort_put_result_for_parallel () - put result file for parallel
 *   return:
 *   thread_p(in):
 *   sort_param(in):
 */
void
sort_put_result_for_parallel (cubthread::entry & thread_ref, SORT_PARAM * sort_param)
{
  THREAD_ENTRY *thread_p = &thread_ref;
  SORT_INFO *sort_info_p = NULL, *ori_sort_info_p;
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;
  PX_STATUS px_status;

  thread_ref.tran_index = sort_param->px_orig_thread_p->tran_index;
  thread_ref.m_px_orig_thread_entry = sort_param->px_orig_thread_p;
  thread_ref.conn_entry = sort_param->px_orig_thread_p->conn_entry;

  thread_p->push_resource_tracks ();

  thread_ref.on_trace = sort_param->px_orig_thread_p->on_trace;
  thread_set_sort_stats_active (thread_p, true);
  if (perfmon_parallel_stats_needed (&thread_ref))
    {
      perfmon_initialize_parallel_stats (&thread_ref);
    }
  if (thread_is_on_trace (sort_param->px_orig_thread_p))
    {
      tsc_getticks (&start_tick);
    }

  if (sort_param->px_type == SORT_ORDER_BY)
    {
      sort_info_p = (SORT_INFO *) sort_param->put_arg;
      ori_sort_info_p = (SORT_INFO *) sort_param->ori_sort_param->put_arg;
      if (sort_param->file_contents[0].start_index == 0)
	{
	  /* first file : use origin output temp file */
	  sort_info_p->output_file = ori_sort_info_p->output_file;
	}
      else
	{
	  sort_info_p->output_file =
	    qfile_open_list (thread_p, &ori_sort_info_p->input_file->type_list, ori_sort_info_p->sort_list_p,
			     ori_sort_info_p->input_file->query_id, ori_sort_info_p->flag | QFILE_FLAG_NO_MEMBUF, NULL);
	}
    }

  /* write last temp file */
  if (sort_put_result_from_tmpfile (thread_p, sort_param, sort_param->file_contents[0].start_index) != NO_ERROR)
    {
      px_status = PX_ERR_FAILED;
    }
  else
    {
      px_status = PX_DONE;
    }

  if (sort_param->px_type == SORT_ORDER_BY)
    {
      qfile_close_list (thread_p, sort_info_p->output_file);
      if (sort_info_p->output_recdes.data)
	{
	  db_private_free_and_init (NULL, sort_info_p->output_recdes.data);
	  sort_info_p->output_recdes.data = NULL;
	}
    }

  if (thread_is_on_trace (sort_param->px_orig_thread_p))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);
      TSC_ADD_TIMEVAL (sort_param->orderby_stats.orderby_time, tv_diff);

      sort_param->orderby_stats.orderby_pages += (perfmon_get_from_statistic (thread_p, PSTAT_SORT_NUM_DATA_PAGES));
      sort_param->orderby_stats.orderby_ioreads += (perfmon_get_from_statistic (thread_p, PSTAT_SORT_NUM_IO_PAGES));
    }
  thread_set_sort_stats_active (thread_p, false);
  sort_px_hand_over_stats (thread_p, sort_param);
  thread_p->pop_resource_tracks ();

  /* done */
  pthread_mutex_lock (sort_param->px_mtx);
  sort_param->px_status = px_status;
  if (px_status == PX_ERR_FAILED)
    {
      sort_param->main_error_context->get_current_error_level ().swap (cuberr::context::get_thread_local_error ());
    }
  thread_ref.m_px_orig_thread_entry = NULL;
  pthread_cond_signal (sort_param->complete_cond);
  pthread_mutex_unlock (sort_param->px_mtx);
}

/*
 * sort_start_parallelism () - start parallelism
 *   return: NO_ERROR
 *   px_sort_param(in):
 *   sort_param(in):
 *   parallel_num(in):
 *   sort_parallel_type(in):
 */
int
sort_start_parallelism (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param, SORT_PARAM * sort_param)
{
  int error = NO_ERROR;
  int parallel_num = sort_param->px_parallel_num;

  /* copy sort_param for parallel sort */
  error = sort_copy_sort_param (thread_p, px_sort_param, sort_param, parallel_num);
  if (error != NO_ERROR)
    {
      return ER_FAILED;
    }

  /* case of ORDER BY / ORDER WITH LIMIT — open shared sector scan; put_arg differs per type */
  if (sort_param->px_type == SORT_ORDER_BY || sort_param->px_type == SORT_ORDER_WITH_LIMIT)
    {
      SORT_INFO *sort_info_p = (SORT_INFO *) sort_param->get_arg;
      QFILE_LIST_ID *input_file = sort_info_p->input_file;

      /* open shared sector scan — all workers atomically steal sectors from this */
      sort_param->px_sector_scan =
	(QFILE_LIST_SECTOR_SCAN_INFO *) db_private_alloc (thread_p, sizeof (QFILE_LIST_SECTOR_SCAN_INFO));
      if (sort_param->px_sector_scan == NULL)
	{
	  return ER_FAILED;
	}
      placement_new (sort_param->px_sector_scan);

      error = qfile_open_list_sector_scan (thread_p, input_file, sort_param->px_sector_scan);
      if (error != NO_ERROR)
	{
	  qfile_close_list_sector_scan (thread_p, sort_param->px_sector_scan);
	  sort_param->px_sector_scan->~qfile_list_sector_scan_info ();
	  db_private_free_and_init (thread_p, sort_param->px_sector_scan);
	  return ER_FAILED;
	}

      /* null out get_arg/put_arg so cleanup skips workers not yet initialized */
      for (int i = 0; i < parallel_num; i++)
	{
	  px_sort_param[i].get_arg = NULL;
	  px_sort_param[i].put_arg = NULL;
	}

      for (int i = 0; i < parallel_num; i++)
	{
	  if (sort_param->px_type == SORT_ORDER_BY)
	    {
	      /* Deep-copy put_arg so each worker has its own output_file.
	       * sort_copy_sort_param did a shallow memcpy, so put_arg still
	       * points to the main sort_param's SORT_INFO. */
	      error =
		sort_copy_sort_info (thread_p, (SORT_INFO **) & px_sort_param[i].put_arg,
				     (SORT_INFO *) sort_param->put_arg);
	      if (error != NO_ERROR)
		{
		  return ER_FAILED;
		}
	    }
	  else
	    {
	      /* ORDER_WITH_LIMIT: put is done serially by the main thread after
	       * fan-in; workers only sort their partition into a temp run. */
	      px_sort_param[i].put_fn = NULL;
	      px_sort_param[i].put_arg = NULL;
	    }

	  /* get_arg: key_info/input_file/px_state — plain copy, no deep s_id */
	  SORT_INFO *worker_info_p = (SORT_INFO *) db_private_alloc (thread_p, sizeof (SORT_INFO));
	  if (worker_info_p == NULL)
	    {
	      return ER_FAILED;
	    }
	  memcpy (worker_info_p, sort_param->get_arg, sizeof (SORT_INFO));
	  SORTKEY_INFO_INIT_WORKER_CARRY (&worker_info_p->key_info);
	  worker_info_p->s_id = NULL;	/* not used by qfile_sort_get_next_parallel */
	  worker_info_p->output_file = NULL;
	  worker_info_p->input_file = NULL;	/* set below */
	  worker_info_p->px_state = NULL;	/* set below */
	  px_sort_param[i].get_arg = worker_info_p;

	  /* clone input_file so each worker can redirect tfile_vfid for overflow handling */
	  worker_info_p->input_file = qfile_clone_list_id (input_file, true, QFILE_SKIP_DEPENDENT);
	  if (worker_info_p->input_file == NULL)
	    {
	      return ER_FAILED;
	    }

	  sort_px_list_state *state = (sort_px_list_state *) db_private_alloc (thread_p, sizeof (sort_px_list_state));
	  if (state == NULL)
	    {
	      return ER_FAILED;
	    }
	  placement_new (state);

	  state->sector_scan = sort_param->px_sector_scan;
	  state->curr_page = NULL;
	  state->curr_tfile = NULL;
	  VPID_SET_NULL (&state->curr_vpid);
	  state->curr_tplno = 0;
	  state->curr_offset = 0;
	  state->tplrec.size = 0;
	  state->tplrec.tpl = NULL;

	  worker_info_p->px_state = state;
	  px_sort_param[i].get_fn = &qfile_sort_get_next_parallel;
	}
    }
  else if (sort_param->px_type == SORT_GROUP_BY || sort_param->px_type == SORT_ANALYTIC)
    {
      SORT_LISTFILE_PX_ARG *px = (SORT_LISTFILE_PX_ARG *) sort_param->px_extra_arg;
      QFILE_LIST_ID *input_list = px->input_list;

      /* open shared sector scan */
      sort_param->px_sector_scan =
	(QFILE_LIST_SECTOR_SCAN_INFO *) db_private_alloc (thread_p, sizeof (QFILE_LIST_SECTOR_SCAN_INFO));
      if (sort_param->px_sector_scan == NULL)
	{
	  return ER_FAILED;
	}
      placement_new (sort_param->px_sector_scan);

      error = qfile_open_list_sector_scan (thread_p, input_list, sort_param->px_sector_scan);
      if (error != NO_ERROR)
	{
	  qfile_close_list_sector_scan (thread_p, sort_param->px_sector_scan);
	  sort_param->px_sector_scan->~qfile_list_sector_scan_info ();
	  db_private_free_and_init (thread_p, sort_param->px_sector_scan);
	  return ER_FAILED;
	}

      /* null out get_arg so partial-init cleanup is safe */
      for (int i = 0; i < parallel_num; i++)
	{
	  px_sort_param[i].get_arg = NULL;
	  px_sort_param[i].put_fn = NULL;
	  px_sort_param[i].put_arg = NULL;
	}

      for (int i = 0; i < parallel_num; i++)
	{
	  /* Workers reuse qfile_sort_get_next_parallel via SORT_INFO.
	   * key_info is shallow-copied: workers share the SUBKEY_INFO array
	   * read-only — safe since gbstate outlives SORT_WAIT_PARALLEL. */
	  SORT_INFO *winfo = (SORT_INFO *) db_private_alloc (thread_p, sizeof (SORT_INFO));
	  if (winfo == NULL)
	    {
	      return ER_FAILED;
	    }
	  memset (winfo, 0, sizeof (SORT_INFO));
	  memcpy (&winfo->key_info, px->key_info, sizeof (SORTKEY_INFO));
	  SORTKEY_INFO_INIT_WORKER_CARRY (&winfo->key_info);

	  /* clone input_file per worker so overflow tfile_vfid redirect is thread-safe */
	  winfo->input_file = qfile_clone_list_id (input_list, true, QFILE_SKIP_DEPENDENT);
	  if (winfo->input_file == NULL)
	    {
	      db_private_free_and_init (thread_p, winfo);
	      return ER_FAILED;
	    }

	  sort_px_list_state *state = (sort_px_list_state *) db_private_alloc (thread_p, sizeof (sort_px_list_state));
	  if (state == NULL)
	    {
	      qfile_free_list_id (winfo->input_file);
	      db_private_free_and_init (thread_p, winfo);
	      return ER_FAILED;
	    }
	  placement_new (state);

	  state->sector_scan = sort_param->px_sector_scan;
	  state->curr_page = NULL;
	  state->curr_tfile = NULL;
	  VPID_SET_NULL (&state->curr_vpid);
	  state->curr_tplno = 0;
	  state->curr_offset = 0;
	  state->tplrec.size = 0;
	  state->tplrec.tpl = NULL;

	  winfo->px_state = state;
	  px_sort_param[i].get_arg = winfo;
	  px_sort_param[i].get_fn = &qfile_sort_get_next_parallel;
	}
    }
  else
    {
      /* not implemented yet (analytic function) */
      return ER_FAILED;
    }

  return error;
}

/*
 * sort_merge_worker_runs_for_put () - fan-in Phase 2 for the sorts whose put the main thread runs serially
 *   (SORT_ORDER_WITH_LIMIT, SORT_GROUP_BY, SORT_ANALYTIC).
 *   Merges worker output runs via the async merge queue (shared helpers in sort_merge_queue_*) only until
 *   SORT_MAX_HALF_FILES runs are left and hands those to sort_param as its input files. sort_put_worker_runs ()
 *   merges them and puts each record as it is merged, the way a serial sort's last merge pass does, so the
 *   merged result is never written to a temp file and read back.
 *
 *   Exit state on success (>= 1 non-empty worker run):
 *     sort_param->tot_runs      = number of runs left (1 .. SORT_MAX_HALF_FILES)
 *     sort_param->half_files    = tot_runs
 *     sort_param->tot_tempfiles = 2 * tot_runs   (temp[half_files..] are the output slots)
 *     sort_param->temp[i]       = run i, file_contents[i].{first_run=0, last_run=0, num_pages[0]=its page count}
 *   Exit state when all workers produced empty output:
 *     sort_param->tot_runs      = 0
 */
static int
sort_merge_worker_runs_for_put (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param, SORT_PARAM * sort_param,
				int parallel_num)
{
  int error = NO_ERROR;
  SORT_MERGE_QUEUE_CTX qctx;
  int enqueued;
  int i;

  if (parallel_num > SORT_MAX_PARALLEL)
    {
      return ER_FAILED;
    }

  sort_merge_queue_ctx_init (&qctx, sort_param, px_sort_param, parallel_num);
  qctx.target_runs = SORT_MAX_HALF_FILES;
  enqueued = sort_merge_queue_enqueue_initial_runs (&qctx, px_sort_param, parallel_num);

  if (enqueued == 0)
    {
      /* All workers produced empty output — nothing to merge. */
      sort_param->tot_runs = 0;
      goto cleanup;
    }

  if (qctx.queue_size > qctx.target_runs)
    {
      error = sort_merge_queue_run (thread_p, &qctx);
      if (error != NO_ERROR)
	{
	  goto cleanup;
	}
    }

  /* Point sort_param at the runs left for Phase 3. */
  sort_param->tot_runs = qctx.queue_size;
  for (i = 0; i < sort_param->tot_runs; i++)
    {
      RESULT_RUN run = sort_merge_queue_dequeue (&qctx);

      sort_param->temp[i] = run.temp_file;
      file_find_nth_cursor_reset (&sort_param->temp_cursor[i]);
      sort_param->file_contents[i].num_pages[0] = run.num_pages;
      sort_param->file_contents[i].first_run = 0;
      sort_param->file_contents[i].last_run = 0;
    }
  sort_param->half_files = sort_param->tot_runs;
  sort_param->tot_tempfiles = sort_param->tot_runs * 2;
  sort_param->in_half = 0;

cleanup:
  sort_merge_free_worker_input_files (px_sort_param, parallel_num);
  sort_merge_queue_ctx_destroy (&qctx);

  return error;
}

/*
 * sort_put_worker_runs () - Phase 3 after sort_merge_worker_runs_for_put: merge the runs it left on the main
 *   thread and call put_fn for every record in globally sorted order.
 */
static int
sort_put_worker_runs (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param)
{
  int error = NO_ERROR;
  int file_pg_cnt_est;
  int px_parallel_num;
  int i;

  assert (sort_param->put_fn != NULL);

  if (sort_param->tot_runs == 1)
    {
      /* nothing to merge, and sort_exphase_merge would skip its loop */
      sort_param->px_result_file_idx = 0;
      return sort_put_result_from_tmpfile (thread_p, sort_param, 0);
    }

  /* the merge expects its output files although the last pass puts instead of writing */
  file_pg_cnt_est = MAX (1, sort_get_avg_numpages_of_nonempty_tmpfile (sort_param));
  for (i = sort_param->half_files; i < sort_param->tot_tempfiles; i++)
    {
      error =
	sort_add_new_file (thread_p, &sort_param->temp[i], &sort_param->temp_cursor[i], file_pg_cnt_est, true,
			   sort_param->tde_encrypted);
      if (error != NO_ERROR)
	{
	  return error;
	}
    }

  /* the last merge pass puts only on a sort that is not parallel; the workers are done, so this one no longer is */
  px_parallel_num = sort_param->px_parallel_num;
  sort_param->px_parallel_num = 1;
  if (sort_param->option == SORT_ELIM_DUP)
    {
      error = sort_exphase_merge_elim_dup (thread_p, sort_param);
    }
  else
    {
      error = sort_exphase_merge (thread_p, sort_param);
    }
  sort_param->px_parallel_num = px_parallel_num;

  return error;
}

/*
 * sort_retire_px_temp_files () - Retire the temp files the workers still hold
 *   return: void
 *   px_sort_param(in/out): worker parameters
 *   parallel_num(in): number of workers
 *   keep_result_run(in): keep each worker's result run, which the merge queue takes over
 *
 * Note: Call this only while the workers still own their runs. Once sort_end_parallelism () has
 *       handed them over, a run may sit in the merge queue or in the main parameters and retiring
 *       it here would retire it twice.
 */
static void
sort_retire_px_temp_files (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param, int parallel_num, bool keep_result_run)
{
  int i, k;

  if (px_sort_param == NULL)
    {
      return;
    }

  for (i = 0; i < parallel_num; i++)
    {
      for (k = 0; k < px_sort_param[i].tot_tempfiles; k++)
	{
	  if (keep_result_run && k == px_sort_param[i].px_result_file_idx)
	    {
	      continue;
	    }
	  if (px_sort_param[i].temp[k].volid == NULL_VOLID)
	    {
	      continue;
	    }

	  if (file_temp_retire (thread_p, &px_sort_param[i].temp[k]) != NO_ERROR)
	    {
	      /* keep the identifier: file_temp_retire () already took the file off the transaction list */
	      ASSERT_ERROR ();
	      continue;
	    }

	  VFID_SET_NULL (&px_sort_param[i].temp[k]);
	  file_find_nth_cursor_reset (&px_sort_param[i].temp_cursor[k]);
	}
    }
}

#if defined(SERVER_MODE)
/*
 * sort_px_hand_over_stats () - hand a worker's statistics over to its parameters
 *   return: void
 *   thread_p(in): the worker
 *   px_sort_param(in): the worker's parameters
 *
 * Note: sort_listfile () merges them into the main thread once every worker is done. A merge-queue slot runs
 *       several merges, so a second hand-over adds to the first.
 */
static void
sort_px_hand_over_stats (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param)
{
  if (thread_p->m_px_stats == NULL)
    {
      return;
    }

  if (px_sort_param->px_stats == NULL)
    {
      px_sort_param->px_stats = thread_p->m_px_stats;
      thread_p->m_px_stats = NULL;
      thread_p->m_uses_px_stats = false;
    }
  else
    {
      perfmon_merge_values (px_sort_param->px_stats, thread_p->m_px_stats);
      perfmon_destroy_parallel_stats (thread_p);
    }
}
#endif /* SERVER_MODE */

/*
 * sort_end_parallelism () - end parallelism
 *   return: NO_ERROR
 *   px_sort_param(in):
 *   sort_param(in):
 *   parallel_num(in):
 *   sort_parallel_type(in):
 */
int
sort_end_parallelism (THREAD_ENTRY * thread_p, SORT_PARAM * px_sort_param, SORT_PARAM * sort_param)
{
  int error = NO_ERROR;
  int parallel_num = sort_param->px_parallel_num;

  /* Free shared sector scan — workers are done at this point */
  if (sort_param->px_sector_scan != NULL)
    {
      qfile_close_list_sector_scan (thread_p, sort_param->px_sector_scan);
      sort_param->px_sector_scan->~qfile_list_sector_scan_info ();
      db_private_free_and_init (thread_p, sort_param->px_sector_scan);
    }

  if (sort_param->px_type == SORT_ORDER_BY || sort_param->px_type == SORT_ORDER_WITH_LIMIT)
    {
      if (sort_param->px_type == SORT_ORDER_BY)
	{
	  /* fan-in merge + split + parallel put into per-worker output files */
	  error = sort_merge_run_for_parallel (thread_p, px_sort_param, sort_param, parallel_num);
	  if (error != NO_ERROR)
	    {
	      return ER_FAILED;
	    }
	}
      else
	{
	  /* ORDER_WITH_LIMIT: fan-in, then serial put via put_fn (qexec_ordby_put_next) in the last merge.
	   * put_fn must not run in parallel because ordbynum_val state is shared and
	   * SORT_PUT_STOP must fire exactly once at the global LIMIT boundary. */
	  error = sort_merge_worker_runs_for_put (thread_p, px_sort_param, sort_param, parallel_num);
	  if (error != NO_ERROR)
	    {
	      return ER_FAILED;
	    }

	  if (sort_param->tot_runs > 0)
	    {
	      error = sort_put_worker_runs (thread_p, sort_param);
	      if (error != NO_ERROR)
		{
		  return ER_FAILED;
		}
	    }
	}

      /* Collect per-worker trace stats into orderby_stats. */
      ORDERBY_STATS *orderby_stats = (ORDERBY_STATS *) ((SORT_INFO *) sort_param->get_arg)->orderby_stats;
      if (orderby_stats && thread_is_on_trace (thread_p))
	{
	  orderby_stats->px_min_orderby_time = std::numeric_limits < UINT64 >::max ();
	  orderby_stats->px_min_orderby_pages = std::numeric_limits < UINT64 >::max ();
	  orderby_stats->px_min_orderby_ioreads = std::numeric_limits < UINT64 >::max ();

	  for (int i = 0; i < parallel_num; i++)
	    {
	      orderby_stats->px_min_orderby_time =
		std::min (orderby_stats->px_min_orderby_time,
			  (UINT64) (TO_MSEC (px_sort_param[i].orderby_stats.orderby_time)));
	      orderby_stats->px_max_orderby_time =
		std::max (orderby_stats->px_max_orderby_time,
			  (UINT64) (TO_MSEC (px_sort_param[i].orderby_stats.orderby_time)));
	      orderby_stats->px_min_orderby_pages =
		std::min (orderby_stats->px_min_orderby_pages, px_sort_param[i].orderby_stats.orderby_pages);
	      orderby_stats->px_max_orderby_pages =
		std::max (orderby_stats->px_max_orderby_pages, px_sort_param[i].orderby_stats.orderby_pages);
	      orderby_stats->px_min_orderby_ioreads =
		std::min (orderby_stats->px_min_orderby_ioreads, px_sort_param[i].orderby_stats.orderby_ioreads);
	      orderby_stats->px_max_orderby_ioreads =
		std::max (orderby_stats->px_max_orderby_ioreads, px_sort_param[i].orderby_stats.orderby_ioreads);
	    }
	  orderby_stats->parallel_num = parallel_num;
	}
    }
  else if (sort_param->px_type == SORT_GROUP_BY || sort_param->px_type == SORT_ANALYTIC)
    {
      /* Collect per-worker inphase timing into trace stats (GROUPBY_STATS / ANALYTIC_STATS). */
      SORT_LISTFILE_PX_ARG *px = (SORT_LISTFILE_PX_ARG *) sort_param->px_extra_arg;
      if (px != NULL && px->stats != NULL && thread_is_on_trace (thread_p))
	{
	  UINT64 min_time = std::numeric_limits < UINT64 >::max (), max_time = 0;
	  UINT64 min_pages = std::numeric_limits < UINT64 >::max (), max_pages = 0;
	  UINT64 min_ioreads = std::numeric_limits < UINT64 >::max (), max_ioreads = 0;

	  for (int i = 0; i < parallel_num; i++)
	    {
	      min_time = std::min (min_time, (UINT64) (TO_MSEC (px_sort_param[i].orderby_stats.orderby_time)));
	      max_time = std::max (max_time, (UINT64) (TO_MSEC (px_sort_param[i].orderby_stats.orderby_time)));
	      min_pages = std::min (min_pages, px_sort_param[i].orderby_stats.orderby_pages);
	      max_pages = std::max (max_pages, px_sort_param[i].orderby_stats.orderby_pages);
	      min_ioreads = std::min (min_ioreads, px_sort_param[i].orderby_stats.orderby_ioreads);
	      max_ioreads = std::max (max_ioreads, px_sort_param[i].orderby_stats.orderby_ioreads);
	    }

	  if (sort_param->px_type == SORT_GROUP_BY)
	    {
	      GROUPBY_STATS *gstats = (GROUPBY_STATS *) px->stats;
	      gstats->px_min_groupby_time = min_time;
	      gstats->px_max_groupby_time = max_time;
	      gstats->px_min_groupby_pages = min_pages;
	      gstats->px_max_groupby_pages = max_pages;
	      gstats->px_min_groupby_ioreads = min_ioreads;
	      gstats->px_max_groupby_ioreads = max_ioreads;
	      gstats->parallel_num = parallel_num;
	    }
	  else
	    {
	      ANALYTIC_STATS *astats = (ANALYTIC_STATS *) px->stats;
	      astats->px_min_analytic_time = min_time;
	      astats->px_max_analytic_time = max_time;
	      astats->px_min_analytic_pages = min_pages;
	      astats->px_max_analytic_pages = max_pages;
	      astats->px_min_analytic_ioreads = min_ioreads;
	      astats->px_max_analytic_ioreads = max_ioreads;
	      astats->parallel_num = parallel_num;
	    }
	}

      /* Phase 2: fan-in — merge worker runs down to SORT_MAX_HALF_FILES */
      error = sort_merge_worker_runs_for_put (thread_p, px_sort_param, sort_param, parallel_num);
      if (error != NO_ERROR)
	{
	  return ER_FAILED;
	}

      /* All workers produced empty output — no tuples to process */
      if (sort_param->tot_runs == 0)
	{
	  return NO_ERROR;
	}

      /* Phase 3: the last merge calls put_fn (qexec_gby_put_next / qexec_analytic_put_next) once per tuple
       * in globally sorted order */
      error = sort_put_worker_runs (thread_p, sort_param);
      if (error != NO_ERROR)
	{
	  return ER_FAILED;
	}
    }
  else
    {
      /* not implemented yet */
      return ER_FAILED;
    }

  return error;
}
#endif

/*
 * sort_write_area () - Write memory area to disk
 *   return:
 *   vfid(in): file identifier to write the pages contained in the area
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
sort_write_area (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int first_page,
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
 * sort_read_area () - Read memory area from disk
 *   return:
 *   vfid(in): file identifier to read the pages from
 *   first_page(in): first page to be read from the file
 *   num_pages(in): size of the memory area in terms of number of pages it
 *                  accommodates
 *   area_start(in): beginning address of the area
 *
 * Note: This function reads in successive pages of the specified file into
 *       the given memory area until this area becomes full. A run is read once, by the merge that consumes it, and a
 *       page that is written again is fixed as a new page, so each page is discarded once copied (without being
 *       flushed) instead of staying in the buffer and pushing out pages that are still needed, such as the sort input
 *       that the put reads again.
 */
static int
sort_read_area (THREAD_ENTRY * thread_p, VFID * vfid, FILE_FIND_NTH_CURSOR * cursor, int first_page,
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
      if (pgbuf_copy_temp_page_to_area_and_discard (thread_p, &vpid, page_ptr) == NULL)
	{
	  ASSERT_ERROR_AND_SET (ret);
	  return ret;
	}

      page_ptr += DB_PAGESIZE;
    }

  return NO_ERROR;
}

/*
 * sort_get_num_half_tmpfiles () - Determines the number of temporary files to be used
 *                        during the sorting process
 *   return:
 *   tot_buffers(in): total number of buffers in the buffer pool area
 *   input_pages(in): size of the input file in terms of number of pages it
 *                    occupies
 *
 */
static int
sort_get_num_half_tmpfiles (int tot_buffers, int input_pages)
{
  int half_files = tot_buffers - 1;
  int exp_num_runs = 0;

  /* If there is an estimate on number of input pages */
  if (input_pages > 0)
    {
      /* Conservatively estimate number of runs that will be produced */
      exp_num_runs = CEIL_PTVDIV (input_pages, tot_buffers) + 1;

      if (exp_num_runs < half_files)
	{
	  if ((exp_num_runs > (tot_buffers / 2)))
	    {
	      half_files = exp_num_runs;
	    }
	  else
	    {
	      half_files = (tot_buffers / 2);
	    }
	}
    }

  /* no more files than the runs expected, but as many as a merge pass took before it merged up to
   * SORT_MAX_HALF_FILES runs (the input files are created at once, so a file no run goes to only costs) */
  if (input_pages > 0 && half_files > SORT_FEW_HALF_FILES)
    {
      half_files = MAX (MIN (half_files, exp_num_runs), SORT_FEW_HALF_FILES);
    }

  /* Precaution against underestimation on exp_num_runs and having too few files to merge them */
  if (half_files < SORT_MIN_HALF_FILES)
    {
      return SORT_MIN_HALF_FILES;
    }

  if (half_files < SORT_MAX_HALF_FILES)
    {
      return half_files;
    }
  else
    {
      /* Precaution against saturation (i.e. having too many files) */
      return SORT_MAX_HALF_FILES;
    }
}

/*
 * sort_checkalloc_numpages_of_outfiles () - Check sizes of output files
 *   return: error code
 *   sort_param(in): sort parameters
 *
 * Note: This function determines how many pages will be needed by each output
 *       file of the current stage of the merging phase. This is done by going
 *       over the file_contents lists of the input files and determining how
 *       many pages they will eventually contribute to each output file.
 *       (Again, this is an estimate, not an exact number on the size of output
 *       files.) It then checks whether these output files have that many pages
 *       already. If some of them need more pages, it allocates new pages.
 */
static int
sort_checkalloc_numpages_of_outfiles (THREAD_ENTRY * thread_p, SORT_PARAM * sort_param)
{
  int out_file;
  int out_half;
  int needed_pages[2 * SORT_MAX_HALF_FILES];
  int contains;
  int alloc_pages;
  int i, j;

  int error_code = NO_ERROR;

  for (i = 0; i < (int) DIM (needed_pages); i++)
    {
      needed_pages[i] = 0;
    }

  if (sort_param->in_half == 0)
    {
      out_half = sort_param->half_files;
    }
  else
    {
      out_half = 0;
    }

  /* Estimate the sizes of all new runs to be flushed on output files */
  for (i = sort_param->in_half; i < sort_param->in_half + sort_param->half_files; i++)
    {
      out_file = out_half;

      /* If the list is not empty */
      j = sort_param->file_contents[i].first_run;
      if (j > -1)
	{
	  for (; j <= sort_param->file_contents[i].last_run; j++)
	    {
	      needed_pages[out_file] += sort_param->file_contents[i].num_pages[j];

	      if (++out_file >= out_half + sort_param->half_files)
		{
		  out_file = out_half;
		}
	    }
	}
    }

  /* Allocate enough pages to each output file We don't initialize pages during allocation since we do not care the
   * state of the pages after a rollback or system crashes. Nothing need to be log on the page. The pages are
   * initialized at a later time. */

  /* Files are traversed in reverse order, in order to destroy unnecessary files first. It is expected that returned
   * pages will be reused by the next allocation. */
  for (i = out_half + sort_param->half_files - 1; i >= out_half; i--)
    {
      if (needed_pages[i] > 0)
	{
	  assert (!VFID_ISNULL (&sort_param->temp[i]));
	  error_code = file_get_num_user_pages (thread_p, &sort_param->temp[i], &contains);
	  if (error_code != NO_ERROR)
	    {
	      ASSERT_ERROR ();
	      return error_code;
	    }
	  alloc_pages = (needed_pages[i] - contains);
	  if (alloc_pages > 0)
	    {
	      error_code = file_alloc_multiple (thread_p, &sort_param->temp[i], NULL, NULL, alloc_pages, NULL);
	      if (error_code != NO_ERROR)
		{
		  ASSERT_ERROR ();
		  return error_code;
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
		  return error_code;
		}
	      VFID_SET_NULL (&sort_param->temp[i]);
	      file_find_nth_cursor_reset (&sort_param->temp_cursor[i]);
	    }
	}
    }
  return NO_ERROR;
}

/*
 * sort_get_numpages_of_active_infiles () - Find number of active input files
 *   return:
 *   sort_param(in): sort parameters
 *
 * Note: This function determines how many of the input files still
 *       have input runs (active) to participate in while the merging
 *       process which produces larger size runs. For this purpose,
 *       it checks the file_contents list of each input file. Once the
 *       first file with no remaining input runs (unactive) is found,
 *       it is concluded that all the remaining input temporary files
 *       are also inactive (because of balanced distribution of runs to
 *       the files).
 */
static int
sort_get_numpages_of_active_infiles (const SORT_PARAM * sort_param)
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
 * sort_find_inbuf_size () - Distribute buffers
 *   return:
 *   tot_buffers(in): number of total buffers in the buffer pool area
 *   in_sections(in): number of input sections into which this buffer pool area
 *                    should be divided into (in other words, the number of
 *                    active input files)
 *
 * Note: This function distributes the buffers of the buffer pool area
 *       (i.e., the internal memory) among the active input files and
 *       the output file. Recall that each active input file and the
 *       output file will have a section in the buffer pool area.
 *       This function returns the size of each input section in terms
 *       of number of buffers it occupies. Naturally, the output
 *       section will have the remaining buffers.
 *
 *       Note that when the input runs are merged together the
 *       number of read operations is (roughly) equal to the
 *       number of write operations. For that reason this function
 *       reserves roughly half of the buffers for the output section
 *       and distributes the remaining ones evenly among the input
 *       sections, as each input run is approximately the same size.
 */
static int
sort_find_inbuf_size (int tot_buffers, int in_sections)
{
  int in_sectsize;

  /* Allocate half of the total buffers to output buffer area */
  in_sectsize = (tot_buffers / (in_sections << 1));
  if (in_sectsize != 0)
    {
      return in_sectsize;
    }
  else
    {
      return 1;
    }
}

/*
 * sort_run_add_new () - Adds a new node to the end of the given list
 *   return: NO_ERROR
 *   file_contents(in): which list to add
 *   num_pages(in): what value to put for the new run
 */
static int
sort_run_add_new (FILE_CONTENTS * file_contents, int num_pages)
{
  int new_total_elements;
  int ret = NO_ERROR;

  if (file_contents->first_run == -1)
    {
      /* This is an empty list */
      file_contents->first_run = 0;
      file_contents->last_run = 0;
    }
  else
    {
      file_contents->last_run++;
    }

  /* If there is no room in the dynamic array to keep the next element of the list; expand the dynamic array. */
  if (file_contents->last_run >= file_contents->num_slots)
    {
      new_total_elements = ((int) (((float) file_contents->num_slots * SORT_EXPAND_DYN_ARRAY_RATIO) + 0.5));
      file_contents->num_pages = (int *) realloc (file_contents->num_pages, new_total_elements * sizeof (int));
      if (file_contents->num_pages == NULL)
	{
	  return ER_FAILED;
	}
      file_contents->num_slots = new_total_elements;
    }

  /* Put the "num_pages" info to the "last_run" slot of the array */
  file_contents->num_pages[file_contents->last_run] = num_pages;

  return ret;
}

/*
 * sort_run_remove_first () - Removes the first run of the given file contents list
 *   return: void
 *   file_contents(in): which list to remove from
 */
static void
sort_run_remove_first (FILE_CONTENTS * file_contents)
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
 * sort_get_num_file_contents () - Returns the number of elements kept in the
 *                           given linked list
 *   return:
 *   file_contents(in): which list
 */
static int
sort_get_num_file_contents (FILE_CONTENTS * file_contents)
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

#if defined(CUBRID_DEBUG)
/*
 * sort_print_file_contents () - Prints the elements of the given file contents list
 *   return: void
 *   file_contents(in): which list to print
 *
 * Note: It is used for debugging purposes.
 */
static void
sort_print_file_contents (const FILE_CONTENTS * file_contents)
{
  int j;

  /* If the list is not empty */
  j = file_contents->first_run;
  if (j > -1)
    {
      fprintf (stdout, "File contents:\n");
      for (; j <= file_contents->last_run; j++)
	{
	  fprintf (stdout, " Run with %3d pages\n", file_contents->num_pages[j]);
	}
    }
  else
    {
      fprintf (stdout, "Empty file:\n");
    }
}
#endif /* CUBRID_DEBUG */
