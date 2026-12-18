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
 * test_recv_stop_paths.cpp - a log receiver told to stop, driven along the paths of RecvStop
 *
 * The spec (tooling repository docs/tla/CBRD-27430-U3, RecvStop.tla) and its refinement map (MAP.md) describe a
 * log receiver that waits for its peer's log, the stop request of its HA thread group, the death of the peer's
 * server, and what the header of the copy log says to the applier. A path file is a TLC counterexample of one cfg.
 * This test boots the server in-process on a database of its own and runs:
 *   the receiver: the HA thread group css_ha_group_start () starts, whose thread runs logwr_copy_log_file () and is
 *      parked at its step sites (RecvStarts, RecvAsks, RecvGot, RecvWrites, RecvFails, RecvClassifies, RecvSeesStop);
 *   M, cub_master's stop: css_ha_group_stop () (StopRequest; StopFlagLate is the second half a mutant build has);
 *   the peer's server: the test itself, on a port of this host the receiver connects to. It takes the receiver's connection as
 *      a server that adopts it does, and answers a page request with what this server's own log writer packs
 *      (bridge_logwr_pack_log_pages), so the copy log is a copy of the test database's log. PeerDies closes the
 *      socket and the listener, PeerRevives listens again.
 * MasterCommits and the applier's steps have no code here and are marks of the test: the applier is not run, and
 * ApplierSeesDead only checks that the header page of the copy log, read as the applier reads it, says "dead".
 * After every step the code's state is compared with the model's: the group's stop flag (stop), where the receiver
 * is (rpc, by the site it is parked at) and ha_server_state in the copy log's header page (hdr).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path (the counterexample of the spec with a planted defect) and a reject path must be left by the
 *     code before the end. The same test fails on a build with the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "cas_protocol.h"
#include "network.h"
#include "critical_section.h"
#include "error_manager.h"
#include "file_io.h"
#include "log_impl.h"
#include "log_manager.h"
#include "log_storage.hpp"
#include "log_writer.h"
#include "message_catalog.h"
#include "object_representation.h"
#include "server_support.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include <arpa/inet.h>
#include <fcntl.h>
#include <ifaddrs.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <memory>
#include <vector>

// log_writer.c and server_support.c, under CUBRID_UNIT_TEST_ENABLED
extern int bridge_logwr_pack_log_pages (THREAD_ENTRY *thread_p, LOG_PAGEID first_pageid, int mode, char *logpg_area,
					int *logpg_used_size);
extern int bridge_logwr_copy_log_buffer_npages (void);
extern int bridge_css_ha_group_stop_flag (const char *args);

namespace
{
  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("RECV_PATHS_DB");
    return name != nullptr ? name : "recvpathsdb";
  }

  // the boot of cub_server (net_server_start) without its network layer, as unit_tests/oos boots its server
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
    // a notification of the receiver or an error of a refused connect dumps its call stack through addr2line, which
    // takes seconds on a loaded host: the paths wait for the receiver's steps, not for that
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  // a thread of the engine that reaches a site of the receiver is the receiver; the test's own actors park as usual,
  // and the receiver only at the receiver's sites (its group's thread passes the group's own, hagroup.*)
  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (model_path::scheduler::current ().empty () && strncmp (site, "recvstop.", 9) == 0)
      {
	s.bind ("recv");
      }
    if (!model_path::scheduler::current ().empty ()
	&& (model_path::scheduler::current () != "recv" || strncmp (site, "recvstop.", 9) == 0))
      {
	s.park (site);
      }
  }

  // The server of the receiver's peer, as far as the receiver sees it.
  class peer
  {
    public:
      ~peer ()
      {
	die ();
      }

      bool listen_on (int port)
      {
	struct sockaddr_in addr;
	int on = 1;

	m_listen = socket (AF_INET, SOCK_STREAM, 0);
	if (m_listen < 0)
	  {
	    return false;
	  }
	(void) setsockopt (m_listen, SOL_SOCKET, SO_REUSEADDR, &on, sizeof (on));
	memset (&addr, 0, sizeof (addr));
	addr.sin_family = AF_INET;
	addr.sin_addr.s_addr = htonl (INADDR_ANY);
	addr.sin_port = htons ((unsigned short) port);
	if (bind (m_listen, (struct sockaddr *) &addr, sizeof (addr)) != 0 || listen (m_listen, 4) != 0)
	  {
	    close (m_listen);
	    m_listen = -1;
	    return false;
	  }
	socklen_t len = sizeof (addr);
	(void) getsockname (m_listen, (struct sockaddr *) &addr, &len);
	m_port = ntohs (addr.sin_port);
	return true;
      }

      int port () const
      {
	return m_port;
      }

      // an address of this host that is not the loopback: a connection to the loopback goes to cub_master's unix
      // socket (css_sockaddr), which a receiver's peer on another host never is
      static std::string address ()
      {
	struct ifaddrs *all = NULL;
	std::string found;
	if (getifaddrs (&all) != 0)
	  {
	    return found;
	  }
	for (struct ifaddrs *a = all; a != NULL && found.empty (); a = a->ifa_next)
	  {
	    if (a->ifa_addr != NULL && a->ifa_addr->sa_family == AF_INET)
	      {
		const struct sockaddr_in *in = (const struct sockaddr_in *) a->ifa_addr;
		if (ntohl (in->sin_addr.s_addr) >> 24 != 127)
		  {
		    char text[INET_ADDRSTRLEN];
		    found = inet_ntop (AF_INET, &in->sin_addr, text, sizeof (text));
		  }
	      }
	  }
	freeifaddrs (all);
	return found;
      }

      bool alive () const
      {
	return m_listen >= 0;
      }

      // the receiver's connect: cub_master's request and the server's first frame come in, the server's DIRECT_ACCEPT
      // and the session's connect reply go out
      bool accept_receiver (int msecs)
      {
	struct pollfd p = { m_listen, POLLIN, 0 };
	if (m_listen < 0 || poll (&p, 1, msecs) <= 0)
	  {
	    return false;
	  }
	if (m_conn >= 0)
	  {
	    close (m_conn);
	  }
	m_conn = accept (m_listen, NULL, NULL);
	if (m_conn < 0)
	  {
	    return false;
	  }
	// the request ends with the direct connect body; the receiver then waits for the answer
	if (drain (sizeof (cubconn::adoption::direct_connect_body), 5000) == 0)
	  {
	    return false;
	  }
	cubconn::adoption::msg_header header;
	char reply[CAS_INFO_SIZE + CAS_CONNECTION_REPLY_SIZE];
	const int length = htonl (CAS_CONNECTION_REPLY_SIZE);
	header.magic = cubconn::adoption::PROTO_MAGIC;
	header.op = (unsigned int) cubconn::adoption::msg_op::DIRECT_ACCEPT;
	header.length = 0;
	memset (reply, 0, sizeof (reply));
	return out (&header, sizeof (header)) && out (&length, sizeof (length)) && out (reply, sizeof (reply));
      }

      // the answer to the receiver's page request: what this server's log writer packs for it
      bool serve (std::string &why)
      {
	char request[CAS_CSQL_LOGWR_REQUEST_SIZE];
	OR_ALIGNED_BUF (OR_INT_SIZE * 2) a_reply;
	char *reply = OR_ALIGNED_BUF_START (a_reply);
	INT64 first_pageid;
	int mode, error, size = 0;

	if (m_conn < 0 || drain (CAS_CSQL_LOGWR_REQUEST_SIZE, 5000) < (size_t) CAS_CSQL_LOGWR_REQUEST_SIZE)
	  {
	    why = " the receiver sent no page request";
	    return false;
	  }
	memcpy (request, m_in.data () + m_in.size () - CAS_CSQL_LOGWR_REQUEST_SIZE, CAS_CSQL_LOGWR_REQUEST_SIZE);
	m_in.clear ();
	char *ptr = or_unpack_int64 (request, &first_pageid);
	ptr = or_unpack_int (ptr, &mode);
	ptr = or_unpack_int (ptr, &error);

	std::vector<char> area ((size_t) bridge_logwr_copy_log_buffer_npages () * LOG_PAGESIZE);
	if (bridge_logwr_pack_log_pages (g_boot_thread, first_pageid, mode, area.data (), &size) != NO_ERROR)
	  {
	    why = " this server's log writer packed no pages for page " + std::to_string (first_pageid);
	    return false;
	  }
	ptr = or_pack_int (reply, (int) GET_NEXT_LOG_PAGES);
	ptr = or_pack_int (ptr, size);
	if (!out (reply, OR_ALIGNED_BUF_SIZE (a_reply)) || !out (area.data (), (size_t) size))
	  {
	    why = " the answer could not be sent";
	    return false;
	  }
	return true;
      }

      // the server dies: its connections and its port are gone
      void die ()
      {
	if (m_conn >= 0)
	  {
	    close (m_conn);
	    m_conn = -1;
	  }
	if (m_listen >= 0)
	  {
	    close (m_listen);
	    m_listen = -1;
	  }
	m_in.clear ();
      }

    private:
      // reads what the receiver has sent until at least `least` bytes are in and nothing more comes
      size_t drain (size_t least, int msecs)
      {
	char buf[4096];
	int waited = 0;
	while (true)
	  {
	    struct pollfd p = { m_conn, POLLIN, 0 };
	    const int quiet = m_in.size () >= least ? 50 : 100;
	    if (poll (&p, 1, quiet) > 0)
	      {
		const ssize_t n = recv (m_conn, buf, sizeof (buf), 0);
		if (n <= 0)
		  {
		    return m_in.size ();
		  }
		m_in.insert (m_in.end (), buf, buf + n);
		continue;
	      }
	    waited += quiet;
	    if (m_in.size () >= least || waited >= msecs)
	      {
		return m_in.size ();
	      }
	  }
      }

      bool out (const void *data, size_t size)
      {
	const char *p = (const char *) data;
	while (size > 0)
	  {
	    const ssize_t n = send (m_conn, p, size, MSG_NOSIGNAL);
	    if (n <= 0)
	      {
		return false;
	      }
	    p += n;
	    size -= (size_t) n;
	  }
	return true;
      }

      int m_listen = -1;
      int m_conn = -1;
      int m_port = 0;
      std::vector<char> m_in;
  };

  class recv_stop_driver
  {
    public:
      explicit recv_stop_driver (const model_path::path &p)
	: m_path (p)
	, m_m (new model_path::actor ("m"))
      {
	// the copy log goes to a directory of the test database's paths, one at a time (the items share the database
	// under a ctest RESOURCE_LOCK); the peer is this host, on a port of the test's own
	const char *databases = getenv ("CUBRID_DATABASES");
	m_copy_dir = std::string (databases != nullptr ? databases : ".") + "/" + database () + "_copy";
	(void) mkdir (m_copy_dir.c_str (), 0755);
	char active[PATH_MAX];
	fileio_make_log_active_name (active, m_copy_dir.c_str (), database ());
	m_active = active;
	remove_copy_log ();	// what a run that was killed left
	const std::string host = peer::address ();
	m_ok = !host.empty () && m_peer.listen_on (0);
	(void) prm_set_integer_value (PRM_ID_TCP_PORT_ID, m_peer.port ());
	m_args = std::string ("cub_admin copylogdb -L ") + m_copy_dir + " -m sync " + database () + "@" + host + " ";
      }

      ~recv_stop_driver ()
      {
	// the receiver's group ends: no site parks it any more, its stop request shuts its socket down
	model_path::scheduler::instance ().uninstall ();
	css_ha_group_stop (m_args.c_str ());
	m_peer.die ();
	m_m.reset ();
	for (int i = 0; i < 300 && bridge_css_ha_group_stop_flag (m_args.c_str ()) != -1; i++)
	  {
	    usleep (100 * 1000);
	  }
	EXPECT_EQ (bridge_css_ha_group_stop_flag (m_args.c_str ()), -1) << "the receiver's group did not end";
	remove_copy_log ();
	(void) rmdir (m_copy_dir.c_str ());
      }

      // follows the path; returns the index of the first step the code did not follow, or steps.size ()
      std::size_t follow (std::string &why)
      {
	std::size_t i;
	// a reject path keeps the states of the run it dropped an event from: only whether the code can take the
	// remaining steps counts
	const bool states = m_path.expect.compare (0, 6, "reject") != 0;
	const bool trace = getenv ("MODEL_PATH_TRACE") != NULL;
	if (!m_ok)
	  {
	    why = " the peer got no address of this host or no port";
	    return 0;
	  }
	// the model starts with the receiver connected and waiting; a recorded run starts before its first connect
	if (m_path.steps[0].state.at ("rpc") == "wait" && !start (why))
	  {
	    return 0;
	  }
	for (i = 1; i < m_path.steps.size (); i++)
	  {
	    if (trace)
	      {
		std::cerr << "step " << m_path.steps[i].n << " " << m_path.steps[i].action << " (receiver at "
			  << m_site << ")" << std::endl;
	      }
	    if (!take (i, why) || (states && !compare (m_path.steps[i].state, why)))
	      {
		return i;
	      }
	  }
	return i;
      }

      // D1 on the code's own state: the header of the copy log says "dead" only after the peer broke an exchange
      bool invariants_hold (std::string &why)
      {
	if (header () == "dead" && !m_peer_broke)
	  {
	    why = "the copy log's header says dead and the peer's server never broke an exchange";
	    return false;
	  }
	return true;
      }

    private:
      void remove_copy_log ()
      {
	char name[PATH_MAX];
	(void) unlink (m_active.c_str ());
	(void) unlink ((m_active + "__lock").c_str ());	// the lock file of a mounted volume
	fileio_make_log_info_name (name, m_copy_dir.c_str (), database ());
	(void) unlink (name);
	fileio_make_log_archive_temp_name (name, m_copy_dir.c_str (), database ());
	(void) unlink (name);
	(void) unlink ((std::string (name) + "__lock").c_str ());
      }

      static constexpr const char *WAIT = "recvstop.wait";
      static constexpr const char *GOT = "recvstop.got";
      static constexpr const char *FAILED = "recvstop.failed";
      static constexpr const char *LOOP = "recvstop.loop";
      static constexpr const char *ENDED = "recvstop.ended";

      // ha_server_state in the header page of the copy log, as an applier reads it from the file
      std::string header () const
      {
	std::vector<char> page (LOG_PAGESIZE);
	const int fd = open (m_active.c_str (), O_RDONLY);
	if (fd < 0)
	  {
	    return "active";	// no copy log yet
	  }
	const ssize_t n = pread (fd, page.data (), page.size (), 0);
	close (fd);
	if (n != (ssize_t) page.size ())
	  {
	    return "active";
	  }
	const LOG_HEADER *hdr = (const LOG_HEADER *) ((const LOG_PAGE *) page.data ())->area;
	if (strncmp (hdr->magic, CUBRID_MAGIC_LOG_ACTIVE, CUBRID_MAGIC_MAX_LENGTH) != 0)
	  {
	    return "active";	// formatted, no header written yet
	  }
	return hdr->ha_server_state == HA_SERVER_STATE_DEAD ? "dead" : "active";
      }

      bool at (const char *site, const char *what, std::string &why)
      {
	if (m_site != site)
	  {
	    why = std::string (" the receiver is at ") + (m_site.empty () ? "no site" : m_site) + ", not at " + site
		  + " to " + what;
	    return false;
	  }
	return true;
      }

      void advance (int seconds = 20)
      {
	m_site = model_path::scheduler::instance ().advance ("recv", std::chrono::seconds (seconds));
      }

      // lets the receiver leave logwr_copy_log_file (): its group ends (a stop) or connects again (a dead peer)
      bool end (std::string &why)
      {
	for (int i = 0; i < 3 && m_site != ENDED && !m_site.empty (); i++)
	  {
	    advance ();
	  }
	if (m_site != ENDED)
	  {
	    why = std::string (" the receiver did not end, it is at ") + (m_site.empty () ? "no site" : m_site);
	    return false;
	  }
	(void) model_path::scheduler::instance ().advance ("recv", std::chrono::milliseconds (1));
	m_site.clear ();
	return true;
      }

      // RecvStarts: a group of the receiver (a new one unless the old one is connecting again) connects
      bool start (std::string &why)
      {
	if (!m_peer.alive ())
	  {
	    why = " the peer's server is not there to connect to";
	    return false;
	  }
	// a stopped group is gone before cub_master's next start is taken
	for (int i = 0; i < 100 && bridge_css_ha_group_stop_flag (m_args.c_str ()) == 1; i++)
	  {
	    usleep (50 * 1000);
	  }
	if (bridge_css_ha_group_stop_flag (m_args.c_str ()) == -1)
	  {
	    css_ha_group_start (m_args.c_str ());
	  }
	// a receiver whose connect failed while the peer was away has ended one more run: it goes on to its next
	bool connected = false;
	for (int i = 0; i < 100 && !connected; i++)
	  {
	    if (model_path::scheduler::instance ().site_of ("recv", std::chrono::milliseconds (1)) == ENDED)
	      {
		(void) model_path::scheduler::instance ().advance ("recv", std::chrono::milliseconds (1));
	      }
	    connected = m_peer.accept_receiver (200);
	  }
	if (!connected)
	  {
	    why = " the receiver did not connect";
	    return false;
	  }
	m_site = model_path::scheduler::instance ().site_of ("recv", std::chrono::seconds (10));
	return at (WAIT, "have connected", why);
      }

      bool take (std::size_t i, std::string &why)
      {
	std::string action = m_path.steps[i].action;
	if (action == "Hidden")
	  {
	    // a step the recorded run does not log: named by what it changed
	    const std::map<std::string, std::string> &from = m_path.steps[i - 1].state, &to = m_path.steps[i].state;
	    action = from.at ("peerAlive") != to.at ("peerAlive") ? (to.at ("peerAlive") == "TRUE" ? "PeerRevives" : "PeerDies")
		     : from.at ("rpc") == to.at ("rpc") ? "MasterCommits"
		     : to.at ("rpc") == "wait" ? "RecvAsks" : to.at ("rpc") == "write" ? "RecvGot" : "RecvFails";
	  }

	if (action == "MasterCommits" || action == "ApplierApplies" || action == "ApplierWakes")
	  {
	    return true;	// the master's commit, the applier: marks
	  }
	if (action == "ApplierSeesDead")
	  {
	    if (header () != "dead")
	      {
		why = " the copy log's header does not say dead for an applier to read";
		return false;
	      }
	    return true;
	  }
	if (action == "PeerDies")
	  {
	    m_peer_broke = m_peer_broke || ((m_site == LOOP || m_site == WAIT || m_site == GOT)
					    && bridge_css_ha_group_stop_flag (m_args.c_str ()) == 0);
	    m_peer.die ();
	    return true;
	  }
	if (action == "PeerRevives")
	  {
	    if (!m_peer.listen_on (m_peer.port ()))
	      {
		why = " the peer's port could not be taken again";
		return false;
	      }
	    return true;
	  }
	if (action == "StopRequest")
	  {
	    const std::string site = m_m->post ([this] { css_ha_group_stop (m_args.c_str ()); });
	    m_m_halfway = site != model_path::scheduler::IDLE;
	    return true;
	  }
	if (action == "StopFlagLate")
	  {
	    if (!m_m_halfway)
	      {
		why = " the stop request has returned: its flag and its shutdown are one section";
		return false;
	      }
	    m_m_halfway = model_path::scheduler::instance ().advance ("m") != model_path::scheduler::IDLE;
	    return !m_m_halfway;
	  }
	if (action == "RecvStarts")
	  {
	    if (!m_site.empty ())
	      {
		why = " the receiver has not ended, it is at " + m_site;
		return false;
	      }
	    return start (why);
	  }
	if (action == "RecvGot")
	  {
	    if (!at (WAIT, "take an answer in", why) || !m_peer.serve (why))
	      {
		return false;
	      }
	    advance ();
	    if (m_site == LOOP)
	      {
		// a receiver that found a copy log first asks for the header page alone, to compare the two logs: an
		// exchange that changes nothing. Its next one brings pages.
		advance ();
		if (!at (WAIT, "ask for pages after the header page", why) || !m_peer.serve (why))
		  {
		    return false;
		  }
		advance ();
	      }
	    return at (GOT, "have taken the answer in", why);
	  }
	if (action == "RecvWrites")
	  {
	    if (!at (GOT, "write", why))
	      {
		return false;
	      }
	    advance ();
	    return at (LOOP, "have written", why);
	  }
	if (action == "RecvAsks")
	  {
	    if (!at (LOOP, "ask for the next pages", why))
	      {
		return false;
	      }
	    advance ();
	    return at (WAIT, "have asked (told to stop, it goes into no recv)", why);
	  }
	if (action == "RecvFails")
	  {
	    if (!at (WAIT, "have its recv fail", why))
	      {
		return false;
	      }
	    advance (10);
	    return at (FAILED, "have met a failed recv (the socket is neither shut down nor closed by the peer)", why);
	  }
	if (action == "RecvClassifies")
	  {
	    return at (FAILED, "take the failed recv", why) && end (why);
	  }
	if (action == "RecvSeesStop")
	  {
	    if (!at (LOOP, "read the flag", why))
	      {
		return false;
	      }
	    if (bridge_css_ha_group_stop_flag (m_args.c_str ()) != 1)
	      {
		why = " no stop request is up for the receiver to see";
		return false;
	      }
	    return end (why);
	  }
	why = " no driver step for action " + action;
	return false;
      }

      bool compare (const std::map<std::string, std::string> &model, std::string &why)
      {
	std::map<std::string, std::string> code;
	const int flag = bridge_css_ha_group_stop_flag (m_args.c_str ());
	if (flag != -1)
	  {
	    code["stop"] = flag == 1 ? "TRUE" : "FALSE";	// an ended group has no flag left to read
	  }
	code["hdr"] = header ();
	code["rpc"] = m_site == LOOP ? "loop" : m_site == WAIT ? "wait" : m_site == GOT ? "write" : m_site == FAILED ?
		      "failed" : "ended";
	for (const auto &kv : code)
	  {
	    auto it = model.find (kv.first);
	    if (it != model.end () && it->second != kv.second)
	      {
		why = " " + kv.first + " is " + kv.second + " in the code, " + it->second + " in the model";
		return false;
	      }
	  }
	return true;
      }

      const model_path::path &m_path;
      std::unique_ptr<model_path::actor> m_m;
      peer m_peer;
      bool m_ok = false;
      std::string m_copy_dir, m_args, m_active;
      std::string m_site;	// where the receiver is parked, "" when it has ended or not started
      bool m_m_halfway = false;	// a mutant build's stop request is between its shutdown and its flag
      bool m_peer_broke = false;	// the peer's server died while the receiver was connected to it
  };
}

TEST (RecvStopPath, Follow)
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
    recv_stop_driver d (p);
    followed = d.follow (why);
    std::string inv;
    holds = d.invariants_hold (inv);
    if (!holds)
      {
	why += " | invariant: " + inv;
      }
  }
  (void) xboot_shutdown_server (g_boot_thread, ER_THREAD_FINAL);

  if (p.is_mutant () || p.expect.compare (0, 6, "reject") == 0)
    {
      // the defect's path must be left before its last state, with the invariants kept where the code left it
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
					    << (followed < p.steps.size () ? p.steps[followed].action : "") << "):" << why;
      EXPECT_TRUE (holds) << p.cfg << ":" << why;
    }
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  if (argc != 2)
    {
      std::cerr << "usage: test_recv_stop_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  return RUN_ALL_TESTS ();
}
