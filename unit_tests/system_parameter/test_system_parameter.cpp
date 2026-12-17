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
 * test_system_parameter.cpp - the server checks a request to change system parameters before it applies it
 *
 * - a request is built as a client builds it (sysprm_pack_assign_values) or by hand, as a client that skips its own
 *   checks could send it, and is read back with sysprm_unpack_assign_values, as sprm_server_change_parameters does
 * - sysprm_check_server_assignments must refuse what the client refuses: a parameter that cannot be changed on-line,
 *   a value out of the limits, a float value that is not finite. It must ask for a DBA group member for a parameter
 *   that is not a session parameter of the client
 * - the parameter table is used with its default values; no database is needed
 */

#include "catch2/catch.hpp"

#include "config.h"
#include "object_representation.h"
#include "system_parameter.h"

#include <cmath>
#include <limits>
#include <vector>

namespace
{
  /* pack one change as a client does, then unpack it as the server does */
  SYSPRM_ERR
  check_one (PARAM_ID prm_id, const SYSPRM_VALUE &value, bool *need_dba)
  {
    SYSPRM_ASSIGN_VALUE assign;
    SYSPRM_ASSIGN_VALUE *unpacked = NULL;
    SYSPRM_ERR rc;

    assign.prm_id = prm_id;
    assign.value = value;
    assign.next = NULL;

    std::vector<char> buf (sysprm_packed_assign_values_length (&assign, 0) + MAX_ALIGNMENT);
    char *start = PTR_ALIGN (buf.data (), MAX_ALIGNMENT);

    (void) sysprm_pack_assign_values (start, &assign);
    REQUIRE (sysprm_unpack_assign_values (start, &unpacked) != NULL);
    REQUIRE (unpacked != NULL);

    rc = sysprm_check_server_assignments (unpacked, need_dba);
    sysprm_free_assign_values (&unpacked);
    return rc;
  }

  SYSPRM_VALUE
  int_value (int i)
  {
    SYSPRM_VALUE v;
    v.i = i;
    return v;
  }

  SYSPRM_VALUE
  float_value (float f)
  {
    SYSPRM_VALUE v;
    v.f = f;
    return v;
  }
}

TEST_CASE ("a server parameter in its limits is accepted and needs a DBA group member", "[sysprm]")
{
  bool need_dba = false;

  /* data_buffer_neighbor_flush_pages: user change, server only, [0, 32] */
  REQUIRE (check_one (PRM_ID_PB_NEIGHBOR_FLUSH_PAGES, int_value (16), &need_dba) == PRM_ERR_NO_ERROR);
  REQUIRE (need_dba);
}

TEST_CASE ("a session parameter of the client does not need a DBA group member", "[sysprm]")
{
  bool need_dba = true;

  /* lock_timeout: client and session; the stored unit is seconds, -1 is infinite */
  REQUIRE (check_one (PRM_ID_LK_TIMEOUT, int_value (5000), &need_dba) == PRM_ERR_NO_ERROR);
  REQUIRE_FALSE (need_dba);
}

TEST_CASE ("a value out of the limits is refused", "[sysprm]")
{
  bool need_dba = false;

  REQUIRE (check_one (PRM_ID_PB_NEIGHBOR_FLUSH_PAGES, int_value (33), &need_dba) == PRM_ERR_BAD_RANGE);
  REQUIRE (check_one (PRM_ID_PB_NEIGHBOR_FLUSH_PAGES, int_value (-1), &need_dba) == PRM_ERR_BAD_RANGE);
  REQUIRE (check_one (PRM_ID_LK_TIMEOUT, int_value (-2), &need_dba) == PRM_ERR_BAD_RANGE);
  /* unfill_factor: [0.0, 0.3] */
  REQUIRE (check_one (PRM_ID_HF_UNFILL_FACTOR, float_value (0.5f), &need_dba) == PRM_ERR_BAD_RANGE);
}

TEST_CASE ("a request concurrency or worker limit below the core count is accepted from 1", "[sysprm]")
{
  bool need_dba = false;
  const PARAM_ID ids[] = { PRM_ID_MAX_REQUEST_CONCURRENCY, PRM_ID_MAX_REQUEST_WORKER };

  /* [1, CSS_MAX_CLIENT_COUNT]: the server raises a value below the core count to the core count */
  for (PARAM_ID id : ids)
    {
      REQUIRE (check_one (id, int_value (1), &need_dba) == PRM_ERR_NO_ERROR);
      REQUIRE (check_one (id, int_value (4000), &need_dba) == PRM_ERR_NO_ERROR);
      REQUIRE (check_one (id, int_value (0), &need_dba) == PRM_ERR_BAD_RANGE);
      REQUIRE (check_one (id, int_value (-1), &need_dba) == PRM_ERR_BAD_RANGE);
      REQUIRE (check_one (id, int_value (4001), &need_dba) == PRM_ERR_BAD_RANGE);
    }
}

TEST_CASE ("a time value given by the client parser that does not fit in int is refused", "[sysprm]")
{
  /* the client parser gives a time value as INT64 milliseconds; it must not be cut to the lower 32 bits */
  INT64 msec;

  /* log_trace_flush_time: stored in milliseconds without conversion */
  msec = 4294967396LL;		/* 2^32 + 100 */
  REQUIRE (sysprm_check_range (PRM_ID_LOG_TRACE_FLUSH_TIME_MSECS, &msec) == PRM_ERR_BAD_VALUE);
  msec = 100;
  REQUIRE (sysprm_check_range (PRM_ID_LOG_TRACE_FLUSH_TIME_MSECS, &msec) == PRM_ERR_NO_ERROR);

  /* lock_timeout: a negative value is stored as it is */
  msec = -4294967297LL;		/* -(2^32 + 1) */
  REQUIRE (sysprm_check_range (PRM_ID_LK_TIMEOUT, &msec) == PRM_ERR_BAD_VALUE);
  msec = -1;
  REQUIRE (sysprm_check_range (PRM_ID_LK_TIMEOUT, &msec) == PRM_ERR_NO_ERROR);
}

TEST_CASE ("a float value that is not finite is refused", "[sysprm]")
{
  bool need_dba = false;

  REQUIRE (check_one (PRM_ID_HF_UNFILL_FACTOR, float_value (std::numeric_limits<float>::quiet_NaN ()), &need_dba)
	   == PRM_ERR_BAD_VALUE);
  REQUIRE (check_one (PRM_ID_HF_UNFILL_FACTOR, float_value (std::numeric_limits<float>::infinity ()), &need_dba)
	   == PRM_ERR_BAD_VALUE);
  REQUIRE (check_one (PRM_ID_HF_UNFILL_FACTOR, float_value (0.2f), &need_dba) == PRM_ERR_NO_ERROR);
}

TEST_CASE ("a parameter that cannot be changed on-line is refused", "[sysprm]")
{
  bool need_dba = false;

  /* data_buffer_size (deprecated name of the buffer count) is not PRM_USER_CHANGE */
  REQUIRE (check_one (PRM_ID_PB_NBUFFERS, int_value (1024), &need_dba) == PRM_ERR_CANNOT_CHANGE);
}

TEST_CASE ("a request with a parameter id out of the table is not unpacked", "[sysprm]")
{
  alignas (MAX_ALIGNMENT) char buf[OR_INT_SIZE * 4];
  SYSPRM_ASSIGN_VALUE *unpacked = NULL;
  char *ptr = buf;

  ptr = or_pack_int (ptr, 1);			/* count */
  ptr = or_pack_int (ptr, PRM_LAST_ID + 1);	/* prm_id */
  ptr = or_pack_int (ptr, 0);			/* value */

  REQUIRE (sysprm_unpack_assign_values (buf, &unpacked) == NULL);
  REQUIRE (unpacked == NULL);

  ptr = buf;
  ptr = or_pack_int (ptr, 1);
  ptr = or_pack_int (ptr, -1);
  ptr = or_pack_int (ptr, 0);

  REQUIRE (sysprm_unpack_assign_values (buf, &unpacked) == NULL);
  REQUIRE (unpacked == NULL);
}

TEST_CASE ("an integer list longer than the parser allows is not unpacked", "[sysprm]")
{
  /* call_stack_dump_activation_list is an integer list; a client parser keeps at most 1023 values */
  std::vector<int> ints (3 + 1024 + 8);
  char *buf = PTR_ALIGN ((char *) ints.data (), MAX_ALIGNMENT);
  SYSPRM_ASSIGN_VALUE *unpacked = NULL;
  char *ptr = buf;

  ptr = or_pack_int (ptr, 1);					/* count */
  ptr = or_pack_int (ptr, PRM_ID_CALL_STACK_DUMP_ACTIVATION);	/* prm_id */
  ptr = or_pack_int (ptr, 1024);				/* list count */
  for (int i = 0; i < 1024; i++)
    {
      ptr = or_pack_int (ptr, -1);
    }

  REQUIRE (sysprm_unpack_assign_values (buf, &unpacked) == NULL);
  REQUIRE (unpacked == NULL);

  /* 1023 values are unpacked */
  ptr = buf;
  ptr = or_pack_int (ptr, 1);
  ptr = or_pack_int (ptr, PRM_ID_CALL_STACK_DUMP_ACTIVATION);
  ptr = or_pack_int (ptr, 1023);

  REQUIRE (sysprm_unpack_assign_values (buf, &unpacked) != NULL);
  REQUIRE (unpacked != NULL);
  sysprm_free_assign_values (&unpacked);
}
