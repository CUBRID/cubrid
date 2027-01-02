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

#include "pl_query_cursor.hpp"
#include "qfile_tuple_layout.h"

#include "dbtype.h"
#include "dbtype_def.h"
#include "list_file.h"
#include "log_impl.h"
#include "object_representation.h"
#include "xserver_interface.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace cubpl
{
  query_cursor::query_cursor (cubthread::entry *thread_p, QUERY_ID qid, bool oid_included)
    : m_thread (thread_p)
    , m_query_id (qid)
    , m_query_no (0)
    , m_query_entry (nullptr)
    , m_current_row_index (0)
    , m_is_oid_included (oid_included)
    , m_is_opened (false)
    , m_ends_query_unopened (false)
    , m_query_closed (false)
    , m_is_fetching (false)
    , m_fetch_count (1000) // FIXME: change the fixed value, 1000
  {
    QMGR_QUERY_ENTRY *query_entry = qmgr_get_query_entry (thread_p, qid, LOG_FIND_THREAD_TRAN_INDEX (thread_p));
    if (query_entry != nullptr)
      {
	m_query_no = query_entry->alloc_no;
      }
  }

  query_cursor::~query_cursor ()
  {
    close ();
  }

  /*
   * find_query () - look up the query of this cursor
   *   return: false when it ended: an abort or the client may end it between two fetches
   *
   * Note: a holdable query that outlived a commit is loaded from the session (qmgr_get_query_entry ()).
   */
  bool
  query_cursor::find_query ()
  {
    m_query_entry = qmgr_get_query_entry (m_thread, m_query_id, LOG_FIND_THREAD_TRAN_INDEX (m_thread));
    if (m_query_entry != nullptr && (m_query_entry->alloc_no != m_query_no || m_query_entry->list_id == nullptr))
      {
	/* another query has the id now */
	m_query_entry = nullptr;
      }
    return m_query_entry != nullptr;
  }

  void
  query_cursor::reset ()
  {
    m_current_row_index = 0;
    m_current_tuple.resize (m_query_entry->list_id->type_list.type_cnt);
    for (DB_VALUE &val : m_current_tuple)
      {
	db_make_null (&val);
      }
  }

  int
  query_cursor::open ()
  {
    assert (!m_is_opened && m_query_entry != nullptr);

    reset ();
    if (qfile_open_list_scan (m_query_entry->list_id, &m_scan_id) != NO_ERROR)
      {
	return ER_FAILED;
      }
    m_is_opened = true;
    m_is_fetching = true;
    return NO_ERROR;
  }

  /*
   * start_fetch () - open the scan, or go on where the last fetch left it
   *   return: ER_FAILED when nothing can be read, e.g. the query ended (EXECUTE IMMEDIATE 'ROLLBACK' after a FETCH).
   *	       NO_ERROR also after the last row, when next_row () returns S_END
   *
   * Note: Between two fetches the scan holds nothing of the thread or of the query: no page is fixed, the memory of its
   *	   tuple is freed, and the copy of the list in it is not counted in m_qlist_count of the thread (end_fetch ()).
   *	   So anyone may end the query and free its list, and the scan can be closed after that, on any thread.
   */
  int
  query_cursor::start_fetch ()
  {
    assert (!m_is_fetching);

    if (m_query_closed)
      {
	return NO_ERROR;
      }
    if (!find_query ())
      {
	close_scan ();
	return ER_FAILED;
      }
    if (!m_is_opened)
      {
	return open ();
      }

    qfile_update_qlist_count (m_thread, &m_scan_id.list_id, 1);
    m_is_fetching = true;
    if (m_scan_id.position == S_ON && qfile_start_scan_fix (m_thread, &m_scan_id) != NO_ERROR)
      {
	close ();
	return ER_FAILED;
      }
    return NO_ERROR;
  }

  /*
   * end_fetch () - leave the scan where it is, holding nothing (see start_fetch ())
   */
  void
  query_cursor::end_fetch ()
  {
    if (!m_is_fetching)
      {
	/* closed after the last row */
	return;
      }

    if (m_scan_id.position == S_ON)
      {
	qfile_end_scan_fix (m_thread, &m_scan_id);
      }
    if (m_scan_id.tplrec.tpl != nullptr)
      {
	/* a tuple with overflow pages was copied to the private heap of the thread */
	db_private_free_and_init (m_thread, m_scan_id.tplrec.tpl);
	m_scan_id.tplrec.size = 0;
      }
    qfile_update_qlist_count (m_thread, &m_scan_id.list_id, -1);
    m_query_entry = nullptr;
    m_is_fetching = false;
  }

  /*
   * end_scan () - close the scan, during a fetch or between two
   */
  void
  query_cursor::end_scan ()
  {
    if (!m_is_opened)
      {
	return;
      }

    if (!m_is_fetching)
      {
	/* closing the scan uncounts the copy of the list in it, which end_fetch () did already */
	qfile_update_qlist_count (thread_get_thread_entry_info (), &m_scan_id.list_id, 1);
      }
    qfile_close_scan (m_thread, &m_scan_id);
    m_is_opened = false;
    m_is_fetching = false;
  }

  void
  query_cursor::close ()
  {
    if (m_is_opened || m_ends_query_unopened)
      {
	end_scan ();

	if (find_query ())
	  {
	    // Since the list was not created in this thread,
	    // incrementing the count of the list (m_qlist_count) is required
	    // to make the assertion on m_qlist_count in qexec_execute_query() hold
	    qfile_update_qlist_count (m_thread, m_query_entry->list_id, 1);
	    qfile_close_list (m_thread, m_query_entry->list_id);

	    // clear query entry
	    xqmgr_end_query (m_thread, m_query_id);
	  }
	clear ();
	m_ends_query_unopened = false;
	m_query_closed = true;
      }
  }

  /*
   * leave_query_to_client () - close only the scan, before the cursor is destroyed: the client reads the query and ends it
   */
  void
  query_cursor::leave_query_to_client ()
  {
    end_scan ();
    m_ends_query_unopened = false;
  }

  void
  query_cursor::set_ends_query_unopened ()
  {
    m_ends_query_unopened = true;
  }

  bool
  query_cursor::is_opened () const
  {
    return m_is_opened;
  }

  void
  query_cursor::clear ()
  {
    m_query_entry = nullptr;
    m_current_tuple.clear ();
    m_current_row_index = 0;
    m_fetch_count = 0;
  }

  SCAN_CODE
  query_cursor::next_row ()
  {
    if (m_is_opened == false)
      {
	return S_END;
      }

    QFILE_TUPLE_RECORD tuple_record = QFILE_TUPLE_RECORD_INITIALIZER;
    SCAN_CODE scan_code = qfile_scan_list_next (m_thread, &m_scan_id, &tuple_record, PEEK);
    if (scan_code == S_SUCCESS)
      {
	m_current_row_index++;

	assert (m_query_entry != NULL && m_query_entry->list_id != NULL);
	QFILE_LIST_ID *list_id = m_query_entry->list_id;
	int i;
	for (i = 0; i < list_id->type_list.type_cnt; i++)
	  {
	    DB_VALUE *value = &m_current_tuple[i];
	    TP_DOMAIN *domain = list_id->type_list.domp[i];
	    bool is_null;
	    if (domain == NULL || domain->type == NULL)
	      {
		scan_code = S_ERROR;
		break;
	      }

	    if (qfile_slot_read_column_value (&tuple_record, i, domain, value, true, &is_null) != NO_ERROR)
	      {
		scan_code = S_ERROR;
		break;
	      }
	    if (is_null)
	      {
		db_make_null (value);
	      }
	  }
	if (i < list_id->type_list.type_cnt)
	  {
	    // incomplete tuple due to an error
	    // clear values in the tuple.
	    assert (scan_code == S_ERROR);
	    for (int j = 0; j < i; j++)
	      {
		pr_clear_value (&m_current_tuple[j]);
	      }
	  }
      }

    if (scan_code == S_END || scan_code == S_ERROR)
      {
	close ();
      }

    return scan_code;
  }

  void
  query_cursor::change_owner (cubthread::entry *thread_p)
  {
    if (m_thread != nullptr && m_thread->get_id () == thread_p->get_id ())
      {
	return;
      }

    /* the new owner reads the query from the first row (an SP receives a cursor a function returned) */
    close_scan ();

    // change owner thread
    m_thread = thread_p;
  }

  /*
   * close_scan () - close only the scan and keep the query: the next fetch opens a scan again and reads from the first
   *		     row, as a client does. The query is the cursor's still, and close () ends it, when the cursor is
   *		     destroyed at the latest.
   */
  void
  query_cursor::close_scan ()
  {
    if (!m_is_opened)
      {
	return;
      }

    end_scan ();
    m_ends_query_unopened = true;
  }

  cubthread::entry *
  query_cursor::get_owner () const
  {
    return m_thread;
  }

  std::vector<DB_VALUE>
  query_cursor::get_current_tuple ()
  {
    return m_current_tuple;
  }

  int
  query_cursor::get_current_index ()
  {
    return m_current_row_index;
  }

  OID *
  query_cursor::get_current_oid ()
  {
    if (m_is_oid_included)
      {
	DB_VALUE *first_value = &m_current_tuple[0];
	DB_TYPE type = DB_VALUE_DOMAIN_TYPE (first_value);

	if (type == DB_TYPE_OID)
	  {
	    return db_get_oid (first_value);
	  }
      }
    return NULL;
  }

  bool
  query_cursor::get_is_oid_included ()
  {
    return m_is_oid_included;
  }

  QUERY_ID
  query_cursor::get_query_id ()
  {
    return m_query_id;
  }

  /*
   * get_query_no () - the number of the query of this cursor (QMGR_QUERY_ENTRY::alloc_no)
   */
  UINT64
  query_cursor::get_query_no () const
  {
    return m_query_no;
  }

  bool
  query_cursor::get_is_opened ()
  {
    return m_is_opened;
  }

  int
  query_cursor::get_fetch_count ()
  {
    return m_fetch_count;
  }

  void
  query_cursor::set_fetch_count (int cnt)
  {
    if (cnt > 0 && cnt < INT32_MAX) // check invalid value
      {
	m_fetch_count = cnt;
      }
  }

}
