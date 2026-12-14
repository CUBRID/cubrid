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
 * external_sort.h - External sorting module
 */

#ifndef _EXTERNAL_SORT_H_
#define _EXTERNAL_SORT_H_

#ident "$Id$"

#if !defined (SERVER_MODE) && !defined (SA_MODE)
#error Belongs to server module
#endif /* !defined (SERVER_MODE) && !defined (SA_MODE) */

#include "error_manager.h"
#include "query_list.h"
#include "storage_common.h"
#include "thread_compat.hpp"

#define SORT_PUT_STOP     2

#define NO_SORT_LIMIT (-1)

#define SORT_RECORD_LENGTH_SIZE (sizeof(INT64))	/* for 8byte align */
#define SORT_RECORD_LENGTH(item_p) (*((int *) ((item_p) - SORT_RECORD_LENGTH_SIZE)))

typedef enum
{
  SORT_REC_DOESNT_FIT,
  SORT_SUCCESS,
  SORT_NOMORE_RECS,
  SORT_ERROR_OCCURRED
} SORT_STATUS;

typedef enum
{
  SORT_ELIM_DUP,		/* eliminate duplicate */
  SORT_DUP			/* allow duplicate */
} SORT_DUP_OPTION;

typedef enum
{
  SORT_ORDER_BY,
  SORT_ORDER_WITH_LIMIT,
  SORT_GROUP_BY,
  SORT_ANALYTIC
} SORT_PARALLEL_TYPE;

typedef SORT_STATUS SORT_GET_FUNC (THREAD_ENTRY * thread_p, RECDES *, void *);
typedef int SORT_PUT_FUNC (THREAD_ENTRY * thread_p, const RECDES *, void *);
typedef int SORT_CMP_FUNC (const void *, const void *, void *);

typedef struct SORT_REC SORT_REC;
typedef struct SUBKEY_INFO SUBKEY_INFO;
typedef struct SORTKEY_INFO SORTKEY_INFO;
typedef struct SORT_INFO SORT_INFO;

struct SORT_REC
{
  SORT_REC *next;		/* forward link for duplicate sort_key value */
  union
  {
    /* Bread crumbs back to the original tuple, so that we can go straight there after the keys have been sorted. */
    struct
    {
      INT32 pageid;		/* Page identifier */
      INT16 volid;		/* Volume identifier */
      INT16 offset;		/* offset in page */
      char body[1];		/* sort_key body start position */
    } original;

    /*
     * The offset vector.  A value of zero for an entry means that the
     * corresponding column is null, and that there are no data bytes for
     * the column.  A non-zero entry is interpreted as the offset from
     * the *start* of the SORT_REC to the data bytes for that column.
     */
    int offset[1];
  } s;
};

/*
 * A P_sort_key may carry the columns of its original tuple that are not sort keys behind the key body, instead of
 * pointing back to the tuple; the tuple is then rebuilt from the record after the sort (qfile_generate_carried_tuple)
 * with no page fix of the input list. Such a record has s.original.pageid == NULL_PAGEID (no list page has it; membuf
 * pages use pageid >= 0 with NULL_VOLID) and s.original.offset == the start of the carried columns (a mini tuple
 * laid out by SORTKEY_INFO.rest_tl), relative to the start of the SORT_REC.
 */
#define SORT_REC_HAS_TUPLE(rec)         ((rec)->s.original.pageid == NULL_PAGEID)
#define SORT_REC_REST(rec)              ((char *) (rec) + (rec)->s.original.offset)

#define SORT_CARRY_UNDECIDED            0
#define SORT_CARRY_YES                  1
#define SORT_CARRY_NO                   2

/* start a sort undecided on tuple carrying, with no sample */
#define SORTKEY_INFO_INIT_CARRY(key_info_p) \
  do \
    { \
      (key_info_p)->carry_tuple = SORT_CARRY_UNDECIDED; \
      (key_info_p)->carry_sample = NULL; \
    } \
  while (0)

/* a parallel worker's copy of the key info: it samples its own input (never the leader's sample), unless the sort
 * never carries tuples */
#define SORTKEY_INFO_INIT_WORKER_CARRY(key_info_p) \
  do \
    { \
      if ((key_info_p)->carry_tuple != SORT_CARRY_NO) \
	{ \
	  (key_info_p)->carry_tuple = SORT_CARRY_UNDECIDED; \
	} \
      (key_info_p)->carry_sample = NULL; \
    } \
  while (0)

struct SUBKEY_INFO
{
  /* The actual column number in the list file tuple. */
  int col;


  int permuted_col;

  TP_DOMAIN *col_dom;

  TP_DOMAIN *cmp_dom;		/* for median sorting string in different domain */
  TP_VALUE_CONVERTER cmp_conv;	/* the converter of a col_dom value into cmp_dom, found with it */

  // signature should match pr_type::data_cmpdisk_function_type
  // todo - use a function type for both sort_f and pr_type::data_cmpdisk_function_type
    DB_VALUE_COMPARE_RESULT (*sort_f) (void *tplp1, void *tplp2, TP_DOMAIN * dom, int do_coercion, int total_order,
				       int *start_col);

  /*
   * Non-zero iff the sort on this column is descending.  Factoring
   * this decision out of the actual sort function allows to use only
   * one of those guys, at no particularly great cost in performance,
   * and a big win in maintainability.
   */
  int is_desc;

  int is_nulls_first;

  bool use_cmp_dom;		/* when true, use cmp_dom to make comparing */

  /* the normalized key (CBRD-28357): how this key is encoded in it (QFILE_SORT_NK_*, 0 = cannot be), and for a string
   * key its collation (LANG_COLLATION *), the collation's LANG_SORT_KEY_KIND and the trailing space flag of sort_f */
  int nk_kind;
  const void *nk_coll;
  int nk_lang_kind;
  bool nk_ti;
};

struct SORTKEY_INFO
{
  int nkeys;			/* The number of columns in use today. */
  int use_original;		/* False iff the sort keys consist of all of the input record fields, i.e., if we'll
				 * reconstruct the input records from the keys rather than look them up again in the
				 * original file. */
  SUBKEY_INFO *key;		/* Points to `default_keys' if `nkeys' <= 8; otherwise it points to malloc'ed space. */
  SUBKEY_INFO default_keys[8];	/* Default storage; this ought to work for most cases. */
  int error;			/* median domain convert errors */
  QFILE_TUPLE_VALUE_TYPE_LIST key_tl;	/* key mini-tuple layout: domp[i] = domain of key[i].col */

  /* P_sort_key tuple carrying (SORT_REC_HAS_TUPLE), decided by qfile_build_sort_rec on a sample of the input */
  int carry_tuple;		/* SORT_CARRY_UNDECIDED, SORT_CARRY_YES or SORT_CARRY_NO */
  QFILE_TUPLE_VALUE_TYPE_LIST rest_tl;	/* carried mini-tuple layout: domp[j] = domain of list column rest_col[j] */
  int *rest_col;		/* list column of carried column j (the list columns that are no sort key) */
  int *col_src;			/* per list column: key index i (>= 0), or -1 - carried column index j */
  int col_cnt;			/* number of list columns */
  struct qfile_sort_carry_sample *carry_sample;	/* the sample while undecided */

  /* The normalized key (CBRD-28357): the first nk_nkeys keys of a sort record as one byte string whose memcmp orders
   * the records as the keys do, for the in-buffer sort (qfile_sort_rec_nk). 0: none. nk_key_cnt is the nkeys it was
   * decided for; while nkeys differs, the sort does not use it. */
  int nk_nkeys;
  int nk_key_cnt;

  int pos_rec_cnt;		/* the P_sort_keys built that point back to their tuple (not SORT_REC_HAS_TUPLE) */
};

struct SORT_INFO
{
  SORTKEY_INFO key_info;	/* All of the interesting key information. */
  QFILE_SORT_SCAN_ID *s_id;	/* A SCAN_ID for the input list file.  This is stateful, and records the current
				 * location of the scan between calls to ls_sort_get_next(). */
  QFILE_LIST_ID *input_file;
  QFILE_LIST_ID *output_file;	/* The name of the output file.  This is where ls_sort_put_next_*() deposits its stuff.
				 */
  RECDES output_recdes;		/* A working buffer for output of tuples; used only when we're using
				 * ls_sort_put_next_short() as the output function. */
  void *extra_arg;		/* extra information supplied by the caller */
  /* for parallel */
  SORT_LIST *sort_list_p;	/* to open output list file */
  int flag;			/* to open output list file */
  int parallelism;
  void *orderby_stats;
  void *px_state;		/* per-worker sector scan state (ORDER_BY and GROUP_BY parallel) */
};

/* Passed as px_extra_arg to sort_listfile for SORT_GROUP_BY / SORT_ANALYTIC parallel runs.
 * Populated by query_executor.c (from GROUPBY_STATE or ANALYTIC_STATE) before calling
 * sort_listfile. Gives sort_check_parallelism and sort_start_parallelism the inputs they
 * need without requiring those states to be visible in external_sort.c.
 * Harmless in SA_MODE: parallelism degenerates to 1 and the pointer is ignored. */
typedef struct sort_listfile_px_arg SORT_LISTFILE_PX_ARG;
struct sort_listfile_px_arg
{
  SORTKEY_INFO *key_info;	/* points to the caller's key_info — read-only, shared across workers */
  QFILE_LIST_ID *input_list;	/* points to the input list file scanned by all workers */
  void *stats;			/* GROUPBY_STATS* or ANALYTIC_STATS* in xasl node for trace output */
  int parallelism;		/* parallel(N) hint from xasl->parallelism; -1 = auto */
};

extern int sort_listfile (THREAD_ENTRY * thread_p, INT16 volid, int est_inp_pg_cnt, SORT_GET_FUNC * get_fn,
			  void *get_arg, SORT_PUT_FUNC * put_fn, void *put_arg, SORT_CMP_FUNC * cmp_fn, void *cmp_arg,
			  SORT_DUP_OPTION option, int limit, bool includes_tde_class,
			  SORT_PARALLEL_TYPE sort_parallel_type, void *px_extra_arg = NULL);

typedef struct sort_stream SORT_STREAM;

extern int sort_listfile_parallel_degree (const SORT_INFO * sort_info, SORT_PARALLEL_TYPE px_type);
extern int sort_stream_open (THREAD_ENTRY * thread_p, INT16 volid, int est_inp_pg_cnt, SORT_GET_FUNC * get_fn,
			     void *get_arg, SORT_CMP_FUNC * cmp_fn, void *cmp_arg, SORT_DUP_OPTION option, int limit,
			     bool includes_tde_class, SORT_STREAM ** stream_p);
extern int sort_stream_begin (THREAD_ENTRY * thread_p, SORT_CMP_FUNC * cmp_fn, void *cmp_arg, SORT_DUP_OPTION option,
			      int limit, bool includes_tde_class, SORT_STREAM ** stream_p);
extern int sort_stream_add (THREAD_ENTRY * thread_p, SORT_STREAM * stream, SORT_GET_FUNC * build_fn, void *build_arg);
extern int sort_stream_end_input (THREAD_ENTRY * thread_p, SORT_STREAM * stream);
extern bool sort_stream_is_iterable (const SORT_STREAM * stream);
extern int sort_stream_start_output (THREAD_ENTRY * thread_p, SORT_STREAM * stream);
extern SORT_STATUS sort_stream_next (THREAD_ENTRY * thread_p, SORT_STREAM * stream, RECDES * rec);
extern int sort_stream_drain (THREAD_ENTRY * thread_p, SORT_STREAM * stream, SORT_PUT_FUNC * put_fn, void *put_arg);
extern void sort_stream_close (THREAD_ENTRY * thread_p, SORT_STREAM * stream);

#endif /* _EXTERNAL_SORT_H_ */
