/*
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
 * px_scan_result_handler.hpp
 */

#ifndef _PX_SCAN_RESULT_HANDLER_HPP_
#define _PX_SCAN_RESULT_HANDLER_HPP_

#include "query_list.h"
#include "qfile_tuple_layout.h"	/* QFILE_TUPLE_WALK */
#include "storage_common.h"
#include "thread_entry.hpp"
#include "px_interrupt.hpp"
#include "xasl.h"
#include "px_scan_instnum.hpp"
#include "px_scan_result_type.hpp"
#include "memory_segment.h"
#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <mutex>
#include <type_traits>
#include <vector>

struct hjoin_px_build_worker;

namespace parallel_scan
{
  class list_id_header;
  struct read_spec;
  union VPID64_t;
  class mergeable_list_variables;
  class xasl_snapshot_variables;
  class mergeable_list_tls;
  class xasl_snapshot_tls;
  class trace_handler;

  template <RESULT_TYPE result_type>
  class result_handler
  {
      using interrupt = parallel_query::interrupt;
      using err_messages_with_lock = parallel_query::err_messages_with_lock;
      using read_dest_type = std::conditional_t<result_type == RESULT_TYPE::MERGEABLE_LIST, QFILE_LIST_ID, VAL_LIST>;
      using write_dest_type = std::conditional_t<result_type == RESULT_TYPE::MERGEABLE_LIST, OUTPTR_LIST, VAL_LIST>;
      using variables =
	      std::conditional_t<result_type == RESULT_TYPE::MERGEABLE_LIST, mergeable_list_variables, xasl_snapshot_variables>;
      using tls = std::conditional_t<result_type == RESULT_TYPE::MERGEABLE_LIST, mergeable_list_tls, xasl_snapshot_tls>;
    public:
      result_handler (QUERY_ID query_id, interrupt *interrupt_p, err_messages_with_lock *err_messages_p, int parallelism,
		      XASL_NODE *orig_xasl_tree_for_domain_resolve,
		      cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR));
      /* makes the room for what each worker adds, before the workers start */
      void reserve_results ();
      void read_initialize (THREAD_ENTRY *thread_p);
      SCAN_CODE read (THREAD_ENTRY *thread_p, read_dest_type *dest);
      void read_finalize (THREAD_ENTRY *thread_p);
      /* false: it failed, its error is with the leader and the interrupt is set. er_errid () no longer shows it. */
      bool write_initialize (THREAD_ENTRY *thread_p, OUTPTR_LIST *outptr_list, XASL_NODE *curr_xasl, VAL_DESCR *vd);
      bool write (THREAD_ENTRY *thread_p, write_dest_type *src);
      void write_finalize (THREAD_ENTRY *thread_p);
      void set_trace_handler (trace_handler *trace_handler_p);
      /* a page batch's hash GROUP BY node (qexec_batch_gby_consume ()): the list a dump of this worker's table
       * goes to, and this worker's copy of the table's state brought in line after the node changed it */
      QFILE_LIST_ID *gby_list ();
      void gby_sync ();
      struct hjoin_px_build_worker *hashbuild_worker ();
      void set_orig_vd (VAL_DESCR *orig_vd);
      void set_worker_manager (void *worker_manager_p);
      /* the workers add rows to a hash build that already holds the rows of its first scan */
      void set_hashbuild_append ();
      void set_instnum_seed (INT64 already_emitted);

    private:
      void get_valid_read_spec ();
      int m_parallelism;
      std::mutex m_result_mutex;
      std::condition_variable m_result_cv;
      QUERY_ID m_query_id;
      interrupt *m_interrupt_p;
      err_messages_with_lock *m_err_messages_p;
      variables m_;
      thread_local static tls tl;
  };

  class mergeable_list_variables
  {
    public:
      explicit mergeable_list_variables (cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR))
	: writer_results (heap_id),
	  orig_xasl (nullptr),
	  active_results (0),
	  hgby_results (heap_id),
	  gby_runs (heap_id),
	  trace_handler_p (nullptr),
	  rownum_col_indices (heap_id),
	  build_workers (heap_id) {}
      ~mergeable_list_variables() = default;
      template <typename T>
      using sh_vec = cubmem::vector<T>;
      sh_vec<QFILE_LIST_ID *> writer_results;
      std::mutex writer_results_mutex;
      XASL_NODE *orig_xasl;
      int active_results;
      sh_vec<QFILE_LIST_ID *> hgby_results;
      bool g_hash_eligible;
      AGGREGATE_HASH_STATE hgby_state = HS_NONE;	/* furthest hash state of the workers that hashed rows */
      /* GROUP BY skip (CBRD-27664): workers aggregate by key record and hand their runs of partial aggregates to the
       * leader, which merges them in key order; no row reaches the worker lists */
      bool gby_skip = false;
      sh_vec<QFILE_LIST_ID *> gby_runs;
      INT64 gby_rows = 0;
      trace_handler *trace_handler_p;
      VAL_DESCR *orig_vd = nullptr;	/* leader's: flushes the leader's top-N heap at the merge */
      parallel_scan::instnum_mode instnum_mode = parallel_scan::instnum_mode::NONE;
      sh_vec<int> rownum_col_indices;	/* RENUMBER: ROWNUM positions in the valptr list */
      parallel_scan::atomic_instnum instnum_draw;	/* ATOMIC_DRAW */
      bool is_hashbuild = false;	/* HASHBUILD_PROC parallel 2-wave radix build */
      bool hashbuild_append = false;	/* is_hashbuild, and the build already holds rows */
      void *worker_manager_p = nullptr;
      sh_vec<struct hjoin_px_build_worker *> build_workers;
  };

  class xasl_snapshot_variables
  {
    public:
      explicit xasl_snapshot_variables (cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR))
	: m_heap_id (heap_id),
	  list_id_headers (heap_id),
	  read_specs (heap_id),
	  list_id_header_index (0),
	  current_read_spec (nullptr) {}
      ~xasl_snapshot_variables() = default;
      cubmem::heap_id m_heap_id;
      cubmem::vector<list_id_header> list_id_headers;
      cubmem::vector<read_spec> read_specs;
      std::atomic_int list_id_header_index;
      read_spec *current_read_spec;
  };

  class mergeable_list_tls
  {
    public:
      mergeable_list_tls()
	: writer_result_p (nullptr),
	  vd (nullptr),
	  xasl (nullptr),
	  agg_hash_state (HS_NONE),
	  is_topn (false),
	  write_initialized (false) {}
      ~mergeable_list_tls() = default;
      QFILE_LIST_ID *writer_result_p;
      QFILE_TUPLE_RECORD tpl_buf;
      VAL_DESCR *vd;
      XASL_NODE *xasl;
      AGGREGATE_HASH_STATE agg_hash_state;
      /* per-worker mirror of (xasl->topn_items != nullptr); avoids hot-path pointer chase on every row. */
      bool is_topn;
      /* write_initialize () went through; write_finalize () may use xasl and the hash context. */
      bool write_initialized;
      /* once this worker has seen the atomic-draw quota exhausted, stop touching the shared counter. */
      bool instnum_quota_done = false;
      struct hjoin_px_build_worker *build_worker = nullptr;
  };

  class xasl_snapshot_tls
  {
    public:
      xasl_snapshot_tls()
	: list_id_header_p (nullptr) {}
      ~xasl_snapshot_tls() = default;
      list_id_header *list_id_header_p;
      QFILE_TUPLE_RECORD tpl_buf;
  };

  union VPID64_t
  {
    uint64_t uint64;
    VPID vpid;
  };

  class list_id_header
  {
    public:
      std::atomic<VPID64_t> m_first_vpid;
      std::atomic<VPID64_t> m_last_vpid;
      std::atomic<bool> m_list_closed;
      std::atomic<bool> m_valid;
      QFILE_LIST_ID *m_list_id_p;
      cubmem::vector<std::atomic<TP_DOMAIN *> *> m_type_list;
      int m_type_cnt;

      explicit list_id_header (cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR))
	: m_first_vpid(), m_last_vpid(), m_list_closed (false), m_valid (false),
	  m_list_id_p (nullptr), m_type_list (heap_id), m_type_cnt (0) {}
      list_id_header (const list_id_header &other)
	: m_first_vpid (other.m_first_vpid.load()),
	  m_last_vpid (other.m_last_vpid.load()),
	  m_list_closed (other.m_list_closed.load()),
	  m_valid (other.m_valid.load()),
	  m_list_id_p (other.m_list_id_p),
	  m_type_list (other.m_type_list),
	  m_type_cnt (other.m_type_cnt) {}
      list_id_header (list_id_header &&other) noexcept
	: m_first_vpid (other.m_first_vpid.load()),
	  m_last_vpid (other.m_last_vpid.load()),
	  m_list_closed (other.m_list_closed.load()),
	  m_valid (other.m_valid.load()),
	  m_list_id_p (other.m_list_id_p),
	  m_type_list (std::move (other.m_type_list)),
	  m_type_cnt (other.m_type_cnt)
      {
	other.m_list_id_p = nullptr;
	other.m_type_cnt = 0;
	other.m_list_closed.store (false);
	other.m_valid.store (false);
      }
      list_id_header &operator= (const list_id_header &other)
      {
	if (this != &other)
	  {
	    m_first_vpid.store (other.m_first_vpid.load());
	    m_last_vpid.store (other.m_last_vpid.load());
	    m_list_closed.store (other.m_list_closed.load());
	    m_valid.store (other.m_valid.load());
	    m_list_id_p = other.m_list_id_p;
	    m_type_list = other.m_type_list;
	    m_type_cnt = other.m_type_cnt;
	  }
	return *this;
      }
      list_id_header &operator= (list_id_header &&other) noexcept
      {
	if (this != &other)
	  {
	    m_first_vpid.store (other.m_first_vpid.load());
	    m_last_vpid.store (other.m_last_vpid.load());
	    m_list_closed.store (other.m_list_closed.load());
	    m_valid.store (other.m_valid.load());
	    m_list_id_p = other.m_list_id_p;
	    m_type_list = std::move (other.m_type_list);
	    m_type_cnt = other.m_type_cnt;
	    other.m_list_id_p = nullptr;
	    other.m_type_cnt = 0;
	    other.m_list_closed.store (false);
	    other.m_valid.store (false);
	  }
	return *this;
      }
  };
  struct read_spec
  {
    list_id_header *list_id_header_p;
    bool read_ended;
    bool list_scan_id_opened;
    QFILE_LIST_SCAN_ID list_scan_id;
  };

  /* Where the original BUILDVALUE accumulators currently live. Worker merges force the private
   * heap to 0, so a merged buffer comes from malloc, while everything outside a pass expects the
   * accumulator on the coordinator's private heap -- qexec_clear_agg_list releases it there. */
  enum class agg_rehome_dir
  {
    BORROW,	/* coordinator private heap -> heap 0, before the workers start */
    RESTORE,	/* heap 0 -> coordinator private heap, once the workers are done */
    DISCARD	/* release on heap 0 without cloning; the interrupt path */
  };

  /* Per-aggregate partial snapshot stashed by a BUILDVALUE_OPT worker at write_finalize ()
   * on its own query_ctx shard; merged by the coordinator after the worker barrier. */
  struct buildvalue_partial_entry
  {
    bool has_data = false;
    bool has_list_id = false;
    INT64 curr_cnt = 0;
    INT64 nlargers = 0;
    double percentile_ratio = 0.0;
    SUM_ACC sum_acc;
    DB_VALUE value;
    DB_VALUE value2;
    QFILE_LIST_ID list_id;

    buildvalue_partial_entry ();
  };

  template <>
  class result_handler <RESULT_TYPE::BUILDVALUE_OPT>
  {
      using interrupt = parallel_query::interrupt;
      using err_messages_with_lock = parallel_query::err_messages_with_lock;
      using read_dest_type = AGGREGATE_TYPE;
      using write_dest_type = AGGREGATE_TYPE;
    public:
      result_handler (QUERY_ID query_id, interrupt *interrupt_p, err_messages_with_lock *err_messages_p, int parallelism,
		      AGGREGATE_TYPE *orig_agg_list,
		      cubmem::heap_id heap_id = shmem_heap_id_unlimited (SHMEM_ID_QUERY_MGR));
      void read_initialize (THREAD_ENTRY *thread_p);
      SCAN_CODE read (THREAD_ENTRY *thread_p, read_dest_type *dest);
      void read_finalize (THREAD_ENTRY *thread_p);
      /* Kept for caller compatibility: post-barrier merge keeps m_orig_agg_list on the
       * coordinator's own private heap (BORROW/RESTORE are no-ops; DISCARD cleans stashed
       * worker partials on early abort paths that skip read ()). */
      SCAN_CODE rehome_agg_list (THREAD_ENTRY *thread_p, agg_rehome_dir dir);
      bool write_initialize (THREAD_ENTRY *thread_p, OUTPTR_LIST *outptr_list, write_dest_type *agg_list, VAL_DESCR *vd,
			     xasl_node *xasl_p);
      bool write (THREAD_ENTRY *thread_p);
      void write_finalize (THREAD_ENTRY *thread_p);
      void signal_worker_done ();
    private:
      /* the aggregates that add their values to a list (xasl_aggregate_uses_list ()); the *_node () functions take the
       * ones that accumulate */
      bool open_worker_list (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *agg_node);
      bool add_to_worker_list (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *agg_node, DB_VALUE *db_value_p);
      template <FUNC_CODE F>
      bool initialize_node (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *agg_node);
      template <FUNC_CODE F>
      bool accumulate_node (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *agg_node, DB_VALUE *db_value_p);
      void clear_partial_entry (THREAD_ENTRY *thread_p, buildvalue_partial_entry &entry);
      using partial_vec = cubmem::vector<buildvalue_partial_entry>;
      void clear_partial_vec (THREAD_ENTRY *thread_p, partial_vec &partials);
      void clear_worker_partials (THREAD_ENTRY *thread_p);
      bool merge_partial_node (THREAD_ENTRY *thread_p, AGGREGATE_TYPE *orig_agg_p, buildvalue_partial_entry &partial);
      int m_parallelism;
      std::mutex m_result_mutex;
      std::condition_variable m_result_cv;
      int m_result_completed;
      QUERY_ID m_query_id;
      interrupt *m_interrupt_p;
      err_messages_with_lock *m_err_messages_p;
      AGGREGATE_TYPE *m_orig_agg_list;
      workmem_query_ctx_t *m_qctx;
      cubmem::heap_id m_heap_id;
      std::mutex m_partials_mutex;
      cubmem::vector<partial_vec> m_worker_partials;
      thread_local static AGGREGATE_TYPE *tl_agg_p;
      thread_local static OUTPTR_LIST *tl_outptr_list_p;
      thread_local static VAL_DESCR *tl_vd;
      thread_local static xasl_node *tl_xasl_p;
      thread_local static QFILE_TUPLE_RECORD tl_tpl_buf;
      thread_local static OR_BUF tl_or_buf;
  };
}

#endif /*_PX_SCAN_RESULT_HANDLER_HPP_ */
