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
 * cas_log.h -
 */

#ifndef	_CAS_LOG_H_
#define	_CAS_LOG_H_

#ident "$Id$"

#include <signal.h>
#include "hide_password.h"

#define CAS_LOG_BUFFER_SIZE (8192)

typedef enum
{
  NEW_CONNECTION,
  CLIENT_CHANGED,
  ACL_REJECTED
} ACCESS_LOG_TYPE;

typedef enum
{
  CAS_LOG_FD_NONE,
  CAS_LOG_FD_OPENING,
  CAS_LOG_FD_OPENED,
  CAS_LOG_FD_CLOSING,
  CAS_LOG_FD_CLOSED
} CAS_LOG_FD_STATUS;

extern void cas_log_open (char *br_name);
extern void cas_log_reset (char *br_name);
extern void cas_log_close (bool flag);
extern void cas_log_flush_on_exit (void);
extern void cas_log_sigusr2_handler (int signo, siginfo_t * info, void *ctx);
extern void cas_log_flush_from_signal (void);
#if defined (SERVER_MODE)
extern void cas_log_timer_final (void);
extern bool cas_log_is_open (void);
#endif

extern int cas_access_log (struct timeval *start_time, int as_index, int client_ip_addr, char *dbname, char *dbuser,
			   ACCESS_LOG_TYPE log_type);
extern void cas_log_end (int mode, int run_time_sec, int run_time_msec);
extern void cas_log_write_nonl (unsigned int seq_num, bool unit_start, const char *fmt, ...)
  __attribute__ ((format (printf, 3, 4)));
extern void cas_log_write_nonl_noflush (unsigned int seq_num, bool unit_start, const char *fmt, ...)
  __attribute__ ((format (printf, 3, 4)));
extern void cas_log_write (unsigned int seq_num, bool unit_start, const char *fmt, ...)
  __attribute__ ((format (printf, 3, 4)));
extern void cas_log_write_and_end (unsigned int seq_num, bool unit_start, const char *fmt, ...)
  __attribute__ ((format (printf, 3, 4)));
extern void cas_log_write2_nonl_noflush (const char *fmt, ...) __attribute__ ((format (printf, 1, 2)));
extern void cas_log_write2 (const char *fmt, ...) __attribute__ ((format (printf, 1, 2)));
extern void cas_log_write_value_string (char *value, int size);
extern void cas_log_write_query_string (char *query, int size, HIDE_PWD_INFO_PTR hide_pwd_info_ptr);
extern void cas_log_write_client_ip (const unsigned char *ip_addr);
extern void cas_log_write_query_string_nonl (char *query, int size, HIDE_PWD_INFO_PTR hide_pwd_info_ptr);
extern void cas_log_open_and_write (char *br_name, unsigned int seq_num, bool unit_start, const char *fmt, ...)
  __attribute__ ((format (printf, 4, 5)));
extern CAS_LOG_FD_STATUS cas_log_get_fd_status (void);
extern void cas_log_compile_begin_write_query_string (char *query, int size, HIDE_PWD_INFO_PTR hide_pwd_info_ptr);
extern void cas_log_compile_end_write_query_string (char *query, int size, HIDE_PWD_INFO_PTR hide_pwd_info_ptr);
extern void cas_log_compile_begin_write_query_string_nonl (char *query, int size, HIDE_PWD_INFO_PTR hide_pwd_info_ptr);
extern void cas_log_compile_end_write_query_string_nonl (char *query, int size, HIDE_PWD_INFO_PTR hide_pwd_info_ptr);

extern char *cas_log_query_plan_file (int id);
extern void cas_log_query_info_init (int id, char is_only_query_plan);

extern void cas_slow_log_open (char *br_name);
extern void cas_slow_log_reset (char *br_name);
extern void cas_slow_log_close (void);
extern void cas_slow_log_end (void);
extern void cas_slow_log_write (struct timeval *log_time, unsigned int seq_num, bool unit_start, const char *fmt, ...)
  __attribute__ ((format (printf, 4, 5)));
extern void cas_slow_log_write_and_end (struct timeval *log_time, unsigned int seq_num, const char *fmt, ...)
  __attribute__ ((format (printf, 3, 4)));

extern void cas_slow_log_write2 (const char *fmt, ...) __attribute__ ((format (printf, 1, 2)));
extern void cas_slow_log_write_value_string (char *value, int size);
extern void cas_slow_log_write_query_string (char *query, int size, HIDE_PWD_INFO_PTR hide_pwd_info_ptr);
#endif /* _CAS_LOG_H_ */
