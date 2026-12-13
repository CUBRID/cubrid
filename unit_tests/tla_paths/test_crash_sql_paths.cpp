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
 * test_crash_sql_paths.cpp - the statements a session shows the crash handler, driven along the paths of CrashSql
 *
 * The spec (tooling repository docs/tla/CBRD-27430-I9, CrashSql.tla) and its refinement map (MAP.md) describe the slot
 * list of cas_server_support.cpp: a session's thread takes a node (or pushes a new one), names itself in it,
 * publishes the statement it executes as a pointer and a length and withdraws it; the crash handler walks the list and
 * copies what a node points to with a system call. A path file is a TLC counterexample of one cfg. The code runs in
 * this process with no server (the list is a global of libcubrid):
 *   s<k>, the thread of model session k: cas_server_crash_slot_begin (AcquireCas, AllocNew, Push), the identity
 *      (cas_server_crash_slot_session), cas_server_crash_sql_begin (Begin, PubPtr, PubLen) of a statement the test
 *      holds, unless crash_sql_may_hold_password says it may give a password, cas_server_crash_sql_end (Clear) and
 *      cas_server_crash_slot_end (Release);
 *   the crash handler, cas_server_crash_sql_dump (Crash .. HCopy), in the thread of the session that crashed or in h
 *      (another thread). It writes into a pipe the test reads.
 * Free is the test's: a statement's memory is a page of its own, unmapped (the copy then fails) or given other bytes
 * (a freed block used again), as the path's next copy of it shows. After every step the code's state is compared with
 * the model's: the list (listed, taken), each node's in-use word, identity, length and pointer, the statements whose
 * memory is valid, the handler's place and node, and what it wrote for each node (otext, owho); a node the handler
 * reads that was freed (fault) is a node whose memory a new allocation of a node's size gets back.
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) must be left by the code before the end.
 *     The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "gtest/gtest.h"

#include <fcntl.h>
#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <vector>

extern void cas_server_crash_slot_session (unsigned int session_id, int tran_index);
extern void cas_server_crash_sql_begin (const char *sql, int sql_size, const char *bind, int bind_size, bool framed);
extern void cas_server_crash_sql_end (void);
extern void bridge_crash_slot_begin (const char *broker);
extern void bridge_crash_slot_end (void);
extern const void *bridge_crash_slot_mine (void);
extern const void *bridge_crash_slot_new (void);
extern std::size_t bridge_crash_slots (const void **nodes, std::size_t max);
extern void bridge_crash_slot_read (const void *node, int *in_use, unsigned int *session_id, int *sql_size,
				    const char **sql);
extern std::size_t bridge_crash_slot_size (void);
extern void bridge_crash_sql_dump (int fd);
extern const void *bridge_crash_dump_at (void);
extern bool bridge_crash_sql_may_hold_password (const char *text, int size);

namespace
{
  std::string g_path_file;

  class crash_sql_driver
  {
    public:
      explicit crash_sql_driver (const model_path::path &p)
	: m_path (p)
	, m_ns (std::atoi (p.constant ("NS").c_str ()))
	, m_nn (std::atoi (p.constant ("NN").c_str ()))
	, m_max_req (std::atoi (p.constant ("MaxReq").c_str ()))
      {
	for (int s = 1; s <= m_ns; s++)
	  {
	    m_actor["s" + std::to_string (s)].reset (new model_path::actor ("s" + std::to_string (s)));
	  }
	m_actor["h"].reset (new model_path::actor ("h"));
	m_node.assign (m_nn + 1, nullptr);
	m_buf.assign (m_ns * m_max_req + 1, nullptr);
	m_otext.assign (m_nn + 1, 0);
	m_owho.assign (m_nn + 1, 0);
	for (const std::string &b : model_path::split (p.constant ("PwdBufs").substr (1), ','))
	  {
	    m_pwd.insert (std::atoi (b.c_str ()));
	  }
	m_ok = pipe (m_out) == 0 && fcntl (m_out[0], F_SETFL, O_NONBLOCK) == 0;
      }

      ~crash_sql_driver ()
      {
	sched ().uninstall ();
	for (auto &a : m_actor)
	  {
	    a.second.reset ();
	  }
	close (m_out[0]);
	close (m_out[1]);
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the handler's pipe could not be made";
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (getenv ("MODEL_PATH_TRACE") != NULL)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << std::endl;
	      }
	    if (!take (i, why) || !compare (m_path.steps[i].state, why))
	      {
		break;
	      }
	  }
	return i;
      }

    private:
      static model_path::scheduler &sched ()
      {
	return model_path::scheduler::instance ();
      }

      static std::vector<std::string> split (const std::string &value)
      {
	std::vector<std::string> out (1);
	for (char ch : value)
	  {
	    if (ch == ':')
	      {
		out.emplace_back ();
	      }
	    else
	      {
		out.back () += ch;
	      }
	  }
	return out;
      }

      static std::string at (const std::map<std::string, std::string> &state, const std::string &var, int k)
      {
	const std::vector<std::string> e = split (state.at (var));
	return k >= 1 && k <= (int) e.size () ? e[k - 1] : "";
      }

      // the session a step is about: the one whose place (spc) changed, else the step's first key
      int session_of (std::size_t i) const
      {
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	for (int s = 1; s <= m_ns; s++)
	  {
	    if (at (from, "spc", s) != at (to, "spc", s) || at (from, "sbuf", s) != at (to, "sbuf", s))
	      {
		return s;
	      }
	  }
	const std::vector<std::string> &keys = m_path.steps[i].keys;
	return keys.empty () ? 0 : std::atoi (keys.front ().c_str ());
      }

      bool at_site (const std::string &name, const char *site, const std::string &got, std::string &why)
      {
	if (got == site)
	  {
	    return true;
	  }
	why = " " + name + " is at '" + got + "', not at " + site;
	return false;
      }

      // the statement of buffer b: a page of its own; its length tells it from every other buffer's
      std::string text_of (int b) const
      {
	std::string text = m_pwd.count (b) != 0 ? "ALTER USER u" + std::to_string (b) + " PASSWORD 'secret'"
			   : "SELECT 'buf" + std::to_string (b) + "' FROM db_root";
	text.append (64 + b - text.size (), ' ');
	return text;
      }

      int buffer_of_length (int size) const
      {
	for (int b = 1; b < (int) m_buf.size (); b++)
	  {
	    if ((int) text_of (b).size () == size)
	      {
		return b;
	      }
	  }
	return size == 0 ? 0 : -1;
      }

      int buffer_at (const char *address) const
      {
	auto it = m_address.find (address);
	return address == nullptr ? 0 : it != m_address.end () ? it->second : -1;
      }

      int node_number (const void *node) const
      {
	for (int n = 1; n <= m_nn; n++)
	  {
	    if (node != nullptr && m_node[n] == node)
	      {
		return n;
	      }
	  }
	return 0;
      }

      // the free of buffer b: unmapped, unless the handler's next copy of it reads other bytes and keeps no fault
      void free_buffer (std::size_t i, int b)
      {
	bool garbage = false;
	for (std::size_t j = i + 1; j < m_path.steps.size (); j++)
	  {
	    const model_path::step &st = m_path.steps[j];
	    if (st.action == "HCopy" && st.state.at ("hp") == std::to_string (b))
	      {
		const int n = std::atoi (st.state.at ("hcur").c_str ());
		garbage = std::atoi (at (st.state, "otext", n).c_str ()) == m_ns * m_max_req + 1
			  && st.state.at ("fault") == "FALSE";
		break;
	      }
	  }
	if (garbage)
	  {
	    memset (m_buf[b], '#', text_of (b).size ());	// a block of the allocator, used again
	  }
	else
	  {
	    // gone: no access, and the address stays reserved so that no later statement has it
	    (void) mprotect (m_buf[b], (size_t) getpagesize (), PROT_NONE);
	  }
	m_valid.erase (b);
      }

      // the record the handler wrote for the node it copied: the session it names and what the copy is
      void read_record (int n)
      {
	char chunk[4096];
	ssize_t got;
	while ((got = read (m_out[0], chunk, sizeof (chunk))) > 0)
	  {
	    m_written.append (chunk, (std::size_t) got);
	  }
	const std::size_t head = m_written.find ("session ", m_consumed);
	if (head == std::string::npos)
	  {
	    return;
	  }
	const std::size_t eol = m_written.find ('\n', head);
	const std::size_t end = m_written.find ('\n', eol + 1);
	if (eol == std::string::npos || end == std::string::npos)
	  {
	    return;
	  }
	m_owho[n] = std::atoi (m_written.c_str () + head + 8);
	const std::string copy = m_written.substr (eol + 1, end - eol - 1);
	int text = m_ns * m_max_req + 1;	// other bytes
	if (copy == "(the statement could not be read)")
	  {
	    text = m_ns * m_max_req + 2;
	  }
	for (int b = 1; b < (int) m_buf.size (); b++)
	  {
	    if (copy == text_of (b))
	      {
		text = b;
	      }
	  }
	m_otext[n] = text;
	m_consumed = end + 1;
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	std::string a = st.action;
	const int s = session_of (i);
	const std::string sn = "s" + std::to_string (s);

	if (a == "Hidden")
	  {
	    a = "Free";	// the trace's one step the build does not log
	  }
	if (a == "AcquireCas" || a == "AcquireLoad")
	  {
	    return at_site (sn, a == "AcquireCas" ? "crash.acquired" : "crash.loaded",
			    m_actor[sn]->post ([] { bridge_crash_slot_begin ("crashbrk"); }), why);
	  }
	if (a == "AcquireStore")
	  {
	    return at_site (sn, "crash.acquired", sched ().advance (sn), why);
	  }
	if (a == "AllocNew")
	  {
	    if (!at_site (sn, "crash.alloc", m_actor[sn]->post ([] { bridge_crash_slot_begin ("crashbrk"); }), why))
	      {
		return false;
	      }
	    const void *mine = bridge_crash_slot_new ();
	    m_node[std::atoi (at (st.state, "snode", s).c_str ())] = mine;
	    return mine != nullptr;
	  }
	if (a == "Push")
	  {
	    return at_site (sn, "crash.pushed", sched ().advance (sn), why);
	  }
	if (a == "Identify")
	  {
	    // the rest of cas_server_crash_slot_begin (the node made the session's), then the session's login
	    if (!at_site (sn, model_path::scheduler::IDLE, sched ().advance (sn), why))
	      {
		return false;
	      }
	    const void *mine = nullptr;
	    (void) sched ().inject (sn, [&mine] { mine = bridge_crash_slot_mine (); });
	    m_node[std::atoi (at (st.state, "snode", s).c_str ())] = mine;
	    const unsigned int id = (unsigned int) s;
	    return at_site (sn, "crash.ident", m_actor[sn]->post ([id] { cas_server_crash_slot_session (id, 10 + (int) id); }),
			    why)
		   && at_site (sn, model_path::scheduler::IDLE, sched ().advance (sn), why);
	  }
	if (a == "Begin")
	  {
	    const int b = std::atoi (at (st.state, "sbuf", s).c_str ());
	    const std::string text = text_of (b);
	    char *page = (char *) mmap (NULL, (size_t) getpagesize (), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS,
					-1, 0);
	    if (page == MAP_FAILED)
	      {
		why = " no page for a statement";
		return false;
	      }
	    memcpy (page, text.data (), text.size ());
	    m_buf[b] = page;
	    m_address[page] = b;
	    m_valid.insert (b);
	    // the request's code asks first whether the text may give a password (crash_sql_may_hold_password)
	    if (bridge_crash_sql_may_hold_password (page, (int) text.size ()))
	      {
		return true;
	      }
	    const int size = (int) text.size ();
	    return at_site (sn, "crash.begin", m_actor[sn]->post ([page, size] { cas_server_crash_sql_begin (page, size, NULL, 0, false); }),
			    why);
	  }
	if (a == "PubPtr")
	  {
	    return at_site (sn, "crash.ptr", sched ().advance (sn), why);
	  }
	if (a == "PubLen")
	  {
	    return at_site (sn, "crash.len", sched ().advance (sn), why)
		   && at_site (sn, model_path::scheduler::IDLE, sched ().advance (sn), why);
	  }
	if (a == "Clear")
	  {
	    return at_site (sn, "crash.clear", m_actor[sn]->post ([] { cas_server_crash_sql_end (); }), why)
		   && at_site (sn, model_path::scheduler::IDLE, sched ().advance (sn), why);
	  }
	if (a == "Free" || a == "Forget")
	  {
	    // the buffer that left valid
	    for (int b : m_valid)
	      {
		if (("," + st.state.at ("valid") + ",").find ("," + std::to_string (b) + ",") == std::string::npos)
		  {
		    free_buffer (i, b);
		    break;
		  }
	      }
	    return true;
	  }
	if (a == "Release")
	  {
	    // cas_server_crash_slot_end takes the statement away first (cas_server_crash_sql_end), then frees the node
	    return at_site (sn, "crash.clear", m_actor[sn]->post ([] { bridge_crash_slot_end (); }), why)
		   && at_site (sn, "crash.release", sched ().advance (sn), why)
		   && at_site (sn, model_path::scheduler::IDLE, sched ().advance (sn), why);
	  }
	if (a == "Crash")
	  {
	    const int c = std::atoi (st.state.at ("stopped").c_str ());
	    m_handler = c == 0 ? "h" : "s" + std::to_string (c);
	    const int fd = m_out[1];
	    // a session's thread that stopped in the middle of its step runs the handler there, as a signal handler does
	    const std::string where = sched ().site_of (m_handler, std::chrono::milliseconds (100));
	    return at_site (m_handler, "crash.dump.head",
			    where == model_path::scheduler::IDLE ? m_actor[m_handler]->post ([fd] { bridge_crash_sql_dump (fd); })
			    : sched ().inject (m_handler, [fd] { bridge_crash_sql_dump (fd); }), why);
	  }
	if (a == "HPick" || a == "HDone")
	  {
	    const bool done = st.state.at ("hpc") == "done";
	    return at_site (m_handler, done ? "crash.dump.done" : "crash.dump.pick", sched ().advance (m_handler), why);
	  }
	if (a == "HInUse")
	  {
	    return at_site (m_handler, st.state.at ("hpc") == "len" ? "crash.dump.inuse" : "crash.dump.unused",
			    sched ().advance (m_handler), why);
	  }
	if (a == "HLen")
	  {
	    return at_site (m_handler, st.state.at ("hpc") == "ptr" ? "crash.dump.len" : "crash.dump.nolen",
			    sched ().advance (m_handler), why);
	  }
	if (a == "HPtr")
	  {
	    return at_site (m_handler, "crash.dump.ptr", sched ().advance (m_handler), why);
	  }
	if (a == "HCopy" || a == "HCopyP")
	  {
	    if (!at_site (m_handler, "crash.dump.copied", sched ().advance (m_handler), why))
	      {
		return false;
	      }
	    read_record (node_number (bridge_crash_dump_at ()));
	    return true;
	  }
	why = " no driver for action " + a;
	return false;
      }

      // the nodes the code freed: a new allocation of a node's size gets the memory of a freed one back
      std::set<int> freed_nodes () const
      {
	std::set<int> out;
	void *probe = nullptr;
	if (posix_memalign (&probe, 64, bridge_crash_slot_size ()) == 0)
	  {
	    const int n = node_number (probe);
	    if (n != 0)
	      {
		out.insert (n);
	      }
	    free (probe);
	  }
	return out;
      }

      std::string handler_place () const
      {
	if (m_handler.empty ())
	  {
	    return "off";
	  }
	const std::string site = sched ().site_of (m_handler, std::chrono::milliseconds (20));
	return site == "crash.dump.pick" ? "inuse" : site == "crash.dump.inuse" ? "len" : site == "crash.dump.len" ? "ptr"
	       : site == "crash.dump.ptr" ? "copy" : site == "crash.dump.done" || site == model_path::scheduler::IDLE ? "done"
	       : "pick";	// at its head, or past a node it skipped or copied
      }

      static std::string set_text (const std::set<int> &values)
      {
	std::string out;
	for (int v : values)
	  {
	    out += (out.empty () ? "" : ",") + std::to_string (v);
	  }
	return out;
      }

      template <typename F>
      std::string per_node (F f) const
      {
	std::string out;
	for (int n = 1; n <= m_nn; n++)
	  {
	    out += (n > 1 ? ":" : "") + f (n);
	  }
	return out;
      }

      bool expect (const std::map<std::string, std::string> &want, const std::string &var, const std::string &got,
		   std::string &why)
      {
	if (want.at (var) == got)
	  {
	    return true;
	  }
	why = " " + var + ": the model has " + want.at (var) + ", the code " + got;
	return false;
      }

      bool compare (const std::map<std::string, std::string> &want, std::string &why)
      {
	std::set<int> listed, taken;
	const void *nodes[16];
	const std::size_t count = bridge_crash_slots (nodes, 16);
	for (std::size_t j = 0; j < count; j++)
	  {
	    listed.insert (node_number (nodes[j]));
	  }
	for (int n = 1; n <= m_nn; n++)
	  {
	    if (m_node[n] != nullptr)
	      {
		taken.insert (n);
	      }
	  }
	const std::set<int> nfree = freed_nodes ();
	std::vector<int> in_use (m_nn + 1, 0), len (m_nn + 1, 0), ptr (m_nn + 1, 0);
	std::vector<unsigned int> ident (m_nn + 1, 0);
	for (int n = 1; n <= m_nn; n++)
	  {
	    if (m_node[n] != nullptr && nfree.count (n) == 0)
	      {
		int size = 0;
		const char *sql = nullptr;
		bridge_crash_slot_read (m_node[n], &in_use[n], &ident[n], &size, &sql);
		len[n] = buffer_of_length (size);
		ptr[n] = buffer_at (sql);
	      }
	  }
	const int at_node = m_handler.empty () ? 0 : node_number (bridge_crash_dump_at ());
	// the handler read a freed node: it is at that node past the node's first site
	const std::string hsite = m_handler.empty () ? "" : sched ().site_of (m_handler, std::chrono::milliseconds (20));
	const bool fault = nfree.count (at_node) != 0 && hsite != "crash.dump.pick" && hsite != "crash.dump.head";
	std::set<int> valid (m_valid.begin (), m_valid.end ());
	bool ok = expect (want, "listed", set_text (listed), why) && expect (want, "taken", set_text (taken), why)
		  && expect (want, "nfree", set_text (nfree), why)
		  && expect (want, "inuse", per_node ([&in_use] (int n)
	{
	  return std::string (in_use[n] != 0 ? "TRUE" : "FALSE");
	}), why)
	&& expect (want, "ident", per_node ([&ident] (int n)
	{
	  return std::to_string (ident[n]);
	}), why)
	&& expect (want, "nlen", per_node ([&len] (int n)
	{
	  return std::to_string (len[n]);
	}), why)
	&& expect (want, "nptr", per_node ([&ptr] (int n)
	{
	  return std::to_string (ptr[n]);
	}), why)
	&& expect (want, "valid", set_text (valid), why)
	&& expect (want, "otext", per_node ([this] (int n)
	{
	  return std::to_string (m_otext[n]);
	}), why)
	&& expect (want, "owho", per_node ([this] (int n)
	{
	  return std::to_string (m_owho[n]);
	}), why)
	&& expect (want, "fault", fault ? "TRUE" : "FALSE", why);
	// a handler that read a freed node ends the process (the model's done): its place is not compared then
	return ok && (fault || (expect (want, "hpc", handler_place (), why)
				&& (want.at ("hpc") == "off" || want.at ("hpc") == "pick" || want.at ("hpc") == "done"
				    || expect (want, "hcur", std::to_string (at_node), why))));
      }

      const model_path::path &m_path;
      const int m_ns, m_nn, m_max_req;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::vector<const void *> m_node;	// the code's node of each model node
      std::vector<char *> m_buf;	// the page of each buffer
      std::map<const char *, int> m_address;
      std::set<int> m_valid, m_pwd;
      std::vector<int> m_otext, m_owho;
      std::string m_handler;	// the actor the handler runs in
      std::string m_written;	// what the handler wrote so far
      std::size_t m_consumed = 0;
      int m_out[2] = { -1, -1 };
      bool m_ok = false;
  };
}

TEST (CrashSqlPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  model_path::scheduler::instance ().install ({ "crash." });

  std::string why;
  std::size_t followed;
  {
    crash_sql_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
  }

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
    {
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
					    << (followed < p.steps.size () ? p.steps[followed].n : 0) << " ("
					    << (followed < p.steps.size () ? p.steps[followed].action : "") << "):" << why;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_crash_sql_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
