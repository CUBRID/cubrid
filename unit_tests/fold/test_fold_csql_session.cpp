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

// A name of the largest length works, and one more gives an error: an alias in the text of a plan, a partition, a
// trigger on a column.
TEST (FoldCsqlSession, NamesOfTheLargestLength)
{
  const auto &env = server_environment::instance ();
  const std::string alias (254, 'x'), table (120, 't'), column (254, 'c');
  const auto plan = env.csql ({}, ";plan simple\nselect count (*) from db_class [" + alias + "], db_class b where ["
			      + alias + "].class_name = b.class_name and b.class_name = 'dual';\n");
  EXPECT_EQ (plan.status, 0) << plan.output;
  EXPECT_NE (plan.output.find (alias), std::string::npos) << plan.output;
  EXPECT_EQ (matching_lines (plan.output, " *1 *").size (), 1u) << plan.output;

  // "dba.", the table, "__p__" and the partition take 222 bytes together
  const std::string partition (222 - 4 - table.size () - 5, 'p');
  const auto create = [&table] (const std::string &name)
  {
    return "create table " + table + " (a int) partition by range (a) (partition " + name
	   + " values less than (10), partition q values less than (20));";
  };
  const auto parts = env.csql ({"-c", create (partition) + " insert into " + table + " values (1), (11); alter table "
				+ table + " reorganize partition " + partition + " into (partition r values less than (5), partition "
				+ partition + " values less than (10)); alter table " + table + " drop partition " + partition
				+ "; select count (*) from " + table + "; drop table " + table}, "");
  EXPECT_EQ (parts.output.find ("ERROR"), std::string::npos) << parts.output;
  const auto longer = env.csql ({"-c", create (partition + "p")}, "");
  EXPECT_NE (longer.output.find ("must be less than 223"), std::string::npos) << longer.output;

  const auto trigger = env.csql ({"-c", "create table lt (" + column + " int); create trigger lt_t before update on lt ("
				  + column + ") execute print 'changed'"}, "");
  EXPECT_EQ (trigger.status, 0) << trigger.output;
  const auto shown = env.csql ({}, ";trigger lt_t\n");
  EXPECT_NE (shown.output.find ("(" + column + ")"), std::string::npos) << shown.output;
}

// The locks, the plans and the transactions of every user are for the DBA group.
TEST (FoldCsqlSession, InfoOfOtherSessionsIsForTheDbaGroup)
{
  const auto &env = server_environment::instance ();
  for (const char *what :
       {"lock", "plan", "trantable"
       })
    {
      const auto refused = env.run ({"csql", "-u", "public", env.db}, std::string (";info ") + what + "\n");
      EXPECT_NE (refused.output.find ("DBA"), std::string::npos) << what << ": " << refused.output;
      const auto shown = env.csql ({}, std::string (";info ") + what + "\n");
      EXPECT_EQ (shown.output.find ("ERROR"), std::string::npos) << what << ": " << shown.output;
    }
}

// The conditions and actions of a trigger run also when the session only shows plans at the commit.
TEST (FoldCsqlSession, DeferredTriggerRunsAtEachOptimizationLevel)
{
  const auto &env = server_environment::instance ();
  const auto made = env.csql ({"-c", "create table dt (a int); create table dt_max (m int); insert into dt_max values (100); "
			       "create trigger dt_check deferred insert on dt if (select m from dt_max) < obj.a "
			       "execute invalidate transaction"}, "");
  ASSERT_EQ (made.status, 0) << made.output;
  const auto written = env.csql ({"--no-auto-commit"},
				 "insert into dt values (999);\nset optimization level 2;\ncommit;\n");
  EXPECT_NE (written.output.find ("dt_check"), std::string::npos) << written.output;
  const auto rows = env.csql ({"-c", "select count (*) from dt"}, "");
  EXPECT_EQ (matching_lines (rows.output, " *0 *").size (), 1u) << rows.output;
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new fold_test::server_environment ("fcsql"));
}
