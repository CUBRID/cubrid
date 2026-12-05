/*
 *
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

//
// query_hash_scan - interface for hash list scan during queries
//

#ifndef _QUERY_HASH_SCAN_H_
#define _QUERY_HASH_SCAN_H_

#include "regu_var.hpp"
#include "system.h"		/* HL_HEAPID */

#if defined (SERVER_MODE) || defined (SA_MODE)
#include "memory_hash.h"	/* mht_combinehash64 (), mht_valhash64 () */
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

#define HASH_LIST_SCAN_DUMP_HASH_TABLE 0
#define HASH_LIST_SCAN_DUMP_FILE_HASH 0

#define DUMP_HASH_TABLE_LIMIT 100

struct val_descr;
typedef struct val_descr VAL_DESCR;

/* kind of hash list scan method */
enum hash_method
{
  HASH_METH_NOT_USE = 0,
  HASH_METH_IN_MEM = 1,
  HASH_METH_HYBRID = 2,
  HASH_METH_HASH_FILE = 3
};
typedef enum hash_method HASH_METHOD;

#if defined (SERVER_MODE) || defined (SA_MODE)

#define MAKE_TUPLE_POSTION(tuple_pos, simple_pos, scan_id_p) \
  do \
    { \
      (tuple_pos).status = (scan_id_p)->status; \
      (tuple_pos).position = S_ON; \
      (tuple_pos).vpid = (simple_pos)->vpid; \
      (tuple_pos).offset = (simple_pos)->offset; \
      (tuple_pos).tpl = NULL; \
      (tuple_pos).tplno = 0; /* If tplno is needed, add it from scan_build_hash_list_scan() */ \
    } \
  while (0)

#define MAKE_TFTID_TO_TUPLE_POSTION(tuple_pos, tftid, scan_id_p) \
  do \
    { \
      (tuple_pos).status = (scan_id_p)->status; \
      (tuple_pos).position = S_ON; \
      (tuple_pos).vpid.pageid = (tftid).pageid; \
      (tuple_pos).vpid.volid = (tftid).volid; \
      (tuple_pos).offset = (tftid).offset; \
      (tuple_pos).tpl = NULL; \
      (tuple_pos).tplno = 0; /* If tplno is needed, add it from scan_build_hash_list_scan() */ \
    } \
  while (0)

/* Tuple position structure for hash value */
typedef struct qfile_tuple_simple_pos QFILE_TUPLE_SIMPLE_POS;
struct qfile_tuple_simple_pos
{
  VPID vpid;			/* Real tuple page identifier */
  int offset;			/* Tuple offset inside the page */
};

/* The optimizer's hash-join spill cost (qo_hjoin_cost) uses this size as HJ_HASH_ENTRY_POS_SIZE,
 * but cannot sizeof it because this struct is SERVER/SA-only. Guard against silent drift here. */
static_assert (sizeof (QFILE_TUPLE_SIMPLE_POS) == 12,
	       "QFILE_TUPLE_SIMPLE_POS size changed; update HJ_HASH_ENTRY_POS_SIZE in query_planner.c (qo_hjoin_cost)");

/* hash scan key */
typedef struct hash_scan_key HASH_SCAN_KEY;
struct hash_scan_key
{
  int val_count;		/* key size */
  bool free_values;		/* true if values need to be freed */
  db_value **values;		/* value array */
};

typedef struct file_hash_scan_id FHSID;
struct file_hash_scan_id
{
  /* Fields should be ordered according to their sizes */
  EHID ehid;			/* dir file identifier */
  VFID bucket_file;		/* bucket file identifier */
  unsigned short depth;		/* global depth of the directory */
  char alignment;		/* alignment value used on slots of bucket pages */
};

/* hash list scan */
typedef struct hash_list_scan HASH_LIST_SCAN;
struct hash_list_scan
{
  regu_variable_list_node *build_regu_list;	/* regulator variable list */
  regu_variable_list_node *probe_regu_list;	/* regulator variable list */
  HASH_SCAN_KEY *temp_key;	/* temp probe key */
  HASH_SCAN_KEY *temp_new_key;	/* temp probe key with db_value */
  union
  {
    struct
    {
      MHT_HLS_TABLE *hash_table;	/* memory hash table for hash list scan */
      MHT_HLS_ENTRY *curr_hash_entry;	/* resume handle for get_next (same-hash entry chain cursor) */
    } memory;
    struct
    {
      FHSID *hash_table;	/* extendible hash table file */
      OID curr_oid;		/* current bucket oid */
      bool is_dk_bucket;	/* is current bucket dk? */
    } file;
  };
  HASH_METHOD hash_list_scan_type;	/* IN_MEM, HYBRID or HASH_FILE */
  unsigned int curr_hash_key;	/* current hash key */
};

HASH_METHOD qdata_hash_scan_method (const QFILE_LIST_ID * list_id, const UINT64 mem_limit);

HASH_SCAN_KEY *qdata_alloc_hscan_key (THREAD_ENTRY * thread_p, int val_cnt, bool alloc_vals);
MHT_HLS_ENTRY *qdata_alloc_hscan_value (THREAD_ENTRY * thread_p, HL_HEAPID heap_id, QFILE_TUPLE tpl);
MHT_HLS_ENTRY *qdata_alloc_hscan_value_OID (THREAD_ENTRY * thread_p, HL_HEAPID heap_id, QFILE_LIST_SCAN_ID * scan_id_p);

void qdata_free_hscan_key (THREAD_ENTRY * thread_p, HASH_SCAN_KEY * key, int val_count);

int qdata_build_hscan_key (THREAD_ENTRY * thread_p, VAL_DESCR * vd, REGU_VARIABLE_LIST regu_list, HASH_SCAN_KEY * key);
unsigned int qdata_hash_scan_key (const void *key, unsigned int ht_size, HASH_METHOD hash_method);
STATIC_INLINE UINT64 qdata_hash_scan_key_combine_hash (UINT64 hash_val, UINT64 value_hash)
  __attribute__ ((ALWAYS_INLINE));
STATIC_INLINE UINT64 qdata_hash_scan_key_combine (UINT64 hash_val, const DB_VALUE * value)
  __attribute__ ((ALWAYS_INLINE));
unsigned int qdata_hash_scan_key_finish (unsigned int hash_val, HASH_METHOD hash_method);

int qdata_print_hash_scan_entry (THREAD_ENTRY * thread_p, FILE * fp, const void *data, const void *type_list,
				 void *args);

/* FILE HASH STRUCTURE */
typedef struct temp_file_tuple_id TFTID;
struct temp_file_tuple_id
{
  int pageid;
  short volid;
  short offset;			/* Since the maximum page size is 16K, can store the offset in the short type. */
};

#define SET_TFTID(dest_tftid, vol_id, page_id, param_offset)  \
  do \
    { \
      (dest_tftid).volid = vol_id; \
      (dest_tftid).pageid = page_id; \
      (dest_tftid).offset = param_offset; \
    } \
  while (0)

extern FHSID *fhs_create (THREAD_ENTRY * thread_p, FHSID * fhsid, int exp_num_entries);
extern int fhs_destroy (THREAD_ENTRY * thread_p, FHSID * fhsid);
extern void *fhs_insert (THREAD_ENTRY * thread_p, FHSID * fhsid, void *key, TFTID * value_ptr);
extern EH_SEARCH fhs_search (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hlsid, TFTID * value_ptr);
extern EH_SEARCH fhs_search_next (THREAD_ENTRY * thread_p, HASH_LIST_SCAN * hlsid, TFTID * value_ptr);
extern void fhs_dump (THREAD_ENTRY * thread_p, FHSID * fhsid);
/* end : FILE HASH SCAN */

/*
 * qdata_hash_scan_key_combine () - combine one key value into the 64-bit hash of the values before it
 *   returns: the hash of the values so far
 *   hash_val(in): the hash of the values before this one (0 before the first)
 *   value(in): the key value
 *
 * Behavior:
 *   Combining a key's values in key order from 0, then mht_foldhash64_to_32 () and qdata_hash_scan_key_finish (),
 *   gives qdata_hash_scan_key ()'s hash, for a caller that has the values one at a time.
 */
STATIC_INLINE UINT64
qdata_hash_scan_key_combine (UINT64 hash_val, const DB_VALUE * value)
{
  return qdata_hash_scan_key_combine_hash (hash_val, mht_valhash64 (value));
}

/*
 * qdata_hash_scan_key_combine_hash () - qdata_hash_scan_key_combine () over the value's hash (mht_valhash64 ())
 *   returns: the hash of the values so far
 *   hash_val(in): the hash of the values before this one (0 before the first)
 *   value_hash(in): the hash of the key value
 */
STATIC_INLINE UINT64
qdata_hash_scan_key_combine_hash (UINT64 hash_val, UINT64 value_hash)
{
  hash_val = mht_combinehash64 (hash_val, value_hash);
  return (hash_val != 0) ? hash_val : value_hash;
}

#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

#endif /* _QUERY_HASH_SCAN_H_ */
