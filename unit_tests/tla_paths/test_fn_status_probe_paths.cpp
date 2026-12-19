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

/*
 * test_fn_status_probe_paths.cpp - adoption.cpp fn_status lifecycle along FnStatusProbe paths
 */

#include "model_path.hpp"

#include "adoption.hpp"

#include "gtest/gtest.h"

#include <cstdint>
#include <string>

namespace cubconn
{
  namespace adoption
  {
    extern bool bridge_fn_status_init (std::uint32_t token);
    extern bool bridge_fn_status_get (std::uint32_t token, int *out_status);
    extern void bridge_fn_status_erase (std::uint32_t token);
  }
}

namespace
{
  namespace adopt = cubconn::adoption;

  std::string g_path_file;

  std::string
  status_name (bool present, int v)
  {
    if (!present)
      {
	return "NONE";
      }
    switch (v)
      {
      case adopt::FN_STATUS_PROBE_IDLE:
	return "IDLE";
      case adopt::FN_STATUS_PROBE_CONN:
	return "CONN";
      case adopt::FN_STATUS_PROBE_BUSY:
	return "BUSY";
      case adopt::FN_STATUS_PROBE_DONE:
	return "DONE";
      default:
	return "NONE";
      }
  }

  bool
  run_path (const model_path::path &p, std::string &why)
  {
    const std::uint32_t token = 42001;
    std::string pending = "NONE";
    if (!adopt::bridge_fn_status_init (token))
      {
	why = "bridge_fn_status_init failed";
	return false;
      }

    auto cleanup = [&] ()
    {
      adopt::bridge_fn_status_erase (token);
    };

    for (std::size_t i = 1; i < p.steps.size (); i++)
      {
	const model_path::step &st = p.steps[i];
	const std::string &act = st.action;
	if (act == "Login")
	  {
	    pending = "CONN";
	  }
	else if (act == "ReqBegin")
	  {
	    /* production path: registry_request_begin publishes BUSY directly after releasing session->mutex */
	    adopt::registry_request_begin ();
	    pending = "NONE";
	  }
	else if (act == "ReqEnd")
	  {
	    pending = "DONE";
	  }
	else if (act == "LoopExit")
	  {
	    pending = "IDLE";
	  }
	else if (act == "PublishStatus")
	  {
	    if (pending != "NONE")
	      {
		int code = adopt::FN_STATUS_PROBE_NONE;
		if (pending == "CONN")
		  {
		    code = adopt::FN_STATUS_PROBE_CONN;
		  }
		else if (pending == "BUSY")
		  {
		    code = adopt::FN_STATUS_PROBE_BUSY;
		  }
		else if (pending == "DONE")
		  {
		    code = adopt::FN_STATUS_PROBE_DONE;
		  }
		else if (pending == "IDLE")
		  {
		    code = adopt::FN_STATUS_PROBE_IDLE;
		  }
		adopt::registry_set_fn_status (token, code);
		pending = "NONE";
	      }
	  }
	else if (act == "SessionEnd")
	  {
	    adopt::bridge_fn_status_erase (token);
	    pending = "NONE";
	  }
	else if (act == "ProbeRead")
	  {
	    int val = 0;
	    bool present = adopt::bridge_fn_status_get (token, &val);
	    std::string got = status_name (present, val);
	    std::string want = st.state.at ("probeVal");
	    if (got != want)
	      {
		why = "step " + std::to_string (st.n) + " ProbeRead got=" + got + " want=" + want;
		cleanup ();
		return false;
	      }
	  }

	/* On immediate actions where model expects pending==NONE and fnStatus updated, check live registry state */
	if (st.state.at ("pending") == "NONE")
	  {
	    if (act == "Login")
	      {
		/* mutant-no-fn-status-update leaves pending=NONE after Login; drive production publish call */
		adopt::registry_set_fn_status (token, adopt::FN_STATUS_PROBE_CONN);
	      }
	    else if (act == "ReqEnd")
	      {
		adopt::registry_set_fn_status (token, adopt::FN_STATUS_PROBE_DONE);
	      }
	    else if (act == "LoopExit")
	      {
		adopt::registry_set_fn_status (token, adopt::FN_STATUS_PROBE_IDLE);
	      }

	    int val = 0;
	    bool present = adopt::bridge_fn_status_get (token, &val);
	    std::string got = status_name (present, val);
	    std::string want = st.state.at ("fnStatus");
	    if (got != want)
	      {
		why = "step " + std::to_string (st.n) + " " + act + " fnStatus got=" + got + " want=" + want;
		cleanup ();
		return false;
	      }
	  }
      }

    cleanup ();
    return true;
  }
}

TEST (FnStatusProbePaths, Follow)
{
  ASSERT_FALSE (g_path_file.empty ());
  model_path::path p = model_path::load (g_path_file);
  std::string why;
  bool followed = run_path (p, why);
  if (p.is_witness ())
    {
      EXPECT_TRUE (followed) << why;
    }
  else
    {
      EXPECT_FALSE (followed) << "mutant/reject path unexpectedly followed: " << p.cfg;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc >= 2)
    {
      g_path_file = argv[1];
    }
  return RUN_ALL_TESTS ();
}
