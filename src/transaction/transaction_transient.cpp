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

#include "es.h"
#include "heap_file.h"
#include "lob_locator.hpp"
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

static void lob_locator_free (lob_locator_entry *&entry);
static void lob_locator_set_state (log_tdes *tdes, lob_locator_entry *entry, const char *new_locator,
				   LOB_LOCATOR_STATE state);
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

  assert (lob_locator_is_valid (locator));

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return ER_LOG_UNKNOWN_TRANINDEX;
    }

  {
    lob_locator_entry find;

    find.m_key = lob_locator_key (locator);
    find.key_hash = (int) mht_5strhash (find.m_key.c_str (), INT_MAX);
    entry = RB_FIND (lob_rb_root, &tdes->lob_locator_root, &find);
  }
  if (entry != NULL)
    {
      /* Only an entry kept in LOB_NOT_FOUND state (see xtx_drop_lob_locator) can exist for a locator the client found
       * as not found. Never insert a duplicate key. */
      if (entry->top->state != LOB_NOT_FOUND)
	{
	  assert (false);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  return ER_GENERIC_ERROR;
	}
      if (strcmp (entry->top->locator, locator) != 0)
	{
	  /* the key identifies the file, so the paths are expected to be the same; keep tracking the stored one */
	  assert (false);
	  er_log_debug (ARG_FILE_LINE, "xtx_add_lob_locator: %s differs from the tracked %s\n", locator,
			entry->top->locator);
	}
      lob_locator_set_state (tdes, entry, NULL, state);
      return NO_ERROR;
    }

  entry = new lob_locator_entry ();
  savept = new lob_savepoint_entry ();

  entry->top = savept;
  entry->m_key = lob_locator_key (locator);
  entry->key_hash = (int) mht_5strhash (entry->m_key.c_str (), INT_MAX);

  savept->state = state;
  savept->savept_lsa = LSA_LT (&tdes->savept_lsa, &tdes->topop_lsa) ? tdes->topop_lsa : tdes->savept_lsa;
  savept->prev = NULL;
  strlcpy (savept->locator, locator, sizeof (ES_URI));

  /* Insert entry to the red-black tree (see base/rb_tree.h) */
  RB_INSERT (lob_rb_root, &tdes->lob_locator_root, entry);

  return NO_ERROR;
}

LOB_LOCATOR_STATE
xtx_find_lob_locator (cubthread::entry *thread_p, const char *locator, char *real_locator)
{
  int tran_index;
  LOG_TDES *tdes;

  assert (lob_locator_is_valid (locator));
  assert (real_locator != NULL);

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);

  if (tdes != NULL)
    {
      lob_locator_entry *entry, find;

      find.m_key = lob_locator_key (locator);
      find.key_hash = (int) mht_5strhash (find.m_key.c_str (), INT_MAX);
      /* Find entry from red-black tree (see base/rb_tree.h) */
      entry = RB_FIND (lob_rb_root, &tdes->lob_locator_root, &find);
      if (entry != NULL && entry->top->state != LOB_NOT_FOUND)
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

  assert (lob_locator_is_valid (locator));

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return ER_LOG_UNKNOWN_TRANINDEX;
    }

  find.m_key = lob_locator_key (locator);
  find.key_hash = (int) mht_5strhash (find.m_key.c_str (), INT_MAX);
  entry = RB_FIND (lob_rb_root, &tdes->lob_locator_root, &find);

  if (entry != NULL)
    {
      lob_locator_set_state (tdes, entry, new_locator, state);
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

  assert (lob_locator_is_valid (locator));

  tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_p);
  tdes = LOG_FIND_TDES (tran_index);
  if (tdes == NULL)
    {
      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_LOG_UNKNOWN_TRANINDEX, 1, tran_index);
      return ER_LOG_UNKNOWN_TRANINDEX;
    }

  find.m_key = lob_locator_key (locator);
  find.key_hash = (int) mht_5strhash (find.m_key.c_str (), INT_MAX);
  /* Remove entry that matches 'find' entry from the red-black tree. see base/rb_tree.h for more information */
  entry = RB_FIND (lob_rb_root, &tdes->lob_locator_root, &find);
  if (entry != NULL && entry->top->state == LOB_TRANSIENT_DELETED)
    {
      /* The file of a deleted out-of-transaction locator is bound to a row again (elo_copy reuses it). Keep the entry
       * as LOB_NOT_FOUND instead of removing it: a partial rollback to a savepoint taken before this point must
       * restore the deletion, which a removed entry cannot. */
      lob_locator_set_state (tdes, entry, NULL, LOB_NOT_FOUND);
    }
  else if (entry != NULL)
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
 * lob_locator_set_state () - set the state (and the locator) of an entry; if the current state was set before the
 *                            current savepoint, push it in the savepoint list first so that a partial rollback can
 *                            restore it.
 */
static void
lob_locator_set_state (log_tdes *tdes, lob_locator_entry *entry, const char *new_locator, LOB_LOCATOR_STATE state)
{
  LOG_LSA last_lsa;

  last_lsa = LSA_GE (&tdes->savept_lsa, &tdes->topop_lsa) ? tdes->savept_lsa : tdes->topop_lsa;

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

void
tx_lob_locator_clear (cubthread::entry *thread_p, log_tdes *tdes, bool at_commit, LOG_LSA *savept_lsa)
{
  lob_locator_entry *entry, *next;
  bool need_to_delete;

  if (tdes == NULL)
    {
      return;
    }

  for (entry = RB_MIN (lob_rb_root, &tdes->lob_locator_root); entry != NULL; entry = next)
    {
      /* setup next link before destroy */
      next = RB_NEXT (lob_rb_root, &tdes->lob_locator_root, entry);

      need_to_delete = false;

      if (at_commit)
	{
	  /* LOB_NOT_FOUND: a deleted out-of-transaction file is referenced by a row again, so it must not be deleted
	   * (see xtx_drop_lob_locator) */
	  if (entry->top->state != LOB_PERMANENT_CREATED && entry->top->state != LOB_NOT_FOUND)
	    {
	      need_to_delete = true;
	    }
	}
      else			/* rollback */
	{
	  /* at partial rollback, pop the previous states in the savepoint list util it meets the rollback savepoint */
	  if (savept_lsa != NULL)
	    {
	      lob_savepoint_entry *savept, *tmp;

	      assert (entry->top != NULL);
	      savept = entry->top->prev;

	      while (savept != NULL)
		{
		  if (LSA_LT (&entry->top->savept_lsa, savept_lsa))
		    {
		      break;
		    }

		  /* rollback file renaming: the restored record references the savepoint locator verbatim, so the
		   * file is moved back to exactly that path (directory included) */
		  if (strcmp (entry->top->locator, savept->locator) != 0)
		    {
		      int error;

		      assert (lob_locator_is_valid (savept->locator));

		      /* keep the error that caused the rollback for the client */
		      er_stack_push ();
		      error = es_restore_file (entry->top->locator, savept->locator);
		      er_stack_pop ();
		      if (error != NO_ERROR)
			{
			  er_log_debug (ARG_FILE_LINE, "tx_lob_locator_clear: failed to restore %s to %s\n",
					entry->top->locator, savept->locator);
			  /* keep tracking the file where it actually is, so that the later delete/commit logic acts on
			   * an existing file */
			  strlcpy (savept->locator, entry->top->locator, sizeof (ES_URI));
			}
		    }
		  tmp = entry->top;
		  entry->top = savept;
		  savept = savept->prev;
		  delete tmp;
		}
	    }

	  /* An entry added after the savepoint in LOB_TRANSIENT_DELETED state only recorded the deletion of a file
	   * that existed before it (e.g. a committed file, or a file whose key the tree did not know), and an entry
	   * in LOB_NOT_FOUND state only recorded that such a file was bound to a row again. Both are rolled back, so
	   * drop the entry without deleting the file; otherwise the commit would delete a file that the restored
	   * record references. */
	  if (savept_lsa != NULL && LSA_GE (&entry->top->savept_lsa, savept_lsa)
	      && (entry->top->state == LOB_TRANSIENT_DELETED || entry->top->state == LOB_NOT_FOUND))
	    {
	      RB_REMOVE (lob_rb_root, &tdes->lob_locator_root, entry);
	      lob_locator_free (entry);
	      continue;
	    }

	  /* delete the locator to be created */
	  if ((savept_lsa == NULL || LSA_GE (&entry->top->savept_lsa, savept_lsa))
	      && entry->top->state != LOB_TRANSIENT_DELETED && entry->top->state != LOB_NOT_FOUND)
	    {
	      need_to_delete = true;
	    }
	}

      /* remove from the locator tree */
      if (need_to_delete)
	{
#if defined (SERVER_MODE)
	  if (at_commit && entry->top->state == LOB_PERMANENT_DELETED)
	    {
	      vacuum_notify_es_deleted (thread_p, entry->top->locator);
	    }
	  else
	    {
	      /* The file is created and rolled-back and it is not visible to anyone. Delete it directly without
	       * notifying vacuum. */
	      (void) es_delete_file (entry->top->locator);
	    }
#else /* !SERVER_MODE */
	  /* SA_MODE */
	  (void) es_delete_file (entry->top->locator);
#endif /* !SERVER_MODE */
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
