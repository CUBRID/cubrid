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

#include "transaction_transient.hpp"

#include "chartype.h"
#include "es.h"
#include "heap_file.h"
#include "lob_locator.hpp"
#include "log_manager.h"
#include "oid.h"
#include "memory_hash.h"
#include "memory_private_allocator.hpp"
#include "rb_tree.h"
#include "string_buffer.hpp"
#include "vacuum.h"

#include <cstring>  // for std::strcpy
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"
//
// TODO: Create a "transaction transient" abstract interface and split this into multiple files
//

//
// Modified classes
//

tx_transient_class_entry::tx_transient_class_entry (const char *class_name, const OID &class_oid, const LOG_LSA &lsa)
  : m_class_oid (class_oid)
  , m_last_modified_lsa (lsa)
  , m_class_name (class_name)
{
}

const char *
tx_transient_class_entry::get_classname () const
{
  return m_class_name.c_str ();
}

void
tx_transient_class_registry::add (const char *classname, const OID &class_oid, const LOG_LSA &lsa)
{
  assert (classname != NULL);
  assert (!OID_ISNULL (&class_oid));
  assert (class_oid.volid >= 0);      // is not temp volume

  for (auto &it : m_list)
    {
      if (it.m_class_name == classname && OID_EQ (&it.m_class_oid, &class_oid))
	{
	  it.m_last_modified_lsa = lsa;
	  return;
	}
    }
  m_list.emplace_front (classname, class_oid, lsa);
}

bool
tx_transient_class_registry::has_class (const OID &class_oid) const
{
  for (auto &it : m_list)
    {
      if (OID_EQ (&class_oid, &it.m_class_oid))
	{
	  return true;
	}
    }
  return false;
}

char *
tx_transient_class_registry::to_string () const
{
  const size_t DEFAULT_STRBUF_SIZE = 128;
  string_buffer strbuf (cubmem::PRIVATE_BLOCK_ALLOCATOR, DEFAULT_STRBUF_SIZE);

  strbuf ("{");
  for (list_type::const_iterator it = m_list.cbegin (); it != m_list.cend (); it++)
    {
      if (it != m_list.cbegin ())
	{
	  strbuf (", ");
	}
      strbuf ("name=%s, oid=%d|%d|%d, lsa=%lld|%d", it->m_class_name.c_str (), OID_AS_ARGS (&it->m_class_oid),
	      LSA_AS_ARGS (&it->m_last_modified_lsa));
    }
  strbuf ("}");
  return strbuf.release_ptr ();
}

void
tx_transient_class_registry::map (const map_func_type &func) const
{
  bool stop = false;
  for (const auto &it : m_list)
    {
      func (it, stop);
      if (stop)
	{
	  return;
	}
    }
}

bool
tx_transient_class_registry::empty () const
{
  return m_list.empty ();
}

void
tx_transient_class_registry::decache_heap_repr (const LOG_LSA &downto_lsa)
{
  for (auto &it : m_list)
    {
      assert (!it.m_last_modified_lsa.is_null ());
      if (downto_lsa.is_null () || it.m_last_modified_lsa > downto_lsa)
	{
	  (void) heap_classrepr_decache (NULL, &it.m_class_oid);
	}
    }
}

void
tx_transient_class_registry::clear ()
{
  m_list.clear ();
}

//
// Lobs
//

struct lob_savepoint_entry
{
  LOB_LOCATOR_STATE state;
  LOG_LSA savept_lsa;
  lob_savepoint_entry *prev;
  ES_URI locator;
};

struct lob_locator_entry
{
  /* RB_ENTRY defines red-black tree node header for this structure. see base/rb_tree.h for more information. */
  RB_ENTRY (lob_locator_entry) head;
  lob_savepoint_entry *top;
  /* key_hash is used to reduce the number of strcmp. see the comment of lob_locator_cmp for more information */
  int key_hash;
  std::string m_key;
};

static bool lob_locator_key_is_system_generated (const char *key);
static void lob_locator_set_tree_key (lob_locator_entry &entry, const char *locator);
static void lob_locator_free (lob_locator_entry *&entry);
static void tx_lob_postpone_committed_file_delete (cubthread::entry *thread_p, const log_tdes *tdes,
    const char *locator);
static void tx_lob_locator_postpone_committed_deletes (cubthread::entry *thread_p, log_tdes *tdes);
static LOB_LOCATOR_STATE lob_locator_bottom_state (const lob_locator_entry *entry);
static int lob_locator_cmp (const lob_locator_entry *e1, const lob_locator_entry *e2);
/* RB_PROTOTYPE_STATIC declares red-black tree functions. see base/rb_tree.h */
RB_PROTOTYPE_STATIC (lob_rb_root, lob_locator_entry, head, lob_locator_cmp);

int
xtx_add_lob_locator (cubthread::entry *thread_p, const char *locator, LOB_LOCATOR_STATE state)
{
  int tran_index;
  LOG_TDES *tdes = NULL;
  lob_locator_entry *entry = NULL;
  lob_savepoint_entry *savept = NULL;

  if (lob_locator_key (locator) == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, locator);
      return ER_ES_INVALID_PATH;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return ER_LOG_UNKNOWN_TRANINDEX;
    }

  entry = new lob_locator_entry ();
  savept = new lob_savepoint_entry ();

  entry->top = savept;
  lob_locator_set_tree_key (*entry, locator);

  savept->state = state;
  savept->savept_lsa = LSA_LT (&tdes->savept_lsa, &tdes->topop_lsa) ? tdes->topop_lsa : tdes->savept_lsa;
  savept->prev = NULL;
  strlcpy (savept->locator, locator, sizeof (ES_URI));

  /* Insert entry to the red-black tree (see base/rb_tree.h) */
  RB_INSERT (lob_rb_root, &tdes->lob_locator_root, entry);

  return NO_ERROR;
}

/*
 * xtx_has_lob_locator () - tell whether the transaction of THREAD_P holds any LOB locator entry, that is, whether it
 *			    created or deleted a LOB (CBRD-27892: a row flush skips the LOB relocation without one)
 */
bool
xtx_has_lob_locator (cubthread::entry *thread_p)
{
  LOG_TDES *tdes = LOG_FIND_TDES (LOG_FIND_THREAD_TRAN_INDEX (thread_p));

  return tdes != NULL && !RB_EMPTY (&tdes->lob_locator_root);
}

LOB_LOCATOR_STATE
xtx_find_lob_locator (cubthread::entry *thread_p, const char *locator, char *real_locator)
{
  int tran_index;
  LOG_TDES *tdes;

  assert (real_locator != NULL);

  if (lob_locator_key (locator) == NULL)
    {
      /* a locator without a key can never have been added; it comes from user data (e.g. loaddb) */
      strlcpy (real_locator, locator, sizeof (ES_URI));
      return LOB_NOT_FOUND;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);

  if (tdes != NULL)
    {
      lob_locator_entry *entry, find;

      lob_locator_set_tree_key (find, locator);
      /* Find entry from red-black tree (see base/rb_tree.h) */
      entry = RB_FIND (lob_rb_root, &tdes->lob_locator_root, &find);
      if (entry != NULL)
	{
	  std::strcpy (real_locator, entry->top->locator);
	  return entry->top->state;
	}
    }
  else
    {
      // is this acceptable?
    }

  std::strcpy (real_locator, locator);
  return LOB_NOT_FOUND;
}

int
xtx_change_state_of_locator (cubthread::entry *thread_p, const char *locator, const char *new_locator,
			     LOB_LOCATOR_STATE state)
{
  int tran_index;
  LOG_TDES *tdes;
  lob_locator_entry *entry, find;

  if (lob_locator_key (locator) == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, locator);
      return ER_ES_INVALID_PATH;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return ER_LOG_UNKNOWN_TRANINDEX;
    }

  lob_locator_set_tree_key (find, locator);
  entry = RB_FIND (lob_rb_root, &tdes->lob_locator_root, &find);

  if (entry != NULL)
    {
      LOG_LSA last_lsa;

      last_lsa = LSA_GE (&tdes->savept_lsa, &tdes->topop_lsa) ? tdes->savept_lsa : tdes->topop_lsa;

      if (entry->top->state == LOB_TRANSIENT_DELETED)
	{
	  /* A row binds again the locator that this transaction deleted. */
	  assert (state == LOB_PERMANENT_CREATED && new_locator == NULL);
	  if (entry->top->prev == NULL && LSA_GE (&entry->top->savept_lsa, &last_lsa))
	    {
	      /* The deletion is the only state and no savepoint lies between it and the binding, so no rollback can
	       * undo only one of them. Forget the deletion. */
	      RB_REMOVE (lob_rb_root, &tdes->lob_locator_root, entry);
	      lob_locator_free (entry);
	      return NO_ERROR;
	    }
	  /* Otherwise keep the deletion under the new state, so that a rollback that undoes the binding alone
	   * brings the deletion back and the commit deletes the file. */
	}
      else if (state == LOB_PERMANENT_DELETED)
	{
	  if (lob_locator_bottom_state (entry) == LOB_TRANSIENT_DELETED)
	    {
	      /* The file was made out of this transaction, and a row bound it again after the deletion. Delete it
	       * again as such a file, so that the next binding keeps its name, and a rollback restores the row that
	       * refers to the name. */
	      state = LOB_TRANSIENT_DELETED;
	    }
	}

      /* if it is created prior to current savepoint, push the previous state in the savepoint list */
      if (LSA_LT (&entry->top->savept_lsa, &last_lsa))
	{
	  lob_savepoint_entry *savept = new lob_savepoint_entry ();

	  /* copy structure (avoid redundant memory copy) */
	  savept->state = entry->top->state;
	  savept->savept_lsa = entry->top->savept_lsa;
	  std::strcpy (savept->locator, entry->top->locator);
	  savept->prev = entry->top;
	  entry->top = savept;
	}

      /* set the current state */
      if (new_locator != NULL)
	{
	  strlcpy (entry->top->locator, new_locator, sizeof (ES_URI));
	}
      entry->top->state = state;
      entry->top->savept_lsa = last_lsa;
    }

  return NO_ERROR;
}

/*
 * xlog_drop_lob_locator -
 *
 * return: error code
 *
 *   thread_p(in):
 *   locator(in):
 *
 * NOTE:
 */
int
xtx_drop_lob_locator (cubthread::entry *thread_p, const char *locator)
{
  int tran_index;
  LOG_TDES *tdes;
  lob_locator_entry *entry, find;

  if (lob_locator_key (locator) == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, locator);
      return ER_ES_INVALID_PATH;
    }

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return ER_LOG_UNKNOWN_TRANINDEX;
    }

  lob_locator_set_tree_key (find, locator);
  /* Remove entry that matches 'find' entry from the red-black tree. see base/rb_tree.h for more information */
  entry = RB_FIND (lob_rb_root, &tdes->lob_locator_root, &find);
  if (entry != NULL)
    {
      entry = RB_REMOVE (lob_rb_root, &tdes->lob_locator_root, entry);
      if (entry != NULL)
	{
	  lob_locator_free (entry);
	}
    }

  return NO_ERROR;
}

/*
 * lob_locator_key_is_system_generated () - whether the key of a locator has the format of the part that external
 *                                          storage generates for a name
 *
 * return: true if key is "<20 digits>_<4 digits>"
 *
 *   key(in): the key of a locator (lob_locator_key ())
 *
 * NOTE: external storage names a file "<meta>.%020llu_%04d" (es_get_unique_name () of es_posix.c and
 *       es_make_unique_name () of es_owfs.c). Keep this function in step with them.
 */
static bool
lob_locator_key_is_system_generated (const char *key)
{
  constexpr int NUM_DIGITS = 20;
  constexpr int RAND_DIGITS = 4;
  int i;

  for (i = 0; i < NUM_DIGITS; i++)
    {
      if (!char_isdigit (key[i]))
	{
	  return false;
	}
    }
  if (key[i++] != '_')
    {
      return false;
    }
  for (int j = 0; j < RAND_DIGITS; j++, i++)
    {
      if (!char_isdigit (key[i]))
	{
	  return false;
	}
    }

  return key[i] == '\0';
}

/*
 * lob_locator_set_tree_key () - set the key of a locator in the locator tree of a transaction, and its hash
 *
 *   entry(out): the entry to set the key of
 *   locator(in): a locator that has a key (lob_locator_key () is not NULL)
 *
 * NOTE: when the part after the last '.' has the format that external storage generates, that part is the key: it is
 *       unique, and es_rename_file () keeps it when it replaces the meta of the name, so that the entry of a file is
 *       still found by its new locator after the file is renamed.
 *       A locator without that format, such as one loaded by loaddb, may share that part with another
 *       locator: "jpg" of "file:/a/p.jpg" and "file:/b/q.jpg", or "0/blob" of "file:/d1.0/blob" and
 *       "file:/d2.0/blob". Its key is the whole locator, so that the two locators do not share an entry.
 */
static void
lob_locator_set_tree_key (lob_locator_entry &entry, const char *locator)
{
  const char *key = lob_locator_key (locator);

  assert (key != NULL);

  entry.m_key = lob_locator_key_is_system_generated (key) ? key : locator;
  entry.key_hash = (int) mht_5strhash (entry.m_key.c_str (), INT_MAX);
}

static void
lob_locator_free (lob_locator_entry *&entry)
{
  while (entry->top != NULL)
    {
      lob_savepoint_entry *savept;

      savept = entry->top;
      entry->top = savept->prev;
      delete savept;
    }

  delete entry;
  entry = NULL;
}

/*
 * tx_lob_postpone_committed_file_delete () - postpone, at commit, the delete of a file that an earlier transaction
 *                                           committed
 *
 *   thread_p(in):
 *   tdes(in): the transaction
 *   locator(in): the file
 *
 * Rows of other transactions point to the file until this commit is on disk, and old snapshots see those rows, so
 * the file is deleted after both, by vacuum (SA_MODE: after the commit is on disk).
 */
static void
tx_lob_postpone_committed_file_delete (cubthread::entry *thread_p, const log_tdes *tdes, const char *locator)
{
  /* log_append_postpone runs the postpone of a transaction that is not active at once, before the commit record, and
   * logs a redo that has no page. So do not call it then. No such transaction is known to come here with a file to
   * delete: a participant of a two-phase commit logged its postpones before it prepared (tx_lob_locator_prepare), and
   * the coordinator (dblink) commits locally while still active. */
  if (!LOG_ISTRAN_ACTIVE (tdes) || vacuum_log_es_delete_postpone (thread_p, locator) != NO_ERROR)
    {
      /* Keep the file: a leak, never a row pointing to a deleted file. Leave a trace of it in the error log
       * (a warning is not logged unless error_log_warning is set). */
      er_clear ();
      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "LOB file kept (cannot log its delete)",
	      locator);
      er_clear ();
    }
}

/*
 * tx_lob_locator_postpone_committed_deletes () - postpone the delete of every file that this transaction deleted and
 *                                                an earlier transaction committed, and forget its entry
 *
 *   thread_p(in):
 *   tdes(in): the transaction
 *
 * The one place of the commit rule of LOB_TRANSIENT_DELETED, for a commit and for the prepare of a participant.
 */
static void
tx_lob_locator_postpone_committed_deletes (cubthread::entry *thread_p, log_tdes *tdes)
{
  lob_locator_entry *entry, *next;

  for (entry = RB_MIN (lob_rb_root, &tdes->lob_locator_root); entry != NULL; entry = next)
    {
      next = RB_NEXT (lob_rb_root, &tdes->lob_locator_root, entry);

      if (entry->top->state == LOB_TRANSIENT_DELETED)
	{
	  tx_lob_postpone_committed_file_delete (thread_p, tdes, entry->top->locator);
	  RB_REMOVE (lob_rb_root, &tdes->lob_locator_root, entry);
	  lob_locator_free (entry);
	}
    }
}

/*
 * tx_lob_locator_prepare () - log, before a participant of a two-phase commit prepares, the delete of the files that
 *                             it deleted and an earlier transaction committed
 *
 *   thread_p(in):
 *   tdes(in): the transaction, still active
 *
 * A prepared transaction is not active, so a postpone it logs at commit runs at once, before its commit record; a
 * crash then leaves the in-doubt transaction, whose old row versions point to the file, while vacuum may have deleted
 * the file. Logged before the prepare record, the postpone runs after the commit record with postpone, like the
 * postpone of a local transaction. An abort after the prepare discards it and keeps the file.
 */
void
tx_lob_locator_prepare (cubthread::entry *thread_p, log_tdes *tdes)
{
  if (tdes == NULL)
    {
      return;
    }

  assert (LOG_ISTRAN_ACTIVE (tdes));
  tx_lob_locator_postpone_committed_deletes (thread_p, tdes);
}

/*
 * lob_locator_bottom_state () - the state that the transaction gave the locator first
 *
 * return: the state at the bottom of the savepoint list of the entry
 *   entry(in): locator entry
 */
static LOB_LOCATOR_STATE
lob_locator_bottom_state (const lob_locator_entry *entry)
{
  const lob_savepoint_entry *bottom = entry->top;

  while (bottom->prev != NULL)
    {
      bottom = bottom->prev;
    }
  return bottom->state;
}

/*
 * tx_lob_locator_separate_sysop () - make the next system operation start after the last state of the locators
 *
 * return: nothing
 *   thread_p(in): thread entry
 *
 * Note: A locator state keeps the LSA of the last savepoint or system operation as the start of its interval, and a
 *       partial rollback undoes the states at or after the rollback LSA. A system operation starts at the tail LSA
 *       without a log record, so when no record follows the last savepoint (a client DML that flushes its rows
 *       late), the next server statement would start at the LSA that the earlier states keep, and its rollback would
 *       undo them too. Append a dummy record so that the statement starts after them.
 */
void
tx_lob_locator_separate_sysop (cubthread::entry *thread_p)
{
  LOG_TDES *tdes;
  const LOG_LSA *last_lsa;

  tdes = LOG_FIND_CURRENT_TDES (thread_p);
  if (tdes == NULL || RB_EMPTY (&tdes->lob_locator_root))
    {
      return;
    }

  last_lsa = LSA_GE (&tdes->savept_lsa, &tdes->topop_lsa) ? &tdes->savept_lsa : &tdes->topop_lsa;
  if (LSA_EQ (&tdes->tail_lsa, last_lsa))
    {
      log_append_empty_record (thread_p, LOG_DUMMY_GENERIC, NULL);
    }
}

void
tx_lob_locator_clear (cubthread::entry *thread_p, log_tdes *tdes, bool at_commit, LOG_LSA *savept_lsa)
{
  lob_locator_entry *entry, *next;
  bool need_to_delete;
  bool need_to_forget;

  if (tdes == NULL)
    {
      return;
    }

  if (at_commit)
    {
      tx_lob_locator_postpone_committed_deletes (thread_p, tdes);
    }

  for (entry = RB_MIN (lob_rb_root, &tdes->lob_locator_root); entry != NULL; entry = next)
    {
      /* setup next link before destroy */
      next = RB_NEXT (lob_rb_root, &tdes->lob_locator_root, entry);

      need_to_delete = false;
      need_to_forget = false;

      if (at_commit)
	{
	  if (entry->top->state != LOB_PERMANENT_CREATED)
	    {
	      need_to_delete = true;
	    }
	}
      else			/* rollback */
	{
	  bool pop_states = (savept_lsa != NULL);

	  if (savept_lsa == NULL)
	    {
	      /* The bottom state is a deletion of a locator made out of this transaction (s4), and a row bound it
	       * again. The rollback restores the deleted row and undoes the binding, so pop the states back to the
	       * deletion and keep the file; the bound state on the top would delete it below. */
	      pop_states = (lob_locator_bottom_state (entry) == LOB_TRANSIENT_DELETED);
	    }

	  /* at partial rollback, pop the previous states in the savepoint list util it meets the rollback savepoint */
	  if (pop_states)
	    {
	      lob_savepoint_entry *savept, *tmp;

	      assert (entry->top != NULL);
	      savept = entry->top->prev;

	      while (savept != NULL)
		{
		  if (savept_lsa != NULL && LSA_LT (&entry->top->savept_lsa, savept_lsa))
		    {
		      break;
		    }

		  /* Rollback file renaming. The restored row refers to the previous locator, so move the file back to
		   * exactly that locator. A name made again from the previous one would differ from it. */
		  if (strcmp (entry->top->locator, savept->locator) != 0
		      && es_move_file (entry->top->locator, savept->locator) != NO_ERROR)
		    {
		      /* The rollback cannot stop here, and es_move_file () has set the error. Keep the name that the
		       * file still has, so that this transaction can still delete the file. The tree is freed at the end
		       * of the transaction, so a later transaction does not find the file by the locator of the row. */
		      std::strcpy (savept->locator, entry->top->locator);
		    }
		  tmp = entry->top;
		  entry->top = savept;
		  savept = savept->prev;
		  delete tmp;
		}
	    }

	  if (savept_lsa == NULL || LSA_GE (&entry->top->savept_lsa, savept_lsa))
	    {
	      if (entry->top->state != LOB_TRANSIENT_DELETED)
		{
		  /* delete the locator to be created */
		  need_to_delete = true;
		}
	      else if (savept_lsa != NULL)
		{
		  /* The row that refers to this locator was deleted after the savepoint, and the rollback restored the
		   * row. Forget the deletion, so that the commit does not delete the file of the restored row.
		   * The loop above pops every state made after the savepoint while a previous state is left, so this
		   * is the bottom state that xtx_add_lob_locator () made. */
		  assert (entry->top->prev == NULL);
		  need_to_forget = true;
		}
	    }
	}

      if (need_to_delete)
	{
	  /* at commit, LOB_TRANSIENT_DELETED entries are gone (tx_lob_locator_postpone_committed_deletes) */
	  assert (!at_commit || entry->top->state != LOB_TRANSIENT_DELETED);
#if defined (SERVER_MODE)
	  if (at_commit && entry->top->state == LOB_PERMANENT_DELETED)
	    {
	      vacuum_notify_es_deleted (thread_p, entry->top->locator);
	    }
	  else
#endif /* SERVER_MODE */
	    {
	      /* No committed row points to the file: it is created and rolled back, or at commit a transient file,
	       * or (SA_MODE) a file that this transaction created and deleted. Delete it directly without notifying
	       * vacuum. */
	      (void) es_delete_file (entry->top->locator);
	    }
	}

      /* remove from the locator tree */
      if (need_to_delete || need_to_forget)
	{
	  RB_REMOVE (lob_rb_root, &tdes->lob_locator_root, entry);
	  lob_locator_free (entry);
	}
    }

  /* at the end of transaction, free the locator list */
  if (savept_lsa == NULL)
    {
      for (entry = RB_MIN (lob_rb_root, &tdes->lob_locator_root); entry != NULL; entry = next)
	{
	  next = RB_NEXT (lob_rb_root, &tdes->lob_locator_root, entry);
	  RB_REMOVE (lob_rb_root, &tdes->lob_locator_root, entry);
	  lob_locator_free (entry);
	}
      assert (RB_EMPTY (&tdes->lob_locator_root));
    }
}

static int
lob_locator_cmp (const lob_locator_entry *e1, const lob_locator_entry *e2)
{
  if (e1->key_hash != e2->key_hash)
    {
      return e1->key_hash - e2->key_hash;
    }
  else
    {
      return e1->m_key.compare (e2->m_key);
    }
}

/*
 * Below macro generates lob rb tree functions (see base/rb_tree.h)
 * Note: semi-colon is intentionally added to be more beautiful
 */
RB_GENERATE_STATIC (lob_rb_root, lob_locator_entry, head, lob_locator_cmp);

void
lob_rb_root::init ()
{
  RB_INIT (this);
}
