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

/*
 * db_stmt_cache.cpp - compilations of closed statements, kept for a later prepare of the same text
 */

#include "db_stmt_cache.hpp"

#include <algorithm>
#include <functional>
#include <new>
#include <string_view>

#include "authenticate.h"
#include "db.h"
#include "db_session.h"
#include "dbi.h"
#include "error_manager.h"
#include "intl_support.h"
#include "locator_cl.h"
#include "network_interface_cl.h"
#include "parser.h"
#include "schema_manager.h"
#include "transaction_cl.h"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace stmt_cache
{
  /* one malloc'd block, so that db_close_session () frees it with the session without knowing it */
  struct privilege_record
  {
    MOP user;
    unsigned int auth_version;
    unsigned int generation;	/* of the store when recorded (store::keep ()) */
    bool kept;
    int num_classes;		/* parser->num_lcks_classes; their privileges follow the struct */
  };

  static privilege_record *
  record_of (const DB_SESSION *session)
  {
    return (privilege_record *) session->stmt_cache_record;
  }

  static unsigned int *
  privileges_of (privilege_record *record)
  {
    return (unsigned int *) (record + 1);
  }

  static bool
  keeps_type (int stmt_type)
  {
    switch (stmt_type)
      {
      case CUBRID_STMT_SELECT:
      case CUBRID_STMT_SELECT_UPDATE:
      case CUBRID_STMT_INSERT:
      case CUBRID_STMT_UPDATE:
      case CUBRID_STMT_DELETE:
      case CUBRID_STMT_MERGE:
	return true;
      default:
	return false;
      }
  }

  /* the current user's privileges on a class; the error of a failure is left for the caller */
  static int
  class_privilege (const char *class_name, unsigned int *privilege)
  {
    DB_OBJECT *class_mop = (class_name != NULL) ? db_find_class (class_name) : NULL;
    SM_CLASS *class_;

    *privilege = 0;		/* au_get_class_privilege () leaves it as it is under Au_disable */
    /* fetched first: au_get_class_privilege () reads mop->object as it is */
    if (class_mop == NULL || au_fetch_class_force (class_mop, &class_, AU_FETCH_READ) != NO_ERROR
	|| au_get_class_privilege (class_mop, privilege) != NO_ERROR)
      {
	return ER_FAILED;
      }
    return NO_ERROR;
  }

  /* an error that ended the transaction, cancelled the request or timed out a lock: a new compilation would report
   * it, after waiting for the same lock again */
  static bool
  ends_request (int error)
  {
    return ER_IS_ABORTED_DUE_TO_DEADLOCK (error) || ER_IS_SERVER_DOWN_ERROR (error) || ER_IS_LOCK_TIMEOUT_ERROR (error)
	   || error == ER_INTERRUPTED;
  }

  /* a compilation resting on more than its classes: a synonym, a stored routine or a method (EXECUTE is checked when
   * the XASL is generated), a serial, a remote table (its server's address and account are in the tree) */
  static PT_NODE *
  find_unkept (PARSER_CONTEXT *parser, PT_NODE *node, void *arg, int *continue_walk)
  {
    bool *found = (bool *) arg;
    PT_NODE *name;

    if (node->node_type == PT_METHOD_CALL || (node->node_type == PT_EXPR && PT_IS_SERIAL (node->info.expr.op))
	|| node->node_type == PT_DBLINK_TABLE || node->node_type == PT_DBLINK_TABLE_DML
	|| (node->node_type == PT_SPEC && node->info.spec.remote_server_name != NULL))
      {
	*found = true;
      }
    else if (node->node_type == PT_SPEC && (name = node->info.spec.entity_name) != NULL && name->node_type == PT_NAME
	     && name->info.name.db_object != NULL)
      {
	const char *class_name = sm_get_ch_name (name->info.name.db_object);

	/* a synonym resolves to its target class under its own name */
	if (class_name == NULL || intl_identifier_casecmp (name->info.name.original, class_name) != 0)
	  {
	    *found = true;
	  }
      }
    *continue_walk = *found ? PT_STOP_WALK : PT_CONTINUE_WALK;
    return node;
  }

  void
  store::make_record (const char *sql, int variant, DB_SESSION *session)
  {
    PARSER_CONTEXT *parser = session->parser;
    bool unkept = false;

    assert (m_owner == std::this_thread::get_id ());
    assert (session->stmt_cache_record == NULL);
    sync ();
    /* a session variable or an interpreter parameter (SELECT ... INTO :x changes it): its value is no class's */
    if (db_statement_count (session) != 1 || session->statements[0]->flag.cannot_prepare
	|| !keeps_type (db_get_statement_type (session, 1)) || pt_has_session_variable (parser, session->statements[0])
	|| parser->flag.has_interpreter_parameter)
      {
	return;
      }
    /* a view: neither its definition nor the privileges on it are among the classes it locked (those under it) */
    if (parser->flag.expanded_vclass)
      {
	return;
      }
    /* a SHOW statement: its result may rest on the catalog it read when parsed (SHOW CREATE TABLE) */
    if (session->statements[0]->node_type == PT_SELECT
	&& PT_SELECT_INFO_IS_FLAGED (session->statements[0], PT_SELECT_INFO_READ_ONLY))
      {
	return;
      }
    /* the RECOMPILE hint asks for a new plan at every PREPARE */
    if (session->statements[0]->flag.recompile)
      {
	return;
      }
    /* an SQL-level EXECUTE runs the statement the server session holds under its name, which no class lock or schema
     * version tracks */
    if (session->statements[0]->node_type == PT_EXECUTE_PREPARE)
      {
	return;
      }
    (void) parser_walk_tree (parser, session->statements[0], find_unkept, &unkept, NULL, NULL);
    if (unkept || !seen_recently (sql, variant))
      {
	return;
      }

    privilege_record *record =
	    (privilege_record *) malloc (sizeof (privilege_record) + parser->num_lcks_classes * sizeof (unsigned int));
    if (record == NULL)
      {
	return;
      }
    record->user = Au_user;
    record->auth_version = au_authorization_cache_version ();
    record->generation = m_generation;
    record->kept = false;
    record->num_classes = parser->num_lcks_classes;
    for (int i = 0; i < parser->num_lcks_classes; i++)
      {
	if (class_privilege (parser->lcks_classes[i], &privileges_of (record)[i]) != NO_ERROR)
	  {
	    er_clear ();
	    free (record);
	    return;
	  }
      }
    session->stmt_cache_record = record;
  }

  bool
  has_record (const DB_SESSION *session)
  {
    return session->stmt_cache_record != NULL;
  }

  bool
  was_kept (const DB_SESSION *session)
  {
    return record_of (session)->kept;
  }

  /* the locks a new compilation's class prefetch takes (pt_class_pre_fetch ()), in one request that also brings the
   * classes: finding them by name afterwards stays in the workspace */
  static bool
  lock_classes (PARSER_CONTEXT *parser)
  {
    /* only the repeatable read lock already taken: the hint records the one it is given as taken even when the server
     * fails to take it, so a lock still to take is left to lock_rep_read () */
    const LOCK lock_rr_tran = TM_TRAN_REP_READ_LOCK ();

    try
      {
	/* no count optimization flag, which sends the hint to the server even for locked classes: an execution that
	 * counts loads the class statistics it needs itself (qexec_evaluate_aggregates_optimize ()) */
	std::vector<LOCK> locks (parser->num_lcks_classes, SCH_S_LOCK);
	std::vector<LC_PREFETCH_FLAGS> flags (parser->num_lcks_classes, LC_PREF_FLAG_LOCK);

	return locator_lockhint_classes (parser->num_lcks_classes, (const char **) parser->lcks_classes, locks.data (),
					 parser->lcks_need_subclasses, flags.data (), true, lock_rr_tran)
	       == LC_CLASSNAME_EXIST;
      }
    catch (const std::bad_alloc &)
      {
	return false;
      }
  }

  /* whether a kept compilation is what a new one would be in a later transaction than the one it was last checked in:
   * the same privileges on the classes it locked, none of which another client changed or dropped since */
  static bool
  still_holds (DB_SESSION *session)
  {
    PARSER_CONTEXT *parser = session->parser;
    privilege_record *record = record_of (session);
    unsigned int privilege;

    if (record->auth_version == au_authorization_cache_version ())
      {
	return true;
      }
    /* recorded from the compilation at PREPARE; the one an execution compiled for its values locks the same classes */
    if (parser->num_lcks_classes != record->num_classes || !lock_classes (parser))
      {
	return false;
      }
    for (int i = 0; i < parser->num_lcks_classes; i++)
      {
	if (class_privilege (parser->lcks_classes[i], &privilege) != NO_ERROR || privilege != privileges_of (record)[i])
	  {
	    return false;
	  }
      }
    return db_has_modified_class (session, 0) == DB_CLASS_NOT_MODIFIED;
  }

  /* the lock a new compilation's class prefetch takes for a repeatable read transaction (pt_class_pre_fetch ()): it
   * makes another such transaction's ADD COLUMN ... NOT NULL wait */
  static bool
  lock_rep_read ()
  {
    return TM_TRAN_ISOLATION () < TRAN_REPEATABLE_READ || TM_TRAN_REP_READ_LOCK () != NULL_LOCK
	   || tran_lock_rep_read (S_LOCK) == NO_ERROR;
  }

  store::store (int capacity)
    : m_entries (capacity > 0 ? capacity : 0, entry { std::string (), 0, 0, NULL, 0 })
    , m_recent ()
    , m_recent_window (std::max (RECENT_PREPARES_MIN, 4 * m_entries.size ()))
    , m_recent_unused (0)
    , m_prepares (0)
    , m_clock (0)
    , m_generation (0)
    , m_schema_version (sm_local_schema_version ())
    , m_compile_env_version (db_compile_environment_version ())
    , m_owner (std::this_thread::get_id ())
  {
    if (!m_entries.empty ())
      {
	std::size_t slots = 1;
	while (slots < 2 * m_recent_window)
	  {
	    slots <<= 1;
	  }
	m_recent.assign (slots, recent_prepare {});
	m_recent_unused = slots;
      }
  }

  /* where a key's probe starts in a table of mask + 1 slots */
  static std::size_t
  home_slot (std::size_t sql_hash, int variant, std::size_t mask)
  {
    return (sql_hash ^ (std::size_t) variant) & mask;
  }

  bool
  store::seen_recently (const char *sql, int variant)
  {
    if (m_recent.empty ())
      {
	return false;
      }

    /* before a key is added: a table that cannot be rebuilt keeps its slots never used, and this prepare goes
     * unrecorded */
    if (m_recent_unused < m_recent.size () / 4)
      {
	try
	  {
	    rebuild_recent ();
	  }
	catch (const std::bad_alloc &)
	  {
	    return false;
	  }
      }

    /* admission rests on the hash alone; take () and keep () compare the full SQL text after it */
    const recent_prepare key { std::hash<std::string_view> {} (sql), variant, Au_user, ++m_prepares };
    const std::size_t mask = m_recent.size () - 1;
    recent_prepare *slot = NULL;

    /* a key has one slot, before the first slot never used on its probe */
    for (std::size_t i = home_slot (key.sql_hash, variant, mask);; i = (i + 1) & mask)
      {
	recent_prepare &r = m_recent[i];

	if (r.seq == 0)
	  {
	    if (slot == NULL)
	      {
		slot = &r;
		m_recent_unused--;
	      }
	    break;
	  }
	if (r.sql_hash == key.sql_hash && r.variant == key.variant && r.user == key.user)
	  {
	    const bool seen = r.seq + m_recent_window >= key.seq;

	    r.seq = key.seq;
	    return seen;
	  }
	if (slot == NULL && r.seq + m_recent_window < key.seq)
	  {
	    slot = &r;		/* a key out of the window, overwritten in place */
	  }
      }
    *slot = key;
    return false;
  }

  /* only the keys still within the window, into slots never used: with none left, a key not recorded would be looked
   * for in every slot */
  void
  store::rebuild_recent ()
  {
    std::vector<recent_prepare> old (m_recent.size (), recent_prepare {});
    const std::size_t mask = m_recent.size () - 1;

    old.swap (m_recent);
    m_recent_unused = m_recent.size ();
    for (const recent_prepare &r : old)
      {
	if (r.seq == 0 || r.seq + m_recent_window <= m_prepares)
	  {
	    continue;
	  }
	std::size_t i = home_slot (r.sql_hash, r.variant, mask);
	while (m_recent[i].seq != 0)
	  {
	    i = (i + 1) & mask;
	  }
	m_recent[i] = r;
	m_recent_unused--;
      }
  }

  store::~store ()
  {
    for (entry &e : m_entries)
      {
	drop (e);
      }
  }

  void
  store::drop (entry &e)
  {
    if (e.session != NULL)
      {
	db_close_session (e.session);
	e.session = NULL;
      }
  }

  void
  store::drop_entries ()
  {
    for (entry &e : m_entries)
      {
	drop (e);
      }
    m_generation++;
  }

  /* this client's DDL, GRANT, REVOKE and user change move the local schema version, as for the view cache, and a SET,
   * PREPARE and the like the compile environment version */
  void
  store::sync ()
  {
    if (m_schema_version != sm_local_schema_version () || m_compile_env_version != db_compile_environment_version ())
      {
	/* the recent prepares stay: a key recurs as often after the change */
	drop_entries ();
	m_schema_version = sm_local_schema_version ();
	m_compile_env_version = db_compile_environment_version ();
      }
  }

  /* the text only when the hash matches: a text compare is a strlen and a memcmp, for every entry */
  bool
  store::entry::holds (std::size_t hash, const char *text, int var, MOP user) const
  {
    return session != NULL && variant == var && sql_hash == hash && record_of (session)->user == user
	   && sql.compare (text) == 0;
  }

  DB_SESSION *
  store::take (const char *sql, int variant, int *error)
  {
    assert (m_owner == std::this_thread::get_id ());
    *error = NO_ERROR;
    sync ();
    const std::size_t hash = std::hash<std::string_view> {} (sql);
    for (entry &e : m_entries)
      {
	/* the user is part of the key: an owner's rights routine runs the same text as another user */
	if (!e.holds (hash, sql, variant, Au_user))
	  {
	    continue;
	  }

	DB_SESSION *session = e.session;
	er_clear ();
	if (still_holds (session) && lock_rep_read ())
	  {
	    /* checked in this transaction: its privileges stay cached until it ends */
	    record_of (session)->auth_version = au_authorization_cache_version ();
	    session->stmt_cache_taken = true;
	    e.session = NULL;
	  }
	else
	  {
	    /* any other error a new compilation meets again and reports as it would without the store */
	    session = NULL;
	    if (ends_request (er_errid ()))
	      {
		*error = er_errid ();
	      }
	    else
	      {
		er_clear ();
	      }
	  }
	drop (e);
	return session;
      }
    return NULL;
  }

  void
  store::keep (const char *sql, int variant, DB_SESSION *session)
  {
    assert (m_owner == std::this_thread::get_id ());
    assert (has_record (session));
    sync ();
    /* every call counts, kept or not: a new working set that is all refused would otherwise never age the old one */
    const unsigned long long now = ++m_clock;
    if (m_entries.empty () || record_of (session)->generation != m_generation)
      {
	db_close_session (session);
	return;
      }

    const std::size_t hash = std::hash<std::string_view> {} (sql);
    entry *victim = NULL, *oldest = NULL;
    for (entry &e : m_entries)
      {
	if (e.session == NULL)
	  {
	    victim = (victim != NULL) ? victim : &e;
	    continue;
	  }
	/* two handles of one text open at once: the one closed last was checked last */
	if (e.holds (hash, sql, variant, record_of (session)->user))
	  {
	    victim = &e;
	    break;
	  }
	if (oldest == NULL || e.kept_at < oldest->kept_at)
	  {
	    oldest = &e;
	  }
      }
    if (victim == NULL)
      {
	/* under LRU, capacity + 1 statements used in turn evict each other just before their next use */
	if (oldest->kept_at + 2 * m_entries.size () >= now)
	  {
	    db_close_session (session);
	    return;
	  }
	victim = oldest;
      }
    /* the one step that may fail, before the victim is closed: a string that throws is left as it was */
    try
      {
	victim->sql.assign (sql);
      }
    catch (const std::bad_alloc &)
      {
	db_close_session (session);
	return;
      }
    drop (*victim);

    /* the values of its last execution: the next one binds its own */
    db_clear_bind_values (session);
    victim->sql_hash = hash;
    victim->variant = variant;
    victim->session = session;
    record_of (session)->kept = true;
    victim->kept_at = now;
  }

  void
  store::clear ()
  {
    assert (m_owner == std::this_thread::get_id ());
    drop_entries ();
    std::fill (m_recent.begin (), m_recent.end (), recent_prepare {});
    m_recent_unused = m_recent.size ();
  }
}
