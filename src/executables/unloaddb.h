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
 *      unloaddb.h: simplified object descriptions
 */

#ifndef _UNLOADDB_H_
#define _UNLOADDB_H_

#ident "$Id$"

#include "locator_cl.h"
#include "load_common.hpp"

struct extract_context;
class print_output;

/*
 * In the server the utility runs for a thin command tool, on its session's thread, and the unloads of several tools
 * run at once: what a run keeps is one structure of each file (UNLD_VAR, the names below), which the run's
 * extractor and writer threads borrow from the session's thread. Where the client process gave up with an exit the
 * run ends with an error (unload_fatal, caught by unloaddb_server_request ()).
 */
#if defined (SERVER_MODE)
#define UNLD_VAR(decl)
/* a run's variables are read for every row: the pointer to them is read without a call (the pointers are small,
 * and the server loads its library at its start) */
#if !defined (UNLD_RUN_TLS)
#define UNLD_RUN_TLS thread_local __attribute__ ((tls_model ("initial-exec")))
#endif
/* a name that functions also take as a parameter has no define: UNLD_G (name) is the run's */
#define UNLD_G(name) (unld_Main->name)
struct unload_fatal
{
};
#define UNLD_FATAL_EXIT() throw unload_fatal ()
extern void extract_objects_give_up (void);
extern void extract_objects_run_vars (bool begin);
extern void unload_object_file_run_vars (bool begin);

// *INDENT-OFF*
struct unld_main_vars
{
  char *database_name = NULL;
  const char *output_dirname = NULL;
  char *input_filename = NULL;
  FILE *output_file = NULL;
  int g_pre_alloc_varchar_size = 1024;
  int g_request_pages = 30;
  int g_read_ahead_sectors = 0;
  int g_fetcher_count = 0;
  bool g_thread_count_auto = false;
  int page_size = 4096;
  int cached_pages = 100;
  int64_t est_size = 0;
  char *hash_filename = NULL;
  int debug_flag = 0;
  bool verbose_flag = false;
  bool latest_image_flag = false;
  bool include_references = false;
  bool required_class_only = false;
  bool datafile_per_class = false;
  bool split_schema_files = false;
  bool is_as_dba = false;
  LIST_MOPS *class_table = NULL;
  DB_OBJECT **req_class_table = NULL;
  char *output_prefix = NULL;
  bool ignore_err_flag = false;
  int g_data_format = 0;
};
// *INDENT-ON*
extern UNLD_RUN_TLS unld_main_vars *unld_Main;
#define database_name (unld_Main->database_name)
#define g_pre_alloc_varchar_size (unld_Main->g_pre_alloc_varchar_size)
#define g_request_pages (unld_Main->g_request_pages)
#define g_read_ahead_sectors (unld_Main->g_read_ahead_sectors)
#define g_fetcher_count (unld_Main->g_fetcher_count)
#define g_thread_count_auto (unld_Main->g_thread_count_auto)
#define page_size (unld_Main->page_size)
#define cached_pages (unld_Main->cached_pages)
#define est_size (unld_Main->est_size)
#define hash_filename (unld_Main->hash_filename)
#define debug_flag (unld_Main->debug_flag)
#define verbose_flag (unld_Main->verbose_flag)
#define latest_image_flag (unld_Main->latest_image_flag)
#define include_references (unld_Main->include_references)
#define required_class_only (unld_Main->required_class_only)
#define datafile_per_class (unld_Main->datafile_per_class)
#define split_schema_files (unld_Main->split_schema_files)
#define is_as_dba (unld_Main->is_as_dba)
#define class_table (unld_Main->class_table)
#define req_class_table (unld_Main->req_class_table)
#define ignore_err_flag (unld_Main->ignore_err_flag)
#define g_data_format (unld_Main->g_data_format)
#else
#define UNLD_VAR(decl) decl
#define UNLD_G(name) (::name)
#define UNLD_FATAL_EXIT() _exit (1)
#endif

UNLD_VAR (extern char *database_name);
UNLD_VAR (extern char *input_filename);
UNLD_VAR (extern int g_pre_alloc_varchar_size);
UNLD_VAR (extern int g_request_pages);
UNLD_VAR (extern int g_read_ahead_sectors);
/* the most fetchers of -t a class takes, and the upper bound of --fetcher-count */
#define UNLOAD_MAX_FETCHERS (8)
UNLD_VAR (extern int g_fetcher_count);
/* -t was not given, so unloaddb set it from the CPUs */
UNLD_VAR (extern bool g_thread_count_auto);
UNLD_VAR (extern int g_data_format);
UNLD_VAR (extern int page_size);
UNLD_VAR (extern int cached_pages);
UNLD_VAR (extern int64_t est_size);
UNLD_VAR (extern char *hash_filename);
UNLD_VAR (extern int debug_flag);
UNLD_VAR (extern bool verbose_flag);
UNLD_VAR (extern bool latest_image_flag);
UNLD_VAR (extern bool include_references);
UNLD_VAR (extern bool ignore_err_flag);
UNLD_VAR (extern bool required_class_only);
UNLD_VAR (extern bool datafile_per_class);
UNLD_VAR (extern bool split_schema_files);
UNLD_VAR (extern LIST_MOPS * class_table);
UNLD_VAR (extern DB_OBJECT ** req_class_table);
extern int is_req_class (DB_OBJECT * class_);
extern int get_requested_classes (const char *input_filename, DB_OBJECT * class_list[]);

#define PRINT_IDENTIFIER(s) "[", (s), "]"
#define PRINT_IDENTIFIER_WITH_QUOTE(s) "\"", (s), "\""
#define PRINT_FUNCTION_INDEX_NAME(s) "\"", (s), "\""

#define PRINT_OWNER_NAME(owner, print, output_owner, output_len)  do {                \
  assert (((int) strlen (owner) + 4) < STATIC_CAST (int, output_len));                \
  if (print)                                                                          \
      snprintf (output_owner, output_len, "%s%s%s%s", PRINT_IDENTIFIER (owner), "."); \
  else                                                                                \
      strcpy (output_owner, "");                                                      \
} while (0)

/* 
 * name is user_specified_name.
 * owner_name must be a char array of size DB_MAX_IDENTIFIER_LENGTH to copy user_specified_name.
 * class_name refers to class_name after dot(.).
 */
#define SPLIT_USER_SPECIFIED_NAME(name, owner_name, class_name) do {        \
  const char *p = strchr (name, '.');                                       \
  if (p)                                                                    \
  {                                                                         \
    assert ((int) (p - name) < STATIC_CAST (int, sizeof (owner_name)));     \
    assert ((int) strlen (p + 1) < STATIC_CAST (int, sizeof (class_name))); \
    memcpy (owner_name, name, p - name);                                    \
    owner_name[p - name] = '\0';                                            \
    strcpy (class_name, p + 1);                                             \
  }                                                                         \
  else                                                                      \
  {                                                                         \
    assert (false);                                                         \
    owner_name[0] = '\0';                                                   \
    strcpy (class_name, name);                                              \
  }                                                                         \
} while (0)

extern int extract_classes_to_file (extract_context & ctxt);
extern int extract_triggers (extract_context & ctxt, print_output & output_ctx);
extern int extract_triggers_to_file (extract_context & ctxt, const char *output_filename);
extern int extract_indexes_to_file (extract_context & ctxt, const char *output_filename);

extern int extract_objects (extract_context & ctxt, const char *output_dirname, int nthreads, int sampling_records,
			    bool enhanced_estimates, int data_format);

extern int create_filename_schema (const char *output_dirname, const char *output_prefix,
				   char *output_filename_p, const size_t filename_size);
extern int create_filename_trigger (const char *output_dirname, const char *output_prefix,
				    char *output_filename_p, const size_t filename_size);
extern int create_filename_indexes (const char *output_dirname, const char *output_prefix,
				    char *output_filename_p, const size_t filename_size);
#endif /* _UNLOADDB_H_ */
