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
 * test_logwr_stop_paths.cpp - the server's stop against a session that serves a peer's log receiver, driven along
 *                             the paths of LogwrStop
 *
 * The spec (tooling repository docs/tla/CBRD-27430-logwr-stop, LogwrStop.tla) and its refinement map (MAP.md)
 * describe the two phases of the stop of the adopted sessions (adoption::stop_sessions (), the shutdown's last
 * flush, adoption::stop_log_writers ()), a session in xlogwr_get_log_pages (), the hangup watch of its request,
 * a log flush, and another session's request. This test boots the server in-process on a database of its own,
 * starts the adoption manager, and is the peer's log receiver and the other session's driver:
 *   l, the receiver's session thread (a LOG_COPIER's DIRECT_CONNECT and its CAS_CSQL_SUB_LOGWR request), parked at
 *      the logwr.* sites of xlogwr_get_log_pages () and of its wait, adopt.cleanup.cleared and adopt.finish.erased;
 *   n, the other session's thread, parked at cancel.req.begun, suspend.wait / suspend.woken (a wait for the page
 *      latch the holder x keeps on the table's first heap page, which its SELECT reads), cancel.req.done,
 *      drv.sess.loop_done and the sites of its end;
 *   m, the stop: stop_sessions (), the tail (an empty log record and logpb_force_flush_pages ()), stop_log_writers ();
 *   f, a flush of the running server; h, the hangup watch of l's request (logwr.hangup, kill.woke);
 *   the test itself is the peer: it reads the pages l sends, answers with the next page request, or hangs up.
 * After every step the code's state is compared with the model's: llogwr (the connection's stop_phase), lintr
 * (l's transaction interrupt), lres (l's resume status while it waits) and lfetch (its writer entry is FETCH).
 *   - a witness path must be followed state by state; at a state where the stop has ended with the peer
 *     connected, the pages the peer got hold the shutdown's last record (TailDelivered);
 *   - a mutant path must be left by the code before the end; a liveness mutant's path that ends in stuttering is
 *     left when the code moves after it (a round of the stop, a wake). The same test fails on a build with the
 *     defect planted (mutants/<Mutant>.patch).
 */

#include "model_path.hpp"
#include "tla_tmp.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "connection_defs.h"
#include "connection_globals.h"
#include "critical_section.h"
#include "db_client_type.hpp"
#include "environment_variable.h"
#include "error_manager.h"
#include "heap_file.h"
#include "locator_sr.h"
#include "log_impl.h"
#include "log_manager.h"
#include "log_record.hpp"
#include "log_storage.hpp"
#include "log_writer.h"
#include "message_catalog.h"
#include "network.h"
#include "object_representation.h"
#include "page_buffer.h"
#include "server_support.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"
#include "xserver_interface.h"

#undef FREE
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wredundant-decls"
#include "cas_protocol.h"
#pragma GCC diagnostic pop

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <unistd.h>

#include <atomic>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <vector>

extern void bridge_net_server_init (void);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;
  const char *const TABLE = "lwsp_t";

  const char *database ()
  {
    const char *name = getenv ("LOGWR_STOP_PATHS_DB");
    return name != nullptr ? name : "lwspdb";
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
    bridge_net_server_init ();
    ASSERT_EQ (boot_restart_server (g_boot_thread, false, database (), false, &check_args, NULL, true), NO_ERROR);
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
    // the log flush wakes the waiting log writers of an HA server only (logpb_flush_all_append_pages)
    prm_set_integer_value (PRM_ID_HA_MODE, HA_MODE_FAIL_BACK);
    // the receiver's next page request comes when the path says, not within the default 5 s
    prm_set_integer_value (PRM_ID_HA_COPY_LOG_TIMEOUT, -1);
  }

  // the names the driver has ready for the next session thread and for the hangup watch of l's request
  std::mutex g_names_mutex;
  std::deque<std::string> g_session_names, g_hangup_names;
  std::map<std::string, THREAD_ENTRY *> g_entry;	// the thread entry of a session's thread, at its last site

  bool parks (const std::string &who, const char *site)
  {
    auto is = [site] (const char *s)
    {
      return strcmp (site, s) == 0;
    };
    if (who == "l")
      {
	return (strncmp (site, "logwr.", 6) == 0 && !is ("logwr.flush.woke") && !is ("logwr.hangup"))
	       || is ("adopt.cleanup.cleared") || is ("adopt.finish.erased");
      }
    if (who == "n")
      {
	return is ("cancel.req.begun") || is ("suspend.wait") || is ("suspend.woken") || is ("cancel.req.done")
	       || is ("drv.sess.loop_done") || is ("adopt.cleanup.cleared") || is ("adopt.finish.erased");
      }
    if (who == "h")
      {
	return is ("logwr.hangup") || is ("kill.woke");
      }
    if (who == "m")
      {
	return strncmp (site, "adopt.stop.", 11) == 0 || is ("adopt.logwr.round") || is ("logwr.flush.woke");
      }
    if (who == "f")
      {
	return is ("logwr.flush.woke");
      }
    return false;
  }

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (model_path::scheduler::current ().empty ())
      {
	std::string name;
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  std::deque<std::string> *names = strcmp (site, "drv.sess.start") == 0 ? &g_session_names
					   : strcmp (site, "logwr.hangup") == 0 ? &g_hangup_names : nullptr;
	  if (names == nullptr || names->empty ())
	    {
	      return;
	    }
	  name = names->front ();
	  names->pop_front ();
	}
	s.bind (name);
      }
    const std::string &who = model_path::scheduler::current ();
    if (parks (who, site))
      {
	// the sign-off runs after the session's cleanup gave its thread entry back
	if ((who == "l" || who == "n") && strncmp (site, "adopt.finish.", 13) != 0)
	  {
	    std::lock_guard<std::mutex> lock (g_names_mutex);
	    g_entry[who] = thread_get_thread_entry_info ();
	  }
	s.park (site);
      }
  }

  void put_be32 (std::string &out, int v)
  {
    const uint32_t n = htonl ((uint32_t) v);
    out.append ((const char *) &n, 4);
  }

  int get_be32 (const char *p)
  {
    uint32_t n;
    memcpy (&n, p, 4);
    return (int) ntohl (n);
  }

  // a request of the CAS protocol: the function code and its arguments, each with its length
  struct request
  {
    std::string body;

    explicit request (int func_code)
    {
      body.push_back ((char) func_code);
    }
    request &raw (const char *data, int size)
    {
      put_be32 (body, size);
      body.append (data, (size_t) size);
      return *this;
    }
    request &i (int v)
    {
      const uint32_t n = htonl ((uint32_t) v);
      return raw ((const char *) &n, 4);
    }
    request &c (char v)
    {
      return raw (&v, 1);
    }
    request &z (const std::string &v)
    {
      return raw (v.c_str (), (int) v.size () + 1);
    }
  };

  bool send_all (int fd, const std::string &bytes)
  {
    return send (fd, bytes.data (), bytes.size (), MSG_NOSIGNAL) == (ssize_t) bytes.size ();
  }

  bool send_request (int fd, const request &rq)
  {
    std::string frame;
    put_be32 (frame, (int) rq.body.size ());
    frame.append ("\xff\xff\xff\xff", 4);
    return send_all (fd, frame + rq.body);
  }

  bool read_exact (int fd, void *buf, std::size_t n, int ms = 5000)
  {
    char *p = (char *) buf;
    while (n > 0)
      {
	struct pollfd pfd = { fd, POLLIN, 0 };
	if (poll (&pfd, 1, ms) <= 0)
	  {
	    return false;
	  }
	const ssize_t r = recv (fd, p, n, 0);
	if (r <= 0)
	  {
	    return false;
	  }
	p += r;
	n -= (std::size_t) r;
      }
    return true;
  }

  // a CAS reply: its length, the 4 bytes of the session's state, the body
  bool read_reply (int fd, std::string &body, int ms = 10000)
  {
    char head[8];
    if (!read_exact (fd, head, 8, ms))
      {
	return false;
      }
    body.assign ((std::size_t) get_be32 (head), '\0');
    return body.empty () || read_exact (fd, &body[0], body.size (), ms);
  }

  int connect_adoption ()
  {
    const char *tmp = envvar_get ("TMP");
    const std::string path = std::string (tmp != nullptr && tmp[0] != '\0' ? tmp : "/tmp") + "/" + envvar_prefix ()
			     + "_adopt_" + database ();
    struct sockaddr_un addr;
    memset (&addr, 0, sizeof (addr));
    addr.sun_family = AF_UNIX;
    strncpy (addr.sun_path, path.c_str (), sizeof (addr.sun_path) - 1);
    const int fd = socket (AF_UNIX, SOCK_STREAM, 0);
    if (fd >= 0 && ::connect (fd, (struct sockaddr *) &addr, sizeof (addr)) != 0)
      {
	close (fd);
	return -1;
      }
    return fd;
  }

  // a tool's connection of the given client type: DIRECT_CONNECT, DIRECT_ACCEPT, the connect reply
  // remote: as a peer's log receiver comes, a descriptor cub_master passes (adopt_remote), from an HA node
  int connect_tool (int client_type, model_path::actor *remote = NULL)
  {
    int fd = -1;
    if (remote != NULL)
      {
	int pair[2];
	if (socketpair (AF_UNIX, SOCK_STREAM, 0, pair) != 0)
	  {
	    return -1;
	  }
	model_path::scheduler::instance ().set_choice ([] (const std::string &choice, const void *, bool computed)
	{
	  return choice == "adopt.peer_near" ? true : computed;
	});
	// on a thread with an entry, as the server's master reader thread
	if (remote->post ([&pair] { cubconn::adoption::adopt_remote (pair[1], (cubconn::adoption::reject_reason) 0); })
	    != model_path::scheduler::IDLE)
	  {
	    close (pair[0]);
	    return -1;
	  }
	fd = pair[0];
      }
    else
      {
	fd = connect_adoption ();
      }
    if (fd < 0)
      {
	return -1;
      }
    cubconn::adoption::direct_connect_body body;
    memset (&body, 0, sizeof (body));
    body.client_type = (unsigned char) client_type;
    memcpy (body.driver_header, "CUBRK", 5);
    body.driver_header[5] = (char) CAS_CLIENT_CCI;
    body.driver_header[6] = (char) (CAS_PROTO_INDICATOR | CURRENT_PROTOCOL);
    body.driver_header[7] = (char) (BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT);
    strncpy (body.db_info, database (), SRV_CON_DBNAME_SIZE - 1);
    strncpy (body.db_info + SRV_CON_DBNAME_SIZE, "dba", SRV_CON_DBUSER_SIZE - 1);
    strncpy (body.db_info + SRV_CON_DBNAME_SIZE + SRV_CON_DBUSER_SIZE + SRV_CON_DBPASSWD_SIZE, "thin_csql",
	     SRV_CON_URL_SIZE - 1);
    cubconn::adoption::msg_header header;
    header.magic = cubconn::adoption::PROTO_MAGIC;
    header.op = (unsigned int) cubconn::adoption::msg_op::DIRECT_CONNECT;
    header.length = sizeof (body);
    cubconn::adoption::msg_header accept;
    char head[8];
    char reply[CAS_CONNECTION_REPLY_SIZE];
    if (send (fd, &header, sizeof (header), MSG_NOSIGNAL) != (ssize_t) sizeof (header)
	|| send (fd, &body, sizeof (body), MSG_NOSIGNAL) != (ssize_t) sizeof (body)
	|| !read_exact (fd, &accept, sizeof (accept), 30000)
	|| accept.op != (unsigned int) cubconn::adoption::msg_op::DIRECT_ACCEPT || !read_exact (fd, head, 8, 30000)
	|| !read_exact (fd, reply, sizeof (reply), 30000))
      {
	close (fd);
	return -1;
      }
    return fd;
  }

  std::string unquote (const std::string &v)
  {
    return v.size () >= 2 && v.front () == '"' && v.back () == '"' ? v.substr (1, v.size () - 2) : v;
  }

  THREAD_ENTRY *claim ()
  {
    THREAD_ENTRY *e = cubthread::get_manager ()->claim_entry ();
    e->register_id ();
    e->type = TT_SERVER;
    e->tran_index = LOG_SYSTEM_TRAN_INDEX;
    e->m_status = cubthread::entry::status::TS_RUN;
    e->shutdown = false;
    e->get_error_context ().register_thread_local ();
    return e;
  }

  class logwr_stop_driver
  {
    public:
      explicit logwr_stop_driver (const model_path::path &p)
	: m_path (p)
	, m_with_n (p.constant ("WithN") == "TRUE")
	, m_m (new model_path::actor ("m"))
	, m_f (new model_path::actor ("f"))
	, m_x (new model_path::actor ("x"))
      {
	for (const model_path::step &s : p.steps)
	  {
	    m_n_waits = m_n_waits || s.action == "NSusp";
	  }
	m_m->post ([this] { m_m_entry = claim (); });
	m_f->post ([this] { m_f_entry = claim (); });
	m_x->post ([this] { m_x_entry = claim (); });
	m_ok = cubconn::adoption::start (database ()) == NO_ERROR && make_table () && start_n () && start_l ();
      }

      ~logwr_stop_driver ()
      {
	// a stop or a session the path left inside a wait must not keep the test from its verdict
	std::thread watchdog ([this]
	{
	  std::unique_lock<std::mutex> lock (m_end_mutex);
	  if (!m_end_cv.wait_for (lock, std::chrono::seconds (20), [this] { return m_ended; }))
	  {
	    std::cout << "teardown did not end in 20 s; exiting with the verdict" << std::endl;
	    std::cout.flush ();
	    _exit (::testing::Test::HasFailure () ? 1 : 0);
	  }
	});
	model_path::scheduler::instance ().uninstall ();
	for (int fd :
	     {
		     m_l_fd, m_n_fd
	     })
	  {
	    if (fd >= 0)
	      {
		close (fd);
	      }
	  }
	if (m_held != NULL)
	  {
	    m_x->post ([this] { pgbuf_unfix_and_init (m_x_entry, m_held); });
	  }
	m_m.reset ();	// what is left of its command (a stop) ends here
	m_f.reset ();
	m_x.reset ();
	if (!m_freed)
	  {
	    cubconn::adoption::stop ();
	  }
	for (THREAD_ENTRY *e :
	     {
		     m_m_entry, m_f_entry, m_x_entry
	     })
	  {
	    if (e != nullptr)
	      {
		e->tran_index = NULL_TRAN_INDEX;
		e->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
	{
	  std::lock_guard<std::mutex> lock (m_end_mutex);
	  m_ended = true;
	}
	m_end_cv.notify_all ();
	watchdog.join ();
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the adoption manager, the table or the sessions could not be set up:" + m_setup;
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
		return i;
	      }
	  }
	if (m_path.loop_to != 0 && m_path.lasso_end == m_path.steps.size () && moves_after_stutter (why))
	  {
	    // the lasso ends in stuttering: a code that takes a step after it has left the path at its end
	    return m_path.steps.size () - 1;
	  }
	return i;
      }

      // TailDelivered on the code's own state: a stop that has ended with the peer connected has sent the peer
      // the shutdown's last record (when the receiver's session was a log writer at the stop's first round)
      bool invariants_hold (std::string &why)
      {
	if (m_freed && !m_peer_gone && m_l_logwr_at_round && m_tail_appended && !tail_received ())
	  {
	    why = "the stop has ended, the peer is connected and has not got the shutdown's last record";
	    return false;
	  }
	return true;
      }

    private:
      static model_path::scheduler &sched ()
      {
	return model_path::scheduler::instance ();
      }

      bool fail (std::string &why, const std::string &what)
      {
	why = " " + what;
	return false;
      }

      // a csql session that makes the table and leaves (unnamed: it parks nowhere)
      bool make_table ()
      {
	const int fd = connect_tool (DB_CLIENT_TYPE_CSQL);
	if (fd < 0)
	  {
	    m_setup = " no csql session for the table";
	    return false;
	  }
	const std::string sql = std::string ("drop table if exists ") + TABLE + "; create table " + TABLE + " (a int);";
	std::string reply;
	const bool ok = send_request (fd, request (CAS_FC_CSQL_REQUEST).i (CAS_CSQL_SUB_EXECUTE)
				      .i (CAS_CSQL_FLAG_AUTO_COMMIT).i (0).i (1).i (0).z ("").z ("").z ("").z (sql).z (""))
			&& read_reply (fd, reply);
	close (fd);
	if (!ok)
	  {
	    m_setup = " the table was not made";
	  }
	return ok;
      }

      // N: a driver's request (EXECUTE_BATCH of a SELECT, which reads the table's first heap page; GET_DB_VERSION
      // reads nothing), parked at its start; with NSusp in the path, x first holds that page. Not the class record: a
      // debug build reads it first in a check with interrupts off, a wait the stop's wake passes by. Not a csql
      // request: its hangup watch would wake n when the stop closes the connection.
      bool start_n ()
      {
	if (!m_with_n)
	  {
	    return true;
	  }
	if (m_n_waits)
	  {
	    const std::string name = std::string ("dba.") + TABLE;
	    m_x->post ([this, name]
	    {
	      OID class_oid;
	      if (xlocator_find_class_oid (m_x_entry, name.c_str (), &class_oid, NULL_LOCK) == LC_CLASSNAME_EXIST)
		{
		  HFID hfid;
		  bool found = false;
		  if (heap_get_class_info (m_x_entry, &class_oid, &hfid, NULL, &found) == NO_ERROR && found)
		    {
		      VPID vpid = { hfid.hpgid, hfid.vfid.volid };
		      m_held = pgbuf_fix (m_x_entry, &vpid, OLD_PAGE, PGBUF_LATCH_WRITE, PGBUF_UNCONDITIONAL_LATCH);
		    }
		}
	    });
	    if (m_held == NULL)
	      {
		m_setup = " x could not latch the table's first heap page";
		return false;
	      }
	  }
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  g_session_names.push_back ("n");
	}
	m_n_fd = connect_tool (DB_CLIENT_TYPE_CSQL);
	const std::string select = std::string ("select a from ") + TABLE;
	const request rq = m_n_waits ? request (CAS_FC_EXECUTE_BATCH).c (0).i (0).z (select)
			   : request (CAS_FC_GET_DB_VERSION).c (1);
	if (m_n_fd < 0 || !send_request (m_n_fd, rq))
	  {
	    m_setup = " n's request was not sent";
	    return false;
	  }
	m_n_site = sched ().site_of ("n", std::chrono::seconds (10));
	if (m_n_site != "cancel.req.begun")
	  {
	    m_setup = " n is at " + (m_n_site.empty () ? std::string ("no site") : m_n_site);
	    return false;
	  }
	return true;
      }

      // L: the receiver's LOGWR request from the page the log is appended to now, parked as it enters
      bool start_l ()
      {
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  g_session_names.push_back ("l");
	  g_hangup_names.push_back ("h");
	}
	m_l_fd = connect_tool (DB_CLIENT_TYPE_LOG_COPIER, m_x.get ());
	if (m_l_fd < 0)
	  {
	    m_setup = " no LOG_COPIER session";
	    return false;
	  }
	m_next_pageid = log_Gl.hdr.append_lsa.load ().pageid;
	OR_ALIGNED_BUF (CAS_CSQL_LOGWR_REQUEST_SIZE) a_req;
	char *ptr = or_pack_int64 (OR_ALIGNED_BUF_START (a_req), m_next_pageid);
	ptr = or_pack_int (ptr, (int) LOGWR_MODE_SYNC);
	ptr = or_pack_int (ptr, NO_ERROR);
	if (!send_request (m_l_fd, request (CAS_FC_CSQL_REQUEST).i (CAS_CSQL_SUB_LOGWR)
			   .raw (OR_ALIGNED_BUF_START (a_req), CAS_CSQL_LOGWR_REQUEST_SIZE)))
	  {
	    m_setup = " the LOGWR request was not sent";
	    return false;
	  }
	m_l_site = sched ().site_of ("l", std::chrono::seconds (10));
	if (m_l_site != "logwr.begin")
	  {
	    m_setup = " l is at " + (m_l_site.empty () ? std::string ("no site") : m_l_site);
	    return false;
	  }
	m_l_in = true;
	return true;
      }

      THREAD_ENTRY *entry_of (const std::string &who)
      {
	std::lock_guard<std::mutex> lock (g_names_mutex);
	auto it = g_entry.find (who);
	return it != g_entry.end () ? it->second : nullptr;
      }

      // the peer reads what l sent: a GET_NEXT_LOG_PAGES frame and its pages
      bool peer_reads (std::string &why)
      {
	char head[OR_INT_SIZE * 2];
	if (!read_exact (m_l_fd, head, sizeof (head)))
	  {
	    return fail (why, "the peer got no frame after l's send");
	  }
	int code, size;
	(void) or_unpack_int (or_unpack_int (head, &code), &size);
	if (code != GET_NEXT_LOG_PAGES || size < 0)
	  {
	    return fail (why, "the peer got frame " + std::to_string (code) + ", not log pages");
	  }
	std::string area ((std::size_t) size, '\0');
	if (size > 0 && !read_exact (m_l_fd, &area[0], area.size ()))
	  {
	    return fail (why, "the peer got fewer pages than the frame said");
	  }
	for (std::size_t at = 0; at + LOG_PAGESIZE <= area.size (); at += LOG_PAGESIZE)
	  {
	    const LOG_PAGE *page = (const LOG_PAGE *) (area.data () + at);
	    m_pages[page->hdr.logical_pageid].push_back (area.substr (at, LOG_PAGESIZE));
	    m_next_pageid = page->hdr.logical_pageid;
	  }
	return true;
      }

      // the peer's next page request: from the last page it got, which the server sends again when it fills up
      bool peer_asks (std::string &why)
      {
	OR_ALIGNED_BUF (CAS_CSQL_LOGWR_REQUEST_SIZE) a_req;
	char *ptr = or_pack_int64 (OR_ALIGNED_BUF_START (a_req), m_next_pageid);
	ptr = or_pack_int (ptr, (int) LOGWR_MODE_SYNC);
	ptr = or_pack_int (ptr, NO_ERROR);
	if (!send_all (m_l_fd, std::string (OR_ALIGNED_BUF_START (a_req), CAS_CSQL_LOGWR_REQUEST_SIZE)))
	  {
	    return fail (why, "the peer could not ask for the next pages");
	  }
	return true;
      }

      // a page copy the peer got holds the shutdown's last record
      bool tail_received () const
      {
	auto it = m_pages.find (m_tail_lsa.pageid);
	if (it == m_pages.end ())
	  {
	    return false;
	  }
	for (const std::string &copy : it->second)
	  {
	    const LOG_PAGE *page = (const LOG_PAGE *) copy.data ();
	    LOG_RECORD_HEADER head;
	    if ((std::size_t) m_tail_lsa.offset + sizeof (head) > LOG_PAGESIZE - sizeof (LOG_HDRPAGE))
	      {
		continue;
	      }
	    memcpy (&head, page->area + m_tail_lsa.offset, sizeof (head));
	    if (head.type == LOG_DUMMY_GENERIC)
	      {
		return true;
	      }
	  }
	return false;
      }

      // an empty record and the flush, on the actor's thread: the tail of the shutdown (m) or a commit's flush (f)
      std::string flush_on (model_path::actor &a, THREAD_ENTRY *&entry, LOG_LSA *record_lsa)
      {
	return a.post ([&entry, record_lsa]
	{
	  if (record_lsa != NULL)
	    {
	      *record_lsa = log_Gl.prior_info.prior_lsa;
	    }
	  log_append_empty_record (entry, LOG_DUMMY_GENERIC, NULL);
	  logpb_force_flush_pages (entry);
	});
      }

      bool at (const std::string &who, const std::string &got, const std::set<std::string> &want, std::string &why)
      {
	if (want.count (got) == 0)
	  {
	    std::string list;
	    for (const std::string &w : want)
	      {
		list += (list.empty () ? "" : " or ") + w;
	      }
	    return fail (why, who + " is at " + (got.empty () ? std::string ("no site") : got) + ", the model at " + list);
	  }
	return true;
      }

      // advances an actor through the sites it may pass until one it must end at
      std::string advance_to (const std::string &who, const std::set<std::string> &pass,
			      std::chrono::milliseconds timeout = std::chrono::seconds (5))
      {
	std::string site = sched ().advance (who, timeout);
	for (int k = 0; k < 64 && pass.count (site) != 0; k++)
	  {
	    site = sched ().advance (who, timeout);
	  }
	return site;
      }

      static const std::map<std::string, std::string> &l_site_pc ()
      {
	static const std::map<std::string, std::string> map =
	{
	  { "logwr.begin", "req" }, { "logwr.entered", "reg" }, { "logwr.requested", "reg" }, { "logwr.delayed", "reg" },
	  { "logwr.registered", "pre" }, { "logwr.wait.set", "set" }, { "logwr.wait.woken", "woke" },
	  { "logwr.copying", "send" }, { "logwr.checked", "send" }, { "logwr.sent", "await" }, { "logwr.error", "end" },
	  { "adopt.cleanup.cleared", "out" }, { "adopt.finish.erased", "gone" }
	};
	return map;
      }

      std::string l_pc () const
      {
	if (m_l_waiting)
	  {
	    return "susp";
	  }
	auto it = l_site_pc ().find (m_l_site);
	return it != l_site_pc ().end () ? it->second : m_l_site;
      }

      // l goes on to the site of the model's next lpc
      bool l_to (const std::string &pc, std::string &why, std::chrono::milliseconds timeout = std::chrono::seconds (5))
      {
	m_l_site = sched ().advance ("l", timeout);
	if (l_pc () != pc)
	  {
	    return fail (why, "l went to " + (m_l_site.empty () ? std::string ("no site") : m_l_site) + " (lpc "
			 + l_pc () + "), the model to lpc=" + pc);
	  }
	if (pc == "end" || pc == "out" || pc == "gone")
	  {
	    m_l_in = pc == "end";
	  }
	return true;
      }

      // the hangup watch of l's request has seen the hangup (the peer's, or the stop's shutdown of the socket)
      bool h_fired (std::string &why)
      {
	m_h_site = sched ().site_of ("h", std::chrono::seconds (5));
	return at ("h", m_h_site, { "logwr.hangup" }, why);
      }

      bool take (std::size_t i, std::string &why)
      {
	const std::string &a = m_path.steps[i].action;
	const std::map<std::string, std::string> &to = m_path.steps[i].state;
	const std::map<std::string, std::string> &from = m_path.steps[i - 1].state;

	if (a == "Term" || a == "Serving")
	  {
	    return true;
	  }

	// ---- L ----
	if (a == "LEnter")
	  {
	    return l_to ("reg", why);
	  }
	if (a == "LReg" || a == "LSet" || a == "LCheck")
	  {
	    return l_to (to.at ("lpc"), why);
	  }
	if (a == "LWait")
	  {
	    // into pthread_cond_wait: no site until a signal ends it
	    m_l_site = sched ().advance ("l", std::chrono::milliseconds (300));
	    if (!m_l_site.empty ())
	      {
		return fail (why, "l did not wait (it went to " + m_l_site + ")");
	      }
	    m_l_waiting = true;
	    return true;
	  }
	if (a == "LWoken")
	  {
	    m_l_site = sched ().site_of ("l", std::chrono::seconds (5));
	    m_l_waiting = m_l_site.empty ();
	    return at ("l", m_l_site, { "logwr.wait.woken" }, why);
	  }
	if (a == "LSend")
	  {
	    if (!l_to (to.at ("lpc"), why))
	      {
		return false;
	      }
	    return to.at ("lpc") != "await" || peer_reads (why);
	  }
	if (a == "LAwait")
	  {
	    if (to.at ("lpc") == "reg" && !peer_asks (why))
	      {
		return false;
	      }
	    return l_to (to.at ("lpc"), why);
	  }
	if (a == "LEnd")
	  {
	    m_l_site = advance_to ("l", { "logwr.error" });
	    m_l_in = false;
	    if (m_l_site.empty () && m_freed)
	      {
		// registry_begin_session_cleanup () on a deleted manager finds none and passes no site
		m_l_site = "adopt.cleanup.cleared";
	      }
	    return at ("l", m_l_site, { "adopt.cleanup.cleared" }, why);
	  }
	if (a == "LSignOff")
	  {
	    m_l_site = sched ().advance ("l");
	    if (m_l_site.empty () && m_freed)
	      {
		// registry_session_finished () on a deleted manager: the model's use after free
		m_l_site = "adopt.finish.erased";
	      }
	    return at ("l", m_l_site, { "adopt.finish.erased" }, why);
	  }

	// ---- N ----
	if (a == "NSusp")
	  {
	    m_n_site = sched ().advance ("n");
	    return at ("n", m_n_site, { "suspend.wait" }, why);
	  }
	if (a == "NWoken")
	  {
	    m_n_site = sched ().advance ("n");
	    return at ("n", m_n_site, { "suspend.woken" }, why);
	  }
	if (a == "NDone")
	  {
	    m_n_site = sched ().advance ("n");
	    return at ("n", m_n_site, { "cancel.req.done" }, why);
	  }
	if (a == "NEof")
	  {
	    m_n_site = sched ().advance ("n");
	    return at ("n", m_n_site, { "drv.sess.loop_done" }, why);
	  }
	if (a == "NEnd")
	  {
	    m_n_site = advance_to ("n", { "suspend.woken", "cancel.req.done", "drv.sess.loop_done" });
	    return at ("n", m_n_site, { "adopt.cleanup.cleared" }, why);
	  }
	if (a == "NSignOff")
	  {
	    m_n_site = sched ().advance ("n");
	    return at ("n", m_n_site, { "adopt.finish.erased" }, why);
	  }

	// ---- M ----
	if (a == "MStop")
	  {
	    m_m_site = m_m->post ([] { cubconn::adoption::stop_sessions (); });
	    if (!at ("m", m_m_site, { "adopt.stop.begun" }, why))
	      {
		return false;
	      }
	    m_m_site = sched ().advance ("m");
	    return at ("m", m_m_site, { "adopt.stop.channels_shut" }, why);
	  }
	if (a == "StopRound1")
	  {
	    if (!m_round1_done)
	      {
		m_l_logwr_at_round = m_l_in && from.at ("llogwr") == "TRUE";
	      }
	    m_m_site = sched ().advance ("m");
	    if (!at ("m", m_m_site, { m_round1_done ? "adopt.stop.round" : "adopt.stop.registry_shut" }, why))
	      {
		return false;
	      }
	    m_round1_done = true;
	    return true;	// a shutdown of l's socket is a hangup its request's watch sees later (HFire)
	  }
	if (a == "StopDrained1")
	  {
	    m_m_site = advance_to ("m", { "adopt.stop.round" });
	    if (!at ("m", m_m_site, { "adopt.stop.drained" }, why))
	      {
		return false;
	      }
	    m_m_site = sched ().advance ("m");
	    return at ("m", m_m_site, { model_path::scheduler::IDLE }, why);
	  }
	if (a == "StopTail")
	  {
	    m_tail_appended = true;
	    m_m_site = flush_on (*m_m, m_m_entry, &m_tail_lsa);
	    return at ("m", m_m_site, { to.at ("lfetch") == "TRUE" ? "logwr.flush.woke" : model_path::scheduler::IDLE }, why);
	  }
	if (a == "StopTailDone")
	  {
	    if (m_m_site != model_path::scheduler::IDLE)
	      {
		m_m_site = sched ().advance ("m");
	      }
	    return at ("m", m_m_site, { model_path::scheduler::IDLE }, why);
	  }
	if (a == "StopRound2")
	  {
	    m_m_site = m_m_site == model_path::scheduler::IDLE
		       ? m_m->post ([] { cubconn::adoption::stop_log_writers (); }) : sched ().advance ("m");
	    return at ("m", m_m_site, { "adopt.logwr.round" }, why);
	  }
	if (a == "StopFree")
	  {
	    // a session that signed off is past its sign-off in the model: let its thread leave the manager
	    // (active_finishers), which the stop waits for
	    // (the site stays the sign-off's, which the comparison reads as "gone")
	    if (m_l_site == "adopt.finish.erased")
	      {
		(void) sched ().advance ("l", std::chrono::milliseconds (100));
	      }
	    if (m_n_site == "adopt.finish.erased")
	      {
		(void) sched ().advance ("n", std::chrono::milliseconds (100));
	      }
	    m_m_site = m_m_site == model_path::scheduler::IDLE
		       ? m_m->post ([] { cubconn::adoption::stop_log_writers (); })
		       : advance_to ("m", { "adopt.logwr.round", "adopt.stop.finished", "adopt.stop.joined" });
	    if (m_m_site == "adopt.stop.finished" || m_m_site == "adopt.stop.joined")
	      {
		m_m_site = advance_to ("m", { "adopt.stop.finished", "adopt.stop.joined" });
	      }
	    m_freed = m_m_site == model_path::scheduler::IDLE;
	    return at ("m", m_m_site, { model_path::scheduler::IDLE }, why);
	  }

	// ---- F ----
	if (a == "FFlush")
	  {
	    m_f_site = flush_on (*m_f, m_f_entry, NULL);
	    return at ("f", m_f_site, { to.at ("fpc") == "wait" ? "logwr.flush.woke" : model_path::scheduler::IDLE }, why);
	  }
	if (a == "FEnd")
	  {
	    m_f_site = sched ().advance ("f");
	    return at ("f", m_f_site, { model_path::scheduler::IDLE }, why);
	  }

	// ---- the peer and the hangup watch ----
	if (a == "PHang")
	  {
	    m_peer_gone = true;
	    (void) shutdown (m_l_fd, SHUT_RDWR);
	    return true;
	  }
	if (a == "HFire")
	  {
	    // the watch's poll saw the hangup: it parks at its site before the interrupt
	    return h_fired (why);
	  }
	if (a == "HIntr")
	  {
	    // a watch that raises the interrupt alone ends there (hpc "done"): no site after it
	    const bool done = to.at ("hpc") == "done";
	    m_h_site = sched ().advance ("h", done ? std::chrono::milliseconds (500) : std::chrono::milliseconds (5000));
	    return at ("h", m_h_site, { done ? "" : "kill.woke" }, why);
	  }
	if (a == "HWake")
	  {
	    // net_server_wakeup_workers (), then the watch's thread ends: no site after it
	    m_h_site = sched ().advance ("h", std::chrono::milliseconds (500));
	    return at ("h", m_h_site, { "" }, why);
	  }
	return fail (why, "no driver step for action " + a);
      }

      // after a stuttering lasso's last state, does the code still move: a round of the stop, a wake of l or n
      bool moves_after_stutter (std::string &why)
      {
	for (int k = 0; k < 10; k++)
	  {
	    if (m_m_site == "adopt.stop.registry_shut" || m_m_site == "adopt.stop.round" || m_m_site == "adopt.logwr.round"
		|| m_m_site == "adopt.stop.channels_shut")
	      {
		const std::string next = sched ().advance ("m", std::chrono::milliseconds (300));
		if (!next.empty ())
		  {
		    m_m_site = next;
		  }
	      }
	    if (m_l_waiting && !sched ().site_of ("l", std::chrono::milliseconds (100)).empty ())
	      {
		why = " after the last state l was woken from its wait";
		return true;
	      }
	    if (m_n_site == "suspend.wait" && sched ().advance ("n", std::chrono::milliseconds (100)) == "suspend.woken")
	      {
		why = " after the last state n was woken from its wait";
		return true;
	      }
	    if (m_m_site == "adopt.stop.drained" || m_m_site == model_path::scheduler::IDLE)
	      {
		why = " after the last state the stop went on to " + m_m_site;
		return true;
	      }
	  }
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	THREAD_ENTRY *l = entry_of ("l");
	std::map<std::string, std::string> code;
	const std::string lpc = model.at ("lpc");
	if (l != nullptr && m_l_in && l->conn_entry != NULL)
	  {
	    code["llogwr"] = l->conn_entry->stop_phase == THREAD_STOP_LOGWR ? "TRUE" : "FALSE";
	    const LOG_TDES *tdes = LOG_FIND_TDES (l->tran_index);
	    if (tdes != NULL)
	      {
		code["lintr"] = tdes->interrupt ? "TRUE" : "FALSE";
	      }
	    if (lpc == "set" || lpc == "susp" || lpc == "woke")
	      {
		code["lres"] = l->resume_status == THREAD_LOGWR_SUSPENDED ? "none"
			       : l->resume_status == THREAD_LOGWR_RESUMED ? "logwr"
			       : l->resume_status == THREAD_RESUME_DUE_TO_INTERRUPT ? "intr" : "other";
	      }
	    bool fetch = false;
	    (void) pthread_mutex_lock (&log_Gl.writer_info->wr_list_mutex);
	    for (LOGWR_ENTRY *e = log_Gl.writer_info->writer_list; e != NULL; e = e->next)
	      {
		fetch = fetch || (e->thread_p == l && e->status == LOGWR_STATUS_FETCH);
	      }
	    (void) pthread_mutex_unlock (&log_Gl.writer_info->wr_list_mutex);
	    code["lfetch"] = fetch ? "TRUE" : "FALSE";
	  }
	for (const auto &kv : code)
	  {
	    auto it = model.find (kv.first);
	    if (it != model.end () && it->second != kv.second)
	      {
		return fail (why, kv.first + " is " + kv.second + " in the code, " + it->second + " in the model");
	      }
	  }
	if (l_pc () != lpc && ! (lpc == "gone" && !m_l_in && m_l_site == "adopt.finish.erased"))
	  {
	    return fail (why, "l is at " + (m_l_site.empty () ? std::string ("no site") : m_l_site) + " (lpc " + l_pc ()
			 + "), the model at lpc=" + lpc);
	  }
	if (model.at ("mpc") == "freed" && model.at ("palive") == "TRUE" && model.at ("classL") == "logwr"
	    && model.at ("sent") == model.at ("flushed") && !tail_received ())
	  {
	    return fail (why, "the stop has ended and the peer has not got the shutdown's last record");
	  }
	return true;
      }

      const model_path::path &m_path;
      const bool m_with_n;
      bool m_n_waits = false;
      std::unique_ptr<model_path::actor> m_m, m_f, m_x;
      THREAD_ENTRY *m_m_entry = nullptr, *m_f_entry = nullptr, *m_x_entry = nullptr;
      PAGE_PTR m_held = NULL;
      bool m_ok = false;
      std::string m_setup;
      int m_l_fd = -1, m_n_fd = -1;
      std::string m_l_site, m_n_site, m_m_site = model_path::scheduler::IDLE, m_f_site, m_h_site;
      bool m_l_in = false;		// l is inside its LOGWR request
      bool m_l_waiting = false;	// l is in pthread_cond_wait
      bool m_round1_done = false;
      bool m_l_logwr_at_round = false;
      bool m_peer_gone = false;
      bool m_freed = false;
      bool m_tail_appended = false;
      LOG_LSA m_tail_lsa = LSA_INITIALIZER;
      LOG_PAGEID m_next_pageid = NULL_PAGEID;
      std::map<LOG_PAGEID, std::vector<std::string>> m_pages;	// every copy of a page the peer got
      std::mutex m_end_mutex;
      std::condition_variable m_end_cv;
      bool m_ended = false;
  };
}

TEST (LogwrStopPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  bool holds;
  {
    logwr_stop_driver d (p);
    followed = d.follow (why);
    std::string inv;
    holds = d.invariants_hold (inv);
    if (!holds)
      {
	why += " | invariant: " + inv;
      }
    if (p.is_mutant ())
      {
	EXPECT_LT (followed, p.steps.size ()) << p.cfg << ": the code followed the mutant path to the end";
	EXPECT_TRUE (holds) << p.cfg << " at step " << followed << ":" << why;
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
					      << (followed < p.steps.size () ? p.steps[followed].action : "") << "):" << why
					      << "\n" << model_path::scheduler::instance ().describe ();
	EXPECT_TRUE (holds) << p.cfg << ":" << why;
      }
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_logwr_stop_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption socket of this test's server, away from every other server of the host
  const std::string tmp = tla_tmp::set_cubrid_tmp (false);
  const int rc = RUN_ALL_TESTS ();
  tla_tmp::remove (tmp);
  return rc;
}
