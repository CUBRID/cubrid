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

// Internal BLOB/CLOB values (CBRD-26929) on fold sessions, whose client half does what a CAS or a csql of develop
// does as a client of the server: a JDBC client uploads values and reads them back (java/InternalLob.java); a user
// who may read a view only reads the values of a row through it, since the session keeps the locators the server
// sent it; csql inserts values read from a file through the LOB DML stream, as the server takes no file name from a
// client; unloaddb writes the values into the LOB sidecar beside its object file and loaddb reads them back, again
// through the same files; and a driver below PROTOCOL_V13 is refused, as a CAS refuses it.
// FOLD_TEST_REMOTE=1: loaddb and unloaddb run as tools of another host (fold_test_remote.hpp), whose files the
// server reads and writes through the tool.

#include "fold_test_remote.hpp"
#include "fold_test_wire.hpp"

using namespace fold_test;

namespace
{
  const bool REMOTE = env_or ("FOLD_TEST_REMOTE", "0") == "1";

  root &R ()
  {
    return server_environment::instance ();
  }

  // The observations "name value|..." of a scenario of java/InternalLob.java.
  std::string scenario (const std::string &user, const std::string &mode)
  {
    std::string line;
    for (const auto &l : lines (R ().java_output ("InternalLob", {std::to_string (R ().broker_port), R ().db, user,
				mode
								 })))
      {
	if (l.rfind ("OBS ", 0) == 0)
	  {
	    line += l.substr (4) + "|";
	  }
      }
    return line;
  }

  std::string csql (const std::string &statements)
  {
    const auto r = R ().csql ({"-c", statements}, "");
    EXPECT_EQ (r.status, 0) << statements << "\n" << r.output;
    return r.output;
  }

  // A file of `size` decimal digits that start with `first`.
  std::string digits (const std::string &name, size_t size, char first)
  {
    const fs::path path = R ().dir / "tmp" / name;
    std::string text (size, '0');
    for (size_t i = 0; i < size; i++)
      {
	text[i] = (char) ('0' + (first - '0' + i) % 10);
      }
    fs::create_directories (path.parent_path ());
    std::ofstream (path, std::ios::binary) << text;
    return path.string ();
  }

  // loaddb or unloaddb, in the namespace of another host for the remote run.
  result tool (std::vector<std::string> args, const fs::path &cwd)
  {
    args.push_back (R ().db + (REMOTE ? std::string ("@") + remote::HOST_FROM_NAMESPACE : ""));
    if (REMOTE)
      {
	const std::vector<std::string> inside = {"nsenter", "-U", "-n", "--preserve-credentials", "-t",
						 std::to_string (remote::the_namespace ()), "setpriv", "--bounding-set=-all"
						};
	args.insert (args.begin (), inside.begin (), inside.end ());
      }
    fs::create_directories (cwd);
    return R ().run (args, "", 58, cwd);
  }
}

class FoldInternalLob : public ::testing::Test
{
  protected:
    static void SetUpTestSuite ()
    {
      const auto made = R ().csql ({"-c", "create user u746v; create table tl (id int primary key, b blob, c clob); "
				    "create view vl as select * from tl; grant select on vl to u746v; "
				    "insert into tl values (9, bit_to_blob (X'0102030405'), char_to_clob ('view text'))"}, "");
      ASSERT_EQ (made.status, 0) << made.output;
    }
};

// A JDBC client's values of 1 MB go up as bytes and strings and as streams, and come back the same through the
// stream reads of their locators; CLOB_TO_CHAR reads a stored value.
TEST_F (FoldInternalLob, JdbcValuesGoUpAndComeBack)
{
  EXPECT_EQ (scenario ("dba", "roundtrip"),
	     "insert OK|bytes OK|string OK|stream OK|reader OK|scalar OK|length 1048576 8388608|");
}

// A user who may read the view only reads the content of the values of a row through it: the server sent the
// session their locators. The table itself the user may not read.
TEST_F (FoldInternalLob, ViewReaderReadsTheContent)
{
  EXPECT_EQ (scenario ("u746v", "view"), "blob 0102030405|clob view text|table ERR -494|");
}

// csql's INSERT of values read from a file: the client half streams the file (the server refuses a value that names
// a file from a client), and the server stores what it was sent.
TEST_F (FoldInternalLob, CsqlInsertsValuesFromAFile)
{
  const std::string file = digits ("lob746.txt", 100000, '0');
  csql ("insert into tl values (3, blob_from_file ('" + file + "'), clob_from_file ('" + file + "'))");
  const std::string out = csql ("select length (c), bit_length (b), substr (clob_to_char (c), 50001, 10) from tl "
				"where id = 3");
  EXPECT_NE (out.find ("100000"), std::string::npos) << out;
  EXPECT_NE (out.find ("800000"), std::string::npos) << out;
  EXPECT_NE (out.find ("'0123456789'"), std::string::npos) << out;
}

// unloaddb writes the values into the LOB sidecar beside its object file and loaddb reads them back. The second
// round unloads other values into the same files, and loads those.
TEST_F (FoldInternalLob, UnloadAndLoadThroughTheSidecar)
{
  const fs::path dir = R ().dir / "tmp" / "unl746";
  const std::string objects = (dir / (R ().db + "_objects")).string ();
  fs::create_directories (dir);
  std::ofstream (dir / "classes") << "tl\n";
  for (int round = 1; round <= 2; round++)
    {
      const size_t size = 70000 * (size_t) round;
      const std::string file = digits ("round" + std::to_string (round), size, (char) ('0' + round));
      csql ("delete from tl where id = 4; insert into tl values (4, blob_from_file ('" + file + "'), "
	    "clob_from_file ('" + file + "'))");
      // the prefix is given: by default it is the database argument, db@host in the remote run
      const auto unloaded = tool ({"cubrid", "unloaddb", "-C", "-u", "dba", "-d", "-O", dir.string (),
				   "--output-prefix=" + R ().db, "-i", (dir / "classes").string (), "--input-class-only"
				  }, dir);
      ASSERT_EQ (unloaded.status, 0) << unloaded.output;
      ASSERT_TRUE (fs::exists (dir / (R ().db + "_lob"))) << unloaded.output;
      csql ("delete from tl");
      const auto loaded = tool ({"cubrid", "loaddb", "-C", "-u", "dba", "-d", objects}, dir);
      ASSERT_EQ (loaded.status, 0) << loaded.output;
      const std::string out = csql ("select length (c), bit_length (b), substr (clob_to_char (c), 1, 3) from tl "
				    "where id = 4");
      const std::string first = std::string (1, (char) ('0' + round)) + (char) ('0' + (round + 1) % 10)
				+ (char) ('0' + (round + 2) % 10);
      EXPECT_NE (out.find (std::to_string (size)), std::string::npos) << round << "\n" << out;
      EXPECT_NE (out.find (std::to_string (size * 8)), std::string::npos) << round << "\n" << out;
      EXPECT_NE (out.find ("'" + first + "'"), std::string::npos) << round << "\n" << out;
      EXPECT_NE (csql ("select clob_to_char (c) from tl where id = 9").find ("'view text'"), std::string::npos);
    }
}

// A driver below PROTOCOL_V13 cannot read this server's BLOB/CLOB columns: its connection is refused with
// CAS_ER_VERSION and a message an old driver shows (DBMS_ERROR_INDICATOR), as a CAS of develop refuses it.
TEST_F (FoldInternalLob, DriverBelowV13IsRefused)
{
  try
    {
      auto c = wire::connection::to_port (R ().broker_port, 15);
      c.send (std::string ("CUBRK") + std::string ("\x03\x4c\x00\x00\x00", 5));
      ASSERT_EQ (wire::get_be32 (c.read (4), 0), 0u);
      c.send (wire::db_info (R ().db));
      const std::string head = c.read (8);
      const std::string body = c.read (wire::get_be32 (head, 0));
      EXPECT_EQ ((int32_t) wire::get_be32 (body, 0), -2);	// DBMS_ERROR_INDICATOR
      EXPECT_EQ ((int32_t) wire::get_be32 (body, 4), -10016);	// CAS_ER_VERSION
      EXPECT_NE (body.find ("is too old for this server"), std::string::npos) << body.substr (8);
    }
  catch (const std::exception &e)
    {
      FAIL () << e.what ();
    }
}

int
main (int argc, char **argv)
{
  return fold_test::run_all (argc, argv, new server_environment ("filob", root::SESSION_PARAMETERS, [] (const root & r)
  {
    return r.broker_section ("FILOB", 0);
  }));
}
