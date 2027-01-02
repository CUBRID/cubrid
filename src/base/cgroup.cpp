/*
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
 * cgroup.cpp - get information about cgroup
 */

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <limits>

#include "filesys_parser.hpp"
#include "cgroup.hpp"

// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

namespace os::cgroup
{
  namespace
  {
    std::string_view strip_newline (char *buf)
    {
      std::size_t len = std::strlen (buf);
      while (len > 0 && (buf[len - 1] == '\n' || buf[len - 1] == '\r'))
	{
	  len--;
	}
      return std::string_view (buf, len);
    }

    bool read_first_token (const char *file_path, char *buf, std::size_t buf_size, std::string_view &token)
    {
      FILE *fp = std::fopen (file_path, "r");
      if (fp == nullptr)
	{
	  return false;
	}
      bool ok = (std::fgets (buf, static_cast<int> (buf_size), fp) != nullptr);
      std::fclose (fp);
      if (!ok)
	{
	  return false;
	}
      std::string_view sv = strip_newline (buf);
      std::size_t start = sv.find_first_not_of (" \t");
      if (start == std::string_view::npos)
	{
	  return false;
	}
      std::size_t end = sv.find_first_of (" \t", start);
      token = (end == std::string_view::npos) ? sv.substr (start) : sv.substr (start, end - start);
      return !token.empty ();
    }
  }

  std::optional<std::filesystem::path> mountpoint_v2 (std::filesystem::path *root)
  {
    FILE *file = std::fopen (path::proc_mountinfo, "r");
    std::size_t separator, whitespace;
    char buf[4096];

    if (file == nullptr)
      {
	/* _er_log_debug (ARG_FILE_LINE, "failed to open %s: %s\n", path::proc_mountinfo, strerror (errno)); */
	return std::nullopt;
      }

    while (std::fgets (buf, sizeof (buf), file) != nullptr)
      {
	std::string_view line = strip_newline (buf);
	separator = line.find (" - ");
	if (separator == std::string_view::npos)
	  {
	    continue;
	  }

	whitespace = line.find (' ', separator + 3);
	if (whitespace == std::string_view::npos)
	  {
	    continue;
	  }

	std::string_view name = line.substr (separator + 3, whitespace - (separator + 3));
	if (name.empty () || name != "cgroup2")
	  {
	    continue;
	  }

	auto vec = parser::string_to_vector (line.substr (0, separator), ' ');
	if (vec.size () > 4)
	  {
	    if (root)
	      {
		*root = vec[3].c_str ();
	      }
	    std::fclose (file);
	    return std::filesystem::path (vec[4].c_str ());
	  }
	std::fclose (file);
	return std::nullopt;
      }

    std::fclose (file);
    return std::nullopt;
  }

  std::optional<std::filesystem::path> relative_v2 ()
  {
    FILE *file = std::fopen (path::proc_cgroup, "r");
    char buf[4096];

    if (file == nullptr)
      {
	/* _er_log_debug (ARG_FILE_LINE, "failed to open %s: %s\n", path::proc_cgroup, strerror (errno)); */
	return std::nullopt;
      }

    while (std::fgets (buf, sizeof (buf), file) != nullptr)
      {
	std::string_view line = strip_newline (buf);
	auto vec = parser::string_to_vector (line, ':');
	if (vec.size () <= 2)
	  {
	    continue;
	  }
	if (vec[0].compare ("0"))
	  {
	    continue;
	  }
	std::fclose (file);
	return std::filesystem::path (vec[2].c_str ());
      }

    std::fclose (file);
    return std::nullopt;
  }

  std::optional<std::filesystem::path> mountpoint_v1 (std::string_view controller, std::filesystem::path *root)
  {
    FILE *file = std::fopen (path::proc_mountinfo, "r");
    std::size_t separator;
    char buf[4096];

    if (file == nullptr)
      {
	/* _er_log_debug (ARG_FILE_LINE, "failed to open %s: %s\n", path::proc_mountinfo, strerror (errno)); */
	return std::nullopt;
      }

    while (std::fgets (buf, sizeof (buf), file) != nullptr)
      {
	std::string_view line = strip_newline (buf);
	separator = line.find (" - ");
	if (separator == std::string_view::npos)
	  {
	    continue;
	  }

	/* fields after " - ": <fstype> <mount source> <super options> */
	auto post = parser::string_to_vector (line.substr (separator + 3), ' ');
	if (post.size () < 3)
	  {
	    continue;
	  }

	if (post[0].compare ("cgroup"))
	  {
	    continue;
	  }

	auto options = parser::string_to_vector (post[post.size () - 1].view (), ',');
	bool found = false;
	for (const auto &option : options)
	  {
	    if (!option.compare (controller))
	      {
		found = true;
		break;
	      }
	  }
	if (!found)
	  {
	    continue;
	  }

	auto vec = parser::string_to_vector (line.substr (0, separator), ' ');
	if (vec.size () > 4)
	  {
	    if (root)
	      {
		*root = vec[3].c_str ();
	      }
	    std::fclose (file);
	    return std::filesystem::path (vec[4].c_str ());
	  }
	std::fclose (file);
	return std::nullopt;
      }

    std::fclose (file);
    return std::nullopt;
  }

  namespace
  {
    std::filesystem::path remove_mount_root (const std::filesystem::path &relative, const std::filesystem::path &root)
    {
      std::filesystem::path normalized_relative = relative.relative_path ().lexically_normal ();
      std::filesystem::path normalized_root = root.relative_path ().lexically_normal ();
      std::filesystem::path result;
      auto relative_it = normalized_relative.begin ();
      auto root_it = normalized_root.begin ();

      for (; relative_it != normalized_relative.end () && root_it != normalized_root.end (); ++relative_it, ++root_it)
	{
	  if (*relative_it != *root_it)
	    {
	      return normalized_relative;
	    }
	}

      if (root_it != normalized_root.end ())
	{
	  return normalized_relative;
	}

      for (; relative_it != normalized_relative.end (); ++relative_it)
	{
	  result /= *relative_it;
	}

      return result;
    }

    std::filesystem::path make_path (const std::filesystem::path &mountpoint,
				     const std::optional<std::filesystem::path> &relative, const std::filesystem::path &root)
    {
      std::filesystem::path path;

      if (!relative)
	{
	  return mountpoint;
	}

      path = remove_mount_root (*relative, root);
      if (path.empty ())
	{
	  return mountpoint;
	}

      return mountpoint / path;
    }
  }

  std::optional<std::filesystem::path> relative_v1 (std::string_view controller)
  {
    FILE *file = std::fopen (path::proc_cgroup, "r");
    char buf[4096];

    if (file == nullptr)
      {
	/* _er_log_debug (ARG_FILE_LINE, "failed to open %s: %s\n", path::proc_cgroup, strerror (errno)); */
	return std::nullopt;
      }

    while (std::fgets (buf, sizeof (buf), file) != nullptr)
      {
	std::string_view line = strip_newline (buf);
	/* format: <hierarchy-id>:<controller-list>:<cgroup-path> */
	auto vec = parser::string_to_vector (line, ':');
	if (vec.size () <= 2)
	  {
	    continue;
	  }

	auto controllers = parser::string_to_vector (vec[1].view (), ',');
	for (const auto &name : controllers)
	  {
	    if (!name.compare (controller))
	      {
		std::fclose (file);
		return std::filesystem::path (vec[2].c_str ());
	      }
	  }
      }

    std::fclose (file);
    return std::nullopt;
  }

  namespace cpu
  {
    std::optional<double> max_v2 (std::filesystem::path path)
    {
      std::filesystem::path file_path = path / "cpu.max";
      FILE *file = std::fopen (file_path.c_str (), "r");
      char first[64];
      double quota, period = 0;

      if (file == nullptr)
	{
	  return std::nullopt;
	}

      int n = std::fscanf (file, "%63s %lf", first, &period);
      std::fclose (file);
      if (n != 2 || period <= 0)
	{
	  return std::nullopt;
	}

      if (std::strcmp (first, "max") == 0)
	{
	  return std::numeric_limits<double>::max ();
	}

      quota = std::atof (first);
      if (quota > 0)
	{
	  return quota / period;
	}
      return std::nullopt;
    }

    std::optional<cubmem::set<std::size_t>> effective_v2 (std::filesystem::path path)
    {
      std::filesystem::path file_path = path / "cpuset.cpus.effective";
      char buf[4096];
      std::string_view line;

      if (!read_first_token (file_path.c_str (), buf, sizeof (buf), line))
	{
	  /* _er_log_debug (ARG_FILE_LINE, "the file %s is empty.\n", path.c_str ()); */
	  return std::nullopt;
	}
      return parser::range_set_to_set<std::size_t> (line);
    }

    context quota_v2 ()
    {
      std::optional<std::filesystem::path> mountpoint, relative;
      std::optional<cubmem::set<std::size_t>> effective;
      std::optional<double> max;
      std::filesystem::path path, root;
      bool flag = true;
      context ctx;

      mountpoint = cgroup::mountpoint_v2 (&root);
      if (!mountpoint)
	{
	  return ctx;
	}
      relative = cgroup::relative_v2 ();
      path = make_path (*mountpoint, relative, root);

      while (path != mountpoint || flag)
	{
	  max = max_v2 (path);
	  if (max)
	    {
	      if (ctx.max)
		{
		  if (*ctx.max > *max)
		    {
		      ctx.max = *max;
		    }
		}
	      else
		{
		  ctx.max = *max;
		}
	    }

	  effective = effective_v2 (path);
	  if (effective && !effective->empty ())
	    {
	      if (ctx.effective && !ctx.effective->empty ())
		{
		  ctx.effective = parser::intersection (*ctx.effective, *effective);
		}
	      else
		{
		  ctx.effective = std::move (effective);
		}
	    }

	  if (path != mountpoint)
	    {
	      path = path.parent_path ();
	    }
	  else
	    {
	      flag = false;
	    }
	}

      return ctx;
    }

    std::optional<double> max_v1 (std::filesystem::path path)
    {
      std::filesystem::path quota_path = path / "cpu.cfs_quota_us";
      std::filesystem::path period_path = path / "cpu.cfs_period_us";
      FILE *quota_file = std::fopen (quota_path.c_str (), "r");
      FILE *period_file = std::fopen (period_path.c_str (), "r");
      double quota = 0, period = 0;

      if (quota_file == nullptr || period_file == nullptr)
	{
	  if (quota_file != nullptr)
	    {
	      std::fclose (quota_file);
	    }
	  if (period_file != nullptr)
	    {
	      std::fclose (period_file);
	    }
	  return std::nullopt;
	}

      int nq = std::fscanf (quota_file, "%lf", &quota);
      int np = std::fscanf (period_file, "%lf", &period);
      std::fclose (quota_file);
      std::fclose (period_file);

      if (nq != 1 || np != 1 || period <= 0)
	{
	  return std::nullopt;
	}

      if (quota < 0)
	{
	  /* a quota of -1 means "no limit" in cgroup v1 */
	  return std::numeric_limits<double>::max ();
	}
      if (quota > 0)
	{
	  return quota / period;
	}
      return std::nullopt;
    }

    std::optional<cubmem::set<std::size_t>> effective_v1 (std::filesystem::path path)
    {
      char buf[4096];
      std::string_view line;

      std::filesystem::path eff_path = path / "cpuset.effective_cpus";
      if (!read_first_token (eff_path.c_str (), buf, sizeof (buf), line))
	{
	  std::filesystem::path cpus_path = path / "cpuset.cpus";
	  if (!read_first_token (cpus_path.c_str (), buf, sizeof (buf), line))
	    {
	      return std::nullopt;
	    }
	}

      return parser::range_set_to_set<std::size_t> (line);
    }

    context quota_v1 ()
    {
      std::optional<std::filesystem::path> mountpoint, relative;
      std::optional<cubmem::set<std::size_t>> effective;
      std::optional<double> max;
      std::filesystem::path path, root;
      bool flag = true;
      context ctx;

      /* cpu controller: CFS bandwidth limit (cpu.cfs_quota_us / cpu.cfs_period_us) */
      mountpoint = mountpoint_v1 ("cpu", &root);
      if (mountpoint)
	{
	  relative = relative_v1 ("cpu");
	  path = make_path (*mountpoint, relative, root);

	  flag = true;
	  while (path != mountpoint || flag)
	    {
	      max = max_v1 (path);
	      if (max)
		{
		  if (ctx.max)
		    {
		      if (*ctx.max > *max)
			{
			  ctx.max = *max;
			}
		    }
		  else
		    {
		      ctx.max = *max;
		    }
		}

	      if (path != mountpoint)
		{
		  path = path.parent_path ();
		}
	      else
		{
		  flag = false;
		}
	    }
	}

      /* cpuset controller: effective cpus (cpuset.effective_cpus, or cpuset.cpus on older v1) */
      mountpoint = mountpoint_v1 ("cpuset", &root);
      if (mountpoint)
	{
	  relative = relative_v1 ("cpuset");
	  path = make_path (*mountpoint, relative, root);

	  flag = true;
	  while (path != mountpoint || flag)
	    {
	      effective = effective_v1 (path);
	      if (effective && !effective->empty ())
		{
		  if (ctx.effective && !ctx.effective->empty ())
		    {
		      ctx.effective = parser::intersection (*ctx.effective, *effective);
		    }
		  else
		    {
		      ctx.effective = std::move (effective);
		    }
		}

	      if (path != mountpoint)
		{
		  path = path.parent_path ();
		}
	      else
		{
		  flag = false;
		}
	    }
	}

      return ctx;
    }

    context quota ()
    {
      /* prefer cgroup v2 (unified hierarchy); fall back to v1 (legacy / hybrid setups) */
      context ctx = quota_v2 ();
      if (ctx.max && ctx.effective)
	{
	  return ctx;
	}

      context v1 = quota_v1 ();
      if (!ctx.max)
	{
	  ctx.max = v1.max;
	}
      if (!ctx.effective)
	{
	  ctx.effective = std::move (v1.effective);
	}
      return ctx;
    }
  }

  namespace memory
  {
    static std::optional<std::uint64_t> read_limit_file (const std::filesystem::path &file_path)
    {
      char buf[128];
      std::string_view token;
      if (!read_first_token (file_path.c_str (), buf, sizeof (buf), token) || token == "max")
	{
	  return std::nullopt;
	}
      char *endp = nullptr;
      unsigned long long val = std::strtoull (buf, &endp, 10);
      if (endp == buf || val == 0)
	{
	  return std::nullopt;
	}
      return static_cast<std::uint64_t> (val);
    }

    static std::optional<std::uint64_t> walk_min (const std::filesystem::path &mountpoint,
	const std::optional<std::filesystem::path> &relative, const std::filesystem::path &root, const char *filename)
    {
      std::filesystem::path path = make_path (mountpoint, relative, root);
      std::optional<std::uint64_t> best;
      bool flag = true;
      while (path != mountpoint || flag)
	{
	  auto v = read_limit_file (path / filename);
	  if (v && (!best || *v < *best))
	    {
	      best = *v;
	    }
	  if (path == mountpoint)
	    {
	      flag = false;
	    }
	  else
	    {
	      std::filesystem::path parent = path.parent_path ();
	      if (parent == path)
		{
		  break;
		}
	      path = parent;
	    }
	}
      return best;
    }

    std::optional<std::uint64_t> limit ()
    {
      std::filesystem::path root;
      if (auto mp = cgroup::mountpoint_v2 (&root))
	{
	  if (auto v2 = walk_min (*mp, cgroup::relative_v2 (), root, "memory.max"))
	    {
	      return v2;
	    }
	}
      if (auto mp = cgroup::mountpoint_v1 ("memory", &root))
	{
	  return walk_min (*mp, cgroup::relative_v1 ("memory"), root, "memory.limit_in_bytes");
	}
      return std::nullopt;
    }
  }
}
