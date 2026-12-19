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
 * Path tests of docs/tla/CBRD-27430-files ToolFiles (tooling repository): the session's connection of a remote
 * unloaddb, shared by the session's thread and the writer thread for the file operations their tool does on its
 * own host. The server is booted in-process on a database of the test's own. The session thread serves the
 * unloaddb request of a thin tool that came through cub_master (cas_process_request on one end of a socket pair);
 * the test is the tool on the other end: it reads the frames, does the file operations on its own directory and
 * answers them (ToolDo), dies (ToolDie), interrupts the request's transaction (Interrupt). The writer thread is the
 * one process_class () starts; the hang-up watch's thread is an actor from its interrupt.
 *   - a witness path must be followed state by state;
 *   - a mutant path must be left by the code before the end; the same test fails on a build with the mutant's
 *     patch.
 */

#include "model_path.hpp"

#include "authenticate.h"
#include "boot_cl.h"
#include "boot_sr.h"
#include "client_session_context.hpp"
#include "connection_sr.h"
#include "csql.h"
#include "critical_section.h"
#include "db.h"
#include "dbi.h"
#include "error_manager.h"
#include "fault_injection.h"
#include "log_impl.h"
#include "log_manager.h"
#include "message_catalog.h"
#include "network_interface_cl.h"
#include "session.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "transaction_cl.h"
#include "tz_support.h"
#include "utility.h"

// the CAS headers last: they name FREE, which page_buffer.h names too, and declare again what db.h declares
#undef FREE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
#include "cas.h"
#include "cas_common_vars.h"
#include "cas_dispatch.h"
#include "cas_execute.h"
#include "cas_net_buf.h"
#include "cas_protocol.h"
#pragma GCC diagnostic pop

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <atomic>
#include <csignal>
#include <fcntl.h>
#include <fstream>
#include <memory>
#include <poll.h>
#include <deque>
#include <set>
#include <sstream>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

// unload_object.c, unload_object_file.c, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_unload_run (void **obj_vars, void **file_vars);
extern void bridge_unload_state (void *obj_vars, void *file_vars, bool *ext_term, bool *wr_term, bool *err,
				 bool *signaled, bool *broadcasted, int *used);
extern int bridge_unload_queued (void *file_vars);
// cas_csql.cpp, under CUBRID_UNIT_TEST_ENABLED
extern void bridge_csql_wire_state (void *wire, bool *held, bool *gave_up, bool *torn);
extern void bridge_csql_wire_end (bool *gave_up, bool *torn);
extern void bridge_csql_asked (int *op, int *handle, const char **path);
extern thread_local unsigned int db_on_server;

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("TF_PATHS_DB");
    return name != nullptr ? name : "tfpathsdb";
  }

  void boot ()
  {
    ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
    cubthread::initialize (g_boot_thread);
    ASSERT_NE (g_boot_thread, nullptr);
    ASSERT_EQ (msgcat_init (), NO_ERROR);
    ASSERT_EQ (tz_load (), NO_ERROR);
    (void) sysprm_load_and_init (database (), NULL, SYSPRM_LOAD_ALL);
    ASSERT_EQ (sync_initialize_sync_stats (), NO_ERROR);
    ASSERT_EQ (csect_initialize_static_critical_sections (), NO_ERROR);
    CHECK_ARGS check_args = { true, true };
    ASSERT_EQ (boot_restart_server (g_boot_thread, false, database (), false, &check_args, NULL, true), NO_ERROR);
    cas_server_speaker_boot_init (database ());
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  THREAD_ENTRY *claim ()
  {
    THREAD_ENTRY *e = cubthread::get_manager ()->claim_entry ();
    e->register_id ();
    e->type = TT_SERVER;
    e->tran_index = NULL_TRAN_INDEX;
    e->m_status = cubthread::entry::status::TS_RUN;
    e->shutdown = false;
    e->get_error_context ().register_thread_local ();
    return e;
  }

  void put_be32 (std::string &s, uint32_t v)
  {
    v = htonl (v);
    s.append ((const char *) &v, 4);
  }

  uint32_t get_be32 (const char *p)
  {
    uint32_t v;
    memcpy (&v, p, 4);
    return ntohl (v);
  }

  bool read_exact (int fd, char *buf, size_t n)
  {
    for (size_t got = 0; got < n;)
      {
	const ssize_t r = read (fd, buf + got, n - got);
	if (r <= 0)
	  {
	    return false;
	  }
	got += (size_t) r;
      }
    return true;
  }

  // a frame the server sent: its chunks, and whether it is the request's last
  struct frame
  {
    struct chunk
    {
      int tag;
      std::string data;
    };
    bool read = false;	// a whole frame was read
    bool last = false;
    int status = 0;
    std::vector<chunk> chunks;

    const chunk *file () const
    {
      for (const chunk &c : chunks)
	{
	  if (c.tag == CAS_CSQL_CHUNK_FILE)
	    {
	      return &c;
	    }
	}
      return nullptr;
    }

    bool lost () const
    {
      for (const chunk &c : chunks)
	{
	  if (c.tag == CAS_CSQL_CHUNK_LOST)
	    {
	      return true;
	    }
	}
      return false;
    }
  };

  // the tool: the frames on its end of the socket and the files of its own host
  class tool
  {
    public:
      explicit tool (const std::string &dir) : m_dir (dir) {}

      ~tool ()
      {
	for (int fd : m_files)
	  {
	    if (fd >= 0)
	      {
		close (fd);
	      }
	  }
      }

      // the next frame, if one is there within ms
      frame next (int fd, int ms)
      {
	frame f;
	struct pollfd pfd = { fd, POLLIN, 0 };
	char head[8];
	if (fd < 0 || poll (&pfd, 1, ms) <= 0 || !read_exact (fd, head, 8))
	  {
	    return f;
	  }
	std::string body (get_be32 (head), '\0');
	if (!read_exact (fd, &body[0], body.size ()) || body.size () < 9)
	  {
	    return f;
	  }
	f.read = true;
	f.status = (int) get_be32 (&body[4]);
	for (size_t pos = 9; pos < body.size ();)
	  {
	    const int tag = (unsigned char) body[pos++];
	    if (tag == CAS_CSQL_CHUNK_END || tag == CAS_CSQL_CHUNK_MORE)
	      {
		f.last = tag == CAS_CSQL_CHUNK_END;
		break;
	      }
	    if (pos + 4 > body.size ())
	      {
		f.last = true;	// not a frame of this protocol: a reply the dispatcher wrote for an error
		break;
	      }
	    const uint32_t n = get_be32 (&body[pos]);
	    pos += 4;
	    f.chunks.push_back ({ tag, body.substr (pos, n) });
	    pos += n;
	  }
	return f;
      }

      // does the operation of a file chunk on this host and returns the answer's status and bytes
      int perform (const std::string &c, std::string &answer)
      {
	const int op = (int) get_be32 (&c[0]), handle = (int) get_be32 (&c[4]), arg1 = (int) get_be32 (&c[8]);
	const int arg2 = (int) get_be32 (&c[12]);
	const off_t offset = (off_t) (((uint64_t) get_be32 (&c[16]) << 32) | get_be32 (&c[20]));
	const std::string body = c.substr (CAS_CSQL_FILE_HEAD_SIZE);
	const std::string path = body.empty () ? std::string () : std::string (body.c_str ());
	answer.clear ();
	m_last_op = op;
	m_last_path = op == CAS_CSQL_FILE_OPEN || op == CAS_CSQL_FILE_REMOVE || op == CAS_CSQL_FILE_ACCESS
		      || op == CAS_CSQL_FILE_CREATE_CHECK ? path : handle >= 0 && handle < (int) m_names.size ()
		      ? m_names[handle] : std::string ();
	switch (op)
	  {
	  case CAS_CSQL_FILE_OPEN:
	  {
	    int flags = O_RDONLY;
	    if ((arg1 & CAS_CSQL_FILE_O_WRITE) != 0)
	      {
		flags = ((arg1 & CAS_CSQL_FILE_O_READ) != 0 ? O_RDWR : O_WRONLY) | O_CREAT
			| ((arg1 & CAS_CSQL_FILE_O_APPEND) != 0 ? O_APPEND : O_TRUNC);
	      }
	    const int fd = open (path.c_str (), flags, (mode_t) (arg2 & 0777));
	    if (fd < 0)
	      {
		return -errno;
	      }
	    struct stat st;
	    const uint64_t size = fstat (fd, &st) == 0 ? (uint64_t) st.st_size : 0;
	    put_be32 (answer, (uint32_t) (size >> 32));
	    put_be32 (answer, (uint32_t) (size & 0xffffffff));
	    m_files.push_back (fd);
	    m_names.push_back (path);
	    return (int) m_files.size () - 1;
	  }
	  case CAS_CSQL_FILE_READ:
	  case CAS_CSQL_FILE_WRITE:
	  case CAS_CSQL_FILE_CLOSE:
	  {
	    if (handle < 0 || handle >= (int) m_files.size () || m_files[handle] < 0)
	      {
		return -EBADF;
	      }
	    const int fd = m_files[handle];
	    if (op == CAS_CSQL_FILE_CLOSE)
	      {
		m_files[handle] = -1;
		return close (fd) == 0 ? 0 : -errno;
	      }
	    if (op == CAS_CSQL_FILE_READ)
	      {
		answer.resize ((size_t) std::max (0, std::min (arg1, CAS_CSQL_FILE_IO_MAX)));
		const ssize_t n = pread (fd, &answer[0], answer.size (), offset);
		answer.resize (n > 0 ? (size_t) n : 0);
		return n < 0 ? -errno : (int) n;
	      }
	    const ssize_t n = write (fd, body.data (), body.size ());
	    return n < 0 ? -errno : (int) n;
	  }
	  case CAS_CSQL_FILE_REMOVE:
	    return remove (path.c_str ()) == 0 ? 0 : -errno;
	  case CAS_CSQL_FILE_ACCESS:
	    return access (path.c_str (), arg1) == 0 ? 0 : -errno;
	  case CAS_CSQL_FILE_CREATE_CHECK:
	  {
	    const int fd = open (path.c_str (), O_RDWR | O_CREAT | O_TRUNC, 0600);
	    if (fd < 0)
	      {
		return -errno;
	      }
	    close (fd);
	    (void) unlink (path.c_str ());
	    return 0;
	  }
	  default:
	    return -EINVAL;
	  }
      }

      static bool answer (int fd, int status, const std::string &bytes)
      {
	std::string a;
	put_be32 (a, (uint32_t) (4 + bytes.size ()));
	a.append (4, '\xff');
	put_be32 (a, (uint32_t) status);
	a.append (bytes);
	return write (fd, a.data (), a.size ()) == (ssize_t) a.size ();
      }

      // the file a handle of this tool names
      std::string name_of (int handle) const
      {
	return handle >= 0 && handle < (int) m_names.size () ? m_names[handle] : std::string ();
      }

      int m_last_op = 0;
      std::string m_last_path;

    private:
      std::string m_dir;
      std::vector<int> m_files;
      std::vector<std::string> m_names;
  };

  const char *op_name (int op)
  {
    static const char *const names[] = { "?", "open", "read", "write", "close", "remove", "access", "create_check" };
    return op >= 1 && op <= 7 ? names[op] : names[0];
  }


  using state_t = std::map<std::string, std::string>;

  const std::string &value (const state_t &state, const std::string &name)
  {
    static const std::string none;
    auto it = state.find (name);
    return it != state.end () ? it->second : none;
  }

  int num (const state_t &state, const std::string &name)
  {
    const std::string &v = value (state, name);
    return v.empty () ? 0 : atoi (v.c_str ());
  }

  // what a thread of the run does at its choices during one step: the answers in the order it meets them (the last
  // one stays)
  struct plan
  {
    std::map<std::string, std::deque<bool>> answers;
  };

  plan with (std::initializer_list<std::pair<const std::string, std::deque<bool>>> answers)
  {
    plan p;
    p.answers = answers;
    return p;
  }

  const char *const IDLE = model_path::scheduler::IDLE;
  const char *const WANT = "toolwire.want";
  const char *const OUT = "toolwire.out";
  const char *const LOCKED = "toolwire.locked";
  const char *const HEAD = "toolwire.head";
  const char *const SENT = "toolwire.sent";
  const char *const REPLY = "toolwire.reply";

  class tool_files_driver;
  tool_files_driver *g_driver = nullptr;

  class tool_files_driver
  {
    public:
      explicit tool_files_driver (const model_path::path &p)
	: m_path (p)
	, m_nb (atoi (p.constant ("NB").c_str ()))
	, m_qmax (atoi (p.constant ("QMax").c_str ()))
	, m_s (new model_path::actor ("S"))
      {
	g_driver = this;
	// the path's SOpen and SClose are the object file's open and close, its SPreOp and SPostOp the log's open,
	// last write and close; a recorded run models every operation of the session thread. The others (the class
	// list, the object file's header) are done by the test as the tool, answered as they ask (MAP.md, Path tests)
	for (std::size_t i = 1; i < p.steps.size (); i++)
	  {
	    const std::string &f = value (p.steps[i - 1].state, "pcS"), &t = value (p.steps[i].state, "pcS");
	    m_pre += f == "start" && t == "pre_r" ? 1 : 0;
	    m_post += f == "end" && t == "post_r" ? 1 : 0;
	  }
	m_all = p.cfg.compare (0, 14, "ToolFilesTrace") == 0;
	// the recorded loads: their files are read by the session thread, they start no thread (the model's writer has
	// nothing to write, NB = 0, as in the unload whose first write failed)
	m_load = p.cfg.find ("trace-load") != std::string::npos;
	m_ack_close = p.constant ("Ack") == "\"close\"";
	// verbose (the gauge, an output frame) for a path with an output frame of an unload, and the recorded verbose run
	m_verbose = p.cfg.find ("trace-verbose") != std::string::npos;
	for (std::size_t i = 1; i < p.steps.size (); i++)
	  {
	    m_verbose = m_verbose || num (p.steps[i].state, "outs") > num (p.steps[i - 1].state, "outs");
	  }
	char dir[] = "tool_files.XXXXXX";
	m_dir = mkdtemp (dir) != NULL ? std::string (getcwd (m_cwd, sizeof (m_cwd))) + "/" + dir : "";
	m_class = "tfc" + std::to_string (getpid ());
	m_tool.reset (new tool (m_dir));
	model_path::scheduler::instance ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  return answer (choice, computed);
	});
	(void) m_s->post ([this] { begin (); });
      }

      ~tool_files_driver ()
      {
	release ("H");
	release ("W");
	model_path::scheduler::instance ().uninstall ();
	if (m_fds[1] >= 0)
	  {
	    close (m_fds[1]);
	    m_fds[1] = -1;
	  }
	(void) m_s->post ([this] { end (); });
	m_s.reset ();
	if (m_s_entry != nullptr)
	  {
	    m_s_entry->tran_index = NULL_TRAN_INDEX;
	    m_s_entry->m_status = cubthread::entry::status::TS_DEAD;
	  }
	g_driver = nullptr;
	m_tool.reset ();
	for (const char *f :
	     { "/classes", "/tf_objects", "/tf_unloaddb.log", "/obj"
	     })
	  {
	    (void) unlink ((m_dir + f).c_str ());
	  }
	(void) rmdir (m_dir.c_str ());
      }

      // the step hook: the writer binds at its first site, the hang-up watch's thread at its interrupt; the
      // extractor, which the session thread never gives an area, is no actor
      void on_step (const char *site)
      {
	model_path::scheduler &s = model_path::scheduler::instance ();
	if (model_path::scheduler::current ().empty ())
	  {
	    if (strncmp (site, "unload.w.", 9) == 0)
	      {
		s.bind ("W");
	      }
	    else if (strcmp (site, "toolwire.hangup") == 0)
	      {
		s.bind ("H");
	      }
	    else
	      {
		return;
	      }
	  }
	if (strncmp (site, "unload.", 7) != 0 && strncmp (site, "toolwire.", 9) != 0)
	  {
	    return;
	  }
	if (m_trace_sites)
	  {
	    std::cerr << "    " << model_path::scheduler::current () << " parks at " << site << std::endl;
	  }
	s.park (site);
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	if (m_boot_error != NO_ERROR || m_dir.empty ())
	  {
	    why = " the session's client did not boot or the class was not made (" + std::to_string (m_boot_error) + ")";
	    return 0;
	  }
	// Init: the request is in the utility, the session thread at its first file operation the path models
	send_request ();
	m_site["S"] = m_s->post ([this] { m_fn_ret = cas_process_request (m_fds[0], &m_net_buf, &req_info, INVALID_SOCKET); });
	if (m_site["S"] != WANT)
	  {
	    why = " the request did not reach its first file operation (at " + m_site["S"] + ")";
	    return 0;
	  }
	(void) model_path::scheduler::instance ().inject ("S", [this] { m_wire = csql_tool_wire_of_thread (); });
	if (m_wire == nullptr)
	  {
	    why = " the request has no wire to its tool";
	    return 0;
	  }
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	std::size_t i;
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    const std::string action = classify (i);
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " = " << action << std::endl;
	      }
	    if (!take (i, action, why))
	      {
		return i;
	      }
	    if (getenv ("TF_DIAG") != NULL)
	      {
		std::cerr << "  interrupt flag " << (int) LOG_FIND_TDES (m_tran)->interrupt << std::endl;
	      }
	    if (trace)
	      {
		for (const auto &kv : m_site)
		  {
		    std::cerr << "  " << kv.first << " at " << kv.second << std::endl;
		  }
	      }
	    why = compare (m_path.steps[i].state);
	    if (!why.empty ())
	      {
		return i;
	      }
	  }
	if (m_path.loop_to > 0 && moves_a_stuck_process (why))
	  {
	    return i - 1;	// the code leaves the run the lasso repeats for ever
	  }
	return i;
      }

    private:
      // the action of step i, by what it changes (a recorded run names only the steps it logged)
      std::string classify (std::size_t i) const
      {
	const state_t &f = m_path.steps[i - 1].state, &t = m_path.steps[i].state;
	const std::string &label = m_path.steps[i].action;
	auto changed = [&f, &t] (const std::string &k)
	{
	  return value (f, k) != value (t, k);
	};
	const std::string fs = value (f, "pcS"), ts = value (t, "pcS");
	if (fs != ts)
	  {
	    static const std::map<std::pair<std::string, std::string>, std::string> by_pc =
	    {
	      { { "open", "open_r" }, "SOpen" }, { { "open", "end" }, "SOpenIntr" }, { { "open_r", "start" }, "SOpenR" }, { { "open_r", "end" }, "SOpenR" },
	      { { "start", "pre_r" }, "SPreOp" }, { { "pre_r", "start" }, "SPreOpR" }, { { "pre_r", "end" }, "SPreOpR" },
	      { { "start", "run" }, "SStart" }, { { "start", "close" }, "SStartIntr" }, { { "run", "enq" }, "SRunEnq" },
	      { { "enq", "run" }, "SEnq" }, { { "run", "log_r" }, "SRunLog" }, { { "log_r", "run" }, "SLogR" },
	      { { "run", "join" }, "SRunTerm" }, { { "run", "close" }, "SRunTerm" }, { { "join", "close" }, "SJoin" },
	      { { "close", "close_r" }, "SClose" }, { { "close_r", "end" }, "SCloseR" }, { { "end", "post_r" }, "SPostOp" },
	      { { "post_r", "end" }, "SPostOpR" }, { { "end", "end_r" }, "SEnd" }, { { "end_r", "done" }, "SEndR" },
	    };
	    auto it = by_pc.find ({ fs, ts });
	    return it != by_pc.end () ? it->second : "S?" + fs + ">" + ts;
	  }
	if (changed ("pcW"))
	  {
	    const std::string fw = value (f, "pcW"), tw = value (t, "pcW");
	    return fw == "loop" && (tw == "wr_r" || tw == "hand_w") ? "WDeq" : fw == "wr_r" ? "WWrR"
		   : fw == "hand_w" ? "WHandR" : "WExit";
	  }
	if (changed ("outs"))
	  {
	    return "SRunOut";
	  }
	if (fs == "run" && changed ("err"))
	  {
	    return "SRunIntr";
	  }
	if (changed ("tool"))
	  {
	    return "ToolDie";
	  }
	if (changed ("intr"))
	  {
	    if (label == "Interrupt" || label == "Hangup")
	      {
		return label;
	      }
	    return value (f, "tool") == "dead" && m_site.count ("H") != 0 ? "Hangup" : "Interrupt";
	  }
	if (changed ("misparse"))
	  {
	    return "NextRead";
	  }
	for (const char *th :
	     { "S", "W"
	     })
	  {
	    const std::string k = std::string ("w.") + th;
	    if (!changed (k))
	      {
		continue;
	      }
	    const std::string fw = value (f, k), tw = value (t, k), res = value (t, std::string ("res.") + th);
	    if (fw == "want")
	      {
		return std::string ("Begin.") + th;
	      }
	    if (fw == "locked")
	      {
		return std::string (tw == "mid" ? "Head." : "HeadFail.") + th;
	      }
	    if (fw == "mid")
	      {
		return std::string (tw == "wait" ? "Body." : changed ("downTorn") ? "AbandonSend." : res == "fail"
				    ? "BodyFail." : "BodyDone.") + th;
	      }
	    if (fw == "wait")
	      {
		if (res != "fail")
		  {
		    return std::string ("Wait.") + th;
		  }
		if (label == "Eof" || label == "Abandon")
		  {
		    return label + "." + th;
		  }
		return std::string (value (f, "intr") == "TRUE" ? "Abandon." : "Eof.") + th;
	      }
	  }
	if (changed ("o1") || changed ("u1") || changed ("u2"))
	  {
	    return "ToolDo";
	  }
	return "?";
      }

      // the choice of the thread that meets it: the plan of its current step, else the test's settings
      bool answer (const std::string &choice, bool computed)
      {
	const std::string &who = model_path::scheduler::current ();
	{
	  std::lock_guard<std::mutex> lock (m_plan_mutex);
	  auto p = m_plans.find (who);
	  if (p != m_plans.end ())
	    {
	      auto a = p->second.answers.find (choice);
	      if (a != p->second.answers.end () && !a->second.empty ())
		{
		  bool v = a->second.front ();
		  if (a->second.size () > 1)
		    {
		      a->second.pop_front ();
		    }
		  return v;
		}
	    }
	}
	if (choice == "unload.list_full")
	  {
	    return true;	// the session thread prints every area itself: the blocks are its own (MAP.md)
	  }
	if (choice == "unload.gauge" || choice == "unload.flush" || choice == "unload.pump")
	  {
	    return false;	// a gauge, a block, a pump only when the step does it
	  }
	return computed;
      }

      void set_plan (const std::string &who, plan pl)
      {
	std::lock_guard<std::mutex> lock (m_plan_mutex);
	m_plans[who] = std::move (pl);
      }

      // the session thread that runs on without parking may wait for the hang-up watch, which saw the tool hang up
      // (or the server's own shutdown of a socket that was torn) and parks at its interrupt: the watch goes on
      std::string unblock (const std::string &who, std::string site)
      {
	if (site.empty () && who == "S")
	  {
	    model_path::scheduler &sch = model_path::scheduler::instance ();
	    if (m_site.count ("H") == 0 || m_site["H"] == "gone")
	      {
		const std::string h = sch.site_of ("H", std::chrono::milliseconds (500));
		if (h.empty ())
		  {
		    return site;
		  }
		m_site["H"] = h;
	      }
	    release ("H");
	    site = sch.site_of ("S", std::chrono::seconds (3));
	  }
	return site;
      }

      // the thread goes on until it parks at one of the sites want, passing at most a few of the sites pass
      bool go (const std::string &who, const std::set<std::string> &want, plan pl, std::string &why,
	       const std::set<std::string> &pass = {})
      {
	set_plan (who, std::move (pl));
	std::string site = m_site[who];
	for (int k = 0; k < 16; k++)
	  {
	    site = unblock (who, model_path::scheduler::instance ().advance (who, std::chrono::seconds (3)));
	    m_site[who] = site.empty () ? "gone" : site;
	    if (want.count (site) != 0)
	      {
		std::lock_guard<std::mutex> lock (m_plan_mutex);
		m_plans.erase (who);
		return true;
	      }
	    if (site.empty () || pass.count (site) == 0)
	      {
		break;
	      }
	  }
	{
	  std::lock_guard<std::mutex> lock (m_plan_mutex);
	  m_plans.erase (who);
	}
	std::string names;
	for (const std::string &s : want)
	  {
	    names += (names.empty () ? "" : " ") + s;
	  }
	why = " " + who + " went to " + (site.empty () ? "no site" : site) + ", not to " + names;
	return false;
      }

      // the thread leaves its frame on the wire: it goes on to the next site of its program
      bool leave_wire (const std::string &who, plan pl, std::string &why)
      {
	set_plan (who, std::move (pl));
	std::string site = unblock (who, model_path::scheduler::instance ().advance (who, std::chrono::seconds (3)));
	{
	  std::lock_guard<std::mutex> lock (m_plan_mutex);
	  m_plans.erase (who);
	}
	m_site[who] = site.empty () ? "gone" : site;
	if (site.empty () || site == LOCKED || site == HEAD || site == SENT)
	  {
	    why = " " + who + " went to " + (site.empty () ? "no site" : site) + ", not out of its frame";
	    return false;
	  }
	return true;
      }

      // a thread that ends (the writer after its join, the watch after its interrupt) leaves its last site
      void release (const std::string &who)
      {
	auto it = m_site.find (who);
	if (it == m_site.end () || it->second == "gone" || it->second.empty ())
	  {
	    return;
	  }
	for (int k = 0; k < 8; k++)
	  {
	    if (model_path::scheduler::instance ().advance (who, std::chrono::milliseconds (300)).empty ())
	      {
		break;
	      }
	  }
	it->second = "gone";
      }

      // is the operation the session thread asks for at its toolwire.want one the path does not model?
      bool hidden ()
      {
	int op = 0, handle = -1;
	const char *path = NULL;
	(void) model_path::scheduler::instance ().inject ("S", [&] { bridge_csql_asked (&op, &handle, &path); });
	std::string name = path != NULL ? path : m_tool->name_of (handle);
	name = name.substr (name.rfind ('/') + 1);
	m_asked = op_name (op) + std::string (" ") + name;
	if (m_trace_sites)
	  {
	    std::cerr << "    S asks " << m_asked << std::endl;
	  }
	if (name.size () > 4 && name.compare (name.size () - 4, 4, "_lob") == 0)
	  {
	    // the LOB sidecar (CBRD-26929): an unload opens it before its writer starts and closes it after the join, a
	    // load opens the one beside its object file; the recorded runs are older than it
	    return true;
	  }
	if (m_all)
	  {
	    return false;
	  }
	if (name == "tf_objects")
	  {
	    return op != CAS_CSQL_FILE_OPEN && op != CAS_CSQL_FILE_CLOSE;	// the header the session writes
	  }
	if (name == "tf_unloaddb.log")
	  {
	    return op == CAS_CSQL_FILE_OPEN ? m_pre < 1 : op == CAS_CSQL_FILE_WRITE ? m_post < 1 : m_post < 2;
	  }
	return true;	// the class list
      }

      // the session thread's file operations the path does not model, done and answered by the test as the tool
      bool hidden_ops (std::string &why)
      {
	while (m_site["S"] == WANT && hidden ())
	  {
	    std::string site = model_path::scheduler::instance ().advance ("S");
	    for (int k = 0; k < 4 && (site == LOCKED || site == HEAD); k++)
	      {
		site = model_path::scheduler::instance ().advance ("S");
	      }
	    if (site == SENT && m_ack_close && m_asked.compare (0, 5, "write") == 0)
	      {
		// the option ack_at_close: the tool does the write and answers nothing
		frame f = m_tool->next (m_fds[1], 2000);
		std::string bytes;
		if (f.file () != nullptr)
		  {
		    (void) m_tool->perform (f.file ()->data, bytes);
		  }
		site = model_path::scheduler::instance ().advance ("S");
	      }
	    else if (site == SENT)
	      {
		frame f;
		if (!next_op (f))
		  {
		    why = " the tool got no frame for the session's " + m_asked;
		    return false;
		  }
		std::string bytes;
		const int status = m_tool->perform (f.file ()->data, bytes);
		(void) tool::answer (m_fds[1], status, bytes);
		site = model_path::scheduler::instance ().advance ("S");
	      }
	    site = unblock ("S", site);
	    m_site["S"] = site.empty () ? "gone" : site;
	    if (site.empty ())
	      {
		why = " the session's " + m_asked + ", which the path does not model, did not end";
		return false;
	      }
	  }
	return true;
      }

      // the oldest frame on the tool's end that asks for a file operation; output frames before it are read
      bool next_op (frame &f)
      {
	for (int k = 0; k < 16; k++)
	  {
	    if (m_frames.empty ())
	      {
		frame n = m_tool->next (m_fds[1], 2000);
		if (!n.read)
		  {
		    return false;
		  }
		m_frames.push_back (n);
	      }
	    f = m_frames.front ();
	    m_frames.pop_front ();
	    if (f.file () != nullptr && m_ack_close && (int) get_be32 (&f.file ()->data[0]) == CAS_CSQL_FILE_WRITE)
	      {
		std::string bytes;
		(void) m_tool->perform (f.file ()->data, bytes);	// the option ack_at_close: not answered
		continue;
	      }
	    if (f.file () != nullptr)
	      {
		return true;
	      }
	    if (f.last)
	      {
		m_last = true;
	      }
	  }
	return false;
      }

      // the S program step's next one, for the gauge after a block
      bool next_s_step_is (std::size_t i, const char *action) const
      {
	for (std::size_t k = i + 1; k < m_path.steps.size (); k++)
	  {
	    const std::string a = classify (k);
	    if (a.compare (0, 1, "S") == 0 && a.find ('.') == std::string::npos)
	      {
		return a == action;
	      }
	  }
	return false;
      }

      bool take (std::size_t i, const std::string &action, std::string &why)
      {
	const state_t &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	model_path::scheduler &sch = model_path::scheduler::instance ();
	const std::size_t dot = action.find ('.');
	const std::string name = action.substr (0, dot), who = dot == std::string::npos ? "" : action.substr (dot + 1);

	// the session's file operations: its thread is at the operation's first site
	if (name == "SOpen" || name == "SPreOp" || name == "SClose" || name == "SPostOp" || name == "SRunLog")
	  {
	    if (!hidden_ops (why))
	      {
		return false;
	      }
	    if (m_site["S"] != WANT)
	      {
		why = " S is at " + m_site["S"] + ", not at a file operation";
		return false;
	      }
	    return true;
	  }
	if ((name == "SOpenR" || name == "SPreOpR") && m_site["S"] == "unload.s.classes")
	  {
	    // after the object file's open the utility picks the classes: its reads there take the interrupt
	    return leave_wire ("S", plan (), why);
	  }
	if (name == "SOpenR" || name == "SPreOpR" || name == "SPostOpR" || name == "SLogR" || name == "SCloseR"
	    || name == "SRunOut" || name == "NextRead")
	  {
	    if (name == "SRunOut" && m_site["S"] != OUT)
	      {
		why = " S is at " + m_site["S"] + ", not at an output frame";
		return false;
	      }
	    return true;	// the result is the thread's own: it went on from its answer
	  }
	if (m_load && (name == "SStart" || name == "SRunTerm" || name == "SJoin" || name == "WExit" || name == "SStartIntr"))
	  {
	    return true;	// a load starts no thread: the model's writer has nothing to write
	  }
	if (name == "SStart")
	  {
	    if (!hidden_ops (why))
	      {
		return false;
	      }
	    if ((m_site["S"] != "unload.s.create" && !go ("S", { "unload.s.create" }, plan (), why))
		|| !go ("S", { "unload.s.fetch" }, plan (), why, { "unload.s.created", "unload.s.wcreate" }))
	      {
		return false;
	      }
	    (void) sch.inject ("S", [this] { bridge_unload_run (&m_obj, &m_file); });
	    m_frame = true;
	    m_site["W"] = sch.site_of ("W");
	    if (m_site["W"] != "unload.w.loop")
	      {
		why = " the writer is at " + m_site["W"] + ", not at its loop";
		return false;
	      }
	    return true;
	  }
	if (name == "SOpenIntr")
	  {
	    // the class list's lookups read the interrupt: the request ends with no file open
	    if (!hidden_ops (why))
	      {
		return false;
	      }
	    if (m_site["S"] != REPLY)
	      {
		why = " S is at " + m_site["S"] + ", not at the request's reply";
		return false;
	      }
	    m_wire = nullptr;
	    return true;
	  }
	if (name == "SStartIntr")
	  {
	    if (!hidden_ops (why))
	      {
		return false;
	      }
	    // the utility reads the interrupt before the threads: it goes on to the object file's close
	    return m_site["S"] == WANT || go ("S", { WANT }, plan (), why);
	  }
	if (name == "SRunEnq")
	  {
	    return go ("S", { "unload.p.flush_last" }, plan (), why, { "unload.s.fetch", "unload.s.fetching",
		       "unload.s.add", "unload.p.row"
								     });
	  }
	if (name == "SEnq")
	  {
	    const bool queued = num (to, "q") > num (from, "q");
	    const bool gauge = queued && next_s_step_is (i, "SRunOut");
	    plan pl = with ({ { "unload.flush", { true } }, { "unload.q_room", { queued } }, { "unload.gauge", { gauge } } });
	    if (gauge)
	      {
		return go ("S", { OUT }, pl, why);
	      }
	    return go ("S", { "unload.s.fetch", "unload.s.term" }, pl, why, { "unload.q.full" });
	  }
	if (name == "SRunIntr")
	  {
	    // the next fetch reads the interrupt
	    return go ("S", { "unload.s.term" }, plan (), why, { "unload.s.fetch", "unload.s.fetching", "unload.s.sfail" });
	  }
	if (name == "SRunTerm")
	  {
	    plan pl = with ({ { "unload.flush", { false } }, { "unload.q_room", { false } } });
	    if (value (to, "pcS") == "close")
	      {
		// the mutant no_join: the session thread goes on to the object file's close without the join
		return go ("S", { WANT }, pl, why, { "unload.s.fetch", "unload.s.fetching", "unload.s.term",
						     "unload.s.bcast", "unload.s.join", "unload.s.rest", "unload.s.rested", "unload.s.srest",
						     "unload.s.wterm", "unload.q.full", "unload.s.sfail", "unload.s.wjoin", "unload.s.leave"
						   });
	      }
	    return go ("S", { "unload.s.wjoin" }, pl, why, { "unload.s.fetch", "unload.s.fetching", "unload.s.term",
		       "unload.s.bcast", "unload.s.join", "unload.s.rest", "unload.s.rested", "unload.s.srest",
		       "unload.s.wterm", "unload.q.full", "unload.s.sfail"
							   });
	  }
	if (name == "SJoin")
	  {
	    release ("W");
	    m_frame = false;
	    return go ("S", { WANT }, plan (), why, { "unload.s.wjoin", "unload.s.leave" });
	  }
	if (name == "SEnd" && m_wire == nullptr && m_site["S"] == REPLY)
	  {
	    return true;	// the request is at its reply already (SOpenIntr)
	  }
	if (name == "SEnd")
	  {
	    if (!hidden_ops (why))
	      {
		return false;
	      }
	    // the request ends: the hang-up watch is joined (a watch that took the hang-up goes on), then the reply
	    if (m_tool_dead && m_site.count ("H") == 0)
	      {
		const std::string h = sch.site_of ("H", std::chrono::seconds (2));
		if (!h.empty ())
		  {
		    m_site["H"] = h;
		  }
	      }
	    release ("H");
	    read_wire ();
	    // to the reply (none after a frame that may have gone out in part: the request ends there)
	    const bool ok = m_site["S"] == REPLY || go ("S", { REPLY, IDLE }, plan (), why);
	    m_wire = nullptr;
	    return ok;
	  }
	if (name == "SEndR")
	  {
	    if (m_site["S"] == REPLY)
	      {
		m_dead_at_reply = m_tool_dead;
		return go ("S", { IDLE }, plan (), why);
	      }
	    return true;
	  }

	// the writer
	if (name == "WDeq")
	  {
	    // the option session_only: the writer hands its block over and waits
	    const char *at = value (to, "pcW") == "hand_w" ? "unload.w.hand" : WANT;
	    // unload.w.wait: the wait on an empty queue (UnloadLend WWait) is no step of this model
	    return go ("W", { at }, plan (), why, { "unload.w.loop", "unload.w.flush", "unload.w.wait" });
	  }
	if (name == "WHandR")
	  {
	    return go ("W", { "unload.w.flush", "unload.w.exit" }, plan (), why);
	  }
	if (name == "WWrR")
	  {
	    const std::string want = value (to, "pcW") == "exit" ? "unload.w.exit" : "unload.w.flush";
	    if (m_site["W"] != want)
	      {
		why = " W is at " + m_site["W"] + ", not at " + want;
		return false;
	      }
	    return true;
	  }
	if (name == "WExit")
	  {
	    return go ("W", { "unload.t.end" }, plan (), why, { "unload.w.loop", "unload.w.flush", "unload.w.wait",
		       "unload.w.exit"
							      });
	  }

	// a frame on the wire
	if (name == "Begin")
	  {
	    if (value (to, "kind." + who) == "end")
	      {
		return true;	// the final frame is the dispatcher's, written when the request ended (SEnd)
	      }
	    return go (who, { LOCKED }, plan (), why);
	  }
	if (name == "Head" || name == "HeadFail" || name == "Body" || name == "BodyDone" || name == "BodyFail")
	  {
	    if (value (to, "kind." + who) == "end" || value (from, "kind." + who) == "end")
	      {
		// the final frame: the request's reply, which the dispatcher writes once the session thread leaves
		// toolwire.reply
		if (name == "Head")
		  {
		    if (m_site["S"] != REPLY)
		      {
			why = " the request has no reply to write (S at " + m_site["S"] + ")";
			return false;
		      }
		    return true;
		  }
		if (m_site["S"] == REPLY)
		  {
		    m_dead_at_reply = m_tool_dead;
		    if (!go ("S", { IDLE }, plan (), why))
		      {
			return false;
		      }
		  }
		m_ended = !m_tool_dead && read_last ();
		const bool sent = name == "BodyDone";
		if (!m_tool_dead && m_ended != sent)
		  {
		    why = std::string (" the final frame was ") + (m_ended ? "" : "not ") + "written";
		    return false;
		  }
		return true;
	      }
	    if (name == "Head")
	      {
		return go (who, { HEAD }, plan (), why);
	      }
	    if (name == "Body")
	      {
		return go (who, { SENT }, plan (), why);
	      }
	    if (name == "BodyDone")
	      {
		// an output frame went out: the thread leaves it
		if (!go (who, { SENT }, plan (), why))
		  {
		    return false;
		  }
		return leave_wire (who, plan (), why);
	      }
	    if (name == "HeadFail" && m_tool_dead && !m_gave_up_seen)
	      {
		// a connection not given up yet: the code looks at its own flag only, it starts the frame, whose send
		// fails on the closed socket
		if (!go (who, { HEAD }, plan (), why))
		  {
		    return false;
		  }
	      }
	    return leave_wire (who, plan (), why);	// refused, or the send failed: the tool is gone
	  }
	if (name == "AbandonSend")
	  {
	    return leave_wire (who, with ({ { "toolwire.no_room", { true } }, { "toolwire.not_ready", { true } } }), why);
	  }
	if (name == "Wait" || name == "Eof")
	  {
	    return leave_wire (who, plan (), why);
	  }
	if (name == "Abandon")
	  {
	    return leave_wire (who, with ({ { "toolwire.not_ready", { true } } }), why);
	  }

	// the tool and the environment
	if (name == "ToolDo")
	  {
	    frame f;
	    if (!next_op (f))
	      {
		why = " the tool got no frame to do";
		return false;
	      }
	    const bool err = value (to, "u2") != "none" ? value (to, "ue2") == "TRUE" : value (to, "ue1") == "TRUE";
	    std::string bytes;
	    int status;
	    if (err)
	      {
		const int op = (int) get_be32 (&f.file ()->data[0]);
		status = op == CAS_CSQL_FILE_WRITE ? -ENOSPC : -EIO;
	      }
	    else
	      {
		status = m_tool->perform (f.file ()->data, bytes);
	      }
	    (void) tool::answer (m_fds[1], status, bytes);
	    return true;
	  }
	if (name == "ToolDie")
	  {
	    close (m_fds[1]);
	    m_fds[1] = -1;
	    m_tool_dead = true;
	    return true;
	  }
	if (name == "Interrupt")
	  {
	    (void) logtb_set_tran_index_interrupt (g_boot_thread, m_tran, true);
	    return true;
	  }
	if (name == "Hangup")
	  {
	    if (m_site.count ("H") != 0 && m_site["H"] == "gone")
	      {
		return true;	// the session thread's end waited for it: it interrupted the request then
	      }
	    m_site["H"] = sch.site_of ("H", std::chrono::seconds (2));
	    if (m_site["H"] != "toolwire.hangup")
	      {
		why = " the hang-up watch is at " + m_site["H"] + ", not at its interrupt";
		return false;
	      }
	    release ("H");
	    return true;
	  }
	why = " no code for the step " + action;
	return false;
      }

      // the wire's state, while the request is in the utility
      void read_wire ()
      {
	if (m_wire == nullptr)
	  {
	    return;
	  }
	if (m_site["S"] == IDLE)
	  {
	    // the request returned (a frame that may have gone out in part ends it without a reply): its wire, a local
	    // of fn_csql_request, is gone and holds nothing; a read of its memory reads whatever the stack holds now
	    m_held = false;
	    (void) model_path::scheduler::instance ().inject ("S", [this] { bridge_csql_wire_end (&m_gave_up, &m_torn); });
	    return;
	  }
	bridge_csql_wire_state (m_wire, &m_held, &m_gave_up, &m_torn);
      }

      // the request's last frame on the tool's end
      bool read_last ()
      {
	for (int k = 0; k < 16 && !m_last; k++)
	  {
	    frame n = m_tool->next (m_fds[1], k == 0 ? 2000 : 200);
	    if (!n.read)
	      {
		break;
	      }
	    m_last = n.last;
	    if (!n.last)
	      {
		m_frames.push_back (n);	// an operation the tool has not done yet
	      }
	  }
	return m_last;
      }

      std::string compare (const state_t &model)
      {
	std::string why;
	auto expect = [&why] (const char *name, const std::string &code, const std::string &model_value)
	{
	  if (code != model_value)
	    {
	      why += std::string (" ") + name + ": code " + code + ", model " + model_value + ";";
	    }
	};
	const std::string pcS = value (model, "pcS");
	if (m_wire != nullptr)
	  {
	    read_wire ();
	    // the mutex: held while a thread is inside a frame
	    expect ("mtx", m_held ? "held" : "free", value (model, "mtx") == "free" ? "free" : "held");
	    expect ("poisoned", m_gave_up ? "TRUE" : "FALSE", value (model, "poisoned"));
	    m_gave_up_seen = m_gave_up;
	    if (!m_tool_dead)
	      {
		expect ("downTorn", m_torn ? "TRUE" : "FALSE", value (model, "downTorn"));
	      }
	  }
	if (m_frame && (pcS == "run" || pcS == "enq" || pcS == "join"))
	  {
	    expect ("q", std::to_string (bridge_unload_queued (m_file)), value (model, "q"));
	  }
	if (pcS == "done")
	  {
	    // a session that gave up a frame or an answer is closed: by the reply, or without one when a frame may
	    // have gone out in part
	    // (or the reply's write failed on the closed socket of a tool that is gone: the session ends there)
	    expect ("closed", m_fn_ret == FN_CLOSE_CONN || m_torn || m_dead_at_reply ? "TRUE" : "FALSE", value (model, "closed"));
	  }
	return why;
      }

      // after a lasso: a thread the model never moves again is let go; the code leaves the lasso when it moves
      bool moves_a_stuck_process (std::string &why)
      {
	const auto &steps = m_path.steps;
	for (const char *who :
	     { "S", "W"
	     })
	  {
	    const std::string pc = std::string ("pc") + who, wk = std::string ("w.") + who;
	    bool acts = false;
	    for (std::size_t k = std::max (1, m_path.loop_to); k < steps.size (); k++)
	      {
		acts = acts || value (steps[k - 1].state, pc) != value (steps[k].state, pc)
		       || value (steps[k - 1].state, wk) != value (steps[k].state, wk);
	      }
	    const std::string from = m_site[who];
	    if (acts || from.empty () || from == IDLE || from == "gone" || from == "unload.t.end")
	      {
		continue;
	      }
	    // a session thread the model leaves at enq queues its block, into the room the last state has
	    set_plan (who, with ({ { "unload.flush", { true } }, { "unload.q_room", { num (steps.back ().state, "q") < m_qmax } } }));
	    std::string site = from;
	    for (int k = 0; k < 3 && (site == from || site == "unload.q.full"); k++)
	      {
		site = model_path::scheduler::instance ().advance (who, std::chrono::seconds (3));
		if (site.empty ())
		  {
		    break;
		  }
	      }
	    m_site[who] = site.empty () ? "gone" : site;
	    if (!site.empty () && site != from && site != "unload.q.full")
	      {
		why = " after the lasso " + std::string (who) + " went on from " + from + " to " + site;
		return true;
	      }
	  }
	return false;
      }

      int exec (const std::string &sql)
      {
	DB_QUERY_RESULT *result = NULL;
	DB_QUERY_ERROR error;
	int n = db_execute (sql.c_str (), &result, &error);
	if (result != NULL)
	  {
	    db_query_end (result);
	  }
	return n < 0 ? n : NO_ERROR;
      }

      // NB areas of one row: a row fills a heap page, which is an area of a fetch; random hex does not compress
      int make_class ()
      {
	if (m_load)
	  {
	    // a load of a table of one column: its object file is the tool's
	    std::ofstream obj (m_dir + "/obj");
	    obj << "%class [" << m_class << "] ([a])\n";
	    for (int r = 1; r <= 2000; r++)
	      {
		obj << r << "\n";
	      }
	    int error = exec ("CREATE TABLE " + m_class + " (a INT)");
	    return error == NO_ERROR ? db_commit_transaction () : error;
	  }
	int error = exec ("CREATE TABLE " + m_class + " (a INT, pad VARCHAR(16000))");
	unsigned int seed = 7707;
	for (int r = 0; error == NO_ERROR && r < std::max (1, m_nb); r++)
	  {
	    std::string pad (13900, '0');
	    for (char &c : pad)
	      {
		c = "0123456789abcdef"[rand_r (&seed) & 15];
	      }
	    error = exec ("INSERT INTO " + m_class + " VALUES (" + std::to_string (r + 1) + ", '" + pad + "')");
	  }
	if (error == NO_ERROR)
	  {
	    error = db_commit_transaction ();
	  }
	std::ofstream (m_dir + "/classes") << m_class << "\n";
	return error;
      }

      // as driver_session_run for a thin unloaddb of another host: a connection cub_master handed over, the
      // in-process client of a thin command tool, the request loop's state
      void begin ()
      {
	char driver_header[SRV_CON_CLIENT_INFO_SIZE] = { 0 };
	cubconn::adoption::session_config config;

	m_s_entry = claim ();
	memset (&config, 0, sizeof (config));
	memcpy (driver_header, SRV_CON_CLIENT_MAGIC_STR, strlen (SRV_CON_CLIENT_MAGIC_STR));
	driver_header[SRV_CON_MSG_IDX_CLIENT_TYPE] = CAS_CLIENT_CCI;
	driver_header[SRV_CON_MSG_IDX_PROTO_VERSION] = (char) (CAS_PROTO_INDICATOR | CURRENT_PROTOCOL);
	driver_header[SRV_CON_MSG_IDX_FUNCTION_FLAG] = (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);

	m_ctx = new client_session_context ();
	csc_activate (m_ctx);
	m_conn = css_make_conn (INVALID_SOCKET);
	const BOOT_CLIENT_TYPE type = m_load ? DB_CLIENT_TYPE_LOADDB_UTILITY : DB_CLIENT_TYPE_ADMIN_UTILITY;
	m_conn->client_type = type;
	m_conn->fold_remote = true;
	(void) css_increment_num_conn (type);
	css_insert_into_active_conn_list (m_conn);
	m_s_entry->conn_entry = m_conn;
	db_on_server = 0;

	cas_server_session_slot_begin (CAS_CLIENT_CCI, CAS_MAKE_PROTO_VER (driver_header), driver_header, "tool_files",
				       "127.0.0.1", &config);
	AU_DISABLE_PASSWORDS ();
	m_boot_error = db_restart_ex (m_load ? "loaddb" : "unloaddb", database (), "DBA", NULL, NULL, type);
	if (m_boot_error != NO_ERROR)
	  {
	    return;
	  }
	m_boot_error = session_adopt_client_context (m_s_entry, m_ctx);
	if (m_boot_error == NO_ERROR)
	  {
	    m_boot_error = make_class ();
	  }
	m_tran = tm_Tran_index;
	ux_get_default_setting ();
	memset (&m_net_buf, 0, sizeof (m_net_buf));
	net_buf_init (&m_net_buf, CAS_MAKE_PROTO_VER (driver_header));
	m_net_buf.data = (char *) malloc (NET_BUF_ALLOC_SIZE);
	m_net_buf.alloc_size = NET_BUF_ALLOC_SIZE;
	memset (&req_info, 0, sizeof (req_info));
	req_info.client_version = CAS_MAKE_PROTO_VER (driver_header);
	memcpy (req_info.driver_info, driver_header, SRV_CON_CLIENT_INFO_SIZE);
	req_info.need_rollback = TRUE;
	is_first_request = false;
	(void) socketpair (AF_UNIX, SOCK_STREAM, 0, m_fds);
      }

      void end ()
      {
	if (m_conn == nullptr)
	  {
	    return;
	  }
	if (m_boot_error == NO_ERROR)
	  {
	    (void) logtb_set_tran_index_interrupt (g_boot_thread, m_tran, false);
	    (void) ux_end_tran (CCI_TRAN_ROLLBACK, false, true);
	    (void) exec ("DROP TABLE IF EXISTS " + m_class);
	    (void) db_commit_transaction ();
	    db_set_keep_session (false);
	    (void) ux_end_session ();
	    hm_srv_handle_table_final ();
	    if (m_conn->session_p != NULL)
	      {
		db_on_server++;
		session_destroy_attached_sessions (m_s_entry, m_conn->session_p, m_conn->client_id);
		db_on_server--;
	      }
	    (void) boot_unregister_client (tm_Tran_index);
	    tm_Tran_index = NULL_TRAN_INDEX;
	  }
	if (m_net_buf.data != NULL)
	  {
	    net_buf_destroy (&m_net_buf);
	  }
	cas_server_session_slot_end ();
	m_s_entry->conn_entry = NULL;
	css_prepare_shutdown_conn (m_conn);
	css_free_conn (m_conn);
	m_conn = nullptr;
	m_s_entry->tran_index = NULL_TRAN_INDEX;
	csc_deactivate ();
	for (int &fd : m_fds)
	  {
	    if (fd >= 0)
	      {
		close (fd);
		fd = -1;
	      }
	  }
      }

      // the thin unloaddb's request: the class, into the tool's directory, by one extractor, verbose
      void send_request ()
      {
	int iv[CAS_CSQL_UTILITY_INT_ARGS] = { 0x0800 | 0x1000 | 0x0010 | 0x0002 | (m_verbose ? 0x0040 : 0), 0, 100, 0x100,
					      1, -1, 1 << 8, 0
					    };
	std::string names = m_dir + "/classes\n" + m_dir + "\ntf\ndba\nunloaddb\n\n";
	std::string where = "18\n" + m_dir;
	if (m_load)
	  {
	    // cubrid loaddb -C -u dba -d <obj> db: the schema, index, trigger, object, error, ignore and schema list
	    // files, the user, then the tool's directory
	    const int load_iv[CAS_CSQL_UTILITY_INT_ARGS] = { 0x0200, 5000, 10240, 0, 0, 0, 0, 0 };
	    std::copy (load_iv, load_iv + CAS_CSQL_UTILITY_INT_ARGS, iv);
	    names = "\n\n\n" + m_dir + "/obj\n\n\n\ndba\n" + m_dir + "\n";
	    where.clear ();
	  }
	const std::string sv[CAS_CSQL_UTILITY_STR_ARGS] = { database (), names, where };
	std::string body (1, (char) CAS_FC_CSQL_REQUEST);
	auto arg_int = [&body] (int v)
	{
	  put_be32 (body, 4);
	  put_be32 (body, (uint32_t) v);
	};
	auto arg_str = [&body] (const std::string &v)
	{
	  put_be32 (body, (uint32_t) v.size () + 1);
	  body.append (v.c_str (), v.size () + 1);
	};
	arg_int (CAS_CSQL_SUB_UTILITY);
	arg_str (m_load ? UTIL_OPTION_LOADDB : UTIL_OPTION_UNLOADDB);
	for (int v : iv)
	  {
	    arg_int (v);
	  }
	for (const std::string &v : sv)
	  {
	    arg_str (v);
	  }
	std::string head;
	put_be32 (head, (uint32_t) body.size ());
	head.append (4, '\0');
	(void) write (m_fds[1], head.data (), head.size ());
	(void) write (m_fds[1], body.data (), body.size ());
      }

      const model_path::path &m_path;
      int m_nb, m_qmax;
      std::unique_ptr<model_path::actor> m_s;
      std::unique_ptr<tool> m_tool;
      THREAD_ENTRY *m_s_entry = nullptr;
      client_session_context *m_ctx = nullptr;
      CSS_CONN_ENTRY *m_conn = nullptr;
      T_NET_BUF m_net_buf;
      int m_fds[2] = { -1, -1 };	// [0] the session thread's end, [1] the tool's
      int m_tran = NULL_TRAN_INDEX;
      int m_boot_error = ER_FAILED;
      FN_RETURN m_fn_ret = FN_KEEP_CONN;
      char m_cwd[PATH_MAX] = { 0 };
      std::string m_dir, m_class;
      int m_pre = 0, m_post = 0;	// the path's SPreOp and SPostOp steps
      bool m_all = false;	// a recorded run: the path models every operation of the session thread
      bool m_load = false;	// the request is a loaddb's
      bool m_ack_close = false;	// the option Ack = "close": writes are not answered
      bool m_verbose = false;	// the unload is verbose
      std::string m_asked;	// the operation the session thread asked for last
      void *m_wire = nullptr;
      bool m_held = false, m_gave_up = false, m_torn = false;
      bool m_gave_up_seen = false;	// the wire was given up at the last comparison
      bool m_dead_at_reply = false;	// the tool was gone when the request's reply was written
      void *m_obj = nullptr, *m_file = nullptr;
      bool m_frame = false;	// the session thread is in process_class
      bool m_tool_dead = false, m_last = false, m_ended = false;
      std::deque<frame> m_frames;	// read by the tool, not yet done
      std::map<std::string, std::string> m_site;
      std::mutex m_plan_mutex;
      std::map<std::string, plan> m_plans;
      const bool m_trace_sites = getenv ("MODEL_PATH_TRACE") != NULL && strcmp (getenv ("MODEL_PATH_TRACE"), "2") == 0;
  };

  void on_step (const char *site)
  {
    if (g_driver != nullptr)
      {
	g_driver->on_step (site);
      }
  }
}

TEST (ToolFilesPath, Follow)
{
  signal (SIGPIPE, SIG_IGN);	// the tool's end and the server's end write to sockets the other side closed
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ({ "unload.", "toolwire." });
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    tool_files_driver d (p);
    followed = d.follow (why);
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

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
      std::cerr << "usage: test_tool_files_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
