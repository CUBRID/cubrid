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

//
// sp_code.cpp
//

#include "sp_code.hpp"

#include <mutex>
#include <unordered_map>
#include <string>

#include "dbtype.h"
#include "heap_file.h"
#include "object_representation_sr.h"
#include "sp_constants.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

ATTR_ID spcode_Attrs_id[NUM_SP_CODE_ATTR];
int spcode_Num_attrs = -1;
/* spcode_Attrs_id and spcode_Num_attrs are filled by the first thread that needs them (sp_get_attrid ()); the threads
 * that call stored procedures are many */
static std::mutex spcode_Attrs_mutex;

static int sp_load_sp_code_attribute_info (THREAD_ENTRY *thread_p);
static int sp_get_attrid (THREAD_ENTRY *thread_p, int attr_index, ATTR_ID &attrid);
static int sp_get_attr_idx (const std::string &attr_name);
static int sp_get_pkg_code_attrid (THREAD_ENTRY *thread_p, const std::string &attr_name, ATTR_ID &attrid);

using sp_code_attr_map_type = std::unordered_map <std::string, int>;

static int
sp_get_attr_idx (const std::string &attr_name)
{
  /* a function-local static: initialized once, whatever the number of threads that come here first */
  static const sp_code_attr_map_type attr_idx_map =
  {
#define MAP_LIST_ITEM(item)     { SP_CODE_ATTR_##item, INDEX_SP_CODE_ATTR_##item },
    SP_CODE_ATTR_LIST
#undef MAP_LIST_ITEM
  };

  auto idx_it = attr_idx_map.find (attr_name);
  if (idx_it == attr_idx_map.end ())
    {
      return -1;
    }
  else
    {
      return idx_it->second;
    }
}

int
sp_get_code_attr (THREAD_ENTRY *thread_p, const std::string &attr_name, const OID *sp_oidp, bool is_pkg_code,
		  DB_VALUE *result)
{
  int ret = NO_ERROR;
  HEAP_SCANCACHE scan_cache;
  SCAN_CODE scan;
  RECDES recdesc = RECDES_INITIALIZER;
  HEAP_CACHE_ATTRINFO attr_info, *attr_info_p = NULL;
  ATTR_ID attrid;
  DB_VALUE *cur_val;
  // a package member has no code row of its own: sp_oidp is then the code row of its package
  OID *code_class_oid = is_pkg_code ? oid_Pkg_code_class_oid : oid_Sp_code_class_oid;
  int idx = -1;

  heap_scancache_quick_start_with_class_oid (thread_p, &scan_cache, code_class_oid);
  /* get record into record desc; the requested attribute is read through the attribute layer (CBRD-26847) */
  scan =
	  heap_get_visible_version (thread_p, sp_oidp, code_class_oid, &recdesc, &scan_cache, PEEK, NULL_CHN,
				    HEAP_RECDES_DONT_CONSUME_RAW_BYTES);
  if (scan != S_SUCCESS)
    {
      if (er_errid () == ER_PB_BAD_PAGEID)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_HEAP_UNKNOWN_OBJECT, 3, sp_oidp->volid, sp_oidp->pageid,
		  sp_oidp->slotid);
	}
      else if (er_errid () != ER_OUT_OF_VIRTUAL_MEMORY)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_CANNOT_FETCH_SERIAL, 0);
	}
      goto exit_on_error;
    }

  /* retrieve attribute */
  if (is_pkg_code)
    {
      if (sp_get_pkg_code_attrid (thread_p, attr_name, attrid) != NO_ERROR)
	{
	  goto exit_on_error;
	}
    }
  else
    {
      idx = sp_get_attr_idx (attr_name);
      if (idx == -1)
	{
	  goto exit_on_error;
	}

      if (sp_get_attrid (thread_p, idx, attrid) != NO_ERROR)
	{
	  goto exit_on_error;
	}
    }

  assert (attrid != -1);

  ret = heap_attrinfo_start (thread_p, code_class_oid, 1, &attrid, &attr_info);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  attr_info_p = &attr_info;

  ret = heap_attrinfo_read_dbvalues (thread_p, sp_oidp, &recdesc, attr_info_p);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  cur_val = heap_attrinfo_access (attrid, attr_info_p);

  ret = db_value_clone (cur_val, result);
  if (ret != NO_ERROR)
    {
      goto exit_on_error;
    }

  heap_attrinfo_end (thread_p, attr_info_p);

  heap_scancache_end (thread_p, &scan_cache);

  return NO_ERROR;

exit_on_error:

  if (attr_info_p != NULL)
    {
      heap_attrinfo_end (thread_p, attr_info_p);
    }

  heap_scancache_end (thread_p, &scan_cache);

  ret = (ret == NO_ERROR && (ret = er_errid ()) == NO_ERROR) ? ER_FAILED : ret;
  return ret;
}

static int
sp_get_attrid (THREAD_ENTRY *thread_p, int attr_index, ATTR_ID &attrid)
{
  attrid = -1; // NOT FOUND

  std::lock_guard<std::mutex> lock (spcode_Attrs_mutex);

  if (spcode_Num_attrs < 0)
    {
      int error = sp_load_sp_code_attribute_info (thread_p);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  return error;
	}
    }

  if (attr_index >= 0 && attr_index <= spcode_Num_attrs)
    {
      attrid = spcode_Attrs_id[attr_index];
    }
  return NO_ERROR;
}

/*
 * sp_get_pkg_code_attrid () - find the id of an attribute of the package code class
 *   return: error code
 *   attr_name(in): attribute name
 *   attrid(out): attribute id
 *
 * Note: unlike the code of a standalone routine, the code of a package is read only when a package member is called
 *       directly from SQL, which loads it once for a session, so the id is not cached.
 */
static int
sp_get_pkg_code_attrid (THREAD_ENTRY *thread_p, const std::string &attr_name, ATTR_ID &attrid)
{
  HEAP_SCANCACHE scan;
  RECDES class_record;
  int error;

  attrid = NULL_ATTRID;

  error = heap_scancache_quick_start_with_class_oid (thread_p, &scan, oid_Pkg_code_class_oid);
  if (error != NO_ERROR)
    {
      return error;
    }

  if (heap_get_class_record (thread_p, oid_Pkg_code_class_oid, &class_record, &scan, PEEK) != S_SUCCESS)
    {
      heap_scancache_end (thread_p, &scan);
      return ER_FAILED;
    }

  error = or_get_attrid (&class_record, attr_name.c_str (), &attrid);
  heap_scancache_end (thread_p, &scan);

  if (error == NO_ERROR && attrid == NULL_ATTRID)
    {
      error = ER_FAILED;
    }

  return error;
}

static int
sp_load_sp_code_attribute_info (THREAD_ENTRY *thread_p)
{
  HEAP_SCANCACHE scan;
  RECDES class_record;
  HEAP_CACHE_ATTRINFO attr_info;
  int error = NO_ERROR;

  if (spcode_Num_attrs != -1)
    {
      // already retrived
      return error;
    }

  OID *sp_code_oid_class = oid_Sp_code_class_oid;
  spcode_Num_attrs = -1;

  if (heap_scancache_quick_start_with_class_oid (thread_p, &scan, sp_code_oid_class) != NO_ERROR)
    {
      return ER_FAILED;
    }
  if (heap_get_class_record (thread_p, sp_code_oid_class, &class_record, &scan, PEEK) != S_SUCCESS)
    {
      heap_scancache_end (thread_p, &scan);
      return ER_FAILED;
    }

  error = heap_attrinfo_start (thread_p, sp_code_oid_class, -1, NULL, &attr_info);
  if (error != NO_ERROR)
    {
      (void) heap_scancache_end (thread_p, &scan);
      return error;
    }

  static const char *sp_code_attr_names[NUM_SP_CODE_ATTR] =
  {
#define MAP_LIST_ITEM(item)     SP_CODE_ATTR_##item,
    SP_CODE_ATTR_LIST
#undef MAP_LIST_ITEM
  };

  for (int attr_idx = 0; attr_idx < NUM_SP_CODE_ATTR; attr_idx++)
    {
      error = or_get_attrid (&class_record, sp_code_attr_names[attr_idx], &spcode_Attrs_id[attr_idx]);
      if (error != NO_ERROR)
	{
	  ASSERT_ERROR ();
	  goto exit_on_error;
	}
      if (spcode_Attrs_id[attr_idx] == NULL_ATTRID)
	{
	  assert (false);
	  error = ER_FAILED;
	  goto exit_on_error;
	}
    }
  spcode_Num_attrs = attr_info.num_values;

  heap_attrinfo_end (thread_p, &attr_info);
  error = heap_scancache_end (thread_p, &scan);

  return error;

exit_on_error:

  heap_attrinfo_end (thread_p, &attr_info);
  (void) heap_scancache_end (thread_p, &scan);

  return error;
}
