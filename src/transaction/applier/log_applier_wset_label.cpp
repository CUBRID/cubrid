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
 * log_applier_wset_label.cpp - implementation of the pending writeset label
 */

#include "config.h"

#include "log_applier_wset_label.hpp"

#include <assert.h>

#include "log_applier_run.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined (SERVER_MODE)
static bool la_Wset_label_stored = false;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static int la_Wset_label_tranid = 0;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static LOG_LSA la_Wset_label_dependency_lsa = LSA_INITIALIZER;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static LOG_LSA la_Wset_label_gap_lsa = LSA_INITIALIZER;
#endif /* !SERVER_MODE */
#if !defined (SERVER_MODE)
static bool la_Wset_label_exact = false;
#endif /* !SERVER_MODE */

#if defined (SERVER_MODE)
/* the module's part of the run of the applier the calling thread works for (log_applier_run.hpp) */
// *INDENT-OFF*
struct la_wset_label_run_part
{
  bool la_Wset_label_stored = false;
  int la_Wset_label_tranid = 0;
  LOG_LSA la_Wset_label_dependency_lsa = LSA_INITIALIZER;
  LOG_LSA la_Wset_label_gap_lsa = LSA_INITIALIZER;
  bool la_Wset_label_exact = false;
};
// *INDENT-ON*
static la_run_module_part<la_wset_label_run_part> la_wset_label_run_part_registrar (LA_RUN_WSET_LABEL);
#define LA_THIS_PART LA_RUN_PART (la_wset_label_run_part, LA_RUN_WSET_LABEL)
#define la_Wset_label_stored (LA_THIS_PART.la_Wset_label_stored)
#define la_Wset_label_tranid (LA_THIS_PART.la_Wset_label_tranid)
#define la_Wset_label_dependency_lsa (LA_THIS_PART.la_Wset_label_dependency_lsa)
#define la_Wset_label_gap_lsa (LA_THIS_PART.la_Wset_label_gap_lsa)
#define la_Wset_label_exact (LA_THIS_PART.la_Wset_label_exact)
#endif /* SERVER_MODE */

/*
 * la_wset_label_store - retain a writeset label until its transaction boundary is read
 *
 * return: none
 *
 *   tranid(in): transaction identified by the label
 *   dependency_lsa(in): dependency carried by the label
 */
void
la_wset_label_store (int tranid, const LOG_LSA *dependency_lsa, const LOG_LSA *gap_lsa)
{
  assert (dependency_lsa != NULL);

  la_Wset_label_stored = true;
  la_Wset_label_tranid = tranid;
  LSA_COPY (&la_Wset_label_dependency_lsa, dependency_lsa);
  la_Wset_label_exact = (gap_lsa != NULL && !LSA_ISNULL (dependency_lsa) && !LSA_EQ (gap_lsa, dependency_lsa)
			 && (LSA_ISNULL (gap_lsa) || LSA_LT (gap_lsa, dependency_lsa)));
  if (la_Wset_label_exact)
    {
      LSA_COPY (&la_Wset_label_gap_lsa, gap_lsa);
    }
  else
    {
      LSA_COPY (&la_Wset_label_gap_lsa, dependency_lsa);
    }
}

/*
 * la_wset_label_matches - check whether the pending label belongs to a transaction
 *
 * return: true if the pending label belongs to tranid
 */
bool
la_wset_label_matches (int tranid)
{
  return la_Wset_label_stored && la_Wset_label_tranid == tranid;
}

/*
 * la_wset_label_take - consume the pending label of a transaction
 *
 * return: true if a matching label was consumed
 *
 *   tranid(in): transaction boundary consuming the label
 *   dependency_lsa(out): dependency carried by the label; may be NULL when only consumption is needed
 *
 * Note: a transaction mismatch leaves the label pending for its own boundary.
 */
bool
la_wset_label_take (int tranid, LOG_LSA *dependency_lsa, LOG_LSA *gap_lsa, bool *exact)
{
  if (dependency_lsa != NULL)
    {
      LSA_SET_NULL (dependency_lsa);
    }
  if (gap_lsa != NULL)
    {
      LSA_SET_NULL (gap_lsa);
    }
  if (exact != NULL)
    {
      *exact = false;
    }

  if (!la_wset_label_matches (tranid))
    {
      return false;
    }

  if (dependency_lsa != NULL)
    {
      LSA_COPY (dependency_lsa, &la_Wset_label_dependency_lsa);
    }
  if (gap_lsa != NULL)
    {
      LSA_COPY (gap_lsa, &la_Wset_label_gap_lsa);
    }
  if (exact != NULL)
    {
      *exact = la_Wset_label_exact;
    }

  la_Wset_label_stored = false;
  LSA_SET_NULL (&la_Wset_label_dependency_lsa);
  LSA_SET_NULL (&la_Wset_label_gap_lsa);
  la_Wset_label_exact = false;

  return true;
}

/*
 * la_wset_label_reset - drop a pending label
 *
 * return: none
 *
 * Note: applylogdb can start applying again in the same process after an error (util_cs connects again);
 *       a label the previous run read but did not consume must not reach a boundary of the new run.
 */
void
la_wset_label_reset (void)
{
  la_Wset_label_stored = false;
  la_Wset_label_tranid = 0;
  LSA_SET_NULL (&la_Wset_label_dependency_lsa);
  LSA_SET_NULL (&la_Wset_label_gap_lsa);
  la_Wset_label_exact = false;
}

/*
 * la_wset_label_sysop_end_keeps_items - tell whether a SYSOP_END leaves the transaction's buffered items in place
 *
 * return: true to leave them for a later boundary, false to make them a fragment of this SYSOP_END
 *
 *   labeled(in): a label came right before this SYSOP_END
 *   logical_run_postpone(in): the SYSOP_END ends a logical run postpone (LOG_SYSOP_END_LOGICAL_RUN_POSTPONE)
 *   sysop_postpone(in): that run postpone belongs to the postpone of an outer system operation
 *
 * Note: an independent system operation that committed with postpone runs its postpone first and only then writes
 *       its label and its own SYSOP_END (log_sysop_commit_internal: log_sysop_do_postpone, then repl_finish_sysop).
 *       The unlabeled run postpone operations inside it end before that, so the items the outer operation wrote
 *       before its postpone are taken by its labeled end and ordered by its keys, instead of being split off by the
 *       first run postpone end and applied in commit order.
 */
bool
la_wset_label_sysop_end_keeps_items (bool labeled, bool logical_run_postpone, bool sysop_postpone)
{
  return !labeled && logical_run_postpone && sysop_postpone;
}
