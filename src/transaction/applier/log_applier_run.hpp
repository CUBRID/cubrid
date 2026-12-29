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
 * log_applier_run.hpp - the run of a log applier in a server, which runs an applier for every HA peer
 *
 * What the applylogdb process kept in the file variables of a module is that module's part of the run of the applier
 * the calling thread works for: the applier's coordinator, its workers and its apply info thread see one run, and
 * every applier of the server has its own. The run makes every module's part when it starts and destroys them when it
 * ends (log_applier.c); a module names its part with LA_RUN_PART.
 */

#ifndef _LOG_APPLIER_RUN_HPP_
#define _LOG_APPLIER_RUN_HPP_

#if defined (SERVER_MODE)

#include <assert.h>
#include <pthread.h>
#include <stddef.h>

enum la_run_module
{
  LA_RUN_COORDINATOR,
  LA_RUN_GATE,
  LA_RUN_INFLIGHT,
  LA_RUN_PENDING,
  LA_RUN_RESULT_QUEUE,
  LA_RUN_TASK_QUEUE,
  LA_RUN_WORKER,
  LA_RUN_WSET_LABEL,
  LA_RUN_STAT,
  LA_RUN_STAT_STORE,
  LA_RUN_SQL_LOG,
  LA_RUN_MODULE_COUNT
};

/* the module parts of the run the calling thread works for; NULL out of a run */
// *INDENT-OFF*
extern thread_local __attribute__ ((tls_model ("initial-exec"))) void **la_Run_modules;
// *INDENT-ON*

extern void la_run_register_module (la_run_module module, void * (*create) (void), void (*destroy) (void *));

/* a module's registration of its part T, as a file variable of the module */
template < typename T > struct la_run_module_part
{
  explicit la_run_module_part (la_run_module module)
  {
    la_run_register_module (module, create, destroy);
  }
  static void *create (void)
  {
    return new T ();
  }
  static void destroy (void *part)
  {
    delete (T *) part;
  }
};

#if defined (CUBRID_UNIT_TEST_ENABLED)
/* a unit test calls a module out of any run: the module parts of the process, as the applylogdb process had them */
extern void **la_run_process_modules (void);
#define LA_RUN_MODULES (la_Run_modules != NULL ? la_Run_modules : la_run_process_modules ())
#else
#define LA_RUN_MODULES (assert (la_Run_modules != NULL), la_Run_modules)
#endif
#define LA_RUN_PART(type, module) (*(type *) LA_RUN_MODULES[(module)])

/* a thread of the run (a worker, the apply info thread): a thread of the server that works for the run of the calling
 * thread, in its HA thread group, with its parameters and its error log file */
extern int la_run_thread_create (pthread_t *tid, void * (*body) (void *), void *arg);
#define LA_THREAD_CREATE(tid, body, arg) la_run_thread_create ((tid), (body), (arg))

/* the session of a worker or of the apply info thread, what db_restart_sub () and db_shutdown_sub () are to a
 * sub-client of the applylogdb process */
extern int la_run_session_begin (int sub_index);
extern void la_run_session_end (void);
/* the memory the calling thread's session holds now, and other memory of the run it keeps (ha_apply_max_mem_size) */
extern void la_run_publish_session_bytes (size_t other_bytes);

#else /* SERVER_MODE */

#define LA_THREAD_CREATE(tid, body, arg) pthread_create ((tid), NULL, (body), (arg))

#endif /* SERVER_MODE */

#endif /* _LOG_APPLIER_RUN_HPP_ */
