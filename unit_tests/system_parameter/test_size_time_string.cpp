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
 * test_size_time_string.cpp - the parsers of size ("4K") and time ("5s") parameter values
 *
 * - util_size_string_to_byte () and util_time_string_to_msec () read the value of a system parameter with a size or
 *   time unit, in cubrid.conf, SET SYSTEM PARAMETERS and the createdb/addvoldb size options
 * - a value that cannot be an integer number of bytes or milliseconds must be refused, not changed to another value
 *   without a warning: a positive value that becomes 0 ("0.5"), nan/inf, a value out of the integer range, and a
 *   negative time value that is not an integer ("-0.5") or that has a wrong unit ("-1abc")
 * - parse_ubigint () reads the value of a bigint parameter without a unit (oos_trigger_threshold); it must refuse a
 *   minus sign and characters after the number
 */

#include "catch2/catch.hpp"

#include "config.h"
#include "error_code.h"
#include "porting.h"
#include "utility.h"

namespace
{
  bool
  size_ok (const char *str, UINT64 *out)
  {
    return util_size_string_to_byte (out, str) == NO_ERROR;
  }

  bool
  time_ok (const char *str, INT64 *out)
  {
    return util_time_string_to_msec (out, (char *) str) == NO_ERROR;
  }
}

TEST_CASE ("a size value that is an integer number of bytes is read", "[sysprm][size]")
{
  UINT64 v = 0;

  REQUIRE (size_ok ("0", &v));
  REQUIRE (v == 0);
  REQUIRE (size_ok ("0.0", &v));
  REQUIRE (v == 0);
  REQUIRE (size_ok ("0e-999", &v));
  REQUIRE (v == 0);
  /* -0 is an explicit 0 */
  REQUIRE (size_ok ("-0", &v));
  REQUIRE (v == 0);
  REQUIRE (size_ok ("-0.0", &v));
  REQUIRE (v == 0);
  /* exactly one byte */
  REQUIRE (size_ok ("0.0009765625K", &v));
  REQUIRE (v == 1);
  /* strtod () skips leading white space */
  REQUIRE (size_ok ("  4K", &v));
  REQUIRE (v == 4096);
  REQUIRE (size_ok ("4096", &v));
  REQUIRE (v == 4096);
  REQUIRE (size_ok ("4K", &v));
  REQUIRE (v == 4096);
  REQUIRE (size_ok ("4KB", &v));
  REQUIRE (v == 4096);
  REQUIRE (size_ok ("2M", &v));
  REQUIRE (v == 2 * 1024 * 1024);
}

TEST_CASE ("a size value with a fraction of at least one byte keeps its integer part", "[sysprm][size]")
{
  UINT64 v = 0;

  /* existing settings such as "0.3G" must keep working */
  REQUIRE (size_ok ("0.5K", &v));
  REQUIRE (v == 512);
  REQUIRE (size_ok ("0.4K", &v));
  REQUIRE (v == 409);
  REQUIRE (size_ok ("1.5", &v));
  REQUIRE (v == 1);
  REQUIRE (size_ok ("0.3G", &v));
  REQUIRE (v == 322122547);
}

TEST_CASE ("a positive size value less than one byte is refused", "[sysprm][size]")
{
  UINT64 v = 0;

  REQUIRE_FALSE (size_ok ("0.5", &v));
  REQUIRE_FALSE (size_ok ("0.9B", &v));
  REQUIRE_FALSE (size_ok ("0.0001K", &v));
  REQUIRE_FALSE (size_ok ("1e-300", &v));
  /* strtod () reads these as 0 with ERANGE; they are not an explicit 0 */
  REQUIRE_FALSE (size_ok ("1e-999", &v));
  REQUIRE_FALSE (size_ok ("1e-999K", &v));
  REQUIRE_FALSE (size_ok ("-1e-999", &v));
}

TEST_CASE ("a size value that is not a finite number in the UINT64 range is refused", "[sysprm][size]")
{
  UINT64 v = 0;

  REQUIRE_FALSE (size_ok ("nan", &v));
  REQUIRE_FALSE (size_ok ("inf", &v));
  REQUIRE_FALSE (size_ok ("1e30", &v));
  REQUIRE_FALSE (size_ok ("-1", &v));
  REQUIRE_FALSE (size_ok ("-0.5", &v));
  REQUIRE_FALSE (size_ok ("4X", &v));
  REQUIRE_FALSE (size_ok ("1abc", &v));
  REQUIRE_FALSE (size_ok ("4K ", &v));
  REQUIRE_FALSE (size_ok ("abc", &v));
  REQUIRE_FALSE (size_ok ("", &v));
}

TEST_CASE ("a time value that is an integer number of milliseconds is read", "[sysprm][time]")
{
  INT64 v = 0;

  REQUIRE (time_ok ("0", &v));
  REQUIRE (v == 0);
  REQUIRE (time_ok ("0.0s", &v));
  REQUIRE (v == 0);
  /* -0 is an explicit 0, not a negative mark */
  REQUIRE (time_ok ("-0", &v));
  REQUIRE (v == 0);
  REQUIRE (time_ok ("-0.0", &v));
  REQUIRE (v == 0);
  /* exactly one millisecond */
  REQUIRE (time_ok ("0.001s", &v));
  REQUIRE (v == 1);
  REQUIRE (time_ok (" 5s", &v));
  REQUIRE (v == 5000);
  REQUIRE (time_ok ("100", &v));
  REQUIRE (v == 100);
  REQUIRE (time_ok ("100ms", &v));
  REQUIRE (v == 100);
  REQUIRE (time_ok ("1.5s", &v));
  REQUIRE (v == 1500);
  REQUIRE (time_ok ("1.5", &v));
  REQUIRE (v == 1);
  REQUIRE (time_ok ("2min", &v));
  REQUIRE (v == 120000);
}

TEST_CASE ("a positive time value less than one millisecond is refused", "[sysprm][time]")
{
  INT64 v = 0;

  REQUIRE_FALSE (time_ok ("0.5", &v));
  REQUIRE_FALSE (time_ok ("0.5ms", &v));
  REQUIRE_FALSE (time_ok ("0.0001s", &v));
  REQUIRE_FALSE (time_ok ("0.999", &v));
  /* strtod () reads these as 0 or -0 with ERANGE; they are not an explicit 0 */
  REQUIRE_FALSE (time_ok ("1e-999", &v));
  REQUIRE_FALSE (time_ok ("1e-999s", &v));
  REQUIRE_FALSE (time_ok ("-1e-999", &v));
}

TEST_CASE ("a negative time value is kept as it is only when it is an integer with a valid unit", "[sysprm][time]")
{
  INT64 v = 0;

  /* -1 means infinite; the unit of a negative value is accepted but not applied, as before */
  REQUIRE (time_ok ("-1", &v));
  REQUIRE (v == -1);
  REQUIRE (time_ok ("-1s", &v));
  REQUIRE (v == -1);
  REQUIRE (time_ok ("-1ms", &v));
  REQUIRE (v == -1);

  /* "-0.5" became 0, which is "no wait" for lock_timeout */
  REQUIRE_FALSE (time_ok ("-0.5", &v));
  REQUIRE_FALSE (time_ok ("-1.5s", &v));
  REQUIRE_FALSE (time_ok ("-1abc", &v));
  REQUIRE_FALSE (time_ok ("-1e30", &v));
}

TEST_CASE ("a time value that is not a finite number in the INT64 range is refused", "[sysprm][time]")
{
  INT64 v = 0;

  REQUIRE_FALSE (time_ok ("nan", &v));
  REQUIRE_FALSE (time_ok ("inf", &v));
  REQUIRE_FALSE (time_ok ("-inf", &v));
  REQUIRE_FALSE (time_ok ("1e30", &v));
  REQUIRE_FALSE (time_ok ("5x", &v));
  REQUIRE_FALSE (time_ok ("1abc", &v));
  REQUIRE_FALSE (time_ok ("5s ", &v));
  REQUIRE_FALSE (time_ok ("", &v));
}

TEST_CASE ("an unsigned bigint value is read only when the whole string is one unsigned integer", "[sysprm][bigint]")
{
  UINT64 v = 1;

  REQUIRE (parse_ubigint (&v, "4060", 10) == 0);
  REQUIRE (v == 4060);
  REQUIRE (parse_ubigint (&v, "0", 10) == 0);
  REQUIRE (v == 0);
  REQUIRE (parse_ubigint (&v, " 4060", 10) == 0);
  REQUIRE (v == 4060);
  REQUIRE (parse_ubigint (&v, "18446744073709551615", 10) == 0);
  REQUIRE (v == 18446744073709551615ULL);

  /* strtoull () reads these as UINT64 max or as a prefix of the string */
  REQUIRE (parse_ubigint (&v, "-1", 10) == -1);
  REQUIRE (v == 0);
  REQUIRE (parse_ubigint (&v, " -1", 10) == -1);
  REQUIRE (parse_ubigint (&v, "-0", 10) == -1);
  REQUIRE (parse_ubigint (&v, "4060abc", 10) == -1);
  REQUIRE (parse_ubigint (&v, "0.5", 10) == -1);
  REQUIRE (parse_ubigint (&v, "1e3", 10) == -1);
  REQUIRE (parse_ubigint (&v, "4060 ", 10) == -1);
  REQUIRE (parse_ubigint (&v, "18446744073709551616", 10) == -1);
  REQUIRE (parse_ubigint (&v, "", 10) == -1);
  REQUIRE (parse_ubigint (&v, "abc", 10) == -1);
}
