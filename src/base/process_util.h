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
 * process_util.h - functions for process manipulation
 */

#ifndef _PROCESS_UTIL_H_
#define _PROCESS_UTIL_H_

#include "porting.h"

EXPORT_IMPORT int create_child_process (const char *path, const char *const argv[], int wait_flag,
					const char *stdin_file, char *stdout_file, char *stderr_file, int *exit_status);

EXPORT_IMPORT bool is_terminated_process (const int pid);
EXPORT_IMPORT void terminate_process (const int pid);

#if !defined(WINDOWS)
/*
 * A background process is one that outlives the command that starts it (cub_master, cub_server, cub_pl, HA
 * utilities, broker processes, cub_manager, event handlers). It must not keep the descriptors of whoever started
 * it: an inherited lock file stays locked and an inherited pipe never reaches EOF while the process lives.
 * Every place that starts one calls process_detach_prepare () before fork and process_detach_child () in the
 * child before exec, or a function that does both (create_background_process (), process_open_write_pipe ()).
 */

/* set by the cubrid utility in every background process it starts, and by a cub_master that makes itself a daemon;
 * their children inherit it. the master and the server that have it move their own standard output and error to a
 * console log once they are ready (process_redirect_console). */
#define PROCESS_BACKGROUND_ENV "CUBRID_BACKGROUND_PROCESS"

typedef struct process_detach_info PROCESS_DETACH_INFO;
struct process_detach_info
{
  unsigned int fd_limit;	/* limit of open files (capped), read before fork */
  char console_path[PATH_MAX];	/* standard output and error of the child; empty keeps them */
};

EXPORT_IMPORT void process_detach_prepare (PROCESS_DETACH_INFO * info, const char *console_name);
EXPORT_IMPORT void process_detach_child (const PROCESS_DETACH_INFO * info);
EXPORT_IMPORT char *process_console_path (char *path, size_t size, const char *console_name);
EXPORT_IMPORT void process_rotate_console (const char *console_name);
EXPORT_IMPORT bool process_is_background (void);
EXPORT_IMPORT void process_set_console_name (const char *console_name);
EXPORT_IMPORT const char *process_get_console_name (void);
EXPORT_IMPORT int process_redirect_console (void);
EXPORT_IMPORT FILE *process_open_write_pipe (const char *command, const char *console_name, int *out_pid);
EXPORT_IMPORT int process_close_write_pipe (FILE * fp, int pid);
EXPORT_IMPORT int create_background_process (const char *path, const char *const argv[], const char *console_name);
#endif /* !WINDOWS */
#endif /* _PROCESS_UTIL_H_ */
