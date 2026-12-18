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

// A local csql is a session inside the server. These are the statements whose path through that
// session differs from a client process's: the admin connection, a statement the server library
// alone implements, and the schema undo of one session.

#include "fold_test_env.hpp"

using fold_test::matching_lines;
using fold_test::server_environment;

// An admin csql that writes on a standby is taken from DBA only: the session's proof carries the
// DBA group mark (CBRD-28136). Without it the connection ends in ER_AU_DBA_ONLY.
TEST (FoldCsqlSession, AdminWritesOnStandby)
{
  const auto r = server_environment::instance ().csql ({"--sysadm", "--write-on-standby", "-c",
		 "SELECT 'dba-wos' FROM db_root"}, "");
  EXPECT_EQ (r.status, 0) << r.output;
  EXPECT_NE (r.output.find ("dba-wos"), std::string::npos) << r.output;
}

// CREATE / DROP SENSITIVITY LABEL GRADE reach the implementation of the server library.
TEST (FoldCsqlSession, SensitivityLabelGradeCreateAndDrop)
{
  const auto r = server_environment::instance ().csql ({"-c",
		 "SELECT COUNT(*) FROM _db_sensitivity_label_grade; "
		 "CREATE SENSITIVITY LABEL GRADE 'm659g' LEVEL 3; "
		 "SELECT COUNT(*) FROM _db_sensitivity_label_grade; "
		 "DROP SENSITIVITY LABEL GRADE 'm659g'; "
		 "SELECT COUNT(*) FROM _db_sensitivity_label_grade"}, "");
  EXPECT_EQ (r.status, 0) << r.output;
  std::string counts;
  for (const auto &line : matching_lines (r.output, " +[0-9]+ *"))
    {
      counts += line.substr (line.find_first_not_of (' '), line.find_last_not_of (' ') - line.find_first_not_of (' ') + 1);
    }
  EXPECT_EQ (counts, "010") << r.output;
}

// A rolled-back ALTER is undone for the session's next statement, and a committed one is seen:
// the prepared statement answers after each (the schema undo epoch is the session's).
TEST (FoldCsqlSession, PreparedStatementAcrossSchemaUndo)
{
  const auto r = server_environment::instance ().csql ({}, ";autocommit off\n"
		 "DROP TABLE IF EXISTS m659t;\n"
		 "CREATE TABLE m659t (a INT);\n"
		 "COMMIT;\n"
		 "PREPARE s FROM 'SELECT COUNT(*) FROM m659t WHERE a = ?';\n"
		 "EXECUTE s USING 1;\n"
		 "ALTER TABLE m659t ADD COLUMN b INT;\n"
		 "EXECUTE s USING 1;\n"
		 "ROLLBACK;\n"
		 "EXECUTE s USING 1;\n"
		 "ALTER TABLE m659t ADD COLUMN c VARCHAR;\n"
		 "EXECUTE s USING 1;\n"
		 "COMMIT;\n"
		 "EXECUTE s USING 1;\n"
		 "DROP TABLE m659t;\n"
		 "COMMIT;\n");
  EXPECT_EQ (r.status, 0) << r.output;
  EXPECT_EQ (matching_lines (r.output, " *0 *").size (), 5u) << r.output;
  EXPECT_EQ (r.output.find ("ERROR"), std::string::npos) << r.output;
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new fold_test::server_environment ("fcsql"));
}
