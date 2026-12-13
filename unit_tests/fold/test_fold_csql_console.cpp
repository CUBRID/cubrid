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

// What the client half under a csql prints on the client's own stdout (the TRACE lines of UPDATE STATISTICS and of
// triggers, a method's dump): the client process printed it on its terminal, never into the -o file, in the order
// of the statements' own output. A case is one run of csql; its standard output, standard error, exit status and
// -o file are compared with golden/csql_console/ (fold_test_golden.hpp), which a main line install wrote.

#include "fold_test_golden.hpp"

using namespace fold_test;

namespace
{
  const char *SUITE = "csql_console";

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string out_file (const std::string &name)
  {
    return (R ().dir / "tmp" / name).string ();
  }

  // csql with the statements on its standard input; with an -o file when `file` is set
  void csql (const std::string &name, const std::string &statements, bool file)
  {
    std::vector<std::string> args = {"csql", "-u", "dba", "--no-pager"};
    if (file)
      {
	args.insert (args.end (), {"-o", out_file (name + ".file")});
      }
    args.push_back (R ().db);
    golden::tool (R (), SUITE, name, args, statements);
    if (file)
      {
	golden::written_file (R (), SUITE, name, out_file (name + ".file"));
      }
  }
}

class FoldCsqlConsole : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({}, "CREATE TABLE cc1 (a INT, b VARCHAR (20));\n"
				   "INSERT INTO cc1 SELECT ROWNUM, 'v' || MOD (ROWNUM, 7) FROM db_class x, db_class y "
				   "LIMIT 500;\n"
				   "CREATE TABLE cc2 (a INT);\n"
				   "CREATE TABLE cc2_log (a INT);\n"
				   "CREATE TRIGGER cc2_ins AFTER INSERT ON cc2 IF obj.a > 0 "
				   "EXECUTE INSERT INTO cc2_log VALUES (obj.a);\n"
				   "CREATE USER cu1;\n"
				   "GRANT SELECT ON cc1 TO cu1;\n");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

// SET TRACE ON: UPDATE STATISTICS prints its TRACE lines on the client's stdout, the statements' output with them
TEST_F (FoldCsqlConsole, UpdateStatisticsTrace)
{
  const std::string statements = "SET TRACE ON;\nUPDATE STATISTICS ON cc1 WITH FULLSCAN;\n"
				  "UPDATE STATISTICS ON cc1;\nSET TRACE OFF;\n";
  csql ("trace1", statements, false);
  csql ("trace2", statements, true);
}

// SET TRIGGER TRACE ON: the trigger manager's TRACE lines
TEST_F (FoldCsqlConsole, TriggerTrace)
{
  const std::string statements = "SET TRIGGER TRACE ON;\nINSERT INTO cc2 VALUES (1);\nINSERT INTO cc2 VALUES (0);\n";
  csql ("trigger1", statements, false);
  csql ("trigger2", statements, true);
}

// a method of the catalog that dumps to the client's stdout
TEST_F (FoldCsqlConsole, MethodDump)
{
  const std::string statements = "CALL find_user ('CU1') ON CLASS db_user TO u;\nCALL print_authorizations () ON u;\n";
  csql ("method1", statements, false);
  csql ("method2", statements, true);
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fcons"));
}
