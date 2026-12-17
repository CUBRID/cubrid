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
 * test_log_applier_marker.cpp - the applied-transaction marker set a restart loads, without a database
 *
 * la_load_applied_tx_markers reads the rows of _db_ha_applied_tx_marker and builds the set the workers look commits up
 * in. Reading the rows needs a server, but parsing a list marker (la_applied_tx_marker_set_add_list) and the lookup
 * (la_applied_tx_marker_exists) do not. They are static in log_applier.c, so this file compiles log_applier.c into
 * itself, as test_log_applier_allocation_fault.cpp does; the linker drops what the tests do not reach
 * (-ffunction-sections, --gc-sections in CMakeLists.txt).
 */

#define CATCH_CONFIG_PREFIX_ALL
#include "catch2/catch.hpp"

#include "config.h"

#include <algorithm>
#include <random>
#include <string>
#include <vector>

#include "../../src/transaction/log_applier.c"

namespace
{
  LOG_LSA
  lsa (LOG_PAGEID pageid, int offset)
  {
    LOG_LSA result;

    result.pageid = pageid;
    result.offset = offset;
    return result;
  }

  /* what la_load_applied_tx_markers does with the rows it read: the list markers in any order, then the sort; upto is
   * the largest range marker, NULL_LSA when there is none */
  int
  load_markers (const std::vector<std::string> &lists, LOG_LSA upto)
  {
    int capacity = 0;

    la_free_applied_tx_markers ();
    for (const std::string &list : lists)
      {
	int error = la_applied_tx_marker_set_add_list (list.c_str (), &capacity);
	if (error != NO_ERROR)
	  {
	    la_free_applied_tx_markers ();
	    return error;
	  }
      }
    if (la_Applied_tx_marker_count > 1)
      {
	qsort (la_Applied_tx_markers, la_Applied_tx_marker_count, sizeof (LA_LSA_RANGE), la_lsa_range_compare);
      }
    LSA_COPY (&la_Applied_tx_upto_lsa, &upto);
    return NO_ERROR;
  }

  LOG_LSA
  no_range_marker ()
  {
    LOG_LSA result;

    LSA_SET_NULL (&result);
    return result;
  }

  /* parse one list marker into a fresh set; returns the error */
  int
  parse (const char *text)
  {
    int capacity = 0;

    la_free_applied_tx_markers ();
    return la_applied_tx_marker_set_add_list (text, &capacity);
  }

  bool
  range_is (int i, LOG_LSA first, LOG_LSA last)
  {
    return LSA_EQ (&la_Applied_tx_markers[i].first, &first) && LSA_EQ (&la_Applied_tx_markers[i].last, &last);
  }

  bool
  exists (LOG_PAGEID pageid, int offset)
  {
    LOG_LSA commit_lsa = lsa (pageid, offset);

    return la_applied_tx_marker_exists (&commit_lsa);
  }
}

CATCH_TEST_CASE ("a list marker of single commits adds one range per commit", "[log_applier_marker]")
{
  CATCH_REQUIRE (parse ("10:100,10:200,11:0,") == NO_ERROR);
  CATCH_REQUIRE (la_Applied_tx_marker_count == 3);
  CATCH_CHECK (range_is (0, lsa (10, 100), lsa (10, 100)));
  CATCH_CHECK (range_is (1, lsa (10, 200), lsa (10, 200)));
  CATCH_CHECK (range_is (2, lsa (11, 0), lsa (11, 0)));

  /* the largest LSA text the writer makes (LA_MARKER_LSA_TEXT_MAX) */
  CATCH_REQUIRE (parse ("9223372036854775806:32767,") == NO_ERROR);
  CATCH_REQUIRE (la_Applied_tx_marker_count == 1);
  CATCH_CHECK (range_is (0, lsa (9223372036854775806LL, 32767), lsa (9223372036854775806LL, 32767)));

  /* a row without commits adds nothing */
  CATCH_REQUIRE (parse ("") == NO_ERROR);
  CATCH_CHECK (la_Applied_tx_marker_count == 0);

  la_free_applied_tx_markers ();
}

CATCH_TEST_CASE ("a first-last entry of a list marker adds one range", "[log_applier_marker]")
{
  CATCH_REQUIRE (parse ("10:100-12:50,") == NO_ERROR);
  CATCH_REQUIRE (la_Applied_tx_marker_count == 1);
  CATCH_CHECK (range_is (0, lsa (10, 100), lsa (12, 50)));

  /* a range of one commit, as the writer never makes it but the format allows */
  CATCH_REQUIRE (parse ("7:16-7:16,") == NO_ERROR);
  CATCH_REQUIRE (la_Applied_tx_marker_count == 1);
  CATCH_CHECK (range_is (0, lsa (7, 16), lsa (7, 16)));

  la_free_applied_tx_markers ();
}

CATCH_TEST_CASE ("a list marker mixes single commits and ranges in its order", "[log_applier_marker]")
{
  CATCH_REQUIRE (parse ("5:1,6:0-6:900,8:16-9:32,10:0,") == NO_ERROR);
  CATCH_REQUIRE (la_Applied_tx_marker_count == 4);
  CATCH_CHECK (range_is (0, lsa (5, 1), lsa (5, 1)));
  CATCH_CHECK (range_is (1, lsa (6, 0), lsa (6, 900)));
  CATCH_CHECK (range_is (2, lsa (8, 16), lsa (9, 32)));
  CATCH_CHECK (range_is (3, lsa (10, 0), lsa (10, 0)));

  la_free_applied_tx_markers ();
}

CATCH_TEST_CASE ("a list marker that is not a list of entries is reported corrupted", "[log_applier_marker]")
{
  const char *malformed[] =
  {
    "10:100",			/* no closing comma */
    "10:100-12:50",		/* a range without one */
    "10,",			/* no offset */
    ":5,",			/* no page */
    "abc,",
    ",",
    "10:100,,",			/* an empty entry */
    "10:100;",			/* another separator */
    "10:100-,",			/* a range without its last LSA */
    "10:100-11,",		/* a last LSA without an offset */
    "10:100-11:0-12:0,",	/* a range of three */
    "12:0-11:0,",		/* last before first */
    "12:50-12:49,",
    "5:1,6:0-6:900,x",		/* good entries before a bad one */
  };

  for (const char *text : malformed)
    {
      CATCH_INFO ("applied_lsas \"" << text << "\"");
      er_clear ();
      CATCH_CHECK (parse (text) == ER_SM_CORRUPTED);
      CATCH_CHECK (er_errid () == ER_SM_CORRUPTED);
    }

  /* the load gives up the whole set on such a row, so no lookup sees the entries before the bad one */
  CATCH_CHECK (load_markers ({ "1:0,", "5:1,6:0-6:900,x" }, no_range_marker ()) == ER_SM_CORRUPTED);
  CATCH_CHECK (la_Applied_tx_marker_count == 0);
  CATCH_CHECK (la_Applied_tx_markers == NULL);
  CATCH_CHECK (exists (1, 0) == false);

  la_free_applied_tx_markers ();
  er_clear ();
}

CATCH_TEST_CASE ("the lookup finds the first, last and inner commits of each loaded range and nothing between them",
		 "[log_applier_marker]")
{
  /* rows in any order, as the query returns them; the load sorts them */
  CATCH_REQUIRE (load_markers ({ "9:100-12:0,", "5:10,7:0-7:500,", "20:0,20:8," }, no_range_marker ()) == NO_ERROR);
  CATCH_REQUIRE (la_Applied_tx_marker_count == 5);

  /* before the first range and after the last */
  CATCH_CHECK (exists (0, 0) == false);
  CATCH_CHECK (exists (5, 9) == false);
  CATCH_CHECK (exists (20, 9) == false);
  CATCH_CHECK (exists (100, 0) == false);

  /* a single commit: only itself */
  CATCH_CHECK (exists (5, 10) == true);
  CATCH_CHECK (exists (5, 11) == false);

  /* a range on one page: first, inside, last, and just past it */
  CATCH_CHECK (exists (7, 0) == true);
  CATCH_CHECK (exists (7, 250) == true);
  CATCH_CHECK (exists (7, 500) == true);
  CATCH_CHECK (exists (7, 501) == false);

  /* the gaps between ranges */
  CATCH_CHECK (exists (6, 0) == false);
  CATCH_CHECK (exists (8, 0) == false);
  CATCH_CHECK (exists (9, 99) == false);
  CATCH_CHECK (exists (12, 1) == false);
  CATCH_CHECK (exists (20, 4) == false);

  /* a range over pages */
  CATCH_CHECK (exists (9, 100) == true);
  CATCH_CHECK (exists (10, 0) == true);
  CATCH_CHECK (exists (11, 32767) == true);
  CATCH_CHECK (exists (12, 0) == true);

  /* two single commits on one page */
  CATCH_CHECK (exists (20, 0) == true);
  CATCH_CHECK (exists (20, 8) == true);

  la_free_applied_tx_markers ();
}

CATCH_TEST_CASE ("the largest range marker covers every commit up to it, before the list markers are looked at",
		 "[log_applier_marker]")
{
  CATCH_REQUIRE (load_markers ({ "5:10,", "9:0-9:100," }, lsa (3, 40)) == NO_ERROR);

  CATCH_CHECK (exists (0, 0) == true);
  CATCH_CHECK (exists (3, 39) == true);
  CATCH_CHECK (exists (3, 40) == true);
  CATCH_CHECK (exists (3, 41) == false);
  CATCH_CHECK (exists (4, 0) == false);
  CATCH_CHECK (exists (5, 10) == true);
  CATCH_CHECK (exists (9, 50) == true);
  CATCH_CHECK (exists (9, 101) == false);

  /* no markers at all */
  CATCH_REQUIRE (load_markers ({}, no_range_marker ()) == NO_ERROR);
  CATCH_CHECK (exists (0, 0) == false);
  CATCH_CHECK (exists (5, 10) == false);

  /* a range marker alone */
  CATCH_REQUIRE (load_markers ({}, lsa (8, 0)) == NO_ERROR);
  CATCH_CHECK (exists (8, 0) == true);
  CATCH_CHECK (exists (8, 1) == false);

  la_free_applied_tx_markers ();
}

CATCH_TEST_CASE ("a commit listed twice or in touching ranges is found, and the set grows past its first allocation",
		 "[log_applier_marker]")
{
  /* the same commit in two rows, and a range that ends where the next one starts */
  CATCH_REQUIRE (load_markers ({ "10:100,", "10:100,4:0-5:0,", "5:0-6:0," }, no_range_marker ()) == NO_ERROR);
  CATCH_REQUIRE (la_Applied_tx_marker_count == 4);
  CATCH_CHECK (exists (10, 100) == true);
  CATCH_CHECK (exists (10, 99) == false);
  CATCH_CHECK (exists (10, 101) == false);
  CATCH_CHECK (exists (4, 0) == true);
  CATCH_CHECK (exists (5, 0) == true);
  CATCH_CHECK (exists (5, 500) == true);
  CATCH_CHECK (exists (6, 0) == true);
  CATCH_CHECK (exists (6, 1) == false);

  /* 3,000 commits on the even pages, in rows of up to LA_MARKER_MAX_LSAS_PER_ROW written in shuffled order: past the
   * first 1,024 slots, and every lookup goes through the binary search */
  std::vector<int> pages;
  for (int i = 0; i < 3000; i++)
    {
      pages.push_back (2 * (i + 1));
    }
  std::shuffle (pages.begin (), pages.end (), std::mt19937 (8052));

  std::vector<std::string> rows;
  for (size_t i = 0; i < pages.size (); i += LA_MARKER_MAX_LSAS_PER_ROW)
    {
      std::vector<int> row (pages.begin () + i, pages.begin () + std::min (pages.size (), i + LA_MARKER_MAX_LSAS_PER_ROW));
      std::string text;

      /* a row lists its commits in ascending order */
      std::sort (row.begin (), row.end ());
      for (int page : row)
	{
	  text += std::to_string (page) + ":16,";
	}
      rows.push_back (text);
    }
  CATCH_REQUIRE (load_markers (rows, no_range_marker ()) == NO_ERROR);
  CATCH_REQUIRE (la_Applied_tx_marker_count == 3000);

  int wrong = 0;
  for (int page = 0; page <= 6002; page++)
    {
      bool expected = (page % 2 == 0 && page >= 2 && page <= 6000);

      wrong += (exists (page, 16) != expected);
      wrong += (exists (page, 15) != false);
      wrong += (exists (page, 17) != false);
    }
  CATCH_CHECK (wrong == 0);

  la_free_applied_tx_markers ();
}

CATCH_TEST_CASE ("the lookup relies on the loaded ranges not overlapping", "[log_applier_marker]")
{
  /* The writer never makes overlapping entries: a range holds units one worker applied one right after the other,
   * and the markers of one stream do not repeat a unit (LA_APPLIED_TX_MARKER_NAME). The lookup takes the last range
   * that starts at or before the commit, so a range nested in another one hides the rest of the outer one. This
   * case shows that limit; it is not a state the applier produces. */
  CATCH_REQUIRE (load_markers ({ "1:0-9:0,", "3:0-4:0," }, no_range_marker ()) == NO_ERROR);
  CATCH_CHECK (exists (2, 0) == true);
  CATCH_CHECK (exists (3, 500) == true);
  CATCH_CHECK (exists (5, 0) == false);

  /* ranges that overlap without nesting are still found whole */
  CATCH_REQUIRE (load_markers ({ "1:0-5:0,", "3:0-8:0," }, no_range_marker ()) == NO_ERROR);
  CATCH_CHECK (exists (2, 0) == true);
  CATCH_CHECK (exists (4, 0) == true);
  CATCH_CHECK (exists (7, 0) == true);
  CATCH_CHECK (exists (8, 1) == false);

  la_free_applied_tx_markers ();
}
