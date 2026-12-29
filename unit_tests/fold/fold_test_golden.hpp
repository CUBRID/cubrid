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
 * fold_test_golden.hpp - what a command tool prints, compared with a kept copy
 *
 * A case is one run of a tool; its standard output, standard error, exit status and the file it
 * wrote are compared with golden/<suite>/<case>.<out|err|rc|file> after the parts that differ from
 * run to run (numbers, addresses, times, the paths of this run, the host name) are replaced.
 * FOLD_TEST_GOLDEN_WRITE=1 writes the files instead of comparing (after a change of the tools'
 * output that is meant; read the diff of golden/ before committing it).
 */

#ifndef _FOLD_TEST_GOLDEN_HPP_
#define _FOLD_TEST_GOLDEN_HPP_

#include "fold_test_env.hpp"

#include <algorithm>

namespace fold_test
{
  namespace golden
  {
    inline void replace_all (std::string &text, const std::string &from, const std::string &to)
    {
      if (from.empty ())
	{
	  return;
	}
      for (size_t at = text.find (from); at != std::string::npos; at = text.find (from, at + to.size ()))
	{
	  text.replace (at, from.size (), to);
	}
    }

    // `text` with everything that differs between two runs replaced; blank lines dropped.
    inline std::string normalize (const root &r, std::string text, bool sorted = false)
    {
      char host[256] = "";
      gethostname (host, sizeof (host) - 1);
      replace_all (text, (r.dir / "tmp").string (), "OUT");
      replace_all (text, r.dir.string (), "ROOT");
      replace_all (text, r.install.string (), "INST");
      replace_all (text, host, "HOST");
      static const std::regex address ("0x[0-9a-fA-F]+");
      static const std::regex date ("(Mon|Tue|Wed|Thu|Fri|Sat|Sun) (Jan|Feb|Mar|Apr|May|Jun|Jul|Aug|Sep|Oct|Nov|Dec) +[0-9]+ "
				    "[0-9:]+ [0-9]+");
      static const std::regex key ("Key: [0-9a-f]{64}");
      static const std::regex timestamp ("^\t(Mon|Tue|Wed|Thu|Fri|Sat|Sun) .*");
      static const std::regex number ("[0-9]+(\\.[0-9]+)?");
      static const std::regex blanks ("[ \t]+");
      static const std::regex dashes ("-{3,}");
      static const std::regex equals ("={3,}");
      static const std::regex hashes ("#{3,}");
      static const std::regex sort_method ("index_sort_method=\"(auto|compare)\" \\(\"(auto|compare)\"\\)");
      std::vector<std::string> kept;
      for (auto line : lines (text))
	{
	  line = std::regex_replace (line, address, "ADDR");
	  line = std::regex_replace (line, timestamp, "\tTIMESTAMP");
	  line = std::regex_replace (line, date, "TIMESTAMP");
	  line = std::regex_replace (line, key, "Key: HEX");
	  // (this parameter's default is another one in a release build)
	  line = std::regex_replace (line, sort_method, "index_sort_method=\"BY_BUILD\" (\"BY_BUILD\")");
	  line = std::regex_replace (line, number, "N");
	  line = std::regex_replace (line, blanks, " ");
	  line = std::regex_replace (line, dashes, "---");
	  line = std::regex_replace (line, equals, "===");
	  line = std::regex_replace (line, hashes, "###");
	  line.erase (line.find_last_not_of (' ') + 1);	// a column padded to a width ends in blanks or not, by a path's length
	  if (line.find_first_not_of (' ') != std::string::npos)
	    {
	      kept.push_back (line);
	    }
	}
      if (sorted)
	{
	  std::sort (kept.begin (), kept.end ());
	}
      std::string out;
      for (const auto &line : kept)
	{
	  out += line + "\n";
	}
      return out;
    }

    // The lines of `text` that `other` lacks, each as "<prefix> <line>" (lines compared as a multiset).
    inline std::vector<std::string> lines_missing_in (const std::string &text, const std::string &other,
	const std::string &prefix)
    {
      std::map<std::string, int> counts;
      for (const auto &line : lines (other))
	{
	  counts[line]++;
	}
      std::vector<std::string> missing;
      for (const auto &line : lines (text))
	{
	  if (counts[line]-- <= 0)
	    {
	      missing.push_back (prefix + " " + line);
	    }
	}
      return missing;
    }

    // Compares `normalized` with golden/<suite>/<name>. Three other modes, by the environment:
    //   FOLD_TEST_GOLDEN_WRITE=1        writes the golden file (the output of this build is the new expectation)
    //   FOLD_TEST_GOLDEN_BASELINE=write the binary runs on an install of the main line, before the tools moved into
    //                                   the server: the lines by which its output differs from the golden files are
    //                                   written to golden/<suite>.baseline-diff ("<name> < line": the golden file
    //                                   alone has it, "<name> > line": the main line alone)
    //   FOLD_TEST_GOLDEN_BASELINE=check the same run must differ from the golden files by exactly those lines
    //   FOLD_TEST_GOLDEN_BASELINE=golden the run on a main line install writes the golden files: what the main line
    //                                   did is the expectation of the fold (a suite with no .baseline-diff)
    // Start the binary itself with CUBRID of that install: a ctest item sets CUBRID to its own build. The main line shows
    // the value a default expression has at that moment (cmdep/class.out), which no list can hold.
    // So golden/<suite>.baseline-diff is the list of what the move changed for a user of the tool, and a run on a
    // main line install shows that it changed nothing else.
    inline void compare (const std::string &suite, const std::string &name, const std::string &normalized)
    {
      const fs::path base = fs::path (env_or ("FOLD_TEST_SOURCE_DIR", "")) / "golden";
      const fs::path file = base / suite / name;
      const std::string kept = fs::exists (file) ? read_file (file) : std::string ();
      const std::string baseline = env_or ("FOLD_TEST_GOLDEN_BASELINE", "");
      if (!baseline.empty () && baseline != "golden")
	{
	  const fs::path list = base / (suite + ".baseline-diff");
	  std::vector<std::string> differs = lines_missing_in (kept, normalized, name + " <");
	  const auto more = lines_missing_in (normalized, kept, name + " >");
	  differs.insert (differs.end (), more.begin (), more.end ());
	  if (baseline == "write")
	    {
	      std::ofstream out (list, std::ios::app);	// one list for the items of a suite: remove it before a write run
	      for (const auto &line : differs)
		{
		  out << line << "\n";
		}
	      return;
	    }
	  std::vector<std::string> allowed;
	  for (const auto &line : lines (read_file (list)))
	    {
	      if (line.rfind (name + " ", 0) == 0)
		{
		  allowed.push_back (line);
		}
	    }
	  std::sort (allowed.begin (), allowed.end ());
	  std::sort (differs.begin (), differs.end ());
	  EXPECT_EQ (differs, allowed) << list;
	  return;
	}
      if (env_or ("FOLD_TEST_GOLDEN_WRITE", "0") == "1" || baseline == "golden")
	{
	  fs::create_directories (file.parent_path ());
	  if (normalized.empty ())
	    {
	      fs::remove (file);
	    }
	  else
	    {
	      std::ofstream (file) << normalized;
	    }
	  return;
	}
      EXPECT_EQ (normalized, kept) << file;
    }

    // Runs the tool and compares what it printed and its exit status. `sorted`: the tool prints in an order
    // that differs from run to run (a hash table), so its lines are compared as a set.
    inline root::split_result tool (const root &r, const std::string &suite, const std::string &name,
				    const std::vector<std::string> &args, const std::string &input = "",
				    bool sorted = false, int seconds = 60)
    {
      const auto ran = r.run_split (args, input, seconds);
      compare (suite, name + ".out", normalize (r, ran.out, sorted));
      compare (suite, name + ".err", normalize (r, ran.err, sorted));
      compare (suite, name + ".rc", std::to_string (ran.status) + "\n");
      return ran;
    }

    // The names in a directory, on one line.
    inline void directory (const root &r, const std::string &suite, const std::string &name, const fs::path &dir)
    {
      std::vector<std::string> names;
      if (fs::exists (dir))
	{
	  for (const auto &entry : fs::directory_iterator (dir))
	    {
	      names.push_back (entry.path ().filename ().string ());
	    }
	}
      std::sort (names.begin (), names.end ());
      std::string all;
      for (const auto &n : names)
	{
	  all += n + " ";
	}
      compare (suite, name + ".files", normalize (r, all));
    }

    // The file a tool wrote with -o.
    inline void written_file (const root &r, const std::string &suite, const std::string &name, const fs::path &file,
			      bool sorted = false)
    {
      compare (suite, name + ".file", normalize (r, read_file (file), sorted));
    }
  }
}

#endif // _FOLD_TEST_GOLDEN_HPP_
