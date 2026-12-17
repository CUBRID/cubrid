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
 * writeset_order.hpp - transaction ordering with writeset history
 */

#ifndef _WRITESET_ORDER_HPP_
#define _WRITESET_ORDER_HPP_

#ident "$Id$"

#include "log_lsa.hpp"

#include <cstddef>

typedef struct log_tdes LOG_TDES;

/* A value snapshot, never a pointer into history: keys are probed before the log mutex, then the candidate is
 * resolved against the current ordering boundaries while that mutex fixes the commit order. */
struct wset_dependency_candidate
{
  LOG_LSA lsa;
  bool from_ref;
  /* CBRD-28762: the latest WRITE-slot candidate (a single earlier unit, since writers of one key are serialized
   * by its lock and wset_history_publish_entries raises the floor when a slot is shared) and the latest of every
   * other candidate and the history floor. When write_lsa is above gap_lsa, the slave needs only that unit and
   * the units up to gap_lsa. has_gap is false for a candidate not made by wset_order_probe_keys. */
  bool has_gap;
  LOG_LSA write_lsa;
  LOG_LSA gap_lsa;
};

extern void wset_order_probe_keys (LOG_TDES *tdes, size_t begin, wset_dependency_candidate *candidate);
extern void wset_order_resolve_dependency (LOG_TDES *tdes, const wset_dependency_candidate *candidate,
    LOG_LSA *dependency_lsa);
/* Convenience entry for callers without the log mutex; production commits use the two phases above. */
extern void wset_order_find_dependency (LOG_TDES *tdes, LOG_LSA *dependency_lsa);
extern void wset_order_record_commit (LOG_TDES *tdes, const LOG_LSA *commit_lsa);
extern void wset_order_publish_commit_keys (LOG_TDES *tdes, const LOG_LSA *commit_lsa);
extern void wset_order_find_sysop_dependency (LOG_TDES *tdes, LOG_LSA *dependency_lsa);
extern void wset_order_advance_barrier (const LOG_LSA *lsa, const char *reason);
extern void wset_order_find_sysop_key_dependency (LOG_TDES *tdes, size_t begin, LOG_LSA *dependency_lsa);
extern void wset_order_record_sysop (const LOG_LSA *sysop_lsa);
extern void wset_order_publish_sysop_keys (LOG_TDES *tdes, size_t begin, const LOG_LSA *sysop_lsa);

#endif /* _WRITESET_ORDER_HPP_ */
