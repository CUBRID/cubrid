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
 * tla_tmp.hpp - the CUBRID_TMP of a path test whose servers make adoption sockets (header only)
 *
 * A socket path must fit the 108 bytes of sun_path, and the install's path grows with the worktree's name, so the
 * directory is $HOME/fu/tla/<hash of the test's CUBRID_DATABASES>: short whatever the install, and its own per lane
 * (the install, hence CUBRID_DATABASES, differs) and per test (each test has its own database directory).
 * The directory is removed with what the test's broker leaves in it (its br_session_* socket) when the test ends; one
 * left by an exit that skips it (std::_Exit) is reused by the next run of the same lane and test, since its name is
 * fixed. With per_process, -<pid> is added for tests whose items run side by side.
 */

#ifndef _TLA_TMP_HPP_
#define _TLA_TMP_HPP_

#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <functional>
#include <string>

#include <sys/stat.h>
#include <unistd.h>

namespace tla_tmp
{
  // Makes the directory and sets CUBRID_TMP to it; the caller remove ()s the returned path when its tests end.
  inline std::string
  set_cubrid_tmp (bool per_process)
  {
    const char *home = getenv ("HOME");
    const char *dbs = getenv ("CUBRID_DATABASES");
    char hash[17];
    snprintf (hash, sizeof (hash), "%016zx", std::hash<std::string> {} (dbs != NULL ? dbs : "."));
    std::string dir = std::string (home != NULL ? home : ".") + "/fu";
    (void) mkdir (dir.c_str (), 0700);
    dir += "/tla";
    (void) mkdir (dir.c_str (), 0700);
    dir += std::string ("/") + hash + (per_process ? "-" + std::to_string (getpid ()) : "");
    (void) mkdir (dir.c_str (), 0700);
    setenv ("CUBRID_TMP", dir.c_str (), 1);
    return dir;
  }

  inline void
  remove (const std::string &dir)
  {
    std::error_code ec;
    (void) std::filesystem::remove_all (dir, ec);
  }
}

#endif /* _TLA_TMP_HPP_ */
