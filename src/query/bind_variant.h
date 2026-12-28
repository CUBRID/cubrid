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
 * bind_variant.h - plan variants of one cached query, chosen by bind-value fingerprint
 *
 * A query whose estimates move with its bind values can keep more than one plan. Every plan
 * (variant) is an ordinary XASL cache entry of its own; what ties them to the query is a small
 * directory kept on the query's base cache entry on the server, shared by every client:
 *
 *   - the fingerprint each variant was planned under: the rows every histogram-priced
 *     host-variable predicate was expected to scan, in tree order;
 *   - how many plans the query has and how many compiles produced them.
 *
 * An execution with new values runs the variant whose fingerprint is within the band of its
 * own. A client looks in the directory it last received first and asks the server only when
 * nothing there suits; the server then answers with a variant another client added since, or
 * reserves a new one to compile. A compile that produces a plan some variant already has does
 * not add a variant; its fingerprint becomes another way to reach that variant.
 *
 * The query learns until it has plan_cache_bind_variants distinct plans (the value of the client
 * that first asked, for every client) or BIND_VARIANT_MAX_COMPILES compiles, whichever comes
 * first. Then the directory is final: with one plan the values are not looked at again, with
 * more an execution runs the variant nearest to its values and never compiles. A client that
 * has checked BIND_VARIANT_SETTLE_CHECKS sets of new values while the query still has one plan
 * stops checking too: values arriving after that run that plan. A compile that
 * fails is given back by its client; one whose client never comes back is given up after
 * BIND_VARIANT_RESERVE_TIMEOUT.
 *
 * The directory never replaces a variant, so a plan another client is running never changes
 * under it. A variant's cache entry can still be evicted on its own: the next client that needs
 * it compiles it again under its own values, and the directory keeps the fingerprint and plan
 * signature the variant was first registered with. A compile that turned out to be the same
 * plan as another variant leaves its entry unreferenced under its own key; nothing reaches it
 * again and it goes with ordinary eviction.
 *
 * Everything is dropped with the base entry (DDL, eviction, cache drop, restart), and the next
 * execution starts over. Dropping the base entry or any variant by its sha1 (cubrid plandump -s)
 * drops the whole query: the base entry and the variant entries of every generation. So does the
 * recompile threshold (xcache_check_recompilation_threshold), whichever entry it is reached on:
 * new statistics show a class of the query grown or shrunk so much that the plans, and which
 * values need which, are to be learned again.
 *
 * A base entry recompiled for another reason (a replan) is not dropped: the new entry keeps the
 * old one's creation time and takes the directory over, so the variant numbers clients hold keep
 * naming the same plans. Variant entries carry the base entry's creation time in their key, so a
 * new generation never reuses an old generation's plans.
 *
 * The reply to a prepare that finds the base entry carries the directory, with the XASL_ID each
 * variant was last cached under. A client that compiled the statement anew -- on a new connection,
 * or because it left the statement cache -- then chooses its variant without asking for the
 * directory and without preparing the variant (CBRD-29453).
 *
 * A client learns that its generation is gone when it looks for an entry of it: the execution
 * fails to find the XASL_ID, or the variant it moves to is not in the cache. It then attaches to
 * the query's current base entry and chooses again (db_bind_variant_restart); if only that
 * variant was evicted, it comes back to the same generation.
 *
 * Statistics updated below the threshold do not start a new generation: a client keeps pricing
 * with the histogram it fetched when it prepared the statement, so for a while clients prepared
 * before and after the update can fingerprint the same values differently -- the cost is extra
 * compiles while learning (bounded as above) and, once learning is done, possibly another of the
 * query's plans for the same values.
 */

#ifndef _BIND_VARIANT_H_
#define _BIND_VARIANT_H_

#ident "$Id$"

#include <float.h>

#include "cache_time.h"
#include "sha1.h"
#include "storage_common.h"

/* predicates fingerprinted per statement, in tree order; a statement with more keeps the first
 * ones: the order is the same on every execution, so the comparison stays consistent */
#define BIND_WATCH_MAX_TERMS 32

/* the most compiles a query learns from, however many plans it is allowed: a compile that keeps
 * producing a plan the query already has (a range bound drifting outside every band) would
 * otherwise never stop. Every compile adds one fingerprint, so this also bounds the directory. */
#define BIND_VARIANT_MAX_COMPILES 32

/* a query still learning with a single plan after this many sets of new values (checks) on a
 * client is taken as stable: that client stops looking at the values. One plan has nothing to
 * choose between, and a query whose values keep falling within the band would otherwise be
 * checked on every execution for good -- the compile limit is never reached without compiles. */
#define BIND_VARIANT_SETTLE_CHECKS 32

/* the rows of a predicate whose value the histogram cannot price (a type its keys do not hold):
 * the slot is kept so the predicates after it stay in place, and comparisons skip it */
#define BIND_TERM_UNKNOWN (-1.0)

/* the rows each priced predicate is expected to scan under one set of bind values */
typedef struct bind_fingerprint BIND_FINGERPRINT;
struct bind_fingerprint
{
  int terms;			/* histogram-backed predicates; 0 = none in the statement */
  double rows[BIND_WATCH_MAX_TERMS];
};

/* one way to reach a variant: the fingerprint it was planned under, or one that compiled to
 * the same plan */
typedef struct bind_variant_record BIND_VARIANT_RECORD;
struct bind_variant_record
{
  int variant;
  BIND_FINGERPRINT fp;
};

typedef enum
{
  BIND_VARIANT_OP_CHECK = 1,	/* nothing in the client's directory suits this fingerprint */
  BIND_VARIANT_OP_REGISTER = 2,	/* the reserved variant was compiled to this plan */
  BIND_VARIANT_OP_ABANDON = 3	/* the reserved variant failed to compile: give it back */
} BIND_VARIANT_OP;

/* the key of a variant, written after the hash text of the query: the creation time of the base entry (its
 * generation) and the variant number. The client builds it; the server looks for it to tell a variant entry and
 * to get the hash text of its query (xcache_entry_print_query_sha1). */
#define BIND_VARIANT_KEY_HEAD " /* bind variant "
#define BIND_VARIANT_KEY_TAIL " */"
#define BIND_VARIANT_KEY_FORMAT BIND_VARIANT_KEY_HEAD "%d.%06d #%d" BIND_VARIANT_KEY_TAIL
/* the start of the share key of the query, the only text that may follow the key of a variant */
#define SHARE_KEY_HEAD " [share"

/* seconds after which a reserved variant whose client never registered nor abandoned it is
 * given up (the client died or lost its connection mid-compile) */
#define BIND_VARIANT_RESERVE_TIMEOUT 60

typedef enum
{
  BIND_VARIANT_NOT_FOUND = 0,	/* no base entry of that generation: start over */
  BIND_VARIANT_MATCH,		/* CHECK: run variant `variant` (another client added it) */
  BIND_VARIANT_COMPILE,		/* CHECK: nothing suits; compile into the reserved `variant` */
  BIND_VARIANT_FROZEN,		/* CHECK: the query has learned all it may; choose from the directory */
  BIND_VARIANT_NEW,		/* REGISTER: the plan is new, `variant` is now part of the query */
  BIND_VARIANT_SAME_PLAN	/* REGISTER: an existing variant has that plan; run `variant` */
} BIND_VARIANT_RESULT;

/* a client that found the query done learning while a variant was still being compiled asks
 * again this many times at most before it settles on what it has (the compiling client may
 * have died) */
#define BIND_VARIANT_MAX_POLLS 4

typedef enum
{
  BIND_VARIANT_STATE_WATCH = 0,	/* still learning, or a variant is still being compiled */
  BIND_VARIANT_STATE_DONE,	/* done learning, one plan: the values are not looked at again */
  BIND_VARIANT_STATE_SELECT	/* done learning, several plans: pick the nearest, never compile */
} BIND_VARIANT_STATE;

typedef struct bind_variant_request BIND_VARIANT_REQUEST;
struct bind_variant_request
{
  SHA1Hash sha1;		/* the base entry */
  CACHE_TIME time_stored;	/* ... and its generation */
  int op;			/* BIND_VARIANT_OP */
  int limit;			/* distinct plans the query may have */
  int variant;			/* REGISTER: the reserved variant */
  double band;			/* CHECK: a variant within this factor suits */
  double floor;			/* predicates below this many rows on both sides are not compared */
  UINT64 plan_sig;		/* REGISTER: signature of the compiled plan */
  BIND_FINGERPRINT fp;
};

typedef struct bind_variant_reply BIND_VARIANT_REPLY;
struct bind_variant_reply
{
  int result;			/* BIND_VARIANT_RESULT */
  int variant;
  int state;			/* BIND_VARIANT_STATE after this request */
  int compiles;			/* compiles reserved so far */
  int plans;			/* distinct plans */
  int pending;			/* variants reserved but not registered yet */
  int n_records;
  BIND_VARIANT_RECORD records[BIND_VARIANT_MAX_COMPILES];
};

/* the directory as the reply to a prepare carries it */
typedef struct bind_variant_directory BIND_VARIANT_DIRECTORY;
struct bind_variant_directory
{
  bool found;			/* the query has a directory; nothing below is set otherwise */
  int state;			/* BIND_VARIANT_STATE */
  int plans;			/* distinct plans */
  int n_records;
  BIND_VARIANT_RECORD records[BIND_VARIANT_MAX_COMPILES];
  XASL_ID variant_id[BIND_VARIANT_MAX_COMPILES];	/* per record: its variant's entry; null = not known */
};

#define OR_BIND_VARIANT_REQUEST_SIZE \
  (OR_SHA1_SIZE + OR_INT_SIZE * 6 + MAX_ALIGNMENT + OR_INT64_SIZE + OR_DOUBLE_SIZE * (2 + BIND_WATCH_MAX_TERMS))
#define OR_BIND_VARIANT_REPLY_SIZE \
  (OR_INT_SIZE * (7 + 2 * BIND_VARIANT_MAX_COMPILES) + MAX_ALIGNMENT \
   + OR_DOUBLE_SIZE * BIND_VARIANT_MAX_COMPILES * BIND_WATCH_MAX_TERMS)

/*
 * bind_fingerprint_distance () - how far apart two fingerprints are: the largest factor by
 *   which one predicate's expected scan differs, either way
 * return    : 1.0 when nothing comparable moved; DBL_MAX when the predicate sets differ, or when
 *             no predicate is known on both sides (no evidence the two are alike)
 * floor (in): a predicate below this many rows on both sides moves no plan and is skipped
 *
 * A predicate unknown on either side is skipped too: there is nothing to compare it by.
 */
static inline double
bind_fingerprint_distance (const BIND_FINGERPRINT * a, const BIND_FINGERPRINT * b, double floor)
{
  double worst = 1.0;
  bool compared = false;
  int i;

  if (a->terms != b->terms || a->terms <= 0)
    {
      return DBL_MAX;
    }
  for (i = 0; i < a->terms; i++)
    {
      double x = a->rows[i], y = b->rows[i], fold;

      if (x < 0.0 || y < 0.0)
	{
	  continue;
	}
      compared = true;
      if (x < floor && y < floor)
	{
	  continue;
	}
      if (x == 0.0 || y == 0.0)
	{
	  return DBL_MAX;
	}
      fold = (x >= y) ? x / y : y / x;
      if (fold > worst)
	{
	  worst = fold;
	}
    }
  return compared ? worst : DBL_MAX;
}

/* true when at least one predicate of the fingerprint was priced */
static inline bool
bind_fingerprint_known (const BIND_FINGERPRINT * fp)
{
  int i;

  for (i = 0; i < fp->terms; i++)
    {
      if (fp->rows[i] >= 0.0)
	{
	  return true;
	}
    }
  return false;
}

/*
 * bind_variant_nearest () - the record whose fingerprint is nearest to fp
 * return        : index into records, -1 when there are none
 * out_dist (out): its distance
 */
static inline int
bind_variant_nearest (const BIND_VARIANT_RECORD * records, int n_records, const BIND_FINGERPRINT * fp,
		      double floor, double *out_dist)
{
  int best = -1, i;
  double best_dist = DBL_MAX;

  for (i = 0; i < n_records; i++)
    {
      double d = bind_fingerprint_distance (&records[i].fp, fp, floor);

      if (best < 0 || d < best_dist)
	{
	  best = i;
	  best_dist = d;
	}
    }
  if (out_dist != NULL)
    {
      *out_dist = best_dist;
    }
  return best;
}

#endif /* _BIND_VARIANT_H_ */
