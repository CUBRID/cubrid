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
 * memory_monitor_api.cpp - Implementation of memory monitor APIs
 */

#if !defined(WINDOWS)
#include <cassert>
#include <cstdio>

#include "error_manager.h"
#include "system_parameter.h"
#include "memory_monitor_sr.hpp"

namespace cubmem
{
  memory_monitor *mmon_Gl = nullptr;
}
static char g_mmon_server_name[MMON_MAX_SERVER_NAME_LENGTH];

using namespace cubmem;

const char *
mmon_get_server_name ()
{
  return g_mmon_server_name;
}

int mmon_initialize (const char *server_name)
{
  int error = NO_ERROR;

  assert (mmon_Gl == nullptr && mmon_disabled == true);
  assert (server_name != nullptr);
  std::snprintf (g_mmon_server_name, sizeof (g_mmon_server_name), "%s", server_name);

  if (prm_get_bool_value (PRM_ID_ENABLE_MEMORY_MONITORING))
    {
      mmon_Gl = new (std::nothrow) memory_monitor (server_name);
      if (mmon_Gl == nullptr)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (memory_monitor));
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  return error;
	}
      mmon_disabled = false;
    }
  return error;
}

void mmon_finalize ()
{
  if (mmon_Gl != nullptr)
    {
#if !defined (NDEBUG)
      mmon_Gl->finalize_dump ();
#endif
#if (MMON_DEBUG_LEVEL == 1) || (MMON_DEBUG_LEVEL == 3)
      mmon_Gl->print_debug_result ();
#endif
      /* The monitor must stop tracking before it is deleted. The replacement
       * operator delete routes this delete through cub_free (), which asks
       * mmon_is_memory_monitor_enabled () and then calls mmon_Gl->sub_stat ().
       * With the flag still set that is a call into an object whose destructor
       * has already run. Until now the replacement was only present in a debug
       * build, so this could only happen there; it is linked into every build
       * from this change on. */
      memory_monitor *finalized = mmon_Gl;
      mmon_disabled = true;
      mmon_Gl = nullptr;
      delete finalized;
    }
}

size_t mmon_get_allocated_size (char *ptr)
{
  return mmon_Gl->get_allocated_size (ptr);
}

void mmon_aggregate_server_info (MMON_SERVER_INFO &server_info)
{
  mmon_Gl->aggregate_server_info (server_info);
}

extern "C" void
mmon_memseg_add_stat (char *ptr, size_t usable_size, const char *file, int line)
{
  if (mmon_untracked || mmon_Gl == nullptr)
    {
      return;
    }
  mmon_untracked = true;
  try
    {
      mmon_Gl->add_stat_memseg (ptr, usable_size, file, line);
    }
  catch (const std::bad_alloc &)
    {
      // no memory for the stat name: leave this block untracked
    }
  mmon_untracked = false;
}

extern "C" void
mmon_memseg_sub_stat (char *ptr, size_t usable_size)
{
  memory_monitor *mon = mmon_Gl;
  if (mon != nullptr)
    {
      mon->sub_stat_memseg (ptr, usable_size);
    }
}

extern "C" size_t
mmon_memseg_get_user_size (char *ptr, size_t usable_size)
{
  memory_monitor *mon = mmon_Gl;
  return (mon != nullptr) ? mon->get_user_size_memseg (ptr, usable_size) : usable_size;
}
#endif // !WINDOWS
