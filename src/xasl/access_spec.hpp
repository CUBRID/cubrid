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

//
// access_spec - defines access on tables, lists, indexes
//

#ifndef _ACCESS_SPEC_HPP_
#define _ACCESS_SPEC_HPP_

#include "dbtype_def.h"
#include "storage_common.h"
#include "query_list.h"

// forward definitions
class regu_variable_node;
struct tp_domain;
// *INDENT-OFF*
namespace cubxasl
{
  struct pred_expr;
}
// *INDENT-ON*
struct DOMAIN_KEY_BOUND;
struct DOMAIN_KEY_RANGES;

typedef enum			/* range search option */
{
  NA_NA,			/* v1 and v2 are N/A, so that no range is defined */
  GE_LE,			/* v1 <= key <= v2 */
  GE_LT,			/* v1 <= key < v2 */
  GT_LE,			/* v1 < key <= v2 */
  GT_LT,			/* v1 < key < v2 */
  GE_INF,			/* v1 <= key (<= the end) */
  GT_INF,			/* v1 < key (<= the end) */
  INF_LE,			/* (the beginning <=) key <= v2 */
  INF_LT,			/* (the beginning <=) key < v2 */
  INF_INF,			/* the beginning <= key <= the end */
  EQ_NA,			/* key = v1, v2 is N/A */

  /* following options are reserved for the future use */
  LE_GE,			/* key <= v1 || key >= v2 or NOT (v1 < key < v2) */
  LE_GT,			/* key <= v1 || key > v2 or NOT (v1 < key <= v2) */
  LT_GE,			/* key < v1 || key >= v2 or NOT (v1 <= key < v2) */
  LT_GT,			/* key < v1 || key > v2 or NOT (v1 <= key <= v2) */
  NEQ_NA			/* key != v1 */
} RANGE;

typedef struct key_val_range KEY_VAL_RANGE;
struct key_val_range
{
  RANGE range;
  DB_VALUE key1;
  DB_VALUE key2;
  bool is_truncated;
  int num_index_term;		/* #terms associated with index key range */
  /* CBRD-27583: how key1 and key2 compare with the index keys and with other bounds (their KEY_RANGE's); NULL
   * for a key of the index's own domain */
  const DOMAIN_KEY_BOUND *key1_bound = nullptr;
  const DOMAIN_KEY_BOUND *key2_bound = nullptr;
};

typedef struct key_range KEY_RANGE;
struct key_range
{
  regu_variable_node *key1;		/* pointer to first key value */
  regu_variable_node *key2;		/* pointer to second key value */
  RANGE range;			/* range spec; GE_LE, GT_LE, GE_LT, GT_LT, GE_INF, GT_INF, INF_LT, INF_LE, INF_INF */
  tp_domain *key1_domain;	/* CBRD-27583: the domain a multi-column key1 is written with when a column keeps
				 * its value's own domain (DOMAIN_KEY_KEEP); NULL: the index's */
  tp_domain *key2_domain;	/* the same for key2 */
  /* CBRD-27583: how key1's and key2's values compare with the index keys and with the scan's other bounds
   * (INDX_INFO.key_bounds, decided by XASL generation); a bound without a key (infinite, an equality's key2) has its
   * range's other bound's */
  const DOMAIN_KEY_BOUND *key1_bound;
  const DOMAIN_KEY_BOUND *key2_bound;
};				/* key range structure */

typedef struct key_info KEY_INFO;
struct key_info
{
  key_range *key_ranges;	/* a list of key ranges */
  KEY_VAL_RANGE *key_vals;	/* a list of key values */
  int key_cnt;			/* key count */
  bool is_constant;		/* every key value is a constant */
  bool key_limit_reset;		/* should key limit reset at each range */
  regu_variable_node *key_limit_l;	/* lower key limit */
  regu_variable_node *key_limit_u;	/* upper key limit */
  /* CBRD-27583: the key limits' converters into BIGINT, found at unpack from their regus' domains (NULL for a
   * BIGINT limit); not serialized */
  TP_VALUE_CONVERTER key_limit_l_conv;
  TP_VALUE_CONVERTER key_limit_u_conv;
};				/* key information structure */

/* the most leading index columns an analytic sort skipped by an index scan can cover: one bit each in
 * indx_info.analytic_desc_cols */
#define INDX_INFO_ANALYTIC_MAX_SORT_COLS 31

/* what an index scan needs from the root page of its B-tree, kept in the plan for the next scan it opens
 * (scan_get_index_root_info ()). A change of the index drops the plan; an insert changes only max_key_len. */
typedef struct indx_root_info INDX_ROOT_INFO;
struct indx_root_info
{
  BTID btid;			/* the B-tree read, NULL before the first read: an index scan of a partitioned class moves from
				 * one B-tree to another */
  tp_domain *key_type;
  tp_domain *nonleaf_key_type;
  OID topclass_oid;
  int unique_pk;
  int rev_level;
  int max_key_len;
  bool is_max_key_len_fixed;	/* no key can be longer than max_key_len */
};

typedef struct indx_info INDX_INFO;
struct indx_info
{
  BTID btid;			/* index identifier */
  int coverage;			/* index coverage state */
  QFILE_LIST_ID *cov_list_id;	/* list file id for index coverage */
  OID class_oid;
  RANGE_TYPE range_type;	/* range type */
  KEY_INFO key_info;		/* key information */
  bool orderby_desc;		/* first column of the order by is desc */
  bool groupby_desc;		/* first column of the group by is desc */
  bool use_desc_index;		/* using descending index */
  bool orderby_skip;		/* order by skip information */
  bool groupby_skip;		/* group by skip information */
  int use_iss;			/* number of the leading columns an index skip scan skips, 0 if it is not one */
  int analytic_sort_cols;	/* number of the leading columns an analytic sort skipped by this scan covers, 0 if none */
  int analytic_desc_cols;	/* bit i: that sort is descending on the i-th of them; the keys of a key list are
				 * read in that order (scan_get_index_oidset) */
  int func_idx_col_id;		/* function expression column position, if the index is a function index */
  KEY_RANGE iss_range;		/* placeholder range used for ISS; must be created on the broker */
  KEY_RANGE iss_bound;		/* ISS: the range of the skipped column the searches for its next values stay in;
				 * INF_INF if none */
  cubxasl::pred_expr
  *iss_seq_filter;	/* ISS: the key range terms and the key filter, which a skip scan that turns to reading
				 * the rest of the index in key order evaluates as its key filter; NULL if it may not */
  int num_key_attrs;		/* number of attributes of the index key */
  int key_prefix_length;	/* prefix length of a single column prefix index, 0 if none */
  int *key_attr_ids;		/* their ids */
  tp_domain *key_type;		/* the B-tree's key domain, its root header's */
  /* CBRD-27583: the comparisons of the scan's search key bounds, decided by XASL generation
   * (pt_decide_key_compares): each distinct bound's with the index keys, which the key ranges point to, and those of
   * two bounds */
  DOMAIN_KEY_BOUND *key_bounds;
  int n_key_bounds;
  int ils_prefix_len;		/* index loose scan prefix length */
  const DOMAIN_KEY_RANGES *key_ranges_compares;
  INDX_ROOT_INFO root_info;	/* server only */
};				/* index information structure */

// TODO - move access specification code here; note - this is supposed to be common to both client and server.
//        access spec structures are now partly common and partly server/SA only. this requires some redesign &
//        refactoring

//////////////////////////////////////////////////////////////////////////
// inline/template implementation
//////////////////////////////////////////////////////////////////////////

inline void
range_reverse (RANGE &range)
{
  switch (range)
    {
    case GT_LE:
      range = GE_LT;
      break;
    case GE_LT:
      range = GT_LE;
      break;
    case GE_INF:
      range = INF_LE;
      break;
    case GT_INF:
      range = INF_LT;
      break;
    case INF_LE:
      range = GE_INF;
      break;
    case INF_LT:
      range = GT_INF;
      break;
    case NA_NA:
    case GE_LE:
    case GT_LT:
    case INF_INF:
    case EQ_NA:
    default:
      /* No change. */
      break;
    }
}
#endif // _ACCESS_SPEC_HPP_
