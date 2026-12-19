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
 * cas_csql.cpp - CAS_FC_CSQL_REQUEST: server-rendered csql execution
 *
 * A thin csql ships each statement buffer or server-dependent session
 * command here; the folded csql body renders the result text inside the
 * session bracket, and the ordered stdout/stderr interleaving is returned
 * as tagged chunks.
 */

#ident "$Id$"

#include <poll.h>
#include <sys/eventfd.h>
#include <sys/socket.h>
#include <sys/uio.h>
#include <unistd.h>
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

#include <mutex>
#include <new>
#include <string>
#include <system_error>
#include <thread>
#include <vector>
#include <utility>

#include "cas.h"
#include "authenticate.h"
#include "connection_sr.h"
#include "cas_common.h"
#include "cas_common_vars.h"
#include "cas_function.h"
#include "cas_network.h"
#include "cas_net_buf.h"
#include "cas_log.h"
#include "cas_error.h"
#include "cas_protocol.h"
#include "error_manager.h"
#include "language_support.h"
#include "log_impl.h"
#include "network_interface_cl.h"
#include "object_representation.h"
#include "system_parameter.h"
#include "tz_support.h"
#include "thread_entry.hpp"
#include "thread_manager.hpp"

#include "boot.h"
#include "boot_sr.h"
#include "csql.h"
#include "utility.h"
#include "adoption.hpp"
#include "network.h"
#include "network_interface_sr.h"
#include "fault_injection.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

typedef std::vector<std::pair<char, std::string>> csql_chunk_vec;

/* Cap the server-side render capture so a query with gigantic printable
 * output cannot exhaust cub_server memory before a byte is sent.  32 MiB is
 * far above any legitimate csql result page; on overflow the request becomes
 * a controlled statement error. */
#define CSQL_CAPTURE_LIMIT (32 * 1024 * 1024)
/* error-log records only feed the client's csql.err, which the fat client wrote without failing the
 * statement; past this share of the cap further records are dropped (a PL loop that catches 100000
 * NO_DATA_FOUND errors must still run, shell cbrd_26555) */
#define CSQL_CAPTURE_LOG_LIMIT (4 * 1024 * 1024)
/* past this much render the captured chunks go to the client in a partial frame, as the fat client
 * streamed a result it fetched, instead of piling up in the server (shell cbrd_20654: 800 MB of rows) */
#define CSQL_CAPTURE_FLUSH (1024 * 1024)

typedef struct
{
  csql_chunk_vec *chunks;
  size_t *total;
  bool *overflow;
  char tag;
  size_t log_bytes;		/* CAS_CSQL_CHUNK_LOG only: what the records took so far */
  SOCKET fd;			/* the client, for partial frames */
} csql_capture_cookie;

static thread_local csql_capture_cookie *csql_Error_cookie = NULL;

/* A CS csql that died mid-statement had its transaction interrupted by the server's connection handler
 * (css_connection_handler_thread), so neither its work nor its auto-commit survived. The folded statement
 * runs on the client's own session thread, which reads the socket only between requests: watch it for the
 * hang-up while a request executes. */
class csql_hangup_watch
{
  public:
    /* site: the unit tests' step site of a hangup, told apart for a log receiver's request */
    csql_hangup_watch (SOCKET fd, int tran_index, const char *site = "toolwire.hangup")
      : m_wake (eventfd (0, EFD_CLOEXEC))
    {
      if (m_wake < 0)
	{
	  return;		/* no watch: the statement runs as it would without it */
	}
      const CSS_CONN_ENTRY *conn = thread_get_thread_entry_info ()->conn_entry;
      const int client_id = conn != NULL ? conn->client_id : -1;
      try
	{
	  m_thread = std::thread ([fd, tran_index, client_id, site, wake = m_wake] ()
	  {
	    struct pollfd pfd[2] = { { fd, POLLRDHUP, 0 }, { wake, POLLIN, 0 } };

	    if (poll (pfd, 2, -1) > 0 && (pfd[0].revents & (POLLRDHUP | POLLHUP | POLLERR)) != 0)
	      {
		UNIT_TEST_STEP (site);
		interrupt (tran_index, client_id);
	      }
	  });
	}
      catch (const std::system_error &)
	{
	}
    }

    ~csql_hangup_watch ()
    {
      if (m_thread.joinable ())
	{
	  (void) eventfd_write (m_wake, 1);
	  m_thread.join ();
	}
      if (m_wake >= 0)
	{
	  close (m_wake);
	}
    }

  private:
    /* what a connection worker does when its client closes (handle_connection_close): the interrupt, and the wake
     * of a thread of the transaction suspended in a wait (a log writer waiting for the next flush). It reaches engine
     * code that needs a thread entry and its error context: register this foreign thread the way the adoption control
     * channel does */
    static void interrupt (int tran_index, int client_id)
    {
      cubthread::entry *entry_p = cubthread::get_manager ()->claim_entry ();

      if (entry_p == NULL)
	{
	  return;
	}
      entry_p->register_id ();
      entry_p->type = TT_SERVER;
      entry_p->tran_index = -1;
      entry_p->m_status = cubthread::entry::status::TS_RUN;
      entry_p->shutdown = false;
      entry_p->get_error_context ().register_thread_local ();

      css_wake_session_of_tran (tran_index, client_id);

      entry_p->tran_index = NULL_TRAN_INDEX;
      entry_p->m_status = cubthread::entry::status::TS_DEAD;
      entry_p->private_lru_index = -1;
      entry_p->m_is_private_lru_enabled = false;
      entry_p->get_error_context ().deregister_thread_local ();
      entry_p->unregister_id ();
      cubthread::get_manager ()->retire_entry (*entry_p);
    }

    int m_wake;
    std::thread m_thread;
};

static void
csql_capture_error ()
{
  csql_capture_cookie *cap = csql_Error_cookie;
  if (cap == NULL || *cap->overflow)
    {
      return;
    }

  int err_id, severity, levels, line;
  const char *file, *msg;
  er_all (&err_id, &severity, &levels, &line, &file, &msg);
  size_t size = OR_INT_SIZE * 3 + strlen (msg) + 1;
  /* er_get_area_error substitutes "(null)" for an empty message. */
  if (msg[0] == '\0')
    {
      size += strlen ("(null)");
    }
  if (size > CSQL_CAPTURE_LOG_LIMIT - cap->log_bytes || size > CSQL_CAPTURE_LIMIT - *cap->total)
    {
      cap->log_bytes = CSQL_CAPTURE_LOG_LIMIT;
      return;
    }

  char *area = (char *) malloc (size);
  if (area == NULL)
    {
      *cap->overflow = true;
      return;
    }
  int length = (int) size;
  er_get_area_error (area, &length);
  try
    {
      /* Each record has its own frame; adjacent log records must not merge. */
      cap->chunks->emplace_back (CAS_CSQL_CHUNK_LOG, std::string (area, length));
      *cap->total += length;
      cap->log_bytes += length;
    }
  catch (const std::bad_alloc &)
    {
      *cap->overflow = true;
    }
  free_and_init (area);
}

class csql_error_capture_guard
{
  public:
    explicit csql_error_capture_guard (csql_capture_cookie *cookie)
      : m_previous_cookie (csql_Error_cookie)
      , m_previous_observer (er_register_error_observer (csql_capture_error))
    {
      csql_Error_cookie = cookie;
    }

    ~csql_error_capture_guard ()
    {
      er_register_error_observer (m_previous_observer);
      csql_Error_cookie = m_previous_cookie;
    }

  private:
    csql_capture_cookie *m_previous_cookie;
    er_error_observer_t m_previous_observer;
};

/*
 * The connection of a request whose utility works on its tool's files: a loaddb or unloaddb of a session that came
 * through cub_master (ADR 0083 decision 58). The utility's threads share it: a frame and the answer it asks for
 * belong to the thread that holds the mutex. A send or a wait that the request's interrupt or the tool's end
 * stops leaves a frame in part or an answer unread: the connection carries no further operation, the request's
 * last reply tells the tool that it lost its server (CAS_CSQL_CHUNK_LOST) and the session is closed. Nothing
 * at all follows a frame that went out in part.
 */
struct csql_tool_wire
{
  SOCKET fd;
  int tran_index;
  std::recursive_mutex mutex;
  bool gave_up = false;		/* an answer was not read, or a frame not sent */
  bool torn = false;		/* a frame may have gone out in part */
#if defined (CUBRID_UNIT_TEST_ENABLED)
  ~csql_tool_wire ();
#endif
};

static thread_local csql_tool_wire *csql_Wire = nullptr;

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* the file operation this thread asks its tool for (bridge_csql_asked) */
static thread_local int csql_Asked_op = 0;
static thread_local int csql_Asked_handle = -1;
static thread_local const char *csql_Asked_path = NULL;

/* the last state of the wire this thread's request ended with (bridge_csql_wire_end): the wire is a local of
 * fn_csql_request, gone once the request returns */
static thread_local bool csql_Wire_end_gave_up = false;
static thread_local bool csql_Wire_end_torn = false;

csql_tool_wire::~csql_tool_wire ()
{
  csql_Wire_end_gave_up = gave_up;
  csql_Wire_end_torn = torn;
}
#endif

/* wait for the tool's side of the connection; false when the request was interrupted meanwhile (the tool hung up,
 * a kill, the server stopping): a tool that is stopped does not hold the request */
static bool
csql_wire_wait (csql_tool_wire *w, short events)
{
  THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
  bool continue_checking = true;

  for (;;)
    {
      struct pollfd pfd = { w->fd, events, 0 };
      int n = poll (&pfd, 1, 1000);

      if (n > 0 && UNIT_TEST_CHOICE ("toolwire.not_ready", w, false))
	{
	  n = 0;		/* what was polled for comes just after the poll's second */
	}
      if (n > 0)
	{
	  return true;
	}
      if ((n < 0 && errno != EINTR) || logtb_is_interrupted_tran (thread_p, false, &continue_checking, w->tran_index))
	{
	  return false;
	}
    }
}

/*
 * csql_wire_send () - send a frame that is not the request's last; the caller holds the wire's mutex
 *   return: false when the frame did not go out: the connection carries no further frame but the last reply, and
 *           not that either when a part of this one may have gone out
 */
static bool
csql_wire_send (csql_tool_wire *w, const struct iovec *part, int parts)
{
  if (w->gave_up)
    {
      return false;
    }
  UNIT_TEST_STEP ("toolwire.head");
  for (int i = 0; i < parts; i++)
    {
      for (size_t done = 0; done < part[i].iov_len;)
	{
	  ssize_t n = UNIT_TEST_CHOICE ("toolwire.no_room", w, false) ? (errno = EAGAIN, -1)
		      : send (w->fd, (const char *) part[i].iov_base + done, part[i].iov_len - done, MSG_DONTWAIT | MSG_NOSIGNAL);

	  if (n > 0)
	    {
	      done += n;
	    }
	  else if (errno != EINTR && ((errno != EAGAIN && errno != EWOULDBLOCK) || !csql_wire_wait (w, POLLOUT)))
	    {
	      w->gave_up = w->torn = true;
	      return false;
	    }
	}
    }
  UNIT_TEST_STEP ("toolwire.sent");
  return true;
}

static bool
csql_wire_recv (csql_tool_wire *w, char *buf, size_t size)
{
  for (size_t done = 0; done < size;)
    {
      ssize_t n = csql_wire_wait (w, POLLIN) ? recv (w->fd, buf + done, size - done, 0) : 0;

      if (n > 0)
	{
	  done += n;
	}
      else if (n == 0 || errno != EINTR)
	{
	  w->gave_up = true;
	  return false;
	}
    }
  return true;
}

/* true when the files of the utility this thread runs are its tool's host's */
bool
csql_tool_files (void)
{
  return csql_Wire != nullptr;
}

/* true when the connection to that tool was given up: the utility ends as one whose client is gone */
bool
csql_tool_lost (void)
{
  if (csql_Wire == nullptr)
    {
      return false;
    }
  std::lock_guard<std::recursive_mutex> hold (csql_Wire->mutex);
  return csql_Wire->gave_up;
}

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* the wire's state, read by a thread that does not use it: is its mutex held, was it given up, may a frame have
 * gone out in part */
void
bridge_csql_wire_state (void *wire, bool *held, bool *gave_up, bool *torn)
{
  csql_tool_wire *w = (csql_tool_wire *) wire;

  *held = !w->mutex.try_lock ();
  if (!*held)
    {
      w->mutex.unlock ();
    }
  *gave_up = w->gave_up;
  *torn = w->torn;
}

/* the state the calling thread's last wire ended with, read once its request returned */
void
bridge_csql_wire_end (bool *gave_up, bool *torn)
{
  *gave_up = csql_Wire_end_gave_up;
  *torn = csql_Wire_end_torn;
}
#endif

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* the file operation the calling thread asks its tool for, read at its toolwire.want */
void
bridge_csql_asked (int *op, int *handle, const char **path)
{
  *op = csql_Asked_op;
  *handle = csql_Asked_handle;
  *path = csql_Asked_path;
}
#endif

/* a thread the utility starts takes the wire of the thread that starts it */
void *
csql_tool_wire_of_thread (void)
{
  return csql_Wire;
}

void
csql_tool_wire_set (void *wire)
{
  csql_Wire = (csql_tool_wire *) wire;
}

/*
 * csql_tool_file_op () - have the tool of the request this thread works for do a file operation on its host
 *   return: the operation's result (a handle, a count), or a negative errno
 *   op(in): a CAS_CSQL_FILE_*
 *   data(in): the path, terminated, or the bytes to write
 *   answer(out): what the operation read, at most answer_size bytes
 *   answer_got(out): its size
 *
 * The frame and its answer are one step under the wire's mutex (ADR 0083 decisions 59, 60).
 */
int
csql_tool_file_op (int op, int handle, int arg1, int arg2, INT64 offset, const void *data, int data_size,
		   void *answer, int answer_size, int *answer_got)
{
  csql_tool_wire *w = csql_Wire;
  char frame[8 + 9 + 5 + CAS_CSQL_FILE_HEAD_SIZE], *p = frame;
  char head[8];
  char more = CAS_CSQL_CHUNK_MORE;
  const struct iovec parts[3] = { { frame, sizeof (frame) }, { (void *) data, (size_t) data_size }, { &more, 1 } };
  int size, status;
  auto put_int = [&p] (int v)
  {
    int n = htonl (v);
    memcpy (p, &n, sizeof (n));
    p += sizeof (n);
  };

  *answer_got = 0;
  if (w == nullptr)
    {
      return -EINVAL;
    }
  /* csql_send_partial ()'s layout with one chunk; the final frame tells whether a commit is needed */
  put_int (9 + 5 + CAS_CSQL_FILE_HEAD_SIZE + data_size + 1);
  *p++ = CAS_INFO_STATUS_ACTIVE;
  *p++ = CAS_INFO_RESERVED_DEFAULT;
  *p++ = CAS_INFO_RESERVED_DEFAULT;
  *p++ = CAS_INFO_RESERVED_DEFAULT;
  put_int (0);
  put_int (0);
  *p++ = 0;
  *p++ = CAS_CSQL_CHUNK_FILE;
  put_int (CAS_CSQL_FILE_HEAD_SIZE + data_size);
  put_int (op);
  put_int (handle);
  put_int (arg1);
  put_int (arg2);
  put_int ((int) (offset >> 32));
  put_int ((int) (offset & 0xffffffff));
  assert (p == frame + sizeof (frame));

#if defined (CUBRID_UNIT_TEST_ENABLED)
  csql_Asked_op = op;
  csql_Asked_handle = handle;
  csql_Asked_path = (op == CAS_CSQL_FILE_READ || op == CAS_CSQL_FILE_WRITE || op == CAS_CSQL_FILE_CLOSE)
		    ? NULL : (const char *) data;
#endif
  UNIT_TEST_STEP ("toolwire.want");
  std::lock_guard<std::recursive_mutex> hold (w->mutex);
  UNIT_TEST_STEP ("toolwire.locked");
  if (!csql_wire_send (w, parts, 3) || !csql_wire_recv (w, head, sizeof (head))
      || !csql_wire_recv (w, (char *) &status, sizeof (status)))
    {
      return -EINTR;
    }
  memcpy (&size, head, sizeof (size));
  size = ntohl (size) - (int) sizeof (status);
  if (size < 0 || size > answer_size)
    {
      w->gave_up = true;	/* not this protocol's answer */
      return -EPROTO;
    }
  if (size > 0 && !csql_wire_recv (w, (char *) answer, size))
    {
      return -EINTR;
    }
  *answer_got = size;
  return ntohl (status);
}

/* a frame of csql_reply_chunks' layout ending in CAS_CSQL_CHUNK_MORE; the final frame carries the status */
static bool
csql_send_partial (SOCKET fd, csql_chunk_vec &chunks)
{
  std::string frame (8, '\0');
  auto put_int = [&frame] (int v)
  {
    int n = htonl (v);
    frame.append ((const char *) &n, sizeof (n));
  };

  put_int (0);			/* result code */
  put_int (0);			/* status */
  frame.push_back (db_commit_is_needed ()? 1 : 0);
  for (const auto &c : chunks)
    {
      frame.push_back (c.first);
      put_int ((int) c.second.size ());
      frame.append (c.second);
    }
  frame.push_back (CAS_CSQL_CHUNK_MORE);
  int body_size = htonl ((int) frame.size () - 8);
  memcpy (&frame[0], &body_size, sizeof (body_size));
  frame[4] = CAS_INFO_STATUS_ACTIVE;
  frame[5] = frame[6] = frame[7] = CAS_INFO_RESERVED_DEFAULT;
  if (csql_Wire != nullptr)
    {
      const struct iovec part = { &frame[0], frame.size () };
      UNIT_TEST_STEP ("toolwire.out");
      std::lock_guard<std::recursive_mutex> hold (csql_Wire->mutex);
      UNIT_TEST_STEP ("toolwire.locked");

      if (csql_Wire->gave_up && !csql_Wire->torn)
	{
	  return true;		/* the chunks stay for the last reply */
	}
      chunks.clear ();
      const bool sent = csql_wire_send (csql_Wire, &part, 1);
      UNIT_TEST_STEP ("cancel.partial.sent");
      return sent;
    }
  chunks.clear ();
  const bool sent = net_write_stream (fd, frame.data (), (int) frame.size ()) == 0;
  UNIT_TEST_STEP ("cancel.partial.sent");
  return sent;
}

static ssize_t
csql_capture_write (void *cookie, const char *buf, size_t size)
{
  csql_capture_cookie *cap = (csql_capture_cookie *) cookie;

  /* what a utility says of the operations that fail once its tool is lost was never said to a client */
  if (cap->tag == CAS_CSQL_CHUNK_ERR && csql_tool_lost ())
    {
      return (ssize_t) size;
    }
  if (size > 0 && !*cap->overflow)
    {
      if (!cap->chunks->empty () && !IS_INVALID_SOCKET (cap->fd)
	  && (*cap->total + size > CSQL_CAPTURE_FLUSH || UNIT_TEST_CHOICE ("cancel.partial.now", cap, false)))
	{
	  if (!csql_send_partial (cap->fd, *cap->chunks))
	    {
	      *cap->overflow = true;	/* the client is gone; the final reply fails the same way */
	      return (ssize_t) size;
	    }
	  *cap->total = 0;
	}
      if (*cap->total + size > CSQL_CAPTURE_LIMIT)
	{
	  *cap->overflow = true;
	  return (ssize_t) size;	/* swallow the rest; the handler reports the overflow */
	}
      /* std::string can still throw bad_alloc; the fn_csql_request C++ body
       * catches it at the boundary and turns it into a CAS error */
      if (!cap->chunks->empty () && cap->chunks->back ().first == cap->tag)
	{
	  cap->chunks->back ().second.append (buf, size);
	}
      else
	{
	  cap->chunks->emplace_back (cap->tag, std::string (buf, size));
	}
      *cap->total += size;
    }
  return (ssize_t) size;
}

/* the chunks of the csql request this thread is rendering, for csc_render_fflush */
static thread_local csql_chunk_vec *csql_Flush_chunks = nullptr;
/* the output capture of the request this thread is running, for csql_capture_send_now */
static thread_local csql_capture_cookie *csql_Out_cookie = nullptr;

/* send what the request has printed so far, as a utility that prints at intervals flushed its output */
void
csql_capture_send_now (void)
{
  csql_capture_cookie *cap = csql_Out_cookie;

  if (cap != nullptr && !*cap->overflow && !cap->chunks->empty () && !IS_INVALID_SOCKET (cap->fd))
    {
      if (csql_send_partial (cap->fd, *cap->chunks))
	{
	  *cap->total = 0;
	}
      else
	{
	  *cap->overflow = true;	/* the client is gone; the final reply fails the same way */
	}
    }
}

/*
 * csql_capture_ask () - ask the tool of the request this thread is running
 *   return: false when no tool can be asked or it gave no answer
 *   question(in): the body of a CAS_CSQL_CHUNK_PROMPT
 *   answer(out): the tool's answer, terminated
 *
 * What the request printed so far goes out with the question, so the tool shows it first.
 */
bool
csql_capture_ask (const char *question, int question_size, char *answer, int answer_size)
{
  csql_capture_cookie *cap = csql_Out_cookie;
  char head[8];
  int size, status;

  if (cap == nullptr || *cap->overflow || IS_INVALID_SOCKET (cap->fd))
    {
      return false;
    }
  /* the question and its answer are one step of the connection */
  std::unique_lock<std::recursive_mutex> hold;
  if (csql_Wire != nullptr)
    {
      hold = std::unique_lock<std::recursive_mutex> (csql_Wire->mutex);
      if (csql_Wire->gave_up)
	{
	  return false;
	}
    }
  cap->chunks->emplace_back (CAS_CSQL_CHUNK_PROMPT, std::string (question, question_size));
  if (!csql_send_partial (cap->fd, *cap->chunks))
    {
      *cap->overflow = true;	/* the client is gone; the final reply fails the same way */
      return false;
    }
  *cap->total = 0;

  /* the session's socket carries nothing else until the tool answers; an interrupt (the tool hung up, a kill,
   * the server stopping) ends the wait */
  auto read_exact = [fd = cap->fd] (char *buf, int len)
  {
    THREAD_ENTRY *thread_p = thread_get_thread_entry_info ();
    bool continue_checking = true;

    while (len > 0)
      {
	struct pollfd pfd = { fd, POLLIN, 0 };
	int n = poll (&pfd, 1, 1000);

	if (n == 0 || (n < 0 && errno == EINTR))
	  {
	    if (logtb_is_interrupted (thread_p, false, &continue_checking))
	      {
		return false;
	      }
	    continue;
	  }
	ssize_t got = n < 0 ? -1 : recv (fd, buf, len, 0);
	if (got <= 0)
	  {
	    if (got < 0 && errno == EINTR)
	      {
		continue;
	      }
	    return false;
	  }
	buf += got;
	len -= (int) got;
      }
    return true;
  };

  if (!read_exact (head, sizeof (head)))
    {
      *cap->overflow = true;	/* the frames no longer line up: the reply ends the request as failed */
      return false;
    }
  memcpy (&size, head, sizeof (size));
  size = ntohl (size) - (int) sizeof (status);
  if (size < 0 || size >= answer_size || size > CAS_CSQL_PROMPT_ANSWER_MAX
      || !read_exact ((char *) &status, sizeof (status)) || (size > 0 && !read_exact (answer, size)))
    {
      *cap->overflow = true;
      return false;
    }
  answer[size] = '\0';
  return ntohl (status) == NO_ERROR;
}

void
csql_capture_mark_flush (void)
{
  if (csql_Flush_chunks != nullptr)
    {
      csql_Flush_chunks->emplace_back (CAS_CSQL_CHUNK_FLUSH, std::string ());
    }
}

static FILE *
csql_capture_open (csql_capture_cookie *cap)
{
  cookie_io_functions_t io;

  memset (&io, 0, sizeof (io));
  io.write = csql_capture_write;

  FILE *fp = fopencookie (cap, "w", io);
  if (fp != NULL)
    {
      setvbuf (fp, NULL, _IONBF, 0);
    }
  return fp;
}

static void
csql_fill_arg_from_flags (CSQL_ARGUMENT *csql_arg, int flags)
{
  memset (csql_arg, 0, sizeof (*csql_arg));
  csql_arg->cs_mode = true;
  csql_arg->nopager = true;
  csql_arg->string_width = 0;
  csql_arg->column_delimiter = -1;
  csql_arg->column_enclosure = -1;
  csql_arg->auto_commit = (flags & CAS_CSQL_FLAG_AUTO_COMMIT) != 0;
  csql_arg->continue_on_error = (flags & CAS_CSQL_FLAG_CONTINUE_ON_ERROR) != 0;
  csql_arg->plain_output = (flags & CAS_CSQL_FLAG_PLAIN_OUTPUT) != 0;
  csql_arg->skip_column_names = (flags & CAS_CSQL_FLAG_SKIP_COLUMN_NAMES) != 0;
  csql_arg->line_output = (flags & CAS_CSQL_FLAG_LINE_OUTPUT) != 0;
  csql_arg->query_output = (flags & CAS_CSQL_FLAG_QUERY_OUTPUT) != 0;
  csql_arg->loaddb_output = (flags & CAS_CSQL_FLAG_LOADDB_OUTPUT) != 0;
  csql_arg->sysadm = (flags & CAS_CSQL_FLAG_SYSADM) != 0;
  csql_arg->write_on_standby = (flags & CAS_CSQL_FLAG_WRITE_ON_STANDBY) != 0;
  csql_arg->midxkey_print = (flags & CAS_CSQL_FLAG_MIDXKEY_PRINT) != 0;
  csql_arg->pl_server_output = (flags & CAS_CSQL_FLAG_PL_SERVER_OUTPUT) != 0;
  csql_arg->trigger_action_flag = (flags & CAS_CSQL_FLAG_TRIGGER_ACTION) != 0;
  csql_arg->single_line_execution = (flags & CAS_CSQL_FLAG_SINGLE_LINE) != 0;
  csql_arg->read_only = (flags & CAS_CSQL_FLAG_READ_ONLY) != 0;
}

/* net_decode_str only fixes each argument's byte extent; it does not
 * guarantee an int arg holds 4 bytes or a str arg ends in NUL.  Validate the
 * declared slot size before decoding, and require string args to be
 * NUL-terminated so the folded csql body's strlen()/strdup() stay in
 * bounds. */
static bool
csql_arg_int_ok (void *arg)
{
  int size = 0;
  net_arg_get_size (&size, arg);
  return size >= NET_SIZE_INT;
}

static bool
csql_arg_char_ok (void *arg)
{
  int size = 0;
  net_arg_get_size (&size, arg);
  return size >= 1;
}

/* on success returns the payload (NUL-terminated) and its size; a
 * zero-length arg yields an empty string, not NULL, so callers need no
 * NULL guard */
static bool
csql_arg_str_ok (void *arg, char **value, int *size)
{
  int slot = 0;
  net_arg_get_size (&slot, arg);
  if (slot < 0)
    {
      return false;
    }
  if (slot == 0)
    {
      *value = (char *) "";
      *size = 0;
      return true;
    }
  net_arg_get_str (value, size, arg);
  /* the driver must terminate the string (default stance: untrusted) */
  return *value != NULL && (*value)[slot - 1] == '\0';
}

static void
csql_reply_chunks (T_NET_BUF *net_buf, int status, const csql_chunk_vec &chunks)
{
  UNIT_TEST_STEP ("toolwire.reply");	/* the request's last reply, which the dispatcher writes */
  net_buf_cp_int (net_buf, 0, NULL);	/* result code */
  net_buf_cp_int (net_buf, status, NULL);
  /* the thin client's exit paths mirror the fat client's
   * db_commit_is_needed () decisions from this byte */
  net_buf_cp_byte (net_buf, db_commit_is_needed ()? 1 : 0);
  for (const auto &c : chunks)
    {
      net_buf_cp_byte (net_buf, c.first);
      net_buf_cp_int (net_buf, (int) c.second.size (), NULL);
      net_buf_cp_str (net_buf, c.second.data (), (int) c.second.size ());
    }
  net_buf_cp_byte (net_buf, CAS_CSQL_CHUNK_END);
}

FN_RETURN
fn_csql_request (SOCKET sock_fd, int argc, void **argv, T_NET_BUF *net_buf, T_REQ_INFO *req_info)
{
  int sub_code = 0;
  int cas_err = CAS_ER_ARGS;	/* the shared error epilogue's code (arg_error keeps it) */

  if (argc < 1 || !csql_arg_int_ok (argv[0]))
    {
      ERROR_INFO_SET (CAS_ER_ARGS, CAS_ERROR_INDICATOR);
      NET_BUF_ERR_SET (net_buf);
      return FN_KEEP_CONN;
    }
  net_arg_get_int (&sub_code, argv[0]);

  csql_chunk_vec chunks;
  size_t captured = 0;
  bool overflow = false;
  struct flush_target
  {
    explicit flush_target (csql_chunk_vec *chunks)
    {
      csql_Flush_chunks = chunks;
    }
    ~flush_target ()
    {
      csql_Flush_chunks = nullptr;
      csql_Out_cookie = nullptr;
      csql_Wire = nullptr;
    }
  } flush_target (&chunks);
  csql_tool_wire wire;
  csql_capture_cookie out_cookie = { &chunks, &captured, &overflow, CAS_CSQL_CHUNK_OUT, 0, sock_fd };
  csql_capture_cookie util_log_cookie = { &chunks, &captured, &overflow, CAS_CSQL_CHUNK_UTIL_LOG, 0, sock_fd };
  csql_capture_cookie err_cookie = { &chunks, &captured, &overflow, CAS_CSQL_CHUNK_ERR, 0, sock_fd };
  csql_capture_cookie log_cookie = { &chunks, &captured, &overflow, CAS_CSQL_CHUNK_LOG, 0, sock_fd };
  csql_capture_cookie stdout_cookie = { &chunks, &captured, &overflow, CAS_CSQL_CHUNK_STDOUT, 0, sock_fd };
  FILE *out_fp = NULL, *err_fp = NULL, *stdout_fp = NULL, *util_log_fp = NULL;
  int status = -1;

  csql_Out_cookie = &out_cookie;
  out_fp = csql_capture_open (&out_cookie);
  err_fp = csql_capture_open (&err_cookie);
  stdout_fp = csql_capture_open (&stdout_cookie);
  if (out_fp == NULL || err_fp == NULL || stdout_fp == NULL)
    {
      goto mem_error;
    }

  /* the folded csql body and the render capture are C++; keep a bad_alloc
   * (huge result, OOM under the cap) from escaping into the C dispatcher */
  try
    {
      csql_error_capture_guard error_capture (&log_cookie);
      if (sub_code == CAS_CSQL_SUB_INIT_PARAMETERS)
	{
	  char *parameters = NULL;
	  int size = 0, test_mode = 0;
	  if (!is_first_request || (argc != 3 && argc != 5) || !csql_arg_str_ok (argv[1], &parameters, &size)
	      || !csql_arg_int_ok (argv[2]))
	    {
	      goto arg_error;
	    }
	  net_arg_get_int (&test_mode, argv[2]);
	  if (test_mode != 0 && test_mode != 1)
	    {
	      goto arg_error;
	    }
	  SYSPRM_ERR error = sysprm_init_client_compile_parameters (parameters, test_mode != 0);
	  status = error == PRM_ERR_NO_ERROR ? NO_ERROR : sysprm_set_error (error, parameters);
	  if (status == NO_ERROR && argc == 5)
	    {
	      char *client_tz = NULL, *client_util = NULL;
	      int tz_size = 0, util_size = 0;

	      if (!csql_arg_str_ok (argv[3], &client_tz, &tz_size) || !csql_arg_str_ok (argv[4], &client_util, &util_size))
		{
		  goto arg_error;
		}
	      if (client_tz[0] != '\0')
		{
		  const TZ_DATA *tzd = tz_get_data ();
		  const char *db_name = boot_db_name ();
		  char server_label[DB_MAX_IDENTIFIER_LENGTH + 16];

		  snprintf (server_label, sizeof (server_label), "server '%s'", db_name != NULL ? db_name : "");
		  if (tzd != NULL)
		    {
		      status = check_timezone_compat (client_tz, tzd->checksum,
						      client_util[0] != '\0' ? client_util : "client", server_label);
		      if (status != NO_ERROR)
			{
			  chunks.emplace_back (CAS_CSQL_CHUNK_ERR, er_msg ());
			}
		    }
		}
	    }
	}
      else if (sub_code == CAS_CSQL_SUB_EXECUTE)
	{
	  int flags = 0, input_type = 0, line_no = 0, string_width = 0;
	  char *delims = NULL, *column_widths = NULL, *in_file_name = NULL, *text = NULL, *line_map = NULL;
	  int sz = 0;
	  CSQL_ARGUMENT csql_arg;
	  CSQL_SERVER_EXEC_OPTS opts;

	  if (argc < 9 || !csql_arg_int_ok (argv[1]) || !csql_arg_int_ok (argv[2]) || !csql_arg_int_ok (argv[3])
	      || !csql_arg_int_ok (argv[4]) || !csql_arg_str_ok (argv[5], &delims, &sz)
	      || !csql_arg_str_ok (argv[6], &column_widths, &sz) || !csql_arg_str_ok (argv[7], &in_file_name, &sz)
	      || !csql_arg_str_ok (argv[8], &text, &sz)
	      || (argc >= 10 && !csql_arg_str_ok (argv[9], &line_map, &sz)))
	    {
	      goto arg_error;
	    }
	  net_arg_get_int (&flags, argv[1]);
	  net_arg_get_int (&input_type, argv[2]);
	  net_arg_get_int (&line_no, argv[3]);
	  net_arg_get_int (&string_width, argv[4]);

	  csql_fill_arg_from_flags (&csql_arg, flags);
	  csql_arg.string_width = string_width;
	  if (strlen (delims) >= 2)
	    {
	      csql_arg.column_delimiter = delims[0];
	      csql_arg.column_enclosure = delims[1];
	    }
	  if (in_file_name[0] != '\0')
	    {
	      csql_arg.in_file_name = in_file_name;
	    }

	  memset (&opts, 0, sizeof (opts));
	  opts.input_type = input_type;
	  opts.line_no = line_no;
	  opts.is_interactive = (flags & CAS_CSQL_FLAG_INTERACTIVE) != 0;
	  opts.is_echo_on = (flags & CAS_CSQL_FLAG_ECHO) != 0;
	  opts.is_time_on = (flags & CAS_CSQL_FLAG_TIME_ON) != 0;
	  opts.query_trace = (flags & CAS_CSQL_FLAG_QUERY_TRACE) != 0;
	  opts.column_widths = (column_widths[0] != '\0') ? column_widths : NULL;
	  opts.line_map = (line_map != NULL && line_map[0] != '\0') ? line_map : NULL;
	  opts.stdout_fp = stdout_fp;

	  cas_log_write (0, true, "csql_request execute");
	  {
	    char msg[cubconn::adoption::SESSION_SQL_SIZE];

	    snprintf (msg, sizeof (msg), "%.40s %.*s", as_info->log_msg, (int) sizeof (msg) - 42, text);
	    cubconn::adoption::registry_publish_sql (msg);
	  }
	  csql_hangup_watch watch (sock_fd, LOG_FIND_THREAD_TRAN_INDEX (thread_get_thread_entry_info ()));
	  status = csql_server_execute_request (&csql_arg, &opts, text, out_fp, err_fp);
	}
      else if (sub_code == CAS_CSQL_SUB_SESSION_CMD)
	{
	  int flags = 0, string_width = 0;
	  char *column_widths = NULL, *line = NULL;
	  int sz = 0;
	  CSQL_ARGUMENT csql_arg;
	  CSQL_SERVER_EXEC_OPTS opts;

	  if (argc < 5 || !csql_arg_int_ok (argv[1]) || !csql_arg_int_ok (argv[2])
	      || !csql_arg_str_ok (argv[3], &column_widths, &sz) || !csql_arg_str_ok (argv[4], &line, &sz))
	    {
	      goto arg_error;
	    }
	  net_arg_get_int (&flags, argv[1]);
	  net_arg_get_int (&string_width, argv[2]);

	  csql_fill_arg_from_flags (&csql_arg, flags);
	  csql_arg.string_width = string_width;

	  memset (&opts, 0, sizeof (opts));
	  opts.input_type = 1;	/* STRING semantics */
	  opts.line_no = -1;
	  opts.is_interactive = (flags & CAS_CSQL_FLAG_INTERACTIVE) != 0;
	  opts.is_echo_on = (flags & CAS_CSQL_FLAG_ECHO) != 0;
	  opts.is_time_on = (flags & CAS_CSQL_FLAG_TIME_ON) != 0;
	  opts.query_trace = (flags & CAS_CSQL_FLAG_QUERY_TRACE) != 0;
	  opts.column_widths = (column_widths[0] != '\0') ? column_widths : NULL;
	  opts.stdout_fp = stdout_fp;

	  cas_log_write (0, true, "csql_request session_cmd");
	  csql_hangup_watch watch (sock_fd, LOG_FIND_THREAD_TRAN_INDEX (thread_get_thread_entry_info ()));
	  status = csql_server_session_cmd_request (&csql_arg, &opts, line, out_fp, err_fp);
	}
      else if (sub_code == CAS_CSQL_SUB_TRAN)
	{
	  char op = 0;

	  if (argc < 2 || !csql_arg_char_ok (argv[1]))
	    {
	      goto arg_error;
	    }
	  net_arg_get_char (op, argv[1]);
	  if (op == 'C')
	    {
	      status = (db_commit_transaction () < 0) ? 1 : 0;
	    }
	  else if (op == 'A')
	    {
	      status = (db_abort_transaction () < 0) ? 1 : 0;
	    }
	  else
	    {
	      goto arg_error;
	    }
	  cas_log_write (0, true, "csql_request tran %c", op);
	}
      else if (sub_code == CAS_CSQL_SUB_USER_NAME)
	{
	  /* the fat client asked db_get_user_name () per \u prompt; the thin
	   * one never logs in locally, so the session answers */
	  char *user = db_get_user_name ();
	  if (user != NULL)
	    {
	      try
		{
		  chunks.emplace_back (CAS_CSQL_CHUNK_USER, user);
		}
	      catch (...)
		{
		  db_string_free (user);
		  throw;
		}
	      db_string_free (user);
	    }
	  status = NO_ERROR;
	}
      else if (sub_code == CAS_CSQL_SUB_UTILITY)
	{
	  /* a thin command tool: the utility's name, then its integers and strings */
	  char *name = NULL;
	  int int_args[CAS_CSQL_UTILITY_INT_ARGS];
	  const char *str_args[CAS_CSQL_UTILITY_STR_ARGS];
	  int sz = 0, i;

	  if (argc != 2 + CAS_CSQL_UTILITY_INT_ARGS + CAS_CSQL_UTILITY_STR_ARGS
	      || !csql_arg_str_ok (argv[1], &name, &sz))
	    {
	      goto arg_error;
	    }
	  for (i = 0; i < CAS_CSQL_UTILITY_INT_ARGS; i++)
	    {
	      if (!csql_arg_int_ok (argv[2 + i]))
		{
		  goto arg_error;
		}
	      net_arg_get_int (&int_args[i], argv[2 + i]);
	    }
	  for (i = 0; i < CAS_CSQL_UTILITY_STR_ARGS; i++)
	    {
	      char *value = NULL;

	      if (!csql_arg_str_ok (argv[2 + CAS_CSQL_UTILITY_INT_ARGS + i], &value, &sz))
		{
		  goto arg_error;
		}
	      str_args[i] = value;
	    }
	  /* only the session of a thin command tool runs a utility: a local connection of the server's OS user */
	  if (!BOOT_THIN_UTILITY_CLIENT_TYPE (db_get_client_type ()))
	    {
	      goto arg_error;
	    }
	  /* loaddb and unloaddb take any user and work on the files their tool's command line names. The server
	   * opens them by the tool's paths only for the local socket, which vouches for the OS user who names
	   * them; for a session that came through cub_master the tool does the file operations on its own host */
	  const bool tool_files = strcmp (name, UTIL_OPTION_LOADDB) == 0 || strcmp (name, UTIL_OPTION_UNLOADDB) == 0;
	  const CSS_CONN_ENTRY *const conn = thread_get_thread_entry_info ()->conn_entry;
	  /* every tool but loaddb and unloaddb logs in as DBA (util_restart_as_dba), so only the DBA group runs one; on
	   * top of that, a request the server's request table gives a DBA client alone is refused at the fold
	   * boundary, as net_server_request refuses it (CHECK_AUTHORIZATION) */
	  if (!tool_files && !au_is_dba_group_member (Au_user))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_AU_DBA_ONLY, 1, name);
	      fprintf (err_fp, "%s\n", er_msg ());
	      status = EXIT_FAILURE;	/* the utility's exit status */
	    }
	  else
	    {
	      util_log_fp = csql_capture_open (&util_log_cookie);
	      if (util_log_fp == NULL)
		{
		  goto mem_error;
		}

	      cas_log_write (0, true, "csql_request utility %s", name);
	      csql_hangup_watch watch (sock_fd, LOG_FIND_THREAD_TRAN_INDEX (thread_get_thread_entry_info ()));
	      if (tool_files && (conn == NULL || conn->fold_remote))
		{
		  wire.fd = sock_fd;
		  wire.tran_index = LOG_FIND_THREAD_TRAN_INDEX (thread_get_thread_entry_info ());
		  csql_Wire = &wire;
		}
	      status = util_server_request (name, int_args, str_args, out_fp, stdout_fp, err_fp, util_log_fp);
	      /* the utility joined its threads: the connection is this thread's alone again */
	      if (csql_Wire != nullptr && wire.torn)
		{
		  /* nothing follows a frame that went out in part: the session ends here, without a reply */
		  (void) shutdown (sock_fd, SHUT_RDWR);
		  csql_Wire = nullptr;
		  goto mem_error;
		}
	      csql_Wire = nullptr;
	      fclose (util_log_fp);
	      util_log_fp = NULL;
	      if (tool_files && wire.gave_up && !overflow)
		{
		  /* a late answer would be read as the next request: the reply carries what the utility printed,
		   * tells the tool that it lost its server, and the session ends */
		  fclose (out_fp);
		  fclose (err_fp);
		  fclose (stdout_fp);
		  chunks.emplace_back (CAS_CSQL_CHUNK_LOST, std::string ());
		  csql_reply_chunks (net_buf, status, chunks);
		  return FN_CLOSE_CONN;
		}
	    }
	}
      else if (sub_code == CAS_CSQL_SUB_LOGWR)
	{
	  /* the log receiver of an HA peer: from here the socket carries log pages and its page requests, and the
	   * connection ends with them */
	  char *request = NULL;
	  int sz = 0;

	  if (argc != 2 || db_get_client_type () != DB_CLIENT_TYPE_LOG_COPIER)
	    {
	      goto arg_error;
	    }
	  net_arg_get_str (&request, &sz, argv[1]);
	  if (request == NULL || sz != CAS_CSQL_LOGWR_REQUEST_SIZE)
	    {
	      goto arg_error;
	    }
	  {
	    /* a receiver that hangs up interrupts the wait for the log flush */
	    csql_hangup_watch watch (sock_fd, LOG_FIND_THREAD_TRAN_INDEX (thread_get_thread_entry_info ()), "logwr.hangup");
	    (void) logwr_serve_log_pages (sock_fd, request);
	  }
	  fclose (out_fp);
	  fclose (err_fp);
	  fclose (stdout_fp);
	  return FN_CLOSE_CONN;
	}
      else if (sub_code == CAS_CSQL_SUB_CDC)
	{
	  /* the CDC API: only its own session (client type DEFAULT comes in by DIRECT_CONNECT for it alone) */
	  static const int requests[] =
	  {
	    -1, NET_SERVER_CDC_START_SESSION, NET_SERVER_CDC_FIND_LSA, NET_SERVER_CDC_GET_LOGINFO_METADATA,
	      NET_SERVER_CDC_GET_LOGINFO, NET_SERVER_CDC_END_SESSION
	    };
	  OR_ALIGNED_BUF (CDC_REPLY_SIZE_MAX) a_reply;
	  const char *answer = NULL;
	  char *arg = NULL;
	  char *request = NULL;
	  int op = 0, sz = 0, answer_size = 0;
	  bool owner_lost = true;

	  if (argc != 3 || !csql_arg_int_ok (argv[1]) || db_get_client_type () != DB_CLIENT_TYPE_DEFAULT)
	    {
	      goto arg_error;
	    }
	  net_arg_get_int (&op, argv[1]);
	  net_arg_get_str (&arg, &sz, argv[2]);
	  if (op < CAS_CSQL_CDC_START_SESSION || op > CAS_CSQL_CDC_END_SESSION || sz < 0 || (sz > 0 && arg == NULL))
	    {
	      goto arg_error;
	    }
	  /* the packed request is read at the alignment it was packed at: a buffer of its own */
	  request = (char *) malloc (sz > 0 ? sz : 1);
	  if (request == NULL)
	    {
	      goto mem_error;
	    }
	  if (sz > 0)
	    {
	      memcpy (request, arg, sz);
	    }
	  (void) cdc_request (requests[op], request, sz, OR_ALIGNED_BUF_START (a_reply), &answer, &answer_size,
			      &owner_lost);
	  free (request);
	  if (owner_lost)
	    {
	      cas_log_write (0, true, "csql_request cdc %d: the session does not own CDC", op);
	      fclose (out_fp);
	      fclose (err_fp);
	      fclose (stdout_fp);
	      return FN_CLOSE_CONN;
	    }
	  chunks.emplace_back (CAS_CSQL_CHUNK_CDC, std::string (answer, (size_t) answer_size));
	  status = NO_ERROR;
	}
      else if (sub_code == CAS_CSQL_SUB_DB_CODESET)
	{
	  /* the fat client's lang_charset () was the database's; the thin
	   * one's is the environment's, so the server reports its own */
	  chunks.emplace_back (CAS_CSQL_CHUNK_CODESET, std::to_string ((int) lang_charset ()));
	  status = NO_ERROR;
	}
      else
	{
	  goto arg_error;
	}
    }
  catch (const std::bad_alloc &)
    {
      goto mem_error;
    }

  fclose (out_fp);
  fclose (err_fp);
  fclose (stdout_fp);
  out_fp = err_fp = stdout_fp = NULL;

  if (overflow)
    {
      /* the render exceeded CSQL_CAPTURE_LIMIT — report a controlled error
       * instead of returning a truncated result as success */
      goto mem_error;
    }

  csql_reply_chunks (net_buf, status, chunks);
  return FN_KEEP_CONN;

mem_error:
  cas_err = CAS_ER_NO_MORE_MEMORY;
  /* FALLTHRU */
arg_error:
  if (out_fp != NULL)
    {
      fclose (out_fp);
    }
  if (err_fp != NULL)
    {
      fclose (err_fp);
    }
  if (stdout_fp != NULL)
    {
      fclose (stdout_fp);
    }
  if (util_log_fp != NULL)
    {
      fclose (util_log_fp);
    }
  ERROR_INFO_SET (cas_err, CAS_ERROR_INDICATOR);
  NET_BUF_ERR_SET (net_buf);
  return FN_KEEP_CONN;
}
