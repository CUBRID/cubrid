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

// The database tasks of CUBRID Manager in libcmdep, which run SQL over CCI on a session the library opens on the
// server's adoption socket. A case runs a script of tasks (cmdep/<case>.script) through the library on a database
// loaded with cmdep/fixture.sql and compares, task by task, the return code, the error text and the name-value
// pairs with golden/cmdep/<case>.out (fold_test_golden.hpp). golden/cmdep.baseline-diff lists the lines by which the
// main line differs: there the tasks used the client library's db_* API.
// FOLD_TEST_CMDEP_LIB names another build of the library to run (the main line's with the fixes of what never worked).

#include "fold_test_golden.hpp"

using namespace fold_test;

namespace
{
  const char *SUITE = "cmdep";

  root &R ()
  {
    return server_environment::instance ();
  }

  fs::path source (const std::string &name)
  {
    return fs::path (env_or ("FOLD_TEST_SOURCE_DIR", "")) / "cmdep" / name;
  }

  // Runs cmdep/<name>.script on this root's database and compares what the tasks returned.
  void tasks (const std::string &name)
  {
    std::string script = read_file (source (name + ".script"));
    golden::replace_all (script, "@DB@", R ().db);
    const fs::path file = R ().dir / "tmp" / (name + ".script");
    std::ofstream (file) << script;
    const std::string lib = env_or ("FOLD_TEST_CMDEP_LIB", (R ().dir / "lib" / "libcmdep.so").string ());
    const auto ran = R ().run_split ({FOLD_CMDEP_RUN, lib, file.string ()}, "", 50);
    ASSERT_EQ (ran.status, 0) << ran.out << ran.err;
    golden::compare (SUITE, name + ".out", ran.out);
  }
}

class FoldCmdep : public ::testing::Test
{
};

// DBA, a user that is not, and a wrong password: the login's authority (isdba / isnotdba) or the server's refusal
TEST_F (FoldCmdep, Login)
{
  tasks ("login");
}

// every user with its groups and the grants it holds, in the order the db_* API gave them
TEST_F (FoldCmdep, Userinfo)
{
  tasks ("userinfo");
}

// the system and the user classes: in OID order for DBA, as the db_class view gives them to a user that is not
TEST_F (FoldCmdep, ClassInfo)
{
  tasks ("class_info");
}

// a class's attributes with their types and defaults, methods, method files, resolutions, constraints, query specs
TEST_F (FoldCmdep, Class)
{
  tasks ("class");
}

TEST_F (FoldCmdep, Triggerinfo)
{
  tasks ("triggerinfo");
}

TEST_F (FoldCmdep, Optimizedb)
{
  tasks ("optimizedb");
}

// users created, changed and dropped; a user that is not DBA changes only what SQL lets it
TEST_F (FoldCmdep, Users)
{
  tasks ("users");
}

TEST_F (FoldCmdep, UpdateAttribute)
{
  tasks ("update_attribute");
}

// the server stopped: the stand-alone helpers read the database, and cubrid optimizedb runs on it. The helpers run one
// right after another, while the PL server of the one before still runs: each prints only what it read, and none dies
// of a message written into that PL server's socket
TEST_F (FoldCmdep, ServerDown)
{
  R ().stop_server ();
  tasks ("server_down");
  ASSERT_NO_FATAL_FAILURE (R ().start_server ());
}

// the library reaches the server without a client library: none is among what it needs
TEST_F (FoldCmdep, NeedsNoClientLibrary)
{
  const auto dynamic = R ().run ({"readelf", "-d", (R ().dir / "lib" / "libcmdep.so").string ()});
  ASSERT_EQ (dynamic.status, 0) << dynamic.output;
  EXPECT_NE (dynamic.output.find ("(NEEDED)"), std::string::npos) << dynamic.output;
  for (const char *client :
       {"libcubridsa", "libcubridcs", "libcascci"
       })
    {
      EXPECT_EQ (dynamic.output.find (client), std::string::npos) << dynamic.output;
    }
}

int
main (int argc, char **argv)
{
  auto *environment = new server_environment ("fcmdep");
  environment->before_start = [] (root &r)
  {
    const auto loaded = r.run ({"csql", "-S", "-u", "dba", "-i", source ("fixture.sql").string (), r.db}, "", 120);
    ASSERT_EQ (loaded.status, 0) << loaded.output;
    ASSERT_EQ (loaded.output.find ("ERROR"), std::string::npos) << loaded.output;
  };
  return run_all (argc, argv, environment);
}
