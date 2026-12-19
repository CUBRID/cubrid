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

// Query replacement with a BIND_MAP that moves the binds (#712): the bind vector the rule's mapping builds is the
// session's own. Sessions of one broker run the rule at once, each with values only it binds; a row that carries
// another session's value is a vector the sessions shared (the CAS process had one, the server has one per thread).

#include "fold_test_cci.hpp"

#include <atomic>
#include <mutex>
#include <fstream>
#include <thread>

using namespace fold_test;

namespace
{
  const int SESSIONS = 4;
  const int LOOPS = 2000;

  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    const fs::path rules = r.dir / "qr";
    fs::create_directories (rules / ("dba@" + r.db));
    std::ofstream (rules / ("dba@" + r.db) / "swap.rule")
	<< "ORIG\nSELECT ? || 'x', ? || 'y' FROM db_root\nEND\n"
	<< "REPLACE\nSELECT ? || 'y', ? || 'x' FROM db_root\nEND\n"
	<< "BIND_MAP = 1:2, 2:1\n";
    return r.broker_section ("QR", 0, "MIN_NUM_APPL_SERVER=4\nMAX_NUM_APPL_SERVER=8\nQUERY_REPLACE_RULE=" + rules.string ()
			     + "\n");
  }
}

TEST (FoldQueryReplace, BindMapOfSessionsAtOnce)
{
  std::atomic<int> wrong (0), errors (0), checked (0), swapped (0);
  std::mutex sample_mutex;
  std::string sample;
  std::vector<std::thread> threads;

  for (int s = 0; s < SESSIONS; s++)
    {
      threads.emplace_back ([ &, s] ()
      {
	driver d;
	if (d.connect (R ().db, R ().broker_port).code != 0)
	  {
	    errors++;
	    return;
	  }
	for (int i = 0; i < LOOPS; i++)
	  {
	    const std::string a = "s" + std::to_string (s) + "a" + std::to_string (i);
	    const std::string b = "s" + std::to_string (s) + "b" + std::to_string (i);
	    const auto out = d.sql ("SELECT ? || 'x', ? || 'y' FROM db_root", {a, b});
	    if (out.code != 0 || out.rows.size () != 1 || out.rows[0].size () != 2)
	      {
		errors++;
		continue;
	      }
	    checked++;
	    const auto &row = out.rows[0];
	    if (row[0] == b + "y" && row[1] == a + "x")
	      {
		swapped++;	// the rule ran with this session's binds
	      }
	    else if (! (row[0] == a + "x" && row[1] == b + "y"))
	      {
		wrong++;
		std::lock_guard<std::mutex> lock (sample_mutex);
		if (sample.size () < 2000)
		  {
		    sample += "session " + std::to_string (s) + " loop " + std::to_string (i) + " bound (" + a + ", " + b
			      + ") got (" + row[0] + ", " + row[1] + ")\n";
		  }
	      }
	  }
      });
    }
  for (auto &t : threads)
    {
      t.join ();
    }
  std::cout << "checked=" << checked << " swapped=" << swapped << " wrong=" << wrong << " errors=" << errors
	    << "\n" << sample << std::flush;
  EXPECT_GT (swapped.load (), 0) << "the rule never ran";
  EXPECT_EQ (wrong.load (), 0);
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("fqrep", root::SESSION_PARAMETERS, brokers));
}
