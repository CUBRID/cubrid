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

// The plans the planner picks for a driver's session under four confs of the server: test_mode yes
// or no, with the two parallel page thresholds written in cubrid.conf or not. The planner of a
// session runs in the server; its plans are those a CAS of the main line picks under the same conf
// (golden/planner_conf/, and golden/planner_conf.baseline-diff from a main line install). Every
// ctest item is one conf (FOLD_TEST_PLANNER_CONF). The plan is asked through CCI.

#include "fold_test_cci.hpp"
#include "fold_test_golden.hpp"

using namespace fold_test;

namespace
{
  const char *SUITE = "planner_conf";
  const std::vector<std::string> QUERIES =
  {
    "select /*+ recompile */ count(*) from p663s a, p663s b where a.b = b.b",
    "select /*+ recompile */ count(b) from p663s where b > 0",
    "select /*+ recompile */ count(*) from p663s a, p663s b, p663s c where a.b = b.b and b.a = c.a and c.b > 10",
    "select /*+ recompile */ count(*) from p663l a, p663l b where a.b = b.b",
    "select /*+ recompile */ count(b) from p663l where b > 0",
  };

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("FPLAN", 0, "MIN_NUM_APPL_SERVER=2\nMAX_NUM_APPL_SERVER=2\n");
  }

  std::string conf_name ()
  {
    return env_or ("FOLD_TEST_PLANNER_CONF", "");
  }
}

TEST (FoldPlannerConf, PlansOfSessionUnderServerConf)
{
  const std::string conf = conf_name ();
  ASSERT_FALSE (conf.empty ()) << "an item of one conf (FOLD_TEST_PLANNER_CONF)";
  driver d;
  ASSERT_TRUE (d.connect (R ().db, R ().broker_port, "dba", "", "login_timeout=60000"));
  for (const char *statement :
       {"create table p663s (a int primary key, b int)", "create table p663l (a int primary key, b int)",
	"insert into p663s select rownum, rownum from db_class x, db_class y, db_class z limit 50000",
	"insert into p663l select rownum, rownum from db_class x, db_class y, db_class z limit 300000",
	"update statistics on p663s, p663l with fullscan"
       })
    {
      const auto made = d.sql (statement);
      ASSERT_TRUE (made) << statement << ": " << made.message;
    }

  std::string plans;
  for (size_t i = 0; i < QUERIES.size (); i++)
    {
      T_CCI_ERROR error = {};
      const int request = cci_prepare (d.handle (), QUERIES[i].c_str (), CCI_PREPARE_QUERY_INFO, &error);
      ASSERT_GE (request, 0) << QUERIES[i] << ": " << error.err_msg;
      char *plan = nullptr;
      ASSERT_GE (cci_get_query_plan (request, &plan), 0) << QUERIES[i];
      plans += "Q" + std::to_string (i + 1) + ": " + QUERIES[i] + "\n" + (plan != nullptr ? plan : "") + "\n";
      cci_query_info_free (plan);
      cci_close_req_handle (request);
    }
  golden::compare (SUITE, conf + ".plan", plans);
  int parallel_lines = 0;
  for (const auto &line : lines (plans))
    {
      parallel_lines += line.find ("parallel") != std::string::npos;
    }
  golden::compare (SUITE, conf + ".parallel", std::to_string (parallel_lines) + "\n");

  // what the executor does with the small table: the server's own threshold decides
  ASSERT_TRUE (d.sql ("set trace on"));
  ASSERT_TRUE (d.sql (QUERIES[1]));
  const auto trace = d.sql ("show trace");
  ASSERT_TRUE (trace) << trace.message;
  golden::compare (SUITE, conf + ".executor", std::string (trace.value ().find ("parallel workers") != std::string::npos
		   ? "parallel workers\n" : "no parallel workers\n"));
  const auto parameters = R ().run ({"cubrid", "paramdump", "-C", R ().db});
  std::string server;
  for (const auto &line : lines (parameters.output))
    {
      if (line.find ("test_mode=") != std::string::npos || line.find ("parallel_scan_page_threshold=") != std::string::npos
	  || line.find ("parallel_hash_join_page_threshold=") != std::string::npos)
	{
	  server += line + "\n";
	}
    }
  golden::compare (SUITE, conf + ".server", server);
}

int
main (int argc, char **argv)
{
  const std::string conf = conf_name ();
  std::string extra = "session_state_timeout=60\nupdate_use_attribute_references=yes\n";
  extra += conf.rfind ("tm_yes", 0) == 0 ? "test_mode=yes\n" : "test_mode=no\n";
  if (conf.find ("conf16") != std::string::npos)
    {
      extra += "parallel_scan_page_threshold=16\nparallel_hash_join_page_threshold=16\n";
    }
  return fold_test::run_all (argc, argv, new server_environment ("fplan", extra, brokers));
}
