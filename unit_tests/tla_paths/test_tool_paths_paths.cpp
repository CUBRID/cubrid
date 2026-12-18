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
 * test_tool_paths_paths.cpp - the file operation a thin loaddb / unloaddb does for the server of another host,
 *                             driven along the paths of ToolPaths
 *
 * The spec (tooling repository docs/tla/CBRD-27430-files, ToolPaths.tla) is a decision table: for a utility, an
 * operation and what the path is to the tool's command line, the tool does the operation or refuses it. All of it
 * is code of the tool's process, so this test is linked to the tool's library and has no step site: a path is the
 * state Init chose and one Decide. The test builds the command line's files in a directory of its own, installs the
 * utility's path check (loaddb_thin_file, unloaddb_thin_file) and sends the operation to wire_file_op () as the
 * chunk loop of the tool does for a file operation frame.
 *   util    the checker of a thin loaddb or of a thin unloaddb
 *   cls     input: loaddb's object file, unloaddb's class list; listed: a file loaddb's list of schema files names;
 *           output: a name with unloaddb's output prefix in its output directory; hash: the path of --hash-file;
 *           config: unloaddb.cfg of the directory; other: a file no argument names
 *   op      read: open for reading; write: open for writing (hash: create-check); remove: remove (hash: the
 *           create-check, which removes the name it created; the tool takes no other operation on that path)
 *   verdict done: the operation's result is not an error and the file shows it; refused: EACCES and the file is as
 *           it was
 *   - a witness path must be followed;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code: its verdict
 *     differs. The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "cas_protocol.h"
#include "csql_wire.h"
#include "load_common.hpp"

#include "gtest/gtest.h"

#include <cerrno>
#include <fcntl.h>
#include <fstream>
#include <sys/stat.h>
#include <unistd.h>

// csql_wire.c, load_db.c, unloaddb.c, under CUBRID_UNIT_TEST_ENABLED
extern int bridge_wire_file_op (int op, int handle, int arg1, int arg2, off_t offset, const char *body, int body_size,
				char *answer, int *answer_size);
extern CSQL_WIRE_FILE_CHECKER bridge_loaddb_thin_file_checker (const cubload::load_args *args);
extern CSQL_WIRE_FILE_CHECKER bridge_unloaddb_thin_file_checker (char *input, const char *dirname, char *prefix,
    char *hash);

namespace
{
  std::string g_path_file;
  const char CONTENT[] = "as it was\n";

  bool exists (const std::string &file)
  {
    struct stat st;
    return stat (file.c_str (), &st) == 0;
  }

  std::string content (const std::string &file)
  {
    std::ifstream in (file);
    return std::string ((std::istreambuf_iterator<char> (in)), std::istreambuf_iterator<char> ());
  }

  void put (const std::string &file, const std::string &text)
  {
    std::ofstream out (file);
    out << text;
  }

  class tool_paths_driver
  {
    public:
      explicit tool_paths_driver (const model_path::path &p)
	: m_path (p)
      {
	char dir[] = "tool_paths.XXXXXX";
	m_dir = mkdtemp (dir) != NULL ? dir : "";
	if (m_dir.empty ())
	  {
	    return;
	  }
	(void) mkdir ((m_dir + "/out").c_str (), 0700);
	// loaddb's command line: an object file and a list of schema files that names one file of its directory
	m_file["loaddb.input"] = m_dir + "/objects";
	m_file["loaddb.listed"] = m_dir + "/schema_1";
	m_file["loaddb.other"] = m_dir + "/other";
	m_list = m_dir + "/schema_list";
	put (m_list, "schema_1\n");
	// unloaddb's: a class list, an output directory and prefix, a hash file
	m_file["unloaddb.input"] = m_dir + "/classes";
	m_file["unloaddb.output"] = m_dir + "/out/pfx_objects";
	m_file["unloaddb.hash"] = m_dir + "/hash";
	m_file["unloaddb.config"] = m_dir + "/unloaddb.cfg";
	m_file["unloaddb.other"] = m_dir + "/other";
	for (const auto &f : m_file)
	  {
	    if (f.first != "unloaddb.hash" && f.first != "unloaddb.output")
	      {
		put (f.second, CONTENT);
	      }
	  }
	m_load_args.object_file = m_file["loaddb.input"];
	m_load_args.schema_file_list = m_list;
	m_input = m_file["unloaddb.input"];
	m_out_dir = m_dir + "/out";
	m_hash = m_file["unloaddb.hash"];
      }

      ~tool_paths_driver ()
      {
	csql_wire_set_file_checker (NULL);
	if (m_dir.empty ())
	  {
	    return;
	  }
	for (const auto &f : m_file)
	  {
	    (void) unlink (f.second.c_str ());
	  }
	(void) unlink (m_list.c_str ());
	(void) rmdir ((m_dir + "/out").c_str ());
	(void) rmdir (m_dir.c_str ());
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	if (m_dir.empty ())
	  {
	    why = " no directory for the command line's files";
	    return 0;
	  }
	if (m_path.steps.size () != 2 || m_path.steps[1].action != "Decide")
	  {
	    why = " a path of ToolPaths is Init and one Decide";
	    return 0;
	  }
	const std::map<std::string, std::string> &init = m_path.steps[0].state;
	const std::string util = init.at ("util"), op = init.at ("op"), cls = init.at ("cls");
	auto file = m_file.find (util + "." + cls);
	if (file == m_file.end ())
	  {
	    why = " the command line of " + util + " names no " + cls;
	    return 0;
	  }
	if (util == "loaddb")
	  {
	    csql_wire_set_file_checker (bridge_loaddb_thin_file_checker (&m_load_args));
	  }
	else
	  {
	    csql_wire_set_file_checker (bridge_unloaddb_thin_file_checker (&m_input[0], m_out_dir.c_str (), &m_prefix[0],
					&m_hash[0]));
	  }

	if (op == "read" && !exists (file->second))
	  {
	    put (file->second, CONTENT);	// a file the server asks to read is there: only the tool's check decides
	  }
	const std::string verdict = decide (op, cls, file->second, why);
	if (verdict.empty ())
	  {
	    broken = true;
	    return 1;
	  }
	if (verdict != m_path.steps[1].state.at ("verdict"))
	  {
	    why = " " + util + " " + op + " of " + cls + ": the tool's verdict is " + verdict + ", the model's "
		  + m_path.steps[1].state.at ("verdict");
	    return 1;
	  }
	return 2;
      }

      bool broken = false;	// the operation was neither done nor refused: the driver, not the code, left the path

    private:
      // the operation as a file operation frame asks for it; "" when the tool neither did nor refused it
      std::string decide (const std::string &op, const std::string &cls, const std::string &file, std::string &why)
      {
	char answer[16];
	int answer_size = 0;
	const bool was = exists (file);
	const int body_size = (int) file.size () + 1;
	int result;

	if (cls == "hash" && op != "read")
	  {
	    result = bridge_wire_file_op (CAS_CSQL_FILE_CREATE_CHECK, 0, 0, 0, 0, file.c_str (), body_size, answer,
					  &answer_size);
	    if (result == 0 && exists (file))
	      {
		why = " the create-check left the hash file's name";
		return "";
	      }
	  }
	else if (op == "remove")
	  {
	    result = bridge_wire_file_op (CAS_CSQL_FILE_REMOVE, 0, 0, 0, 0, file.c_str (), body_size, answer,
					  &answer_size);
	    if (result == 0 && exists (file))
	      {
		why = " the file is there after its remove";
		return "";
	      }
	  }
	else
	  {
	    const int flags = op == "read" ? CAS_CSQL_FILE_O_READ : CAS_CSQL_FILE_O_WRITE;
	    result = bridge_wire_file_op (CAS_CSQL_FILE_OPEN, 0, flags, 0600, 0, file.c_str (), body_size, answer,
					  &answer_size);
	    if (result >= 0)
	      {
		if (op == "write" && (!exists (file) || !content (file).empty ()))
		  {
		    why = " the file was not created empty by its open for writing";
		    return "";
		  }
		(void) bridge_wire_file_op (CAS_CSQL_FILE_CLOSE, result, 0, 0, 0, NULL, 0, answer, &answer_size);
	      }
	  }
	if (result >= 0)
	  {
	    return "done";
	  }
	if (result != -EACCES)
	  {
	    why = " the operation failed with " + std::to_string (result) + ", neither done nor refused";
	    return "";
	  }
	if (exists (file) != was || (was && content (file) != CONTENT))
	  {
	    why = " a refused operation changed the file";
	    return "";
	  }
	return "refused";
      }

      const model_path::path &m_path;
      std::string m_dir, m_list;
      std::map<std::string, std::string> m_file;	// "<util>.<cls>" -> the path of that class
      cubload::load_args m_load_args;
      std::string m_input, m_out_dir, m_hash, m_prefix = "pfx";
  };
}

TEST (ToolPathsPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;

  std::string why;
  std::size_t followed;
  bool broken;
  {
    tool_paths_driver d (p);
    followed = d.follow (why);
    broken = d.broken;
  }
  EXPECT_FALSE (broken) << p.cfg << ":" << why;

  if (p.is_mutant ())
    {
      // the defect's verdict is not the code's
      EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
      if (followed < p.steps.size ())
	{
	  std::cout << p.cfg << ": the code left the mutant path at step " << p.steps[followed].n << " ("
		    << p.steps[followed].action << "):" << why << std::endl;
	}
    }
  else
    {
      EXPECT_EQ (followed, p.steps.size ()) << p.cfg << ": diverged at step "
					    << (followed < p.steps.size () ? p.steps[followed].n : 0) << ":" << why;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_tool_paths_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
