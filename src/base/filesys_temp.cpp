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
 * file_sys.cpp: File System namespace & functionality
 */
#include "filesys_temp.hpp"
#include <filesystem>
#include <stdlib.h>

#ifdef LINUX
#include "porting.h"
#elif WINDOWS
#include <windows.h>
#include <cstdio>
#include <fcntl.h>
#include <io.h>
#endif

#include "environment_variable.h"
#if defined (SERVER_MODE)
#include "memory_segment.h"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define	CUBRID_TMP_ENV	"TMP"
#define PREFIX_LEN      3

namespace
{
  filesys::temp_path_string
  make_temp_path_string (const char *s)
  {
#if defined (SERVER_MODE)
    return filesys::temp_path_string (shmem_heap_id_unlimited (SHMEM_ID_BOOT_CONFIG), s);
#else
    return filesys::temp_path_string (s);
#endif
  }

  filesys::temp_path_string unique_tmp_filename (const char *prefix="cub_") //generates an unique filename in tmp folder
  {
#if defined (SERVER_MODE)
    const cubmem::heap_id hid = shmem_heap_id_unlimited (SHMEM_ID_BOOT_CONFIG);
#endif
    const char *cubrid_tmp = envvar_get (CUBRID_TMP_ENV);
#ifdef LINUX
#if defined (SERVER_MODE)
    filesys::temp_path_string filename (hid,
					cubrid_tmp != nullptr ? cubrid_tmp : std::filesystem::temp_directory_path ().c_str ());
#else
    filesys::temp_path_string filename (cubrid_tmp != nullptr ? cubrid_tmp :
					std::filesystem::temp_directory_path ().u8string ());
#endif

    filename += "/";
    filename += prefix;
    filename += "XXXXXX"; //used with mkstemp()
    //TBD (not necessary yet)
#elif WINDOWS
    char buf[L_tmpnam] = {};
#if defined (SERVER_MODE)
    filesys::temp_path_string filename (hid);
#else
    filesys::temp_path_string filename = "";
#endif
    int ret = -1;

    if (cubrid_tmp != nullptr)
      {
	char pf[PREFIX_LEN];

	snprintf (pf, PREFIX_LEN, "%s", prefix != nullptr ? prefix : "CT");
	ret = GetTempFileName (cubrid_tmp, pf, 0, buf);
      }

    if (ret > 0)
      {
	filename = buf;
      }
    else
      {
	filename = std::tmpnam (buf);
	auto pos = filename.rfind ('\\');
	filename.insert (pos+1, prefix);
      }
#endif

    return filename;
  }
}

//--------------------------------------------------------------------------------
std::pair<filesys::temp_path_string, int> filesys::open_temp_filedes (const char *prefix, int flags)
{
#ifdef LINUX
  char filename[PATH_MAX] = {};
  snprintf (filename, sizeof (filename), "%s", unique_tmp_filename (prefix).c_str());
  auto filedesc = mkostemp (filename, flags);
  return {make_temp_path_string (filename), filedesc};
#else /* WINDOWS */
  auto filename = unique_tmp_filename (prefix);
  auto filedesc = _open (filename.c_str(), _O_CREAT|_O_EXCL|_O_RDWR|flags, _S_IWRITE);
  return {std::move (filename), filedesc};
#endif
}

//--------------------------------------------------------------------------------
std::pair<filesys::temp_path_string, FILE *> filesys::open_temp_file (const char *prefix, const char *mode, int flags)
{
#ifdef LINUX
  char filename[PATH_MAX] = {};
  snprintf (filename, sizeof (filename), "%s", unique_tmp_filename (prefix).c_str());
  auto filedesc = mkostemp (filename, flags);
  FILE *fileptr = fdopen (filedesc, mode);
  return {make_temp_path_string (filename), fileptr};
#else /* WINDOWS */
  auto filename = unique_tmp_filename (prefix);
  auto *fileptr = fopen (filename.c_str(), mode);
  return {std::move (filename), fileptr};
#endif
}

filesys::temp_path_string filesys::temp_directory_path (void)
{
  const char *cubrid_tmp = envvar_get (CUBRID_TMP_ENV);
  if (cubrid_tmp != nullptr)
    {
      return make_temp_path_string (cubrid_tmp);
    }
#ifdef WINDOWS
  return make_temp_path_string (std::filesystem::temp_directory_path ().u8string ().c_str ());
#else
  return make_temp_path_string (std::filesystem::temp_directory_path ().c_str ());
#endif
}
