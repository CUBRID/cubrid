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

// Request-path parity checks (#683): result first page, multi-page forward and scrollable cursors,
// interleaved results, generated keys, holdable results across commits, request body buffers around
// and over 64 KB, mixed-type/batch/session-variable/routine string binds, RO/RW commits with unique
// violation and rollback, and concurrent DDL/index changes across sessions. Expected OBS lines are
// the develop CAS baseline's.

#include "fold_test_env.hpp"

using namespace fold_test;

namespace
{
  root &R ()
  {
    return server_environment::instance ();
  }

  std::string brokers (const root &r)
  {
    return r.broker_section ("O683", 0, "MIN_NUM_APPL_SERVER=5\nMAX_NUM_APPL_SERVER=5\nKEEP_CONNECTION=AUTO\n");
  }

  std::string run_group (const std::string &group)
  {
    return R ().java_output ("RequestPath", {std::to_string (R ().broker_port), R ().db, group}, 120);
  }

  class FoldRequestPath : public ::testing::Test
  {
    protected:
      static void SetUpTestSuite ()
      {
	const std::string out = run_group ("setup");
	ASSERT_NE (out.find ("DONE"), std::string::npos) << out;
      }
  };
}

TEST_F (FoldRequestPath, ResultPagesScrollAndHoldable)
{
  const std::string out = run_group ("results");
  EXPECT_NE (out.find ("OBS c1: rows=300 hash=-8015089945702297722"), std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c2 forward: rows=6000 hash=-6728764798659124149"), std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c2 scroll: 0,4999,0,5999,5998,90,5999,0"), std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c3: rows=0"), std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c4: hash=8288663818022719718"), std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c5: 1 2 3 4 5 | 5 5 k4"), std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c11: rows=3000 hash=-5056468741862730850"), std::string::npos) << out;
  EXPECT_NE (out.find ("DONE"), std::string::npos) << out;
}

TEST_F (FoldRequestPath, BuffersBindsAndRoutineArgs)
{
  const std::string out = run_group ("buffers");
  EXPECT_NE (out.find ("OBS c6: 10:true 1000:true 65000:true 65536:true 70000:true 12:true 300000:true 2000:true 65530:true 1:true"),
	     std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c7: matched=60/60"), std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c8: 1688415355 1136521852 3071641 -1916245636 | batch=40 var=-186448369 n=40 batch139"),
	     std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c12: -578623371 1157639334 849344767 inline#9"), std::string::npos) << out;
  EXPECT_NE (out.find ("DONE"), std::string::npos) << out;
}

TEST_F (FoldRequestPath, CommitsAndConcurrentSchemaChanges)
{
  const std::string out = run_group ("txddl");
  EXPECT_NE (out.find ("OBS c9: 100 dup=-670 after-rollback=100 upd-dup=-670 final=100/100 w0 w99"),
	     std::string::npos) << out;
  EXPECT_NE (out.find ("OBS c10: 2:-6338224210353637674 3:-2321982097601886627 4:-8494293104047642920 | 5 d2"),
	     std::string::npos) << out;
  EXPECT_NE (out.find ("DONE"), std::string::npos) << out;
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv,
			     new server_environment ("fo683",
						     std::string (root::SESSION_PARAMETERS) + "stored_procedure=yes\n",
						     brokers));
}
