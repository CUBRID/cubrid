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

// The charset and collation a driver's string bind takes: the client's, from the session's intl_collation, which
// SET NAMES changes. What a session of the server answers is what a CAS of the main line answered
// (golden/string_bind/, written by a run on a main line install). Every ctest item is one conf of the server
// (FOLD_TEST_STRING_BIND_CONF): intl_collation not set, or set in cubrid.conf.

#include "fold_test_cci.hpp"
#include "fold_test_golden.hpp"

using namespace fold_test;

namespace
{
  const char *SUITE = "string_bind";

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("FSBIND", 0, "MIN_NUM_APPL_SERVER=2\nMAX_NUM_APPL_SERVER=2\n");
  }

  std::string conf_name ()
  {
    return env_or ("FOLD_TEST_STRING_BIND_CONF", "");
  }

  // One line per statement: its rows, or its error code.
  std::string line (driver &d, const std::string &statement, const std::vector<std::string> &binds = {})
  {
    const cci_outcome o = d.sql (statement, binds);
    std::string text = statement + " =>";
    if (!o)
      {
	return text + " error " + std::to_string (o.code) + "\n";
      }
    for (const auto &row : o.rows)
      {
	text += " [";
	for (size_t c = 0; c < row.size (); c++)
	  {
	    text += (c > 0 ? "|" : "") + row[c];
	  }
	text += "]";
      }
    return text + "\n";
  }

  // What the bind of `value` takes, and how it compares with a literal of the session's collation.
  std::string probe (driver &d, const std::string &value)
  {
    return line (d, "select charset(?), collation(?), ? = 'ABC', ? < 'b'", {value, value, value, value});
  }

  struct FoldStringBind : public ::testing::Test
  {
    driver d;

    void SetUp () override
    {
      ASSERT_TRUE (d.connect (R ().db, R ().broker_port, "dba", "", "login_timeout=60000"));
    }

    void compare (const std::string &name, const std::string &text)
    {
      golden::compare (SUITE, conf_name () + "." + name, text);
    }
  };
}

// The session's own collation, then the one each SET NAMES gives it.
TEST_F (FoldStringBind, BindTakesSessionCollation)
{
  std::string text = probe (d, "abc");
  for (const char *names :
       {"set names utf8 collate utf8_en_ci", "set names utf8 collate utf8_bin", "set names iso88591"
       })
    {
      text += line (d, names);
      text += probe (d, "abc");
    }
  compare ("collation", text);
}

// A string that is not UTF-8 is refused by a UTF-8 session and taken by an ISO-8859-1 one.
TEST_F (FoldStringBind, InvalidUtf8IsRefused)
{
  const std::string bad ("a\xff\xfe" "b", 4);
  std::string text = line (d, "select length(?)", {bad});
  text += line (d, "set names iso88591");
  text += line (d, "select length(?), charset(?)", {bad, bad});
  compare ("invalid", text);
}

// Several strings of one INSERT, then an array execute (the path of a JDBC executeBatch), into columns of other
// collations than the bind's.
TEST_F (FoldStringBind, StringsOfInsertAndArrayExecute)
{
  std::string text = line (d, "drop table if exists sbind");
  text += line (d,
		"create table sbind (k int, a varchar(20), b varchar(20) collate utf8_en_ci, c char(5) collate utf8_bin)");
  text += line (d, "insert into sbind values (1, ?, ?, ?)", {"Abc", "aBC", "x"});

  T_CCI_ERROR error = {};
  const int request = cci_prepare (d.handle (), "insert into sbind values (?, ?, ?, ?)", 0, &error);
  EXPECT_GE (request, 0) << error.err_msg;
  int keys[3] = {2, 3, 4};
  const char *as[3] = {"b", "C", "d"};
  const char *bs[3] = {"B", "c", "D"};
  const char *cs[3] = {"y", "z", "w"};
  int nulls[3] = {0, 0, 0};
  EXPECT_EQ (cci_bind_param_array_size (request, 3), 0);
  EXPECT_EQ (cci_bind_param_array (request, 1, CCI_A_TYPE_INT, keys, nulls, CCI_U_TYPE_INT), 0);
  EXPECT_EQ (cci_bind_param_array (request, 2, CCI_A_TYPE_STR, as, nulls, CCI_U_TYPE_STRING), 0);
  EXPECT_EQ (cci_bind_param_array (request, 3, CCI_A_TYPE_STR, bs, nulls, CCI_U_TYPE_STRING), 0);
  EXPECT_EQ (cci_bind_param_array (request, 4, CCI_A_TYPE_STR, cs, nulls, CCI_U_TYPE_STRING), 0);
  T_CCI_QUERY_RESULT *result = nullptr;
  const int rows = cci_execute_array (request, &result, &error);
  text += "array execute => " + std::to_string (rows) + "\n";
  if (result != nullptr)
    {
      cci_query_result_free (result, rows);
    }
  cci_close_req_handle (request);

  text += line (d, "select k, a, b, c, collation(a), collation(b) from sbind order by k");
  text += line (d, "select count(*) from sbind where b = ?", {"abc"});
  text += line (d, "select count(*) from sbind where a = ?", {"abc"});
  text += line (d, "drop table sbind");
  compare ("insert", text);
}

int
main (int argc, char **argv)
{
  const std::string conf = conf_name ();
  // (a string the session's charset does not take is refused only when the input is checked)
  std::string extra = "session_state_timeout=60\nintl_check_input_string=yes\n";
  if (conf == "coll_set")
    {
      extra += "intl_collation=utf8_en_ci\n";
    }
  return fold_test::run_all (argc, argv, new server_environment ("fsbind", extra, brokers));
}
