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
 * writeset_history_map.hpp - concurrent key history map for writeset dependencies
 */

#ifndef _WRITESET_HISTORY_MAP_HPP_
#define _WRITESET_HISTORY_MAP_HPP_

#ident "$Id$"

#include "log_lsa.hpp"
#include "memory_private_allocator.hpp"
#include "writeset_types.hpp"

#include "tbb/concurrent_hash_map.h"

#include <cstddef>
#include <optional>

/* Per-key history entry, split into WRITE and REF commit slots. */
typedef struct wset_slots LOG_WSET_SLOTS;
struct wset_slots
{
  LOG_LSA write_lsa;
  LOG_LSA ref_lsa;
};

/* Per-key history of the latest WRITE and REF positions (COMMIT or independent SYSOP_END).
 * The TBB map locks one key at a time, so
 * probe and publish of different keys run in parallel; clear is not safe against them, so the caller holds
 * history_lock of LOG_WSET_HISTORY, shared for probe and publish and exclusive for swapping out the map. */
class wset_history_map
{
  public:
    void init ();
    void destroy ();
    bool probe (LOG_WSET_HASH hash, LOG_WSET_KIND kind, LOG_WSET_SLOTS &slots, LOG_LSA &candidate,
		bool &candidate_is_ref) const;
    /* covered(in), when not NULL: called with the key held and its WRITE slot before this publish, so that the
     * caller can raise the history floor before another transaction can read the slot (CBRD-28762) */
    void publish (LOG_WSET_HASH hash, LOG_WSET_KIND kind, const LOG_LSA &commit_lsa,
		  void (*covered) (const LOG_LSA &prev_write, void *arg) = NULL, void *arg = NULL);
    std::size_t size () const;
    void clear ();
    void swap (wset_history_map &other);

  private:
    using map_type = tbb::concurrent_hash_map<LOG_WSET_HASH, LOG_WSET_SLOTS, tbb::tbb_hash_compare<LOG_WSET_HASH>,
	  cubmem::heap_allocator<std::pair<const LOG_WSET_HASH, LOG_WSET_SLOTS>>>;
    /* Constructed lazily in init () so static wset_History never reads shmem_heap_id_unlimited before boot. */
    std::optional<map_type> m_map;
};

#endif /* _WRITESET_HISTORY_MAP_HPP_ */
