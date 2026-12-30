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
 * test_utility_map.cpp - every function that cub_admin loads by name is exported from the library it loads
 *
 * cub_admin finds the function of a utility with dlsym () and the name in ua_Utility_Map. A function that is declared
 * outside the extern "C" block of utility.h has a mangled name: the build passes and the utility fails when a user runs
 * it. The map is static in util_admin.c, so this file compiles util_admin.c into itself.
 */

#define main cub_admin_main
#include "../../src/executables/util_admin.c"
#undef main

#include <dlfcn.h>

static int
check_symbol (void *library, const char *library_path, const char *name)
{
  if (dlsym (library, name) != NULL)
    {
      return 0;
    }
  fprintf (stderr, "%s does not export %s\n", library_path, name);
  return 1;
}

/* usage: test_utility_map sa|cs <path of the library> */
int
main (int argc, char *argv[])
{
  int n_checked = 0, n_missing = 0;

  if (argc != 3 || (strcmp (argv[1], "sa") != 0 && strcmp (argv[1], "cs") != 0))
    {
      fprintf (stderr, "usage: %s sa|cs <library>\n", argv[0]);
      return EXIT_FAILURE;
    }

  const bool is_sa = strcmp (argv[1], "sa") == 0;
  void *library = dlopen (argv[2], RTLD_NOW | RTLD_LOCAL);
  if (library == NULL)
    {
      fprintf (stderr, "%s\n", dlerror ());
      return EXIT_FAILURE;
    }

  for (const UTIL_MAP *util = ua_Utility_Map; util->utility_index != -1; util++)
    {
      if (util->utility_index == ESTIMATE_DATA || util->utility_index == ESTIMATE_INDEX)
	{
	  /* their functions are not built (ENABLE_UNUSED_FUNCTION) */
	  continue;
	}
      if (util->utility_type == (is_sa ? CS_ONLY : SA_ONLY))
	{
	  continue;
	}
      n_missing += check_symbol (library, argv[2], util->function_name);
      n_checked++;
    }

  n_missing += check_symbol (library, argv[2], UTILITY_INIT_FUNC_NAME);
  n_missing += check_symbol (library, argv[2], UTILITY_USAGE_FUNC_NAME);
  if (is_sa)
    {
      /* cub_admin takes these from the SA library only */
      n_missing += check_symbol (library, argv[2], UTILITY_ADMIN_USAGE_FUNC_NAME);
      n_missing += check_symbol (library, argv[2], UTILITY_ADMIN_VERSION_FUNC_NAME);
    }

  printf ("%s: %d utilities checked, %d symbols missing\n", argv[2], n_checked, n_missing);
  return (n_checked > 0 && n_missing == 0) ? EXIT_SUCCESS : EXIT_FAILURE;
}
