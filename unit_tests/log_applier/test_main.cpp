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

#define CATCH_CONFIG_RUNNER
#include "catch2/catch.hpp"

#include "error_manager.h"
#if defined (SERVER_MODE)
#include "thread_manager.hpp"
#endif /* SERVER_MODE */

int
main (int argc, char *argv[])
{
  /* the modules report overflow and lookup failures through er_set */
  (void) er_init (NULL, ER_NEVER_EXIT);
#if defined (SERVER_MODE)
  /* the applier runs in the server, on threads with a thread entry and its error context */
  THREAD_ENTRY *thread_p = NULL;
  cubthread::initialize (thread_p);
#endif /* SERVER_MODE */

  return Catch::Session ().run (argc, argv);
}
