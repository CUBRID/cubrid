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
 * writeset_history_map.cpp - concurrent key history map for writeset dependencies
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>

#include "writeset_history_map.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

void
wset_history_map::init ()
{
  if (!m_map.has_value ())
    {
      m_map.emplace (map_type::allocator_type (shmem_heap_id_unlimited (SHMEM_ID_WRITESET)));
    }
}

void
wset_history_map::destroy ()
{
  m_map.reset ();
}

/*
 * probe - read the history of one key and choose the commit it must wait for
 *
 *   return: false if the key has no history
 *   hash(in): key hash
 *   kind(in): WRITE or REF
 *   slots(out): both slots of the key, for the trace
 *   candidate(out): the commit to wait for
 *   candidate_is_ref(out): true if the candidate came from ref_lsa
 *
 * Note: A REF waits for write_lsa, the last transaction that changed the referenced key. A WRITE waits for the
 *       later of write_lsa and ref_lsa, because a later transaction may have referenced the key's previous state.
 */
bool
wset_history_map::probe (LOG_WSET_HASH hash, LOG_WSET_KIND kind, LOG_WSET_SLOTS &slots, LOG_LSA &candidate,
			 bool &candidate_is_ref) const
{
  if (!m_map.has_value ())
    {
      return false;
    }

  map_type::const_accessor acc;

  if (!m_map->find (acc, hash))
    {
      return false;
    }

  LSA_COPY (&slots.write_lsa, &acc->second.write_lsa);
  LSA_COPY (&slots.ref_lsa, &acc->second.ref_lsa);

  assert (kind == LOG_WSET_KIND_WRITE || kind == LOG_WSET_KIND_REF);
  candidate_is_ref = (kind == LOG_WSET_KIND_WRITE && LSA_GT (&slots.ref_lsa, &slots.write_lsa));
  LSA_COPY (&candidate, candidate_is_ref ? &slots.ref_lsa : &slots.write_lsa);

  return true;
}

void
wset_history_map::publish (LOG_WSET_HASH hash, LOG_WSET_KIND kind, const LOG_LSA &commit_lsa,
			   void (*covered) (const LOG_LSA &prev_write, void *arg), void *arg)
{
  assert (m_map.has_value ());
  map_type::accessor acc;

  if (m_map->insert (acc, hash))
    {
      LSA_SET_NULL (&acc->second.write_lsa);
      LSA_SET_NULL (&acc->second.ref_lsa);
    }

  if (kind == LOG_WSET_KIND_WRITE)
    {
      if (covered != NULL)
	{
	  covered (acc->second.write_lsa, arg);
	}
      if (LSA_GT (&commit_lsa, &acc->second.write_lsa))
	{
	  LSA_COPY (&acc->second.write_lsa, &commit_lsa);
	}
      return;
    }

  if (kind == LOG_WSET_KIND_REF)
    {
      if (LSA_GT (&commit_lsa, &acc->second.ref_lsa))
	{
	  LSA_COPY (&acc->second.ref_lsa, &commit_lsa);
	}
      return;
    }

  assert (false);
}

std::size_t
wset_history_map::size () const
{
  return m_map.has_value () ? m_map->size () : 0;
}

void
wset_history_map::clear ()
{
  if (m_map.has_value ())
    {
      m_map->clear ();
    }
}

/* Exchange storage under the caller's exclusive history lock; release old entries after unlocking. */
void
wset_history_map::swap (wset_history_map &other)
{
  init ();
  other.init ();
  m_map->swap (*other.m_map);
}
