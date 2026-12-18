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

// The last item of a run that has a fold item (FIXTURES_CLEANUP of them all): no process carries a root of the
// run directory or an item's environment, and no root is left there. What is found is reported as a failure,
// then ended and removed, so that the next run starts clean. FOLD_TEST_KEEP=1 keeps the roots for reading.

#include "fold_test_env.hpp"

using namespace fold_test;

TEST (FoldNoLeftovers, NothingOfTheRunIsLeft)
{
  const std::string run_dir = env_or ("FOLD_TEST_RUN_DIR", "");
  ASSERT_FALSE (run_dir.empty ());
  const std::string root_mark = "CUBRID=" + run_dir + "/", item_mark = "FOLD_TEST_RUN_DIR=" + run_dir;
  for (const auto &entry : fs::directory_iterator ("/proc"))
    {
      const std::string name = entry.path ().filename ().string ();
      if (name.find_first_not_of ("0123456789") != std::string::npos || std::stoi (name) == getpid ())
	{
	  continue;
	}
      const std::string environment = read_file (entry.path () / "environ");
      for (size_t at = 0; at < environment.size (); at += strlen (environment.c_str () + at) + 1)
	{
	  const std::string variable = environment.c_str () + at;
	  if (variable.rfind (root_mark, 0) == 0 || variable == item_mark)
	    {
	      std::string command = read_file (entry.path () / "cmdline");
	      std::replace (command.begin (), command.end (), '\0', ' ');
	      ADD_FAILURE () << "left: pid " << name << " " << command << variable;
	      kill ((pid_t) std::stoi (name), SIGKILL);
	      break;
	    }
	}
    }
  // the shared memory of the slots' brokers (a broker that was killed leaves it)
  const int base = std::stoi (env_or ("FOLD_TEST_BROKER_BASE", "0")), slots = std::stoi (env_or ("FOLD_TEST_PORT_SLOTS",
		   "0"));
  for (int slot = 0; base > 0 && slot < slots; slot++)
    {
      root of_slot;
      of_slot.broker_port = base + 100 * slot;
      for (int n = 0; n < 10; n++)
	{
	  const std::string id = std::to_string (of_slot.broker_port + 90 + n);
	  if (shmget ((key_t) std::stol (id, nullptr, 16), 0, 0) >= 0)
	    {
	      ADD_FAILURE () << "left: shared memory of a broker, id " << id;
	    }
	}
      of_slot.remove_broker_memory ();
    }
  if (!fs::is_directory (run_dir))
    {
      return;
    }
  std::vector<fs::path> roots;
  for (const auto &entry : fs::directory_iterator (run_dir))
    {
      roots.push_back (entry.path ());
    }
  for (const auto &path : roots)
    {
      ADD_FAILURE () << "left: " << path;
      if (env_or ("FOLD_TEST_KEEP", "0") != "1")
	{
	  std::error_code ignored;
	  fs::remove_all (path, ignored);
	}
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
