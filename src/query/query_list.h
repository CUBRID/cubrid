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
 * List files shared
 */

#ifndef _QUERY_LIST_H_
#define _QUERY_LIST_H_


#ident "$Id$"

#ifdef __cplusplus
#include <atomic>
#include <stdint.h>
#include "thread_compat.hpp"
#endif

#include "memory_alloc.h"
#include "storage_common.h"
#include "object_domain.h"

typedef enum
{
  NO_JOIN = -1,
  JOIN_INNER = 0,
  JOIN_LEFT,
  JOIN_RIGHT,
  JOIN_OUTER,
  JOIN_CSELECT,
  JOIN_SEMI,
  JOIN_ANTI
} JOIN_TYPE;

#define IS_OUTER_JOIN_TYPE(t) \
  ((t) == JOIN_LEFT || (t) == JOIN_RIGHT || (t) == JOIN_OUTER)

#define IS_NULL_FILL_JOIN_TYPE(t) \
  (IS_OUTER_JOIN_TYPE (t) || (t) == JOIN_ANTI)

/* PAGE CONSTANTS */

/* aligned size of the field */
#define QFILE_PAGE_HEADER_SIZE          32

/* offset values to access fields */
#define QFILE_TUPLE_COUNT_OFFSET        0
#define QFILE_PREV_PAGE_ID_OFFSET       4
#define QFILE_NEXT_PAGE_ID_OFFSET       8
#define QFILE_LAST_TUPLE_OFFSET         12
#define QFILE_OVERFLOW_PAGE_ID_OFFSET   16
#define QFILE_PREV_VOL_ID_OFFSET        20
#define QFILE_NEXT_VOL_ID_OFFSET        22
#define QFILE_OVERFLOW_VOL_ID_OFFSET    24
#define QFILE_RESERVED_OFFSET		26

/* Invalid offset value to the page */
#define QFILE_NULL_PAGE_OFFSET          -1

/*
 *       		READERS/WRITERS FOR PAGE FIELDS
 */

#define QFILE_GET_TUPLE_COUNT(ptr) \
  OR_GET_INT ((ptr) + QFILE_TUPLE_COUNT_OFFSET)

#define QFILE_GET_PREV_PAGE_ID(ptr) \
  (PAGEID) OR_GET_INT ((ptr) + QFILE_PREV_PAGE_ID_OFFSET)

#define QFILE_GET_NEXT_PAGE_ID(ptr) \
  (PAGEID) OR_GET_INT ((ptr) + QFILE_NEXT_PAGE_ID_OFFSET)

#define QFILE_GET_LAST_TUPLE_OFFSET(ptr) \
  (PAGEID) OR_GET_INT ((ptr) + QFILE_LAST_TUPLE_OFFSET)

#define QFILE_GET_OVERFLOW_PAGE_ID(ptr) \
  (PAGEID) OR_GET_INT ((ptr) + QFILE_OVERFLOW_PAGE_ID_OFFSET)

#define QFILE_GET_PREV_VOLUME_ID(ptr) \
  (VOLID) OR_GET_SHORT ((ptr) + QFILE_PREV_VOL_ID_OFFSET)

#define QFILE_GET_NEXT_VOLUME_ID(ptr) \
  (VOLID) OR_GET_SHORT ((ptr) + QFILE_NEXT_VOL_ID_OFFSET)

#define QFILE_GET_OVERFLOW_VOLUME_ID(ptr) \
  (VOLID) OR_GET_SHORT ((ptr) + QFILE_OVERFLOW_VOL_ID_OFFSET)

/*
 * Don't change the order of reading VPID's member in 'GET_XXX_VPID' series.
 * It is arranged for synchronization of async query execution.
 */

#define QFILE_GET_PREV_VPID(des,ptr) \
  do \
    { \
      (des)->pageid = (PAGEID) OR_GET_INT ((ptr) + QFILE_PREV_PAGE_ID_OFFSET); \
      (des)->volid = (VOLID) OR_GET_SHORT ((ptr) + QFILE_PREV_VOL_ID_OFFSET); \
    } \
  while (0)

#define QFILE_GET_NEXT_VPID(des,ptr) \
  do \
    { \
      (des)->pageid = (PAGEID) OR_GET_INT ((ptr) + QFILE_NEXT_PAGE_ID_OFFSET); \
      (des)->volid = (VOLID) OR_GET_SHORT ((ptr) + QFILE_NEXT_VOL_ID_OFFSET); \
    } \
  while (0)

#define QFILE_GET_OVERFLOW_VPID(des,ptr) \
  do \
    { \
      (des)->pageid = (PAGEID) OR_GET_INT ((ptr) + QFILE_OVERFLOW_PAGE_ID_OFFSET); \
      (des)->volid = (VOLID) OR_GET_SHORT ((ptr) + QFILE_OVERFLOW_VOL_ID_OFFSET); \
    } \
  while (0)

#define QFILE_PUT_TUPLE_COUNT(ptr,val) \
   OR_PUT_INT ((ptr) + QFILE_TUPLE_COUNT_OFFSET, (val))

#define QFILE_PUT_PREV_PAGE_ID(ptr,val) \
   OR_PUT_INT ((ptr) + QFILE_PREV_PAGE_ID_OFFSET, (val))

#define QFILE_PUT_NEXT_PAGE_ID(ptr,val) \
   OR_PUT_INT ((ptr) + QFILE_NEXT_PAGE_ID_OFFSET, (val))

#define QFILE_PUT_LAST_TUPLE_OFFSET(ptr,val) \
   OR_PUT_INT ((ptr) + QFILE_LAST_TUPLE_OFFSET, (val))

#define QFILE_PUT_OVERFLOW_PAGE_ID(ptr,val) \
   OR_PUT_INT ((ptr) + QFILE_OVERFLOW_PAGE_ID_OFFSET, (val))

#define QFILE_PUT_PREV_VOLUME_ID(ptr,val) \
   OR_PUT_SHORT ((ptr) + QFILE_PREV_VOL_ID_OFFSET, (val))

#define QFILE_PUT_NEXT_VOLUME_ID(ptr,val) \
   OR_PUT_SHORT ((ptr) + QFILE_NEXT_VOL_ID_OFFSET, (val))

#define QFILE_PUT_OVERFLOW_VOLUME_ID(ptr,val) \
   OR_PUT_SHORT ((ptr) + QFILE_OVERFLOW_VOL_ID_OFFSET, (val))

/*
 * Don't change the order of writing VPID's member in 'PUT_XXX_VPID' series.
 * It is arranged for synchronization of async query execution.
 */

#define QFILE_PUT_PREV_VPID(ptr,vpid) \
  do \
    { \
      OR_PUT_SHORT ((ptr) + QFILE_PREV_VOL_ID_OFFSET, (vpid)->volid); \
      OR_PUT_INT ((ptr) + QFILE_PREV_PAGE_ID_OFFSET, (vpid)->pageid); \
    } \
  while (0)

#define QFILE_PUT_NEXT_VPID(ptr,vpid) \
  do \
    { \
      OR_PUT_SHORT ((ptr) + QFILE_NEXT_VOL_ID_OFFSET, (vpid)->volid); \
      OR_PUT_INT ((ptr) + QFILE_NEXT_PAGE_ID_OFFSET, (vpid)->pageid); \
    } \
  while (0)

#define QFILE_PUT_OVERFLOW_VPID(ptr,vpid) \
  do \
    { \
      OR_PUT_SHORT ((ptr) + QFILE_OVERFLOW_VOL_ID_OFFSET, (vpid)->volid); \
      OR_PUT_INT ((ptr) + QFILE_OVERFLOW_PAGE_ID_OFFSET, (vpid)->pageid); \
    } \
  while (0)

#define QFILE_PUT_PREV_VPID_NULL(ptr) \
  do \
    { \
      OR_PUT_SHORT ((ptr) + QFILE_PREV_VOL_ID_OFFSET, NULL_VOLID); \
      OR_PUT_INT ((ptr) + QFILE_PREV_PAGE_ID_OFFSET, NULL_PAGEID); \
    } \
  while (0)

#define QFILE_PUT_NEXT_VPID_NULL(ptr) \
  do \
    { \
      OR_PUT_SHORT ((ptr) + QFILE_NEXT_VOL_ID_OFFSET, NULL_VOLID); \
      OR_PUT_INT ((ptr) + QFILE_NEXT_PAGE_ID_OFFSET, NULL_PAGEID); \
    } \
  while (0)

#define QFILE_PUT_OVERFLOW_VPID_NULL(ptr) \
  do \
    { \
      OR_PUT_SHORT ((ptr) + QFILE_OVERFLOW_VOL_ID_OFFSET, NULL_VOLID); \
      OR_PUT_INT ((ptr) + QFILE_OVERFLOW_PAGE_ID_OFFSET, NULL_PAGEID); \
    } \
  while (0)

#define QFILE_COPY_VPID(ptr1, ptr2) \
  do \
    { \
      (ptr1)->pageid = (ptr2)->pageid; \
      (ptr1)->volid  = (ptr2)->volid; \
    } \
  while (0)

/* OVERFLOW PAGE CONSTANTS */

#define QFILE_OVERFLOW_TUPLE_PAGE_SIZE_OFFSET   12

#define QFILE_GET_OVERFLOW_TUPLE_PAGE_SIZE(ptr) \
  (int) OR_GET_INT ((ptr) + QFILE_OVERFLOW_TUPLE_PAGE_SIZE_OFFSET)

#define QFILE_PUT_OVERFLOW_TUPLE_PAGE_SIZE(ptr,val) \
  OR_PUT_INT ((ptr) + QFILE_OVERFLOW_TUPLE_PAGE_SIZE_OFFSET, (val))

/* QFILE_TUPLE CONSTANTS */

#define QFILE_MAX_TUPLE_SIZE_IN_PAGE  (DB_PAGESIZE - QFILE_PAGE_HEADER_SIZE)

/*
 * Tuple byte format:
 *
 *   [len 4B][prev_len 4B, backward capable lists only][null bitmap, has-null tuples only][pad][values][pad]
 *
 *   len       : network order; bit 31 = has-null, low 31 bits = tuple length including padding (multiple of 4)
 *   prev_len  : length of the previous tuple in the page (qfile_scan_prev / cursor_prev_tuple); present iff the
 *               list's type_list.hdr_size == 8
 *   bitmap    : ceil (type_cnt / 8) bytes, bit i = byte[i >> 3] & (1 << (i & 7)), 1 = bound, 0 = NULL
 *   values    : logical column order from data_offset = ALIGN4 (hdr_size + bitmap size). NULL = 0 bytes.
 *               FIXED column: ALIGN (alignby in {2,4}) then disksize bytes of data_writeval (8-byte values are read
 *               by memcpy). VAR/DIRECT column (string/BIT/NUMERIC, index_* encoding): no alignment, 1-byte (<= 127)
 *               or 4-byte (bit 7 of the first byte set, ntohl & 0x7FFFFFFF) body length header, then the body.
 *               VAR/COMPOSITE column (SET/JSON/OBJECT..., data_* encoding, needs INT_ALIGNMENT): ALIGN4, then the
 *               4-byte length header, then the body (4-aligned, (de)coded in place).
 * Every tuple start is 4-byte aligned (page header 32 bytes, every tuple length a multiple of 4).
 * The accessors and the assembler live in qfile_tuple_layout.h; nothing else interprets these bytes.
 */

#define QFILE_TUPLE_HDR_SIZE_FORWARD            4
#define QFILE_TUPLE_HDR_SIZE_BACKWARD           8
#define QFILE_TUPLE_LENGTH_OFFSET               0
#define QFILE_TUPLE_PREV_LENGTH_OFFSET          4
#define QFILE_TUPLE_ALIGNMENT                   INT_ALIGNMENT	/* tuple_alignby = 4 */

/* READERS/WRITERS FOR QFILE_TUPLE FIELDS */

#define QFILE_TUPLE_LENGTH_HAS_NULL_BIT         0x80000000
#define QFILE_TUPLE_LENGTH_MASK                 0x7FFFFFFF

#define QFILE_GET_TUPLE_LENGTH(tpl) \
  ((int) ((unsigned int) OR_GET_INT ((tpl) + QFILE_TUPLE_LENGTH_OFFSET) & QFILE_TUPLE_LENGTH_MASK))

#define QFILE_GET_TUPLE_HAS_NULL(tpl) \
  (((unsigned int) OR_GET_INT ((tpl) + QFILE_TUPLE_LENGTH_OFFSET) & QFILE_TUPLE_LENGTH_HAS_NULL_BIT) != 0)

#define QFILE_GET_PREV_TUPLE_LENGTH(tpl) \
  OR_GET_INT ((tpl) + QFILE_TUPLE_PREV_LENGTH_OFFSET)

/* the length word carries the has-null flag: written by the assembler and by the header rewrite of
 * qfile_add_tuple_to_list_from (); every other writer copies whole tuples and keeps the word as is */
#define QFILE_PUT_TUPLE_LENGTH(tpl,len,has_null) \
  OR_PUT_INT ((tpl) + QFILE_TUPLE_LENGTH_OFFSET, \
	      (int) ((unsigned int) (len) | ((has_null) ? QFILE_TUPLE_LENGTH_HAS_NULL_BIT : 0)))

#define QFILE_PUT_PREV_TUPLE_LENGTH(tpl,val) \
  OR_PUT_INT ((tpl) + QFILE_TUPLE_PREV_LENGTH_OFFSET,val)

/* null bitmap: 1 = bound */
#define QFILE_TUPLE_BITMAP(tpl, hdr_size)       ((const unsigned char *) (tpl) + (hdr_size))
#define QFILE_BITMAP_IS_BOUND(bm, i)            ((((const unsigned char *) (bm))[(i) >> 3] >> ((i) & 7)) & 1)
#define QFILE_BITMAP_SET_BOUND(bm, i)           (((unsigned char *) (bm))[(i) >> 3] |= (unsigned char) (1 << ((i) & 7)))

/* variable value length header */
#define QFILE_VAR_HDR_LONG_BIT                  0x80
#define QFILE_VAR_HDR_LONG_BIT_32               0x80000000
#define QFILE_VAR_HDR_LEN_MASK                  0x7FFFFFFF
#define QFILE_VAR_HDR_SHORT_MAX                 127
#define QFILE_VAR_HDR_SIZE(len)                 ((len) <= QFILE_VAR_HDR_SHORT_MAX ? 1 : 4)

/* Special flag set in the TUPLE_CNT field to indicate an overflow page */
#define QFILE_OVERFLOW_TUPLE_COUNT_FLAG -2

/*
 *       		    QFILE_TUPLE FORMAT DEFINITIONS
 */

typedef char *QFILE_TUPLE;	/* list file tuple */

/* tuple record descriptor == tuple slot.
 * The record keeps its historical owning/non-owning meaning (size > 0: private buffer owned by the record,
 * size == 0: tpl PEEKs into a list page). The slot fields bind the layout descriptor of the list the tuple
 * belongs to and cache the deform position; they are reset by qfile_slot_set_tuple_ptr (), the only sanctioned
 * way to point the record at another tuple, which also takes the size so ownership never trails the pointer. */
struct qfile_tuple_value_type_list;
typedef struct qfile_tuple_record QFILE_TUPLE_RECORD;
struct qfile_tuple_record
{
  char *tpl;			/* tuple pointer */
  int size;			/* area _allocated_ for tuple pointer */
  const struct qfile_tuple_value_type_list *type_list;	/* layout descriptor, bound once per scan */
  int16_t cached_column_index_in_tuple;	/* cached column position; -1 = cache not started */
  /* Constant-offset prefix length, limited by the layout, first NULL and INT16_MAX; not the total FIXED count. */
  int16_t fixed_length_col_cnt;
  int16_t data_offset;		/* type_list->data_offset[has_null] of this tuple */
  bool has_null;		/* has-null bit of this tuple's length word */
  int32_t cached_byte_offset_in_tuple;	/* cached column start from tuple start, before alignment */
};

/* Initialize the unbound record with an unstarted cache; bind tuple and layout with the slot setters before reading. */
#define QFILE_TUPLE_RECORD_INITIALIZER { NULL, 0, NULL, -1, 0, 0, false, 0 }

/* Per-column layout entry of the tuple layout descriptor. Kept at 8 bytes in release builds. */
typedef struct qfile_col_layout QFILE_COL_LAYOUT;
struct qfile_col_layout
{
  /* Constant offset from data_offset; -1 after the first VAR column or when the offset exceeds INT16_MAX. */
  int16_t byte_offset_in_values;
  int16_t size;			/* FIXED: disksize (max 12). VAR: -1 */
  uint8_t kind;			/* QFILE_COL_FIXED | QFILE_COL_VAR */
  uint8_t value_format;		/* VAR only: QFILE_VALUE_DIRECT | QFILE_VALUE_COMPOSITE */
  uint8_t alignby;		/* FIXED: 2 | 4. VAR: 1 */
  uint8_t type_id;		/* DB_TYPE of domp[i] (DB_TYPE_VARIABLE while unresolved): lets the assembler check the value's
				 * type from this entry alone, without the domp[i] -> domain -> type load chain */
#if !defined(NDEBUG)
  uint16_t has_bound_value;	/* this layout has been used to store a non-NULL value; not derived from domp */
#endif
};

/* Type list structure == tuple layout descriptor.
 *
 * Two states. An INPUT type list (locals built by the executor before qfile_open_list) only fills domp/type_cnt
 * and has layout_ready == false; the descriptor fields below are not read. A layout-ready type list (every
 * QFILE_LIST_ID) was allocated by qfile_type_list_alloc () as one block [domp[type_cnt] | column_layout_array[type_cnt]] (so
 * the existing free (domp) sites are untouched) and had qfile_set_layout () run after its last domp
 * mutation. Copies inherit the block by memcpy (qfile_type_list_copy).
 *
 * The descriptor IS the layout: kind/size/alignby of every column come from domp[] (qfile_set_layout),
 * hdr_size from the QFILE_FLAG_BACKWARD flag of qfile_open_list (). */
typedef struct qfile_tuple_value_type_list QFILE_TUPLE_VALUE_TYPE_LIST;
struct qfile_tuple_value_type_list
{
  TP_DOMAIN **domp;		/* array of column domains; head of the [domp | column_layout_array] block when layout_ready */
  int type_cnt;			/* number of data types */
  QFILE_COL_LAYOUT *column_layout_array;	/* points at domp + type_cnt; not a separate allocation */
  /* NULL-independent prefix limit: first VAR or offset > INT16_MAX; type_cnt if none. Not the total FIXED count. */
  int max_fixed_length_col_cnt;
  int16_t data_offset[2];	/* [0] = no-null, [1] = has-null : ALIGN4 (hdr_size + bitmap) */
  int16_t bitmap_size;		/* (type_cnt + 7) >> 3 */
  uint8_t hdr_size;		/* 4 | 8 ; 8 <=> backward capable */
  bool layout_ready;
};

/* QFILE_COL_LAYOUT.kind / .value_format */
enum
{
  QFILE_COL_FIXED = 0,
  QFILE_COL_VAR = 1
};
enum
{
  QFILE_VALUE_DIRECT = 0,
  QFILE_VALUE_COMPOSITE = 1
};

/* tuple value position descriptor */
typedef struct qfile_tuple_value_position QFILE_TUPLE_VALUE_POSITION;
struct qfile_tuple_value_position
{
  TP_DOMAIN *dom;		/* value domain */
  int pos_no;			/* value position number */
};

/*
 *                          SCAN FETCH MODE
 */

typedef enum
{
  QPROC_NO_SINGLE_INNER = 0,	/* 0 or n qualified rows */
  QPROC_SINGLE_INNER,		/* 0 or 1 qualified row - used by NL SEMI/ANTI JOIN inner (first-match) */
  QPROC_SINGLE_OUTER,		/* 1 NULL row or 1 qualified row */
  QPROC_NO_SINGLE_OUTER		/* 1 NULL row or n qualified rows */
} QPROC_SINGLE_FETCH;

/* List File Merge Information */
typedef struct qfile_list_merge_info QFILE_LIST_MERGE_INFO;
struct qfile_list_merge_info
{
  JOIN_TYPE join_type;		/* inner, left, right or outer */
  QPROC_SINGLE_FETCH single_fetch;	/* merge in single fetch mode */
  int ls_column_cnt;		/* join columns count */
  int ls_pos_cnt;		/* tuple value fetch count */
  int *ls_outer_column;		/* outer list join columns number */
  int *ls_outer_unique;		/* outer column values unique?
				 * currently, not used */
  int *ls_inner_column;		/* inner list join columns number */
  int *ls_inner_unique;		/* inner column values unique?
				 * currently, not used */
  int *ls_outer_inner_list;	/* outer/inner list indicators */
  int *ls_pos_list;		/* tuple value positions */
};

typedef enum
{
  T_UNKNOWN,			/* uninitialized: not used */
  T_NORMAL,			/* f_valp[]: one DB_VALUE per column (tuple descriptor path) */
  T_COL_SRC			/* col_src[]: per-column sources (sort key output, merge output, raw item, counters) */
} QFILE_TUPLE_TYPE;

/*
 * Tuple assembler column source. One entry per output column.
 *   val != NULL : encode the DB_VALUE with its type's data_writeval
 *   val == NULL : copy data[0..len) verbatim as the stored body (what qfile_slot_get_column_data () returned for a column of
 *                 the same domain; the source and destination columns must share the layout kind)
 * is_null makes the column NULL regardless of val/data. qfile_tuple_size () writes the disk size of a val source
 * into len so qfile_tuple_fill () does not compute it again.
 */
typedef struct qfile_tuple_col_src QFILE_TUPLE_COL_SRC;
struct qfile_tuple_col_src
{
  const DB_VALUE *val;
  const char *data;
  int len;
  bool is_null;
};

/* tuple descriptor: the per-list staging area for qfile_generate_tuple_into_list () */
typedef struct qfile_tuple_descriptor QFILE_TUPLE_DESCRIPTOR;
struct qfile_tuple_descriptor
{
  int tpl_size;			/* exact tuple size, from the assembler size pass */
  bool has_null;		/* size pass output, consumed by the fill pass */

  /* T_NORMAL */
  int f_cnt;			/* number of field */
  DB_VALUE **f_valp;		/* pointer of field value pointer array (owned by the list) */
  int *f_len;			/* body length of f_valp[i] from the size pass, consumed by the fill pass. Lives in the
				 * f_valp allocation right after the pointers (qfile_tpl_descr_alloc_values), so freeing
				 * f_valp frees it. */

  /* T_COL_SRC */
  QFILE_TUPLE_COL_SRC *col_src;	/* owned by the list; grown on demand by qfile_tpl_descr_col_src () */
  int col_src_cap;
  int col_src_cnt;

  HL_HEAPID heap_id;		/* owner heap of f_valp and col_src (qctx in SERVER_MODE, 0 otherwise) */
};

/*
 *       	      SORTING RELATED DEFINITIONS
 */

typedef enum
{
  SORT_TEMP = 0,
  SORT_GROUPBY,
  SORT_ORDERBY,
  SORT_DISTINCT,
  SORT_LIMIT
} SORT_TYPE;

typedef enum
{
  S_ASC = 1,
  S_DESC
} SORT_ORDER;

typedef enum
{
  S_NULLS_FIRST = 1,
  S_NULLS_LAST
} SORT_NULLS;

typedef struct sort_list SORT_LIST;
struct sort_list
{
  UINT64 del_id;		/* for latch-free freelist */
  struct sort_list *local_next;	/* for latch-free freelist */
  struct sort_list *next;	/* Next sort item */
  QFILE_TUPLE_VALUE_POSITION pos_descr;	/* Value position descriptor */
  SORT_ORDER s_order;		/* Ascending/Descending Order */
  SORT_NULLS s_nulls;		/* NULLS as First/Last position */
};				/* Sort item list */

/*
 * qfile_is_sort_list_covered () -
 *   return: true or false
 *   covering_list_p(in): covering sort item list pointer
 *   covered_list_p(in): covered sort item list pointer
 *
 * Note: if covering_list_p covers covered_list_p returns true.
 *       otherwise, returns false.
 */
static inline bool
qfile_is_sort_list_covered (const SORT_LIST * covering_list_p, const SORT_LIST * covered_list_p)
{
  const SORT_LIST *s1, *s2;

  if (covered_list_p == NULL)
    {
      return false;
    }

  for (s1 = covering_list_p, s2 = covered_list_p; s1 && s2; s1 = s1->next, s2 = s2->next)
    {
      if (s1->s_order != s2->s_order || s1->s_nulls != s2->s_nulls || s1->pos_descr.pos_no != s2->pos_descr.pos_no)
	{
	  return false;
	}
    }

  return s2 == NULL;
}

/*
 *       		     LIST FILE DEFINITIONS
 */

typedef struct qfile_list_id QFILE_LIST_ID;
struct qfile_list_id
{
  QFILE_TUPLE_VALUE_TYPE_LIST type_list;	/* data type of each column */
  SORT_LIST *sort_list;		/* sort info of each column */
  INT64 tuple_cnt;		/* total number of tuples in the file */
  int page_cnt;			/* total number of pages in the list file */
  VPID first_vpid;		/* first real page identifier */
  VPID last_vpid;		/* last real page identifier */
  PAGE_PTR last_pgptr;		/* last page pointer */
  int last_offset;		/* mark current end of last page */
  int lasttpl_len;		/* length of the last tuple file identifier NOTE: A tuple can be larger than one page
				 * therefore, this field must be int instead of a short value */
  QUERY_ID query_id;		/* Associated Query Id */
  VFID temp_vfid;		/* temp file id; duplicated from tfile_vfid */
  struct qmgr_temp_file *tfile_vfid;	/* Create a tmp file per list */
  QFILE_TUPLE_DESCRIPTOR tpl_descr;	/* tuple descriptor */
  bool is_result_cached;	/* for subquery result cache */
  QFILE_LIST_ID *dependent_list_id;	/* Linked as dependent by qfile_connect_list; cleared together. */
};

#define QFILE_CLEAR_LIST_ID(list_id) \
  do \
    { \
      (list_id)->type_list.type_cnt = 0; \
      (list_id)->type_list.domp = NULL; \
      (list_id)->type_list.column_layout_array = NULL; \
      (list_id)->type_list.max_fixed_length_col_cnt = 0; \
      (list_id)->type_list.data_offset[0] = 0; \
      (list_id)->type_list.data_offset[1] = 0; \
      (list_id)->type_list.bitmap_size = 0; \
      (list_id)->type_list.hdr_size = 0; \
      (list_id)->type_list.layout_ready = false; \
      (list_id)->sort_list = NULL; \
      (list_id)->tuple_cnt = 0; \
      (list_id)->page_cnt = 0; \
      (list_id)->first_vpid.pageid = NULL_PAGEID; \
      (list_id)->first_vpid.volid  = NULL_VOLID; \
      (list_id)->last_vpid.pageid = NULL_PAGEID; \
      (list_id)->last_vpid.volid  = NULL_VOLID; \
      (list_id)->last_pgptr = NULL; \
      (list_id)->last_offset = QFILE_NULL_PAGE_OFFSET; \
      (list_id)->lasttpl_len = 0; \
      (list_id)->query_id = 0; \
      (list_id)->temp_vfid.fileid = NULL_PAGEID; \
      (list_id)->temp_vfid.volid = NULL_VOLID; \
      (list_id)->tfile_vfid = NULL; \
      (list_id)->tpl_descr.tpl_size = 0; \
      (list_id)->tpl_descr.has_null = false; \
      (list_id)->tpl_descr.f_cnt = 0; \
      (list_id)->tpl_descr.f_valp = NULL; \
      (list_id)->tpl_descr.f_len = NULL; \
      (list_id)->tpl_descr.col_src = NULL; \
      (list_id)->tpl_descr.col_src_cap = 0; \
      (list_id)->tpl_descr.col_src_cnt = 0; \
      (list_id)->tpl_descr.heap_id = 0; \
      (list_id)->is_result_cached = false; \
      (list_id)->dependent_list_id = NULL; \
    } \
  while (0)

/* Tuple position structure */
typedef struct qfile_tuple_position QFILE_TUPLE_POSITION;
struct qfile_tuple_position
{
  SCAN_STATUS status;		/* Scan status */
  SCAN_POSITION position;	/* Scan position */
  VPID vpid;			/* Real tuple page identifier */
  int offset;			/* Tuple offset inside the page */
  QFILE_TUPLE tpl;		/* Tuple pointer inside the page */
  int tplno;			/* Tuple number inside the page */
};

#define QFILE_RESERVED_HASH_KEY_POS  (-1)	/* first column only: INT -1, overwritten by a consuming hash join */

#define QFILE_OUTER_LIST  0	/* outer list file indicator */
#define QFILE_INNER_LIST  1	/* inner list file indicator */

/* List File Scan Identifier */
typedef struct qfile_list_scan_id QFILE_LIST_SCAN_ID;
struct qfile_list_scan_id
{
  SCAN_STATUS status;		/* Scan Status */
  SCAN_POSITION position;	/* Scan Position */
  VPID curr_vpid;		/* current real page identifier */
  PAGE_PTR curr_pgptr;		/* current page pointer */
  QFILE_TUPLE curr_tpl;		/* current tuple pointer */
  bool keep_page_on_finish;	/* flag; when set, does not free page when scan ends */
  bool is_read_only;		/* false only for a scan that overwrites tuples of its page (WRITE latch) */
  int curr_offset;		/* current page offset */
  int curr_tplno;		/* current tuple number */
  QFILE_TUPLE_RECORD tplrec;	/* used for overflow tuple peeking */
  QFILE_LIST_ID list_id;	/* list file identifier */
};

/* list file flag; denoting type and/or operation of the list file */
enum
{
  QFILE_FLAG_RESULT_FILE = 0x0001,
  QFILE_FLAG_UNION = 0x0010,
  QFILE_FLAG_INTERSECT = 0x0020,
  QFILE_FLAG_DIFFERENCE = 0x0040,
  QFILE_FLAG_ALL = 0x0100,
  QFILE_FLAG_DISTINCT = 0x0200,
  QFILE_FLAG_USE_KEY_BUFFER = 0x0400,
  QFILE_FLAG_NO_MEMBUF = 0x0800,
  QFILE_FLAG_BACKWARD = 0x1000,	/* list may be scanned backward (qfile_scan_prev / cursor_prev_tuple): its tuples
				 * carry the 8-byte [len][prev_len] header (type_list.hdr_size) */
  QFILE_FLAG_DEFER_FILE = 0x2000,	/* the temporary file is made with the first tuple (qfile_make_deferred_file ()):
					 * tfile_vfid is NULL until then */
  QFILE_FLAG_TAKEOVER = 0x4000	/* UNION ALL may take over the first non-empty list file instead of copying it:
				 * qfile_combine_two_list () only, which clears it before it opens a list */
};

/* hdr_size is the only truth about backward capability */
#define QFILE_LIST_IS_BACKWARD(list_id)    ((list_id)->type_list.hdr_size == QFILE_TUPLE_HDR_SIZE_BACKWARD)
/* qfile_open_list () flag that gives a new list the tuple header of an existing one (raw tuple copies between the
 * two then need no header rewrite, see qfile_add_tuple_to_list_from) */
#define QFILE_LIST_BACKWARD_FLAG(list_id)  (QFILE_LIST_IS_BACKWARD (list_id) ? QFILE_FLAG_BACKWARD : 0)

#define QFILE_SET_FLAG(var, flag)          ((var) |= (flag))
#define QFILE_CLEAR_FLAG(var, flag)        ((var) &= (flag))
#define QFILE_IS_FLAG_SET(var, flag)       ((var) & (flag))
#define QFILE_IS_FLAG_SET_BOTH(var, flag1, flag2) (((var) & (flag1)) && ((var) & (flag2)))

#ifdef __cplusplus
/* Sector-based data page info for QFILE_LIST_ID.
 * membuf_tfile: membuf exists only in the first list_id (not in dependent_list_id).
 * sectors/tfiles: parallel arrays, one entry per disk sector across all dependent list_ids. */
typedef struct qfile_list_sector_info QFILE_LIST_SECTOR_INFO;
struct qfile_list_sector_info
{
  // *INDENT-OFF*
  struct qmgr_temp_file *membuf_tfile;	/* tfile owning membuf pages (NULL = none) */
  struct file_partial_sector *sectors;	/* data page sectors (FTAB excluded) */
  void **tfiles;			/* parallel array: tfile per sector */
  int sector_cnt;

  qfile_list_sector_info ()
    : membuf_tfile (NULL)
    , sectors (NULL)
    , tfiles (NULL)
    , sector_cnt (0)
  {
    //
  }

  // *INDENT-ON*
};
#endif /*  __cplusplus */

#ifdef __cplusplus
/* Sector-based parallel page scan distribution state.
 * Wraps QFILE_LIST_SECTOR_INFO with the atomic cursors workers use to coordinate. */
typedef struct qfile_list_sector_scan_info QFILE_LIST_SECTOR_SCAN_INFO;
struct qfile_list_sector_scan_info
{
  // *INDENT-OFF*
  QFILE_LIST_SECTOR_INFO sector_info;	/* sector layout (from qfile_collect_list_sector_info) */
  std::atomic<bool> membuf_claimed;	/* atomic flag: one worker claims all membuf pages */
  std::atomic<int> next_sector_index;	/* atomic cursor for sector distribution */

  qfile_list_sector_scan_info ()
    : sector_info ()
    , membuf_claimed (false)
    , next_sector_index (0)
  {
    //
  }
  // *INDENT-ON*
};
#endif /*  __cplusplus */

#ifdef __cplusplus
/*
 * sector_page_iterator
 *
 * Per-thread sector-based page iterator over a QFILE_LIST_ID's data pages.
 * Phase 1: one worker (the CAS winner of membuf_claimed) iterates the
 *          membuf region sequentially.
 * Phase 2: all workers split disk pages by atomically claiming sectors
 *          via next_sector_index and walking each sector's bitmap.
 */
// *INDENT-OFF*
class sector_page_iterator
{
  public:
    sector_page_iterator ();

    PAGE_PTR get_next_page (THREAD_ENTRY *thread_p, QFILE_LIST_SECTOR_SCAN_INFO &sector_scan);

    inline struct qmgr_temp_file *get_current_tfile () const { return m_current_tfile; }
    inline VPID get_current_vpid () const { return m_last_vpid; }
    /* did get_next_page () return NULL because a page could not be fetched (the error is set on the thread), rather
     * than because every page was handed out? */
    inline bool failed () const { return m_failed; }

  private:
    int m_membuf_index;		/* -1 = initial, >=0 = CAS winner iterating membuf, -2 = not winner */
    int m_sector_index;
    UINT64 m_current_bitmap;
    VSID m_current_vsid;
    VPID m_last_vpid;		/* VPID of the last returned page */
    struct qmgr_temp_file *m_current_tfile;
    bool m_failed;		/* a page fetch failed: get_next_page () returned NULL on an error */
};
// *INDENT-ON*
#endif /* __cplusplus */

/* SORTING RELATED DEFINITIONS */

/* Sorted list identifier */
typedef struct qfile_sorted_list_id QFILE_SORTED_LIST_ID;
struct qfile_sorted_list_id
{
  QFILE_LIST_ID *list_id;	/* List File identifier */
  int sorted;			/* Has file already been sorted? */
};

/* Sorting Scan Identifier */
typedef struct qfile_sort_scan_id QFILE_SORT_SCAN_ID;
struct qfile_sort_scan_id
{
  QFILE_LIST_SCAN_ID *s_id;	/* Scan Identifier */
  QFILE_TUPLE_RECORD tplrec;	/* Tuple Descriptor used for sorting */
};


typedef enum
{
  SYNC_EXEC = 0,
  DEFAULT_EXEC_MODE = SYNC_EXEC
} QUERY_EXEC_MODE;

enum
{
  NOT_FROM_RESULT_CACHE = 0x1 << 0,
  RESULT_CACHE_REQUIRED = 0x1 << 1,
  RESULT_CACHE_INHIBITED = 0x1 << 2,
  RESULT_HOLDABLE = 0x1 << 3,
  DONT_COLLECT_EXEC_STATS = 0x1 << 4,
  MRO_CANDIDATE = 0x1 << 5,
  MRO_IS_USED = 0x1 << 6,
  SORT_LIMIT_CANDIDATE = 0x1 << 7,
  SORT_LIMIT_USED = 0x1 << 8,
  XASL_TRACE_TEXT = 0x1 << 9,
  XASL_TRACE_JSON = 0x1 << 10,
  TRIGGER_IS_INVOLVED = 0x1 << 11,
  RETURN_GENERATED_KEYS = 0x1 << 12,
  XASL_CACHE_PINNED_REFERENCE = 0x1 << 13,
  EXECUTE_QUERY_WITHOUT_DATA_BUFFERS = 0x1 << 14,
  EXECUTE_QUERY_WITH_COMMIT = 0x1 << 15,
  TRAN_AUTO_COMMIT = 0x1 << 16,
  LIKE_RECOMPILE_CANDIDATE = 0x1 << 17,
  HV_PRED_PLAN_UNPEEKED = 0x1 << 18,	/* plan built with unbound host-var predicate markers; the
					 * first execution replans under the actual bind values */
  XASL_TRACE_PLAN_DETAIL = 0x1 << 19,	/* the session shows its plans in detail (csql ;plan detail): the trace
					 * carries the compiled expression programs' section too */
  BIND_WATCH_CANDIDATE = 0x1 << 20,	/* the statement passed target selection for bind-value plan
					 * variants (joined nodes, a skewed host-var predicate not
					 * pinned by a unique key): its executions choose among the
					 * query's plans by fingerprint (bind_variant.h) */
  LIMIT_GUESS_UNPEEKED = 0x1 << 21,	/* CBRD-28454: with HV_PRED_PLAN_UNPEEKED, the plan was charged by a LIMIT
					 * the compilation saw no value of; the first execution replans under
					 * the actual values even when no histogram prices them */
  INTERNAL_LOB_STREAM_TO_CLIENT = 0x1 << 22,	/* the rows go straight to the client: a LOB conversion in the
						 * output list may come as a stream marker the client reads */
  SUBQUERY_CACHE_PRE_EXECUTION = 0x1 << 23	/* CBRD-29020: the client runs a cached subquery before its statement
						 * only to store the result: the server does not run it when it
						 * would not store the result, the statement runs it then */
};

/* the plan choices a LIMIT value decides (pt_recompile_for_limit_optimizations) */
#define XASL_LIMIT_OPT_FLAGS (MRO_CANDIDATE | MRO_IS_USED | SORT_LIMIT_CANDIDATE | SORT_LIMIT_USED)

#define DO_NOT_COLLECT_EXEC_STATS(flag)    ((flag) & DONT_COLLECT_EXEC_STATS)

#define IS_XASL_TRACE_TEXT(flag)    (((flag) & XASL_TRACE_TEXT) != 0)
#define IS_XASL_TRACE_JSON(flag)    (((flag) & XASL_TRACE_JSON) != 0)
#define IS_XASL_TRACE_PLAN_DETAIL(flag)    (((flag) & XASL_TRACE_PLAN_DETAIL) != 0)

#define IS_TRIGGER_INVOLVED(flag)   (((flag) & TRIGGER_IS_INVOLVED) != 0)

#define IS_XASL_CACHE_PINNED_REFERENCE(flag)   (((flag) & XASL_CACHE_PINNED_REFERENCE) != 0)
#define IS_QUERY_EXECUTED_WITHOUT_DATA_BUFFERS(flag)   (((flag) & EXECUTE_QUERY_WITHOUT_DATA_BUFFERS) != 0)
#define IS_QUERY_EXECUTE_WITH_COMMIT(flag)   (((flag) & EXECUTE_QUERY_WITH_COMMIT) != 0)
#define IS_TRAN_AUTO_COMMIT(flag)   (((flag) & TRAN_AUTO_COMMIT) != 0)

typedef int QUERY_FLAG;

#endif /* _QUERY_LIST_H_ */
