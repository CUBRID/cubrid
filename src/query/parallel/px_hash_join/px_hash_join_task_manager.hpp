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
 * px_hash_join_task_manager.hpp
 */

#pragma once

#include "query_hash_join.h"
#include "query_hash_join_split.hpp"	/* HASHJOIN_SPLIT_STAGING_BUFFER, HASHJOIN_SPLIT_WRITER */

#include "px_hash_join_spawn_manager.hpp"	/* parallel_query::hash_join::spawn_manager */
#include "px_task_manager.hpp"
#include "px_thread_safe_queue.hpp"	/* parallel_query::thread_safe_queue */
#include "thread_entry.hpp"		/* cubthread::entry */
#include "thread_entry_task.hpp"	/* cubthread::entry_task */

/*
 * Forward Declarations
 */

struct qmgr_temp_file;

typedef struct qmgr_temp_file QMGR_TEMP_FILE;

/*
 * Class Definitions
 */

namespace parallel_query
{
  namespace hash_join
  {
    /* Forward Declarations */
    class base_task;

    using parallel_query::task_manager;

    class task_execution_guard : public parallel_query::task_execution_guard
    {
      public:
	using parallel_query::task_execution_guard::task_execution_guard;

	inline ~task_execution_guard ()
	{
	  /* Tear down any spawn_manager TLS the task may have obtained via get_spawn_manager()
	   * before the base pops resource tracks. Safe no-op when never acquired (NULL-guarded inside). */
	  spawn_manager::destroy_instance ();
	}

	/* Lazily obtain the per-worker spawn_manager TLS owned by this guard. Returns nullptr
	 * on allocation failure (er_errid set). Subsequent calls return the same instance. */
	inline spawn_manager *get_spawn_manager ()
	{
	  return spawn_manager::get_instance (m_thread_ref);
	}
    };

    /*
     * base_task
     */

    class base_task: public cubthread::entry_task
    {
      public:
	base_task (task_manager &task_manager, HASHJOIN_MANAGER *manager, int index);
	void retire () override;

      protected:
	task_manager &m_task_manager;
	HASHJOIN_MANAGER *m_manager;
	const int m_index;

	/* Worker-local sector/page iterator. join_task does not consume it, but keeping it
	 * in the base avoids splitting the hierarchy just for this single member. */
	sector_page_iterator m_page_iter;
    };

    /*
     * split_task
     */

    class split_task: public base_task
    {
      public:
	split_task (task_manager &task_manager, HASHJOIN_MANAGER *manager, HASHJOIN_INPUT_SPLIT_INFO *split_info,
		    HASHJOIN_SHARED_SPLIT_INFO *shared_info, HASHJOIN_SPLIT_STAGING_BUFFER *staging_buffer, int index);
	void execute (cubthread::entry &thread_ref) override;

      protected:
	HASHJOIN_INPUT_SPLIT_INFO *m_split_info;
	HASHJOIN_SHARED_SPLIT_INFO *m_shared_info;
	HASHJOIN_SPLIT_STAGING_BUFFER *m_staging_buffer;

	/* Gets the next page of the input from the sectors of its temporary file, which the tasks share. *page is
	 * nullptr at the end, and a failed fetch returns its error. */
	virtual int get_next_page (cubthread::entry &thread_ref, PAGE_PTR *page, QMGR_TEMP_FILE **tfile);
	/* Gets the partition of a tuple by its join column values, read into temp_key, and stores their hash key in the
	 * tuple. A tuple with a NULL join column is skipped unless the join NULL-fills one side. */
	virtual int get_part_id (cubthread::entry &thread_ref, QFILE_TUPLE_RECORD *tuple_record, HASH_SCAN_KEY *temp_key,
				 UINT32 *part_id, bool *is_skipped);
	/* Assembles the tuple of a page with overflow pages, since the overflow pages of the input are freed with the
	 * input after the split. */
	virtual int get_overflow_tuple (cubthread::entry &thread_ref, PAGE_PTR page, QMGR_TEMP_FILE *tfile,
					QFILE_TUPLE_RECORD *tuple_record, QFILE_TUPLE_RECORD *overflow_record);
	/* Adds the whole tuple to its partition list. */
	virtual int add_tuple (cubthread::entry &thread_ref, PAGE_PTR page, QFILE_TUPLE_RECORD *tuple_record,
			       UINT32 part_id, HASHJOIN_SPLIT_WRITER *split_writer);
	/* Releases a page of the input, which stays in the temporary file of the input. */
	virtual void release_page (cubthread::entry &thread_ref, PAGE_PTR *page, QMGR_TEMP_FILE *tfile,
				   HASHJOIN_SPLIT_WRITER *split_writer);
    };

    /*
     * resplit_task - split a partition list again: split_task with the hooks of a partition list
     */

    class resplit_task: public split_task
    {
      public:
	resplit_task (task_manager &task_manager, HASHJOIN_MANAGER *manager, HASHJOIN_CONTEXT *context,
		      HASHJOIN_INPUT_SPLIT_INFO *split_info, HASHJOIN_SHARED_SPLIT_INFO *shared_info,
		      HASHJOIN_SPLIT_STAGING_BUFFER *staging_buffer, thread_safe_queue<VPID> *vpid_queue, int index);

      private:
	HASHJOIN_CONTEXT *m_context;	/* the partition whose lists are split again */
	thread_safe_queue<VPID> *m_vpid_queue;

	/* Gets the next page that the main thread pushes (produce_vpids), since a partition list has no sectors of its
	 * own. */
	int get_next_page (cubthread::entry &thread_ref, PAGE_PTR *page, QMGR_TEMP_FILE **tfile) override;
	/* Gets the partition of a tuple by the hash key stored in it at the first split. */
	int get_part_id (cubthread::entry &thread_ref, QFILE_TUPLE_RECORD *tuple_record, HASH_SCAN_KEY *temp_key,
			 UINT32 *part_id, bool *is_skipped) override;
	/* Leaves tuple_record on the first part of the tuple, where its hash key is. Its overflow pages are not read:
	 * they are of a worker tfile, which lives until the end of the join. */
	int get_overflow_tuple (cubthread::entry &thread_ref, PAGE_PTR page, QMGR_TEMP_FILE *tfile,
				QFILE_TUPLE_RECORD *tuple_record, QFILE_TUPLE_RECORD *overflow_record) override;
	/* Adds a tuple of a page with overflow pages by referring to them as they are. */
	int add_tuple (cubthread::entry &thread_ref, PAGE_PTR page, QFILE_TUPLE_RECORD *tuple_record, UINT32 part_id,
		       HASHJOIN_SPLIT_WRITER *split_writer) override;
	/* Keeps a page of the input as a free page of the split writer, since the input is not read again. */
	void release_page (cubthread::entry &thread_ref, PAGE_PTR *page, QMGR_TEMP_FILE *tfile,
			   HASHJOIN_SPLIT_WRITER *split_writer) override;
    };

    /*
     * join_task
     */

    class join_task: public base_task
    {
      public:
	join_task (task_manager &task_manager, HASHJOIN_MANAGER *manager, HASHJOIN_CONTEXT **contexts,
		   HASHJOIN_SHARED_JOIN_INFO *shared_info, int index);
	void execute (cubthread::entry &thread_ref) override;

      private:
	HASHJOIN_CONTEXT **m_contexts;
	HASHJOIN_SHARED_JOIN_INFO *m_shared_info;

	HASHJOIN_CONTEXT *get_next_context ();
    };
    /*
     * probe_task
     */

    class probe_task: public base_task
    {
      public:
	probe_task (task_manager &task_manager, HASHJOIN_MANAGER *manager,
		    HASHJOIN_CONTEXT *context, HASHJOIN_SHARED_PROBE_INFO *shared_info, int index);
	void execute (cubthread::entry &thread_ref) override;

      private:
	HASHJOIN_CONTEXT *m_context;
	HASHJOIN_SHARED_PROBE_INFO *m_shared_info;

	void execute_inner (cubthread::entry &thread_ref);
	void execute_outer (cubthread::entry &thread_ref);
    };
  } /* namespace hash_join */
} /* namespace parallel_query */
