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

#include "network_histogram.hpp"

#if defined(WINDOWS)
#include <sys/timeb.h>
#else
#include <sys/time.h>
#include <sys/timeb.h>
#endif

#include "perf_monitor.h"
#include "system_parameter.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"


bool
histo_is_collecting (void)
{
  return true;
}

bool
histo_is_supported (void)
{
  return prm_get_bool_value (PRM_ID_ENABLE_HISTO);
}

int
histo_start (bool for_all_trans)
{
  return perfmon_start_stats (for_all_trans);
}

int
histo_stop (void)
{
  return perfmon_stop_stats ();
}

int
histo_print (FILE *stream)
{
  int err = NO_ERROR;

  err = perfmon_print_stats (stream);

  return err;
}

int
histo_print_global_stats (FILE *stream, bool cumulative, const char *substr)
{
  int err = NO_ERROR;

  err = perfmon_print_global_stats (stream, cumulative, substr);

  return err;
}

void
histo_clear (void)
{
  perfmon_reset_stats ();
}

void
histo_add_request (int request, int sent)
{
}

void
histo_finish_request (int request, int received)
{
}
