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
 * db_stmt_cache.hpp - compilations of closed statements, kept for a later prepare of the same text
 */

#ifndef _DB_STMT_CACHE_HPP_
#define _DB_STMT_CACHE_HPP_

#include "dbtype_def.h"

#include <string>
#include <thread>
#include <vector>

namespace stmt_cache
{
  /* What a kept compilation is checked against when a later transaction takes it: the user it was compiled for, that
   * user's privileges on the classes it locked, and those classes' CHN. The check locks each class (SCH_S) for the rest
   * of the transaction, so another client's DDL on them waits as it would for a new compilation; within the
   * transaction that checked it last, the locks it holds already do. */
  struct privilege_record;

  /* the record goes with its session (db_close_session ()): a compilation that replaces it has none */
  bool has_record (const DB_SESSION *session);
  /* whether a store kept the session before (store::keep ()) */
  bool was_kept (const DB_SESSION *session);

  /* one client connection's kept compilations: a store belongs to that connection and the thread that runs it, and is
   * never shared, since its sessions hold the connection's workspace objects */
  class store
  {
    public:
      explicit store (int capacity);
      ~store ();

      store (const store &) = delete;
      store &operator= (const store &) = delete;

      /* attaches the record to a session that may be kept, in the transaction that compiled it: one SELECT or DML
       * statement resting on nothing but the classes it locked, whose key was prepared before among the last
       * RECENT_PREPARES; none to any other. The session must own its text (db_open_buffer_copy ()): a kept session
       * outlives the caller's buffer. */
      void make_record (const char *sql, int variant, DB_SESSION *session);
      /* the caller owns the session from here on; NULL when none is kept or it no longer holds. *error is an error
       * that ended the transaction, cancelled the request or timed out a lock while the kept one was checked, for the
       * caller to report as that of a new compilation. */
      DB_SESSION *take (const char *sql, int variant, int *error);
      /* the store owns a session with a record from here on. It replaces the entry of its key, or else the least
       * recently kept entry unless that was kept within the last 2 * capacity calls. A session that finds no room,
       * whose text cannot be copied (std::bad_alloc), or that was recorded before the store was last emptied (what
       * emptied it may have made it stale), is closed instead. */
      void keep (const char *sql, int variant, DB_SESSION *session);
      void clear ();

    private:
      struct entry		/* keyed by sql, variant (the caller's) and the user of the session's record */
      {
	std::string sql;
	std::size_t sql_hash;
	int variant;
	DB_SESSION *session;	/* NULL in an empty entry, whatever sql holds */
	unsigned long long kept_at;

	bool holds (std::size_t hash, const char *text, int var, MOP user) const;
      };

      void sync ();
      void drop (entry &e);
      void drop_entries ();

      /* a key is recognized when it recurs within the last max (RECENT_PREPARES_MIN, 4 * capacity) prepares: as many
       * repeated keys as the store holds still do among three times as many one-time ones */
      static constexpr std::size_t RECENT_PREPARES_MIN = 256;
      struct recent_prepare
      {
	std::size_t sql_hash;
	int variant;
	MOP user;
	unsigned long long seq;	/* the number of its last prepare; 0 in a slot never used */
      };

      bool seen_recently (const char *sql, int variant);
      void rebuild_recent ();
      std::vector<entry> m_entries;
      std::vector<recent_prepare> m_recent;	/* open addressing, at least twice the window */
      std::size_t m_recent_window;
      std::size_t m_recent_unused;	/* slots never used since the table was built */
      unsigned long long m_prepares;
      unsigned long long m_clock;	/* keep () calls */
      unsigned int m_generation;
      unsigned int m_schema_version;
      unsigned int m_compile_env_version;
      std::thread::id m_owner;	/* the thread that created the store, the only one that uses it */
  };
}

/* for the C sources of the CAS, formatted by GNU indent */
typedef stmt_cache::store STMT_CACHE_STORE;

#endif /* _DB_STMT_CACHE_HPP_ */
