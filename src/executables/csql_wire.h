/*
 *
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
 * csql_wire.h - thin csql transport
 *
 * The whole client-side protocol surface of the thin csql: connect (local
 * DIRECT_CONNECT on the adoption socket, or broker TCP for db@host),
 * CAS_FC_CSQL_REQUEST (execute / session command / silent tran), and cancel.
 * Rendering happens server-side; replies are replayed onto the csql
 * output/error streams here.  CS-mode csql body only (CSQL_THIN).
 */

#ifndef _CSQL_WIRE_H_
#define _CSQL_WIRE_H_

#include <stdbool.h>
#include <stdio.h>

#include "csql.h"

#ifdef __cplusplus
extern "C"
{
#endif

/* connect to db_name ("db" local via adoption socket, "db@host" via the
 * broker port from $CUBRID_CSQL_BROKER_PORT, default 33000).  Returns
 * NO_ERROR or an error code (also kept for csql_wire_last_error). */
  extern int csql_wire_connect (const char *db_name, const char *user_name, const char *passwd, int client_type);
  extern void csql_wire_disconnect (void);

/* The CDC API (cubrid_log.c): its session through host's cub_master at port, and one request on it
 * (CAS_CSQL_SUB_CDC); see csql_wire.c for the return codes. csql_wire_disconnect () ends the session. */
  extern int csql_wire_connect_cdc (const char *host, int port, const char *db, const char *user, const char *passwd);
  extern int csql_wire_cdc (int op, const char *request, int request_size, char **answer, int *answer_size);
  extern bool csql_wire_is_connected (void);
  extern bool csql_wire_lost_before_send (void);

/* last wire/server error: returns the error code (0 if none) and copies the
 * server message when msg_buf is given */
  extern int csql_wire_last_error (char **msg);
  extern bool csql_wire_prompt_password (void);

/* run a statement buffer server-side; replays rendered output onto
 * csql_Output_fp / csql_Error_fp.  Returns the statement failure count
 * (>= 0) or a negative code on a wire error. */
  extern int csql_wire_execute (const CSQL_ARGUMENT * csql_arg, int input_type, int line_no, const char *text);

/* run one server-dependent session command line (";schema foo" form).
 * Returns the server DO_CMD_* code or a negative code on a wire error. */
  extern int csql_wire_session_cmd (const CSQL_ARGUMENT * csql_arg, const char *line);

/* A thin command tool: name the utility before csql_wire_connect (trust_os_user: it ran as DBA without a
 * password), then send its requests, CAS_CSQL_UTILITY_INT_ARGS ints and CAS_CSQL_UTILITY_STR_ARGS strings
 * (NULL is ""). The reply's text goes to csql_Output_fp, stdout and csql_Error_fp as the server wrote it.
 * Returns the server's status (>= 0) or a negative code on a wire or server error. */
  extern void csql_wire_set_utility (const char *name, bool trust_os_user);
  extern int csql_wire_utility (const int *int_args, const char *const *str_args);
/* A path of the tool's command line as another process opens the same file: a file of the tool's own
 * (/dev/fd/N, /dev/stdin, /proc/self/...) is named by the tool's process id. Returns path or buf (PATH_MAX). */
  extern const char *csql_wire_tool_path (const char *path, char *buf);

/* The server asks the tool in the middle of a request (CAS_CSQL_CHUNK_PROMPT): the handler shows the prompt,
 * reads the answer (at most CAS_CSQL_PROMPT_ANSWER_MAX bytes, terminated) and returns NO_ERROR, or an error
 * when there is no answer. Without a handler every question is answered with an error. */
  typedef int (*CSQL_WIRE_PROMPT_HANDLER) (int kind, int range_low, int range_high, int reprompt_value,
					   const char *prompt, const char *failure_prompt,
					   const char *secondary_prompt, char *answer);
  extern void csql_wire_set_prompt_handler (CSQL_WIRE_PROMPT_HANDLER handler);
/* The server of another host has the tool do the file operations of its utility (CAS_CSQL_CHUNK_FILE). The tool
 * does one only on a file its own command line names: the checker tells what the path the server names is. */
  typedef enum
  {
    CSQL_WIRE_FILE_OTHER,	/* not the command line's: refused */
    CSQL_WIRE_FILE_INPUT,	/* named for reading: read, never written or removed */
    CSQL_WIRE_FILE_OUTPUT,	/* an output of the utility */
    CSQL_WIRE_FILE_WORK		/* a work file the server keeps itself: the name is created and removed, no more */
  } CSQL_WIRE_FILE_CLASS;
  typedef CSQL_WIRE_FILE_CLASS (*CSQL_WIRE_FILE_CHECKER) (const char *path);
  extern void csql_wire_set_file_checker (CSQL_WIRE_FILE_CHECKER checker);

/* silent commit ('C') / abort ('A') for the exit paths.  Returns 0 on
 * success, 1 on a transaction error, negative on a wire error. */
  extern int csql_wire_tran (char op);

/* whether the last reply reported uncommitted work (db_commit_is_needed) */
  extern bool csql_wire_tran_dirty (void);

/* cancel the in-flight request (called from the SIGINT handler, like the
 * fat client's db_set_interrupt) */
  extern void csql_wire_cancel (void);

/* client-tracked flags the requests carry (set by ;trace, --echo, etc.) */
  extern void csql_wire_set_time_on (bool on);
  extern void csql_wire_set_echo_on (bool on);
  extern void csql_wire_set_trace (bool on);
  extern void csql_wire_set_interactive (bool on);
  extern void csql_wire_set_no_triggers (bool no_triggers);

/* session identity for the \u \d \h prompt escapes (the thin client has no
 * local login); csql_wire_user_name asks the server, NULL on failure */
  extern const char *csql_wire_user_name (void);
  extern const char *csql_wire_db_name (void);
  extern const char *csql_wire_host_name (void);
  extern int csql_wire_db_codeset (void);

#ifdef __cplusplus
}
#endif

#endif				/* _CSQL_WIRE_H_ */
