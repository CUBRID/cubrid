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
 * test_ssl_ack_paths.cpp - when the broker answers a driver's connect, driven along the paths of SslAck
 *
 * The spec (tooling repository docs/tla/CBRD-27430-B2, SslAck.tla) and its refinement map (MAP.md) describe the
 * 4-byte answer a driver waits for after its header: the ack, or an error code. A cleartext driver is acked when it
 * is parked; an SSL driver only once a server has its connection (HANDOFF_ACK), or it gets an error code in its
 * place. A path file is a TLC counterexample of one cfg. This test boots the server in-process on a database of its
 * own and runs the broker's code in the same process; the driver is a loopback connection of the test:
 *   rcv, the broker's receiver: brd_park_client (BPark); the peek engine reads a cleartext driver's db_info (BPeeked,
 *      the test sends it) or drops it at its deadline (BPeekTimeout, by the choice peek.expired);
 *   dp, the dispatcher: brd_dispatch_job of the job the park queued (BDequeue, brd.disp.start), its channel
 *      (BDial, disp.server_down for a server that is not up), its slot (BSlot, brd.slot_wait_expired), its HANDOFF
 *      (BRequest, chan.send.failed for a channel that fails before the descriptor left) and its reply (BAck, BReject,
 *      BReplyTimeout by chan.reply.expired);
 *   r<g>, the server's channel threads: handle_handoff from adopt.handoff.received (SHandle; a refusal by
 *      adopt.clients_exceeded).
 * After every step the code's state is compared with the model's: what the driver was sent (acked, erred, order),
 * whether a server registered the session (held) and whether an SSL driver's ack came while one had (ackHeld), and
 * whether the broker still has its copy of the descriptor (brokerFd).
 *   - a witness path, or a recorded run's path, must be followed state by state;
 *   - a mutant path and a reject path must be left by the code before the end. The same test fails on a build with
 *     the defect planted (the mutant's patch).
 */

#include "model_path.hpp"

#include "adoption.hpp"
#include "boot_sr.h"
#include "connection_defs.h"
#include "critical_section.h"
#include "error_manager.h"
#include "message_catalog.h"
#include "system_parameter.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"
#include "tz_support.h"

#include "gtest/gtest.h"

#include "cas_protocol.h"
#include "broker_config.h"
#include "broker_shm.h"
#include "broker_max_heap.h"
#include "broker_direct.h"

#include <arpa/inet.h>
#include <netinet/in.h>
#include <signal.h>
#include <sys/socket.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <vector>

extern void bridge_net_server_init (void);
extern bool bridge_brd_dial (const char *db_name);
extern bool bridge_brd_queue_job (int job_id, const char *db_info);
extern void bridge_brd_resync_pending (bool pending);

namespace
{
  namespace adopt = cubconn::adoption;

  std::string g_path_file;
  THREAD_ENTRY *g_boot_thread = nullptr;

  const char *database ()
  {
    const char *name = getenv ("SSL_ACK_PATHS_DB");
    return name != nullptr ? name : "sapdb";
  }

  // the boot of cub_server (net_server_start) without its network layer, as unit_tests/oos boots its server
  void boot ()
  {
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
    // an error of a session that ends dumps its call stack through addr2line, which takes seconds on a loaded host
    prm_set_bool_value (PRM_ID_CALL_STACK_DUMP_ON_ERROR, false);
    prm_set_integer_list_value (PRM_ID_CALL_STACK_DUMP_ACTIVATION, NULL);
  }

  // the broker: its shared memory (a heap copy) and job queue. brd_init reads cubrid.conf as a broker process does;
  // in a server that has booted that reload sets the session parameters through the calling thread's session, which a
  // thread of the test has not, so the broker starts before the server boots
  constexpr int BROKER_JOB_QUEUE_SIZE = 16;
  T_SHM_APPL_SERVER *g_broker_shm = nullptr;
  std::vector<T_MAX_HEAP_NODE> g_broker_queue;
  pthread_mutex_t g_broker_queue_mutex = PTHREAD_MUTEX_INITIALIZER;
  pthread_cond_t g_broker_queue_cond = PTHREAD_COND_INITIALIZER;

  bool start_broker (int max_slots)
  {
    g_broker_shm = (T_SHM_APPL_SERVER *) calloc (1, sizeof (T_SHM_APPL_SERVER));
    if (g_broker_shm == nullptr)
      {
	return false;
      }
    g_broker_shm->access_mode = READ_WRITE_ACCESS_MODE;
    g_broker_shm->keep_connection = KEEP_CON_ON;
    // the defaults a broker's conf gives what the handoff passes to its sessions (config_snapshot)
    g_broker_shm->session_timeout = 300;
    g_broker_shm->max_string_length = -1;
    g_broker_shm->max_prepared_stmt_count = 2000;
    g_broker_shm->trigger_action_flag = 1;
    g_broker_shm->statement_pooling = 1;
    g_broker_queue.assign (BROKER_JOB_QUEUE_SIZE + 1, T_MAX_HEAP_NODE ());
    // every SSL client goes to this test's database (DIRECT_HANDOFF_SSL_DB)
    return brd_init ("sapbrk", max_slots, g_broker_shm, 0, database (), g_broker_queue.data (), BROKER_JOB_QUEUE_SIZE,
		     &g_broker_queue_mutex, &g_broker_queue_cond) == 0;
  }

  // the channel threads take r1, r2, ... in the order the broker dialed them
  std::mutex g_names_mutex;
  bool g_dispatching = false;	// dp parks after its HANDOFF is sent (not after a dial's HELLO)

  int g_channels = 0;

  bool parks (const std::string &name, const char *site)
  {
    static const std::set<std::string> dispatcher = { "brd.disp.start", "brd.disp.channel", "brd.disp.admitted" };
    if (name[0] == 'r')
      {
	return strcmp (site, "adopt.handoff.received") == 0 || strcmp (site, "adopt.handoff.registered") == 0;
      }
    if (name == "dp")
      {
	return dispatcher.count (site) != 0 || (g_dispatching && strcmp (site, "brd.req.sent") == 0);
      }
    return false;
  }

  void on_step (const char *site)
  {
    model_path::scheduler &s = model_path::scheduler::instance ();
    if (model_path::scheduler::current ().empty ())
      {
	if (strcmp (site, "adopt.chan.start") != 0)
	  {
	    return;		// a thread the path does not name
	  }
	std::string name;
	{
	  std::lock_guard<std::mutex> lock (g_names_mutex);
	  name = "r" + std::to_string (++g_channels);
	}
	s.bind (name);
      }
    if (parks (model_path::scheduler::current (), site))
      {
	s.park (site);
      }
  }

  THREAD_ENTRY *claim_server_entry ()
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

  int loopback_listener (int &port)
  {
    struct sockaddr_in addr;
    socklen_t len = sizeof (addr);
    int on = 1;
    int fd = socket (AF_INET, SOCK_STREAM, 0);
    (void) setsockopt (fd, SOL_SOCKET, SO_REUSEADDR, &on, sizeof (on));
    memset (&addr, 0, sizeof (addr));
    addr.sin_family = AF_INET;
    addr.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
    if (bind (fd, (struct sockaddr *) &addr, sizeof (addr)) != 0 || listen (fd, 32) != 0
	|| getsockname (fd, (struct sockaddr *) &addr, &len) != 0)
      {
	close (fd);
	return -1;
      }
    port = ntohs (addr.sin_port);
    return fd;
  }

  class ssl_ack_driver
  {
    public:
      explicit ssl_ack_driver (const model_path::path &p)
	: m_path (p)
	, m_ssl (p.constant ("Ssl") == "TRUE")
      {
	for (const char *name : { "rcv", "dp" })
	  {
	    m_actor[name].reset (new model_path::actor (name));
	    THREAD_ENTRY **slot = &m_entries[name];
	    m_actor[name]->post ([slot] { *slot = claim_server_entry (); });
	  }
	m_listen = loopback_listener (m_port);
	sched ().set_choice ([this] (const std::string &choice, const void *, bool computed)
	{
	  if (choice == "chan.reply.expired")
	    {
	      return m_reply_expire || computed;
	    }
	  if (choice == "adopt.clients_exceeded")
	    {
	      return m_refuse || computed;
	    }
	  if (choice == "disp.server_down")
	    {
	      return m_server_down || computed;
	    }
	  if (choice == "brd.slot_wait_expired")
	    {
	      return m_slot_expire || computed;
	    }
	  if (choice == "chan.send.failed")
	    {
	      return m_send_fail || computed;
	    }
	  if (choice == "peek.expired")
	    {
	      return m_peek_expire || computed;
	    }
	  return computed;
	});
	m_ok = m_listen >= 0 && cubconn::adoption::start (database ()) == NO_ERROR;
	bridge_brd_resync_pending (false);
      }

      ~ssl_ack_driver ()
      {
	sched ().set_choice (nullptr);
	sched ().uninstall ();
	if (m_client >= 0)
	  {
	    close (m_client);
	  }
	if (m_listen >= 0)
	  {
	    close (m_listen);
	  }
	for (auto &a : m_actor)
	  {
	    a.second.reset ();
	  }
	cubconn::adoption::stop ();
	for (auto &e : m_entries)
	  {
	    if (e.second != nullptr)
	      {
		e.second->tran_index = NULL_TRAN_INDEX;
		e.second->m_status = cubthread::entry::status::TS_DEAD;
	      }
	  }
      }

      std::size_t follow (std::string &why)
      {
	std::size_t i;
	if (!m_ok)
	  {
	    why = " the adoption manager or the driver's port could not be set up";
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

      bool at_site (const std::string &name, const char *site, const std::string &got, std::string &why)
      {
	if (got == site)
	  {
	    return true;
	  }
	why = " " + name + " is at '" + got + "', not at " + site;
	return false;
      }

      // the step's value of a boolean argument (BDial, BSlot, BRequest, SHandle): the place it led to
      static bool led_to (const model_path::step &st, const char *var, const char *place)
      {
	return st.state.at (var) == place;
      }

      // the job the park queued, out of the broker's queue (the dispatcher's own dequeue)
      bool take_job (std::string &why)
      {
	for (int tries = 0; tries < 300; tries++)
	  {
	    pthread_mutex_lock (&g_broker_queue_mutex);
	    const int got = max_heap_delete (g_broker_queue.data (), &m_job);
	    pthread_mutex_unlock (&g_broker_queue_mutex);
	    if (got >= 0)
	      {
		return true;
	      }
	    std::this_thread::sleep_for (std::chrono::milliseconds (10));
	  }
	why = " the park queued no job";
	return false;
      }

      // what the driver was sent so far
      void read_client ()
      {
	char buf[512];
	ssize_t n;
	while (m_client >= 0 && (n = recv (m_client, buf, sizeof (buf), MSG_DONTWAIT)) > 0)
	  {
	    m_got.append (buf, (std::size_t) n);
	  }
      }

      bool take (std::size_t i, std::string &why)
      {
	const model_path::step &st = m_path.steps[i];
	const std::string &a = st.action;
	if (a == "BPark")
	  {
	    struct sockaddr_in addr;
	    socklen_t len = sizeof (addr);
	    memset (&addr, 0, sizeof (addr));
	    addr.sin_family = AF_INET;
	    addr.sin_addr.s_addr = htonl (INADDR_LOOPBACK);
	    addr.sin_port = htons ((unsigned short) m_port);
	    m_client = socket (AF_INET, SOCK_STREAM, 0);
	    if (connect (m_client, (struct sockaddr *) &addr, sizeof (addr)) != 0
		|| (m_broker_fd = accept (m_listen, NULL, NULL)) < 0)
	      {
		why = " the driver could not connect";
		return false;
	      }
	    (void) getsockname (m_client, (struct sockaddr *) &addr, &len);
	    T_MAX_HEAP_NODE &n = m_job;
	    memset (&n, 0, sizeof (n));
	    n.id = 4800;
	    n.clt_sock_fd = m_broker_fd;
	    n.ip_addr[0] = 127;
	    n.ip_addr[3] = 1;
	    n.port = ntohs (addr.sin_port);
	    memcpy (n.driver_info, m_ssl ? SRV_CON_CLIENT_MAGIC_STR_SSL : SRV_CON_CLIENT_MAGIC_STR, 5);
	    n.driver_info[5] = 1;	// CAS_CLIENT_CCI
	    n.driver_info[6] = (char) (0x40 | 13);	// CAS_PROTO_INDICATOR | the protocol
	    n.driver_info[7] = (char) (0x80 | 0x40);	// BROKER_RENEWED_ERROR_CODE | BROKER_SUPPORT_HOLDABLE_RESULT
	    const int fd = m_broker_fd;
	    T_MAX_HEAP_NODE *job = &m_job;
	    if (!at_site ("rcv", model_path::scheduler::IDLE, m_actor["rcv"]->post ([fd, job] { brd_park_client (fd, job); }),
			  why))
	      {
		return false;
	      }
	    // an SSL client is queued at once, unacked
	    return !m_ssl || take_job (why);
	  }
	if (a == "BPeeked")
	  {
	    char info[adopt::DRIVER_DB_INFO_SIZE];
	    memset (info, 0, sizeof (info));
	    memcpy (info, database (), std::min<std::size_t> (strlen (database ()), 31));
	    memcpy (info + 32, "dba", 3);
	    if (send (m_client, info, sizeof (info), MSG_NOSIGNAL) != (ssize_t) sizeof (info))
	      {
		why = " the driver could not send its db_info";
		return false;
	      }
	    return take_job (why);
	  }
	if (a == "BPeekTimeout")
	  {
	    // the peek engine's deadline: it drops the connection
	    m_peek_expire = true;
	    bool dropped = false;
	    for (int tries = 0; tries < 300 && !dropped; tries++)
	      {
		char c;
		const ssize_t n = recv (m_client, &c, 1, MSG_DONTWAIT | MSG_PEEK);
		dropped = n == 0;
		if (n > 0)
		  {
		    read_client ();
		  }
		std::this_thread::sleep_for (std::chrono::milliseconds (10));
	      }
	    m_peek_expire = false;
	    return dropped || (why = " the peek engine kept the connection", false);
	  }
	if (a == "BDequeue")
	  {
	    T_MAX_HEAP_NODE *job = &m_job;
	    return at_site ("dp", "brd.disp.start", m_actor["dp"]->post ([job] { brd_dispatch_job (job); }), why);
	  }
	if (a == "BDial")
	  {
	    const bool up = led_to (st, "bpc", "slot");
	    m_server_down = !up;
	    const std::string got = sched ().advance ("dp");
	    m_server_down = false;
	    return at_site ("dp", up ? "brd.disp.channel" : model_path::scheduler::IDLE, got, why);
	  }
	if (a == "BSlot")
	  {
	    const bool got_slot = led_to (st, "bpc", "request");
	    m_slot_expire = !got_slot;
	    const std::string got = sched ().advance ("dp");
	    m_slot_expire = false;
	    return at_site ("dp", got_slot ? "brd.disp.admitted" : model_path::scheduler::IDLE, got, why);
	  }
	if (a == "BRequest")
	  {
	    const bool sent = led_to (st, "bpc", "reply");
	    m_send_fail = !sent;
	    g_dispatching = sent;
	    const std::string got = sched ().advance ("dp");
	    g_dispatching = false;
	    m_send_fail = false;
	    if (!at_site ("dp", sent ? "brd.req.sent" : model_path::scheduler::IDLE, got, why))
	      {
		return false;
	      }
	    if (sent)
	      {
		m_reader = "r" + std::to_string (g_channels);
		return at_site (m_reader, "adopt.handoff.received", sched ().site_of (m_reader), why);
	      }
	    return true;
	  }
	if (a == "SHandle")
	  {
	    const bool ok = st.state.at ("spc") == "acked";
	    m_refuse = !ok;
	    const std::string got = sched ().advance (m_reader, std::chrono::milliseconds (500));
	    m_refuse = false;
	    if (got == "adopt.handoff.registered")
	      {
		// registered: the session's thread may end at once (an SSL session whose client starts no handshake)
		std::vector<std::uint32_t> tokens;
		(void) adopt::bridge_adoption_registry (&tokens);
		m_held = m_held || !tokens.empty ();
		(void) sched ().advance (m_reader, std::chrono::milliseconds (200));	// HANDOFF_ACK
	      }
	    return true;
	  }
	if (a == "BAck" || a == "BReject" || a == "BReplyTimeout")
	  {
	    m_reply_expire = a == "BReplyTimeout";
	    const std::string got = sched ().advance ("dp");
	    m_reply_expire = false;
	    return at_site ("dp", model_path::scheduler::IDLE, got, why);
	  }
	if (a == "SLate")
	  {
	    return true;	// the server serves the connection or drops it: nothing of the broker's
	  }
	why = " no driver for action " + a;
	return false;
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
	read_client ();
	// the first 4 bytes: 0 is the ack, another value an error code; a cleartext driver's error after its ack is
	// the connect reply's frame
	bool acked = false, erred = false;
	std::string order;
	if (m_got.size () >= 4)
	  {
	    int first;
	    memcpy (&first, m_got.data (), 4);
	    acked = first == 0;
	    order = first == 0 ? "ack" : "err";
	    // after the ack: the broker's error in the connect reply's frame (its body starts with a negative
	    // indicator), or the session's own connect reply
	    int indicator = 0;
	    if (!m_ssl && acked && m_got.size () >= 4 + 4 + CAS_INFO_SIZE + 4)
	      {
		memcpy (&indicator, m_got.data () + 8 + CAS_INFO_SIZE, 4);
		indicator = (int) ntohl ((uint32_t) indicator);
	      }
	    // an SSL driver's error after an ack is a bare code
	    int second = 0;
	    if (m_ssl && acked && m_got.size () >= 8)
	      {
		memcpy (&second, m_got.data () + 4, 4);
	      }
	    erred = first != 0 || indicator < 0 || second != 0;
	  }
	if (acked && !m_ack_seen)
	  {
	    m_ack_seen = true;
	    m_ack_held = !m_ssl || m_held;	// an SSL driver's ack while a server had its connection
	  }
	const bool broker_fd = m_broker_fd >= 0 && fcntl (m_broker_fd, F_GETFD) != -1;
	return expect (want, "acked", acked ? "TRUE" : "FALSE", why) && expect (want, "erred", erred ? "TRUE" : "FALSE", why)
	       && expect (want, "order", order, why) && expect (want, "held", m_held ? "TRUE" : "FALSE", why)
	       && expect (want, "ackHeld", !m_ssl || !m_ack_seen || m_ack_held ? "TRUE" : "FALSE", why)
	       && expect (want, "brokerFd", broker_fd ? "TRUE" : "FALSE", why);
      }

      const model_path::path &m_path;
      const bool m_ssl;
      std::map<std::string, std::unique_ptr<model_path::actor>> m_actor;
      std::map<std::string, THREAD_ENTRY *> m_entries;
      T_MAX_HEAP_NODE m_job {};
      std::string m_reader;
      std::string m_got;	// what the driver was sent
      int m_client = -1, m_broker_fd = -1;
      bool m_held = false, m_ack_seen = false, m_ack_held = true;
      bool m_reply_expire = false, m_refuse = false, m_server_down = false, m_slot_expire = false, m_send_fail = false;
      bool m_peek_expire = false;
      int m_listen = -1;
      int m_port = 0;
      bool m_ok = false;
  };
}

TEST (SslAckPath, Follow)
{
  model_path::path p = model_path::load (g_path_file);
  ASSERT_FALSE (p.steps.empty ()) << g_path_file;
  signal (SIGPIPE, SIG_IGN);
  ASSERT_EQ (er_init (NULL, ER_NEVER_EXIT), NO_ERROR);
  ASSERT_TRUE (start_broker (4)) << "the broker did not start";
  ASSERT_NO_FATAL_FAILURE (boot ());
  model_path::scheduler::instance ().install ();
  unit_test_set_step_hook (&on_step);

  std::string why;
  std::size_t followed;
  {
    ssl_ack_driver d (p);
    followed = d.follow (why);
    if (followed < p.steps.size () && getenv ("MODEL_PATH_TRACE") != NULL)
      {
	std::cerr << p.cfg << ": left at step " << p.steps[followed].n << " (" << p.steps[followed].action << "):" << why
		  << std::endl;
      }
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
      std::cerr << "usage: test_ssl_ack_paths <path file>" << std::endl;
      return 2;
    }
  g_path_file = argv[1];
  // the adoption sockets of this test's server, away from every other server of the host
  const char *dbs = getenv ("CUBRID_DATABASES");
  static std::string tmp = std::string (dbs != nullptr ? dbs : ".") + "/t";
  (void) mkdir (tmp.c_str (), 0700);
  setenv ("CUBRID_TMP", tmp.c_str (), 1);
  return RUN_ALL_TESTS ();
}
