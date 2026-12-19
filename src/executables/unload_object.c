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
 * unload_object.c: Utility that emits database object definitions in database
 *               object loader format.
 */

#ident "$Id$"

#if !defined(WINDOWS)
#define __STDC_FORMAT_MACROS
#include <inttypes.h>
#endif

#include "config.h"

#include <stdio.h>
#include <errno.h>
#include <string.h>
#include <signal.h>
#include <ctype.h>
#include <assert.h>

#include <sys/stat.h>
#if defined(WINDOWS)
#include <io.h>
#include <sys/timeb.h>
#include <time.h>
#include <direct.h>
#define	SIGALRM	14
#endif /* WINDOWS */
#include <thread>

#include "authenticate.h"
#include "utility.h"
#include "load_object.h"
#include "unload_object_file.h"
#include "log_lsa.hpp"
#include "file_hash.h"
#include "db.h"
#include "memory_hash.h"
#include "memory_alloc.h"
#include "locator_cl.h"
#include "schema_manager.h"
#include "locator.h"
#include "transform_cl.h"
#include "object_accessor.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "set_object.h"

#include "message_catalog.h"
#include "server_interface.h"
#include "porting.h"

#include "system_parameter.h"
#include "schema_system_catalog_constants.h"
#include "schema_information_schema_constants.h"
#include "execute_schema.h"
#include "network_interface_cl.h"
#include "transaction_cl.h"
#include "dbtype.h"

#include "error_context.hpp"
#include "fault_injection.h"
#if defined (SERVER_MODE)
#include "client_credentials.hpp"
#include "log_impl.h"
#include "server_support.h"
#include "thread_manager.hpp"
#include "xserver_interface.h"
#include "csql.h"
#define UTIL_SERVER_TOOL_CONSOLE
#include "utility.h"
#endif
/* last: in the server its names are macros of the run's structure */
#include "unloaddb.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"


#define CREAT_OBJECT_FILE_PERM   0644

#define MARK_CLASS_REQUESTED(cl_no) \
  (class_requested[cl_no / 8] |= 1 << cl_no % 8)
#define MARK_CLASS_REFERENCED(cl_no) \
  (class_referenced[cl_no / 8] |= 1 << cl_no % 8)
#define MARK_CLASS_PROCESSED(cl_no) \
  (class_processed[cl_no / 8] |= 1 << cl_no % 8)
#define IS_CLASS_REQUESTED(cl_no) \
  (class_requested[cl_no / 8] & 1 << cl_no % 8)
#define IS_CLASS_REFERENCED(cl_no) \
  (class_referenced[cl_no / 8] & 1 << cl_no % 8)
#define IS_CLASS_PROCESSED(cl_no) \
  (class_processed[cl_no / 8] & 1 << cl_no % 8)

#define GAUGE_INTERVAL	1

UNLD_VAR (static int output_number = 0);

UNLD_VAR (static FH_TABLE * obj_table = NULL);
UNLD_VAR (static FH_TABLE * cl_table = NULL);

UNLD_VAR (static char *class_requested = NULL);
UNLD_VAR (static char *class_referenced = NULL);
UNLD_VAR (static char *class_processed = NULL);

UNLD_VAR (static OID null_oid);

static const char *prohibited_classes[] = {
  CT_ROOT_NAME,
  CT_USER_NAME,
  CT_AUTHORIZATION_NAME,
  CT_PASSWORD_NAME,
  /* catalog classes */
  CT_TRIGGER_NAME,
  CT_SERIAL_NAME,
  CT_HA_APPLY_INFO_NAME,
  CT_CLASS_NAME,
  CT_ATTRIBUTE_NAME,
  CT_DOMAIN_NAME,
  CT_METHOD_NAME,
  CT_METHSIG_NAME,
  CT_METHARG_NAME,
  CT_METHFILE_NAME,
  CT_QUERYSPEC_NAME,
  CT_INDEX_NAME,
  CT_INDEXKEY_NAME,
  CT_CLASSAUTH_NAME,
  CT_DATATYPE_NAME,
  CT_STORED_PROC_NAME,
  CT_STORED_PROC_ARGS_NAME,
  CT_STORED_PROC_CODE_NAME,
  CT_PARTITION_NAME,
  CT_COLLATION_NAME,
  CT_CHARSET_NAME,
  CT_DUAL_NAME,
  CT_SERVER_NAME,
  CT_SYNONYM_NAME,
  CT_HISTOGRAM_NAME,
  CT_GLOBAL_TRAN_NAME,
  CT_HA_APPLY_STAT_NAME,
  CT_HA_APPLY_WORKER_STAT_NAME,
  CT_HA_APPLIED_TX_MARKER_NAME,
  CT_SENSITIVITY_LABEL_NAME,
  CT_SENSITIVITY_LABEL_GRADE_NAME,
  CT_SENSITIVITY_LABEL_INFO_TYPE_NAME,
  CT_SENSITIVITY_LABEL_SOURCE_NAME,
  /* catalog vclasses */
  CTV_CLASS_NAME,
  CTV_SUPER_CLASS_NAME,
  CTV_VCLASS_NAME,
  CTV_ATTRIBUTE_NAME,
  CTV_ATTR_SD_NAME,
  CTV_METHOD_NAME,
  CTV_METHARG_NAME,
  CTV_METHARG_SD_NAME,
  CTV_METHFILE_NAME,
  CTV_INDEX_NAME,
  CTV_INDEXKEY_NAME,
  CTV_AUTH_NAME,
  CTV_TRIGGER_NAME,
  CTV_SERIAL_NAME,
  CTV_HA_APPLY_INFO_NAME,
  CTV_STORED_PROC_NAME,
  CTV_STORED_PROC_ARGS_NAME,
  CTV_PARTITION_NAME,
  CTV_COLLATION_NAME,
  CTV_USER_NAME,
  CTV_AUTHORIZATION_NAME,
  CTV_CHARSET_NAME,
  CTV_SERVER_NAME,
  CTV_SYNONYM_NAME,
  CTV_SENSITIVITY_LABEL_NAME,
  CTV_SENSITIVITY_LABEL_GRADE_NAME,
  CTV_SENSITIVITY_LABEL_INFO_TYPE_NAME,
  CTV_SENSITIVITY_LABEL_SOURCE_NAME,
  /* information_schema views */
  INFO_SCHEMA_COLUMN_PRIVILEGES_NAME,
  INFO_SCHEMA_COLUMNS_NAME,
  INFO_SCHEMA_DOMAINS_NAME,
  INFO_SCHEMA_FOREIGN_SERVERS_NAME,
  INFO_SCHEMA_KEY_COLUMN_USAGE_NAME,
  INFO_SCHEMA_PARAMETERS_NAME,
  INFO_SCHEMA_PARTITIONS_NAME,
  INFO_SCHEMA_REFERENTIAL_CONS_NAME,
  INFO_SCHEMA_ROUTINE_PRIVILEGES_NAME,
  INFO_SCHEMA_ROUTINES_NAME,
  INFO_SCHEMA_SCHEMATA_NAME,
  INFO_SCHEMA_SENSITIVITY_LABELS_NAME,
  INFO_SCHEMA_SEQUENCES_NAME,
  INFO_SCHEMA_STATISTICS_NAME,
  INFO_SCHEMA_SYNONYMS_NAME,
  INFO_SCHEMA_TABLE_CONSTRAINTS_NAME,
  INFO_SCHEMA_TABLE_PRIVILEGES_NAME,
  INFO_SCHEMA_TABLES_NAME,
  INFO_SCHEMA_TRIGGERS_NAME,
  INFO_SCHEMA_VIEWS_NAME,
  NULL
};

// *INDENT-OFF*
UNLD_VAR (static std::atomic <int64_t>  class_objects_atomic = 0);
UNLD_VAR (static std::atomic <int64_t>  total_objects_atomic = 0);
UNLD_VAR (static std::atomic <int64_t>  failed_objects_atomic = 0);
/* the rows the fetchers of the class have fetched, for --sampling-test */
UNLD_VAR (static std::atomic <int64_t>  class_fetched_atomic = 0);
// *INDENT-ON*

UNLD_VAR (static int64_t approximate_class_objects = 0);
UNLD_VAR (static int64_t total_approximate_class_objects = 0);
UNLD_VAR (static char *gauge_class_name);
#if defined (SERVER_MODE)
UNLD_VAR (static time_t gauge_shown_at = 0);	/* no alarm in the server: the time of the gauge's last line */
#endif


UNLD_VAR (static volatile bool writer_thread_proc_terminate = false);
UNLD_VAR (static volatile bool extractor_thread_proc_terminate = false);
UNLD_VAR (static int max_fetched_copyarea_list = 1);
#if !defined(WINDOWS)
UNLD_VAR (static S_WAITING_INFO wi_unload_class);
UNLD_VAR (static S_WAITING_INFO wi_w_blk_getQ);
UNLD_VAR (S_WAITING_INFO wi_write_file);
#endif
#define INVALID_THREAD_ID  ((pthread_t) (-1))

#define OBJECT_SUFFIX "_objects"

#define HEADER_FORMAT 	"-------------------------------+--------------------------------\n""    %-25s  |  %23s \n""-------------------------------+--------------------------------\n"
#define MSG_FORMAT 	"    %-25s  |  %10ld (%3d%% / %5d%%)"

#define ALIGN_SPACE_FMT "    %-25s  | "



UNLD_VAR (static FILE * unloadlog_file = NULL);

pthread_mutex_t g_update_hash_cs_lock = PTHREAD_MUTEX_INITIALIZER;

typedef struct _unloaddb_class_info UNLD_CLASS_PARAM;
struct _unloaddb_class_info
{
  HFID *hfid;
  DB_OBJECT *class_;
  OID *class_oid;
  SM_CLASS *class_ptr;
  int referenced_class;
  extract_context *pctxt;

#if !defined(WINDOWS)
  S_WAITING_INFO wi_fetch;
#endif

  pthread_mutex_t mtx;
  pthread_cond_t cond;
  volatile bool signaled;
  volatile bool broadcasted;

  class copyarea_list *cparea_lst_ref;
  TEXT_OUTPUT *session_out;	/* of the areas the session's thread prints itself */
};
UNLD_VAR (UNLD_CLASS_PARAM * g_uci = NULL);

#if defined (SERVER_MODE)
// *INDENT-OFF*
struct unld_obj_vars;

/* a fetcher thread of -t, see unload_fetcher_thread () */
typedef struct unload_fetcher_slot UNLOAD_FETCHER_SLOT;
struct unload_fetcher_slot
{
  int idx;
  pthread_t tid;
  int error;			/* the error of the start of the fetcher: its thread entry and transaction */
  int import_error;		/* the error of xlogtb_import_mvcc_snapshot () */
  S_WAITING_INFO wi_fetch;
  unld_main_vars *main_vars;	/* the run the fetcher borrows */
  unld_file_vars *file_vars;
  unld_obj_vars *obj_vars;
};

/* the fetcher threads of -t of a run */
struct unload_fetcher_pool
{
  pthread_mutex_t mtx;
  pthread_cond_t cond;
  int nfetchers = 0;		/* 0 when the pool is not running */
  int nstarted = 0;		/* the fetchers that are done with their start */
  unsigned int job = 0;		/* counts the classes handed over */
  int nbusy = 0;		/* the fetchers still reading the class of job */
  int nactive = 0;		/* the fetchers that read the class of job: slots 0 to nactive - 1 */
  bool quit = false;
  LC_FETCH_VERSION_TYPE fetch_type = LC_FETCH_MVCC_VERSION;
  int read_ahead_sectors = 0;	/* the upper bound for each fetcher of the class of job */
  int snapshot_tran_index = NULL_TRAN_INDEX;	/* the session's transaction, see xlogtb_export_mvcc_snapshot () */
  int snapshot_trid = NULL_TRANID;	/* its id */
  struct css_conn_entry *conn_entry = NULL;	/* the session's: the core whose concurrency slots the fetchers take */
  int fetch_error = NO_ERROR;	/* the first error a fetcher met reading the class, NO_ERROR if none */
  int fetch_error_severity = ER_ERROR_SEVERITY;	/* its severity */
  char *fetch_error_msg = NULL;	/* its message, NULL if it could not be kept */
  UNLOAD_FETCHER_SLOT *slots = NULL;
};

struct unld_obj_vars
{
  int output_number = 0;
  FH_TABLE *obj_table = NULL;
  FH_TABLE *cl_table = NULL;
  char *class_requested = NULL;
  char *class_referenced = NULL;
  char *class_processed = NULL;
  OID null_oid;
  std::atomic <int64_t> class_objects_atomic { 0 };
  std::atomic <int64_t> total_objects_atomic { 0 };
  std::atomic <int64_t> failed_objects_atomic { 0 };
  std::atomic <int64_t> class_fetched_atomic { 0 };
  int64_t approximate_class_objects = 0;
  int64_t total_approximate_class_objects = 0;
  char *gauge_class_name;
  time_t gauge_shown_at = 0;
  volatile bool writer_thread_proc_terminate = false;
  volatile bool extractor_thread_proc_terminate = false;
  int max_fetched_copyarea_list = 1;
  S_WAITING_INFO wi_unload_class;
  S_WAITING_INFO wi_w_blk_getQ;
  FILE *unloadlog_file = NULL;
  UNLD_CLASS_PARAM *g_uci = NULL;
  int unload_Nfetchers = 0;
  int unload_Class_nfetchers = 1;
  unload_fetcher_pool unload_Fetchers;
};
// *INDENT-ON*
static UNLD_RUN_TLS unld_obj_vars *unld_Obj = NULL;
#define output_number (unld_Obj->output_number)
#define obj_table (unld_Obj->obj_table)
#define cl_table (unld_Obj->cl_table)
#define class_requested (unld_Obj->class_requested)
#define class_referenced (unld_Obj->class_referenced)
#define class_processed (unld_Obj->class_processed)
#define null_oid (unld_Obj->null_oid)
#define class_objects_atomic (unld_Obj->class_objects_atomic)
#define total_objects_atomic (unld_Obj->total_objects_atomic)
#define failed_objects_atomic (unld_Obj->failed_objects_atomic)
#define class_fetched_atomic (unld_Obj->class_fetched_atomic)
#define approximate_class_objects (unld_Obj->approximate_class_objects)
#define total_approximate_class_objects (unld_Obj->total_approximate_class_objects)
#define gauge_class_name (unld_Obj->gauge_class_name)
#define gauge_shown_at (unld_Obj->gauge_shown_at)
#define writer_thread_proc_terminate (unld_Obj->writer_thread_proc_terminate)
#define extractor_thread_proc_terminate (unld_Obj->extractor_thread_proc_terminate)
#define max_fetched_copyarea_list (unld_Obj->max_fetched_copyarea_list)
#define wi_unload_class (unld_Obj->wi_unload_class)
#define wi_w_blk_getQ (unld_Obj->wi_w_blk_getQ)
#define unloadlog_file (unld_Obj->unloadlog_file)
#define g_uci (unld_Obj->g_uci)
#define unload_Nfetchers (unld_Obj->unload_Nfetchers)
#define unload_Class_nfetchers (unld_Obj->unload_Class_nfetchers)
#define unload_Fetchers (unld_Obj->unload_Fetchers)
/* the thread entry of a fetcher thread of -t, NULL on any other thread */
// *INDENT-OFF*
static UNLD_RUN_TLS cubthread::entry * unload_Fetcher_entry = NULL;
// *INDENT-ON*

void
extract_objects_run_vars (bool begin)
{
  if (begin)
    {
      unld_Obj = new unld_obj_vars ();
    }
  else
    {
      delete unld_Obj;
      unld_Obj = NULL;
    }
}
#endif /* SERVER_MODE */

typedef struct _lc_copyarea_node LC_COPYAREA_NODE;
struct _lc_copyarea_node
{
  LC_COPYAREA *lc_copy_area;
  LC_COPYAREA_NODE *next;
};

class copyarea_list
{
private:
  pthread_mutex_t m_cs_lock;
  pthread_cond_t m_not_full;	/* add () waits on it, from a full list until the list is down to half */
  LC_COPYAREA_NODE *m_root;
  LC_COPYAREA_NODE *m_tail;

  LC_COPYAREA_NODE *m_free;

  int m_max;
  int m_used;

  void clear_freelist ()
  {
    LC_COPYAREA_NODE *pt;
    LC_COPYAREA_NODE *pt_free;

      pthread_mutex_lock (&m_cs_lock);
      pt_free = m_free;
      m_free = NULL;
      pthread_mutex_unlock (&m_cs_lock);

    while (pt_free)
      {
	pt = pt_free;
	pt_free = pt_free->next;

	locator_free_copy_area (pt->lc_copy_area);
	free (pt);
      }
  }

public:
#if !defined(WINDOWS)
    S_WAITING_INFO m_wi_add_list;
#endif

public:
  copyarea_list (int max = 64)
  {
    pthread_mutex_init (&m_cs_lock, NULL);
    pthread_cond_init (&m_not_full, NULL);
    m_root = m_tail = NULL;
    m_free = NULL;
    m_max = max;
    m_used = 0;
    TIMER_CLEAR (&m_wi_add_list);
  }
  ~copyarea_list ()
  {
    LC_COPYAREA_NODE *pt;
    while (m_root)
      {
	pt = m_root;
	m_root = m_root->next;
	if (pt->lc_copy_area)
	  {
	    locator_free_copy_area (pt->lc_copy_area);
	  }
	free (pt);
      }
    m_root = m_tail = NULL;

    clear_freelist ();
    (void) pthread_cond_destroy (&m_not_full);
    (void) pthread_mutex_destroy (&m_cs_lock);
  }

  void set_max_list (int n)
  {
    m_max = n;
  }

  void add_freelist (LC_COPYAREA_NODE * node)
  {
    pthread_mutex_lock (&m_cs_lock);
    if (m_free == NULL)
      node->next = NULL;
    else
      node->next = m_free;

    m_free = node;
    pthread_mutex_unlock (&m_cs_lock);
  }

  /*
   * add () - append a copy area, waiting while the list is full
   *    return: NO_ERROR when added; otherwise the caller still owns fetch_area:
   *            ER_OUT_OF_VIRTUAL_MEMORY, or ER_FAILED when another thread failed and the unload fails
   */
  int add (LC_COPYAREA * fetch_area, bool try_clear)
  {
    LC_COPYAREA_NODE *pt;
    bool tm_chk_flag = false;

    if (try_clear)
      {
	clear_freelist ();
      }

    pt = (LC_COPYAREA_NODE *) malloc (sizeof (LC_COPYAREA_NODE));
    if (pt == NULL)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (LC_COPYAREA_NODE));
	return ER_OUT_OF_VIRTUAL_MEMORY;
      }
    pt->next = NULL;
    pt->lc_copy_area = fetch_area;

    UNIT_TEST_STEP ("fetch.l.add");
    pthread_mutex_lock (&m_cs_lock);
    if (m_max <= m_used && !error_occurred)
      {
	/* wait until the list is down to half, so that get () wakes the fetchers once for many copy areas, not on
	 * every one; wake_up_adders () wakes them too: an extractor that stopped on an error no longer empties it.
	 * The wait re-checks under the lock what the test saw (a lock section of its own) */
	pthread_mutex_unlock (&m_cs_lock);
	UNIT_TEST_STEP ("fetch.l.wait");
	TIMER_BEGIN ((g_sampling_records >= 0), &m_wi_add_list);
	tm_chk_flag = true;
	pthread_mutex_lock (&m_cs_lock);
	while (m_max / 2 < m_used && !error_occurred)
	  {
	    pthread_cond_wait (&m_not_full, &m_cs_lock);
	  }
      }

    if (tm_chk_flag)
      {
	TIMER_END ((g_sampling_records >= 0), &m_wi_add_list);
      }

    if (error_occurred)
      {
	/* the unload fails: the area is not worth printing, and the list may have no room */
	pthread_mutex_unlock (&m_cs_lock);
	free (pt);
	return ER_FAILED;
      }

    if (m_root == NULL)
      {
	m_root = pt;
	m_tail = m_root;
      }
    else
      {
	assert (m_tail);
	m_tail->next = pt;
	m_tail = pt;
      }
    m_used++;
    pthread_mutex_unlock (&m_cs_lock);
    return NO_ERROR;
  }

  /* wake the fetchers waiting in add (), after error_occurred is set */
  void wake_up_adders ()
  {
    pthread_mutex_lock (&m_cs_lock);
    pthread_cond_broadcast (&m_not_full);
    pthread_mutex_unlock (&m_cs_lock);
  }

  /* asked by the session's thread when it is the class's lone fetcher, the only thread that adds then: a list seen
   * with room still has it at the add */
  bool is_full ()
  {
    pthread_mutex_lock (&m_cs_lock);
    bool full = (m_max <= m_used);
    pthread_mutex_unlock (&m_cs_lock);
    return full;
  }

#if defined (CUBRID_UNIT_TEST_ENABLED)
  void bridge_set_max (int n)
  {
    pthread_mutex_lock (&m_cs_lock);
    m_max = n;
    pthread_mutex_unlock (&m_cs_lock);
  }

  int bridge_used ()
  {
    pthread_mutex_lock (&m_cs_lock);
    int used = m_used;
    pthread_mutex_unlock (&m_cs_lock);
    return used;
  }
#endif

  LC_COPYAREA_NODE *get ()
  {
    LC_COPYAREA_NODE *pt = NULL;

    pthread_mutex_lock (&m_cs_lock);
    if (m_root != NULL)
      {
	pt = m_root;
	m_root = m_root->next;
	if (m_root == NULL)
	  {
	    m_tail = NULL;
	  }
	m_used--;
	if (m_used == m_max / 2)
	  {
	    pthread_cond_broadcast (&m_not_full);
	  }
      }
    pthread_mutex_unlock (&m_cs_lock);
    return pt;
  }
};

static int get_estimated_objs (HFID * hfid, int64_t * est_objects, bool enhanced, int *npages);
static int set_referenced_subclasses (DB_OBJECT * class_);
static bool check_referenced_domain (DB_DOMAIN * dom_list, bool set_cls_ref, int *num_cls_refp);
static void extractobjects_cleanup ();
static void extractobjects_term_handler (int sig);
static bool mark_referenced_domain (SM_CLASS * class_ptr, int *num_set);
static void gauge_alarm_handler (int sig);
static int process_class (extract_context & ctxt, int cl_no, int nthreads, int data_format);
static int process_object (DESC_OBJ * desc_obj, OID * obj_oid, int referenced_class, TEXT_OUTPUT * obj_out);
static int process_set (DB_SET * set, TEXT_OUTPUT * obj_out);
static int process_value (DB_VALUE * value, TEXT_OUTPUT * obj_out);
static void update_hash (OID * object_oid, OID * class_oid, int *data);
static DB_OBJECT *is_class (OID * obj_oid, OID * class_oid);
static int all_classes_processed (void);
static int create_filename (const char *output_dirname, const char *output_prefix, const char *suffix,
			    char *output_filename_p, const size_t filename_size);

static void close_object_file ();
static bool open_object_file (extract_context & ctxt, const char *output_dirname, const char *class_name);
static bool init_thread_param (const char *output_dirname, int nthreads);
static void quit_thread_param ();
static void print_monitoring_info (const char *class_name, int nthreads);
#if defined (SERVER_MODE)
static int unload_fetchers_start (int nfetchers);
static void unload_fetchers_stop (void);
static void unload_fetchers_run (LC_FETCH_VERSION_TYPE fetch_type, int nfetchers);
static int unload_fetch_all_on_fetcher (cubthread::entry * thread_p, const HFID * hfid, LOCK * lock,
					LC_FETCH_VERSION_TYPE fetch_version_type, OID * class_oid, int *nobjects,
					int *nfetched, OID * last_oid, LC_COPYAREA ** fetch_area, int request_pages,
					int nparts, int part, int read_ahead_sectors);
#endif
static int unload_max_fetchers (int nthreads, int data_format, int max_npages);
static void unload_plan_class (int nthreads, int data_format, int npages, int *nconverters, int *nfetchers);

/*
 * How the threads of -t N are shared out (unload_max_fetchers (), unload_plan_class ()).
 *
 * N counts the extractor threads, which convert the rows, and the fetchers that are added to the main client, which
 * fetches anyway: C extractors and F fetchers take C + F - 1 = N. A fetcher holds a connection and a server worker but
 * little CPU of the client, an extractor the CPU of the client. Text costs about 20 to 35 times as much to convert as
 * to fetch, binary about 7 or 8 times, so a fetcher is added for each UNLOAD_THREADS_PER_FETCHER_TEXT or _BINARY
 * threads of N. The connections of the most fetchers any class can take are made at the start; each class takes as
 * many of them as its format and its size call for, and its extractors are at most its copy areas.
 */
#define UNLOAD_THREADS_PER_FETCHER_TEXT     (16)
#define UNLOAD_THREADS_PER_FETCHER_BINARY   (8)
/* a fetcher for each of these heap sectors (64 pages each) of a class at least */
#define UNLOAD_MIN_SECTORS_PER_FETCHER      (4)

/* the fetchers of -t that run; 0 when the session's thread (or the main client) fetches */
UNLD_VAR (static int unload_Nfetchers = 0);
/* the fetchers of the class being unloaded, 1 for the session's thread (or the main client) */
UNLD_VAR (static int unload_Class_nfetchers = 1);

/*
 * get_estimated_objs - get the estimated number of object reside in file heap
 *    return: NO_ERROR if success, error code otherwise
 *    hfid(in): file heap id
 *    est_objects(out): estimated number of object
 */
static int
get_estimated_objs (HFID * hfid, int64_t * est_objects, bool enhanced, int *npages)
{
  int ignore_npages;
  int nobjs = 0;
  int error = NO_ERROR;

#define USE_APPROXIMATION      (1)
#define USE_ACTUAL             (0)

  error = heap_get_class_num_objects_pages (hfid, (enhanced ? USE_ACTUAL : USE_APPROXIMATION), &nobjs,
					    (npages != NULL) ? npages : &ignore_npages);
  if (error < 0)
    return error;

  *est_objects += nobjs;

  return 0;
}

/*
 * set_referenced_subclasses - set class as referenced
 *    return: NO_ERROR, if successful, error number, if not successful.
 *    class(in): root class
 * Note:
 *    CURRENTLY, ALWAYS RETURN NO_ERROR
 */
static int
set_referenced_subclasses (DB_OBJECT * class_)
{
  int error = NO_ERROR;
  int *cls_no_ptr;
  SM_CLASS *class_ptr;
  DB_OBJLIST *u;
  bool check_reference_chain = false;
  int num_set;
  int error_code;

  error_code = fh_get (cl_table, ws_oid (class_), (FH_DATA *) (&cls_no_ptr));
  if (error_code == NO_ERROR && cls_no_ptr != NULL)
    {
      if (UNLD_G (input_filename))
	{
	  if (include_references || is_req_class (class_))
	    {
	      if (!IS_CLASS_REFERENCED (*cls_no_ptr) && !IS_CLASS_REQUESTED (*cls_no_ptr))
		{
		  check_reference_chain = true;
		}
	      MARK_CLASS_REFERENCED (*cls_no_ptr);
	    }
	}
      else
	{
	  if (!IS_CLASS_REFERENCED (*cls_no_ptr) && !IS_CLASS_REQUESTED (*cls_no_ptr))
	    {
	      check_reference_chain = true;
	    }
	  MARK_CLASS_REFERENCED (*cls_no_ptr);
	}
    }
  else
    {
#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
      fprintf (stderr, "cls_no_ptr is NULL\n");
#endif /* CUBRID_DEBUG */
    }

  ws_find (class_, (MOBJ *) (&class_ptr));
  if (class_ptr == NULL)
    {
      goto exit_on_error;
    }

  if (check_reference_chain)
    {
      mark_referenced_domain (class_ptr, &num_set);
    }

  /* dive to the bottom */
  for (u = class_ptr->users; u != NULL && error == NO_ERROR; u = u->next)
    {
      error = set_referenced_subclasses (u->op);
    }

exit_on_end:
  return error;

exit_on_error:
  CHECK_EXIT_ERROR (error);
  goto exit_on_end;
}


/*
 * check_referenced_domain - check for OBJECT domain as referenced
 *    return: true, if found referened OBJECT domain. false, if not
 *            found referenced OBJECT domain.
 *    dom_list(in): domain list of class attributes
 *    set_cls_ref(in): for true, do checking. for false, do marking
 *    num_cls_refp(out): number of referenced classes.
 * Note:
 *    for referenced CLASS domain, mark the CLASS and set the number of
 *    referenced classes.
 */
static bool
check_referenced_domain (DB_DOMAIN * dom_list, bool set_cls_ref, int *num_cls_refp)
{
  bool found_object_dom;
  DB_DOMAIN *dom;
  DB_TYPE type;
  DB_OBJECT *class_;

  found_object_dom = false;	/* init */

  for (dom = dom_list; dom && !found_object_dom; dom = db_domain_next (dom))
    {
      type = TP_DOMAIN_TYPE (dom);
      switch (type)
	{
	case DB_TYPE_OBJECT:
	  class_ = db_domain_class (dom);
	  if (class_ == NULL)
	    {
	      return true;	/* found object domain */
	    }

	  *num_cls_refp += 1;	/* increase number of reference to class */

	  if (set_cls_ref)
	    {
	      if (set_referenced_subclasses (class_) != NO_ERROR)
		{
		  /* cause error - currently, not happened */
		  return true;
		}
	    }
	  break;
	case DB_TYPE_SET:
	case DB_TYPE_MULTISET:
	case DB_TYPE_SEQUENCE:
	  found_object_dom = check_referenced_domain (db_domain_set (dom), set_cls_ref, num_cls_refp);
	  break;
	default:
	  break;
	}
    }
  return found_object_dom;
}


/*
 * check_include_object_domain - check for a domain that may hold an object
 *    return: true when the domain list holds such a domain
 *    dom_list(in): domains of an attribute, or the element domains of a collection
 *    db_type(out): type of the domain found, DB_TYPE_NULL for a collection of no element domain
 * Note:
 *    A collection declared with no element domain may hold any value, OBJECT included, so it is found as
 *    well. A binary section has no place for an object reference, and an extractor thread cannot print one
 *    either, as it has no thread entry that SA_MODE needs to look the object up.
 */
static bool
check_include_object_domain (DB_DOMAIN * dom_list, DB_TYPE * db_type)
{
  DB_DOMAIN *dom;

  for (dom = dom_list; dom; dom = db_domain_next (dom))
    {
      switch (TP_DOMAIN_TYPE (dom))
	{
	case DB_TYPE_OID:
	case DB_TYPE_OBJECT:
	  *db_type = TP_DOMAIN_TYPE (dom);
	  return true;

	case DB_TYPE_SET:
	case DB_TYPE_MULTISET:
	case DB_TYPE_SEQUENCE:
	  if (db_domain_set (dom) == NULL)
	    {
	      *db_type = DB_TYPE_NULL;
	      return true;
	    }
	  if (check_include_object_domain (db_domain_set (dom), db_type))
	    {
	      return true;
	    }
	  break;

	default:
	  break;
	}
    }
  return false;
}


/*
 * extractobjects_cleanup - do cleanup task
 *    return: void
 */
static void
extractobjects_cleanup ()
{
  internal_lob_unload_sidecar_close ();
  close_object_file ();

  if (obj_table != NULL)
    {
      if (debug_flag)
	{
	  fh_dump (obj_table);
	}
      fh_destroy (obj_table);
    }
  if (cl_table != NULL)
    fh_destroy (cl_table);

  free_and_init (class_requested);
  free_and_init (class_referenced);
  free_and_init (class_processed);
  return;
}

#if defined (SERVER_MODE)
/*
 * extract_objects_give_up - the unload of objects ended where the client process would have exited
 *    return: void
 */
void
extract_objects_give_up (void)
{
  if (unloadlog_file != NULL)
    {
      fclose (unloadlog_file);
      unloadlog_file = NULL;
    }
  /* the fetchers borrow the run, which the request deletes after this */
  unload_fetchers_stop ();
  unload_Nfetchers = 0;
  quit_thread_param ();
  extractobjects_cleanup ();
  obj_table = cl_table = NULL;
}
#endif /* SERVER_MODE */

/*
 * extractobjects_term_handler - extractobject terminate handler
 *    return: void
 *    sig(in): not used
 */
#if !defined (SERVER_MODE)
static void
extractobjects_term_handler (int sig)
{
  static volatile int hit_signal = 0;
  int hit = ++hit_signal;
  if (hit != 1)
    {
      return;
    }

  error_occurred = true;
  extractor_thread_proc_terminate = true;
  usleep (1000);
  writer_thread_proc_terminate = true;
  usleep (100);

  extractobjects_cleanup ();
  /* terminate a program */
  _exit (1);
}
#endif /* !SERVER_MODE */

/*
 * mark_referenced_domain - mark given SM_CLASS closure
 *    return: true if no error, false otherwise
 *    class_ptr(in): SM_CLASS
 *    num_set(out): amortized marking number of SM_CLASS closure
 */
static bool
mark_referenced_domain (SM_CLASS * class_ptr, int *num_set)
{
  SM_ATTRIBUTE *attribute;

  if (class_ptr == NULL)
    return true;

  for (attribute = class_ptr->shared; attribute != NULL; attribute = (SM_ATTRIBUTE *) attribute->header.next)
    {
      if (check_referenced_domain (attribute->domain, true /* do marking */ , num_set))
	{
	  return false;
	}
    }

  for (attribute = class_ptr->class_attributes; attribute != NULL; attribute = (SM_ATTRIBUTE *) attribute->header.next)
    {
      if (check_referenced_domain (attribute->domain, true /* do marking */ , num_set))
	{
	  return false;
	}
    }

  for (attribute = class_ptr->ordered_attributes; attribute; attribute = attribute->order_link)
    {
      if (attribute->header.name_space != ID_ATTRIBUTE)
	{
	  continue;
	}
      if (check_referenced_domain (attribute->domain, true /* do marking */ , num_set))
	{
	  return false;
	}
    }
  return true;
}

/*
 * extract_objects - dump the database in loader format.
 *    return: 0 for success. 1 for error
 *    exec_name(in): utility name
 */
int
extract_objects (extract_context & ctxt, const char *output_dirname, int nthreads, int sampling_records,
		 bool enhanced_estimates, int data_format)
{
  int i, error;
  HFID *hfid;
  int64_t est_objects = 0;
  int cache_size;
  SM_CLASS *class_ptr;
  const char **cptr;
  int status = 0;
  int vclass;
  int num_unload_classes = 0;
  DB_OBJECT **unload_class_table = NULL;
  bool has_obj_ref;
  int num_cls_ref;
  SM_ATTRIBUTE *attribute;
  void (*prev_intr_handler) (int sig);
  void (*prev_term_handler) (int sig);
#if !defined (WINDOWS)
  void (*prev_quit_handler) (int sig);
#endif
  int64_t total_objects, failed_objects;
  int max_npages = 0;		/* the heap pages of the largest class to unload, -1 if not known */
  LOG_LSA lsa;
  char unloadlog_filename[PATH_MAX];
#if defined (SERVER_MODE)
  char hash_path[PATH_MAX];
#endif
  char owner_name[DB_MAX_USER_LENGTH] = { '\0' };
  char class_name[DB_MAX_CLASS_LENGTH] = { '\0' };
  char owner_str[DB_MAX_USER_LENGTH + 4] = { '\0' };
  TEXT_OUTPUT *obj_out = NULL;

  // set sampling mode
  g_sampling_records = sampling_records;

#if !defined (SERVER_MODE)
  /* register new signal handlers */
  prev_intr_handler = os_set_signal_handler (SIGINT, extractobjects_term_handler);
  prev_term_handler = os_set_signal_handler (SIGTERM, extractobjects_term_handler);
#if !defined(WINDOWS)
  prev_quit_handler = os_set_signal_handler (SIGQUIT, extractobjects_term_handler);
#endif
#endif /* SERVER_MODE */

  if (cached_pages <= 0)
    {
      fprintf (stderr,
	       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB,
				     UNLOADDB_MSG_INVALID_CACHED_PAGES));
      return 1;
    }
  if (page_size < (ssize_t) (sizeof (OID) + sizeof (int)))
    {
      fprintf (stderr,
	       "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB,
				     UNLOADDB_MSG_INVALID_CACHED_PAGE_SIZE));
      return 1;
    }

  /*
   * Open output file
   */
  if (output_dirname == NULL)
    output_dirname = ".";
  if (strlen (output_dirname) > PATH_MAX - 8)
    {
      fprintf (stderr, "%s",
	       msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, UNLOADDB_MSG_INVALID_DIR_NAME));
      return 1;
    }

  if (init_thread_param (output_dirname, nthreads) == false)
    {
      status = 1;
      goto end;
    }

  if (!datafile_per_class)
    {
      if (internal_lob_unload_sidecar_open (output_dirname, ctxt.output_prefix) != NO_ERROR)
	{
	  status = 1;
	  goto end;
	}
    }

  obj_out = &(g_thr_param[0].text_output);

  if (!datafile_per_class)
    {
      if (open_object_file (ctxt, output_dirname, NULL) == false)
	{
	  status = 1;
	  goto end;
	}
    }


  /*
   * The user indicates which classes are to be processed by
   * using -i with a file that contains a list of classes.
   * If the -i option is not used, it means process all classes.
   * Thus if input_filename is null, it means process all classes.
   * Three bit arrays are allocated to indicate whether a class
   * is requested, is referenced or is processed.  The index
   * into these arrays is the same as the index into class_table->mops.
   */
  if ((unload_class_table = (DB_OBJECT **) malloc (DB_SIZEOF (void *) * class_table->num)) == NULL)
    {
      status = 1;
      goto end;
    }
  for (i = 0; i < class_table->num; ++i)
    {
      unload_class_table[i] = NULL;
    }
  if ((class_requested = (char *) malloc ((class_table->num + 7) / 8)) == NULL)
    {
      status = 1;
      goto end;
    }
  if ((class_referenced = (char *) malloc ((class_table->num + 7) / 8)) == NULL)
    {
      status = 1;
      goto end;
    }
  if ((class_processed = (char *) malloc ((class_table->num + 7) / 8)) == NULL)
    {
      status = 1;
      goto end;
    }

  memset (class_requested, 0, (class_table->num + 7) / 8);
  memset (class_referenced, 0, (class_table->num + 7) / 8);
  memset (class_processed, 0, (class_table->num + 7) / 8);

  /*
   * Create the class hash table
   * Its purpose is to hash a class OID to the index into the
   * class_table->mops array.
   */
  cl_table = fh_create ("class hash", 4096, 1024, 4, NULL, FH_OID_KEY, DB_SIZEOF (int), oid_hash, oid_compare_equals);
  if (cl_table == NULL)
    {
      status = 1;
      goto end;
    }

  has_obj_ref = false;		/* init */
  num_cls_ref = 0;		/* init */

  /*
   * Total the number of objects & mark requested classes.
   */
#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
  fprintf (stderr, "----- all class dump -----\n");
#endif /* CUBRID_DEBUG */
  UNIT_TEST_STEP ("unload.s.classes");
  for (i = 0; i < class_table->num; i++)
    {
      if (WS_IS_DELETED (class_table->mops[i]) || class_table->mops[i] == sm_Root_class_mop)
	{
	  continue;
	}
      /* the tool's Ctrl-C reaches the server as the transaction's interrupt, which the read that reports it clears:
       * it ends the unload here as the client's interrupt handler ends it, instead of skipping a class */
      vclass = db_is_vclass (class_table->mops[i]);
      if (vclass < 0 && er_errid () == ER_INTERRUPTED)
	{
	  status = 1;
	  goto end;
	}
      if (vclass != 0)
	{
	  continue;
	}

      error = au_fetch_class (class_table->mops[i], NULL, AU_FETCH_READ, AU_SELECT);
      if (error == ER_INTERRUPTED)
	{
	  status = 1;
	  goto end;
	}
      if (error != NO_ERROR)
	{
	  /* skip the class the user may not select, and clear its error so that it does not remain */
	  er_clear ();
	  continue;
	}

      ws_find (class_table->mops[i], (MOBJ *) (&class_ptr));
      if (class_ptr == NULL)
	{
	  status = 1;
	  goto end;
	}

      for (cptr = prohibited_classes; *cptr; ++cptr)
	{
	  if (strcmp (*cptr, sm_ch_name ((MOBJ) class_ptr)) == 0)
	    {
	      break;
	    }
	}
      if (*cptr == NULL)
	{
#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
	  fprintf (stderr, "%s%s%s\n", PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)));
#endif /* CUBRID_DEBUG */

	  SPLIT_USER_SPECIFIED_NAME (sm_ch_name ((MOBJ) class_ptr), owner_name, class_name);

	  if ((ctxt.is_dba_user == false && ctxt.is_dba_group_member == false)
	      && strcasecmp (owner_name, ctxt.login_user) != 0)
	    {
	      continue;
	    }

	  fh_put (cl_table, ws_oid (class_table->mops[i]), &i);
	  if (UNLD_G (input_filename))
	    {
	      if (is_req_class (class_table->mops[i]))
		{
		  MARK_CLASS_REQUESTED (i);
		}
	      else if (!required_class_only)
		{
		  error = sm_is_system_class (class_table->mops[i]);
		  if (error < 0)
		    {
		      status = 1;
		      goto end;
		    }
		  if (error > 0)
		    {
		      MARK_CLASS_REQUESTED (i);
		      error = NO_ERROR;
		    }
		}
	    }
	  else
	    {
	      MARK_CLASS_REQUESTED (i);
	    }

	  if (!datafile_per_class && (!required_class_only || IS_CLASS_REQUESTED (i)))
	    {
	      PRINT_OWNER_NAME (owner_name, (ctxt.is_dba_user || ctxt.is_dba_group_member), owner_str,
				sizeof (owner_str));

	      if (text_print (obj_out, NULL, 0, "%cid %s%s%s%s %d\n", '%', owner_str, PRINT_IDENTIFIER (class_name), i)
		  != NO_ERROR)
		{
		  status = 1;
		  goto end;
		}
	    }

	  if (IS_CLASS_REQUESTED (i))
	    {
	      if (!datafile_per_class)
		{
		  if (!has_obj_ref)
		    {		/* not found object domain */
		      for (attribute = class_ptr->shared; attribute != NULL;
			   attribute = (SM_ATTRIBUTE *) attribute->header.next)
			{
			  /* false -> don't set */
			  if ((has_obj_ref = check_referenced_domain (attribute->domain, false, &num_cls_ref)) == true)
			    {
#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
			      fprintf (stderr, "found OBJECT domain: %s%s%s->%s\n",
				       PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)), db_attribute_name (attribute));
#endif /* CUBRID_DEBUG */
			      break;
			    }
			}
		    }

		  if (!has_obj_ref)
		    {		/* not found object domain */
		      for (attribute = class_ptr->class_attributes; attribute != NULL;
			   attribute = (SM_ATTRIBUTE *) attribute->header.next)
			{
			  /* false -> don't set */
			  if ((has_obj_ref = check_referenced_domain (attribute->domain, false, &num_cls_ref)) == true)
			    {
#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
			      fprintf (stderr, "found OBJECT domain: %s%s%s->%s\n",
				       PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)), db_attribute_name (attribute));
#endif /* CUBRID_DEBUG */
			      break;
			    }
			}
		    }

		  if (!has_obj_ref)
		    {		/* not found object domain */
		      for (attribute = class_ptr->ordered_attributes; attribute; attribute = attribute->order_link)
			{
			  if (attribute->header.name_space != ID_ATTRIBUTE)
			    {
			      continue;
			    }
			  has_obj_ref = check_referenced_domain (attribute->domain, false
								 /* don't set */ ,
								 &num_cls_ref);
			  if (has_obj_ref == true)
			    {
#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
			      fprintf (stderr, "found OBJECT domain: %s%s%s->%s\n",
				       PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)), db_attribute_name (attribute));
#endif /* CUBRID_DEBUG */
			      break;
			    }
			}
		    }
		}
	      unload_class_table[num_unload_classes] = class_table->mops[i];
	      num_unload_classes++;
	    }

	  if (IS_CLASS_REQUESTED (i))
	    {
	      hfid = sm_ch_heap ((MOBJ) class_ptr);
	      if (!HFID_IS_NULL (hfid))
		{
		  int npages = 0;

		  if (get_estimated_objs (hfid, &est_objects, enhanced_estimates, &npages) < 0)
		    {
		      status = 1;
		      goto end;
		    }
		  max_npages = MAX (max_npages, npages);
		}
	    }
	}
    }

  OR_PUT_NULL_OID (&null_oid);

#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
  fprintf (stderr, "has_obj_ref = %d, num_cls_ref = %d\n", has_obj_ref, num_cls_ref);
#endif /* CUBRID_DEBUG */

  if (has_obj_ref || num_cls_ref > 0)
    {				/* found any referenced domain */
      int num_set;

      num_set = 0;		/* init */

      for (i = 0; i < class_table->num; i++)
	{
	  if (!IS_CLASS_REQUESTED (i))
	    {
	      continue;
	    }

	  /* check for emptyness, but not implemented NEED FUTURE WORk */

	  if (has_obj_ref)
	    {
	      MARK_CLASS_REFERENCED (i);
	      continue;
	    }

	  ws_find (class_table->mops[i], (MOBJ *) (&class_ptr));
	  if (class_ptr == NULL)
	    {
	      status = 1;
	      goto end;
	    }

	  if (mark_referenced_domain (class_ptr, &num_set) == false)
	    {
	      status = 1;
	      goto end;
	    }


	}			/* for (i = 0; i < class_table->num; i++) */

      if (has_obj_ref)
	{
	  ;			/* nop */
	}
      else
	{
	  if (num_cls_ref != num_set)
	    {
#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
	      fprintf (stderr, "num_cls_ref = %d, num_set = %d\n", num_cls_ref, num_set);
#endif /* CUBRID_DEBUG */
	      status = 1;
	      goto end;
	    }
	}
    }

#if defined(CUBRID_DEBUG) || defined(CUBRID_DEBUG_TEST)
  {
    int total_req_cls = 0;
    int total_ref_cls = 0;

    fprintf (stderr, "----- referenced class dump -----\n");
    for (i = 0; i < class_table->num; i++)
      {
	if (!IS_CLASS_REQUESTED (i))
	  {
	    continue;
	  }
	total_req_cls++;
	if (IS_CLASS_REFERENCED (i))
	  {
	    ws_find (class_table->mops[i], (MOBJ *) (&class_ptr));
	    if (class_ptr == NULL)
	      {
		status = 1;
		goto end;
	      }
	    SPLIT_USER_SPECIFIED_NAME (sm_ch_name ((MOBJ) class_ptr), owner_name, class_name);
	    fprintf (stderr, "%s%s%s.%s%s%s\n", PRINT_IDENTIFIER (owner_name), PRINT_IDENTIFIER (class_name));
	    total_ref_cls++;
	  }
      }
    fprintf (stderr, "class_table->num = %d, total_req_cls = %d, total_ref_cls = %d\n", class_table->num,
	     total_req_cls, total_ref_cls);
  }
#endif /* CUBRID_DEBUG */

  /*
   * Lock all unloaded classes with IS_LOCK
   *   - If there is only view, num_unload_classes can be 0.
   */
  if (num_unload_classes
      && locator_fetch_set (num_unload_classes, unload_class_table, DB_FETCH_READ, DB_FETCH_READ, true) == NULL)
    {
      status = 1;
      goto end;
    }

  locator_get_append_lsa (&lsa);

  /*
   * Estimate the number of objects.
   */

  if (est_size == 0)
    {
      est_size = est_objects;
    }

  cache_size = cached_pages * page_size / (DB_SIZEOF (OID) + DB_SIZEOF (int));
  est_size = est_size > cache_size ? est_size : cache_size;

  /*
   * Create the hash table
   */
#if defined (SERVER_MODE)
  /* the hash file of a tool of another host is the server's own temporary file (ADR 0083 decision 63); the tool
   * creates the name it gave, for the error of a path it cannot create */
  if (util_server_tool_files () && hash_filename != NULL && hash_filename[0] != '\0')
    {
      if (util_server_create_check (hash_filename) != 0)
	{
	  perror (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MIGDB, MIGDB_MSG_FH_HASH_FILENAME));
	  status = 1;
	  goto end;
	}
      hash_filename = NULL;
    }
#endif
  obj_table = fh_create ("object hash", est_size, page_size, cached_pages,
#if defined (SERVER_MODE)
			 util_server_path (hash_filename, hash_path),
#else
			 hash_filename,
#endif
			 FH_OID_KEY, DB_SIZEOF (int), oid_hash, oid_compare_equals);

  if (obj_table == NULL)
    {
      status = 1;
      goto end;
    }

  /*
   * Dump the object definitions
   */
  total_approximate_class_objects = est_objects;

  if (create_filename
      (ctxt.output_dirname, ctxt.output_prefix, "_unloaddb.log", unloadlog_filename, sizeof (unloadlog_filename)) != 0)
    {
      util_log_write_errid (MSGCAT_UTIL_GENERIC_INVALID_ARGUMENT);
      status = 1;
      goto end;
    }

  unloadlog_file = fopen (unloadlog_filename, "w+");
  if (unloadlog_file != NULL)
    {
      fprintf (unloadlog_file, HEADER_FORMAT, "Class Name", "Total Instances");
    }

  if (verbose_flag)
    {
      fprintf (stdout, HEADER_FORMAT, "Class Name", "Total Instances");
    }

  error_occurred = false;
  if (!datafile_per_class)
    {
      error = text_print_request_flush (&(g_thr_param[0].text_output), true);
      if (error != NO_ERROR)
	{
	  status = 1;
	  goto end;
	}
    }
  else
    {
      assert (g_thr_param[0].text_output.head_ptr == NULL || g_thr_param[0].text_output.head_ptr->count <= 0);
    }

  /* the fetchers of -t hand the rows to the extractor threads, so they need some */
#if defined (SERVER_MODE)
  if (nthreads > 0)
    {
      int max_fetchers;

      /* the classes unloaded only as other classes refer to them were not estimated above */
      for (i = 0; i < class_table->num && max_npages >= 0; i++)
	{
	  int64_t ignore_objects = 0;
	  int npages = 0;

	  if (!IS_CLASS_REFERENCED (i) || IS_CLASS_REQUESTED (i) || WS_IS_DELETED (class_table->mops[i])
	      || class_table->mops[i] == sm_Root_class_mop)
	    {
	      continue;
	    }
	  ws_find (class_table->mops[i], (MOBJ *) (&class_ptr));
	  hfid = (class_ptr != NULL) ? sm_ch_heap ((MOBJ) class_ptr) : NULL;
	  if (hfid == NULL || HFID_IS_NULL (hfid))
	    {
	      continue;
	    }
	  if (get_estimated_objs (hfid, &ignore_objects, false, &npages) < 0)
	    {
	      /* not known: no class bounds the fetchers */
	      max_npages = -1;
	      break;
	    }
	  max_npages = MAX (max_npages, npages);
	}

      max_fetchers = unload_max_fetchers (nthreads, data_format, max_npages);

      if (max_fetchers > 1)
	{
	  unload_Nfetchers = unload_fetchers_start (max_fetchers);
	  if (unload_Nfetchers < 0)
	    {
	      unload_Nfetchers = 0;
	      status = 1;
	      goto end;
	    }
	}
    }
  else if (g_fetcher_count > 1)
    {
      fprintf (stderr, "\n'--%s' needs '--%s' of 1 or more; one fetcher is used.\n", UNLOAD_FETCHER_COUNT_L,
	       UNLOAD_THREAD_COUNT_L);
    }
#else
  if (g_fetcher_count > 1)
    {
      fprintf (stderr, "\n'--%s' is valid only with '--%s'; one fetcher is used.\n", UNLOAD_FETCHER_COUNT_L,
	       UNLOAD_CS_MODE_L);
    }
#endif

  do
    {
      for (i = 0; i < class_table->num; i++)
	{
	  if (!WS_IS_DELETED (class_table->mops[i]) && class_table->mops[i] != sm_Root_class_mop)
	    {
	      int ret_val;

	      if (datafile_per_class && IS_CLASS_REQUESTED (i))
		{
		  char sidecar_prefix[PATH_MAX];

		  ws_find (class_table->mops[i], (MOBJ *) (&class_ptr));
		  if (class_ptr == NULL)
		    {
		      status = 1;
		      goto end;
		    }

		  if (open_object_file (ctxt, output_dirname, sm_ch_name ((MOBJ) class_ptr)) == false)
		    {
		      status = 1;
		      goto end;
		    }

		  /* The per-class object file is <prefix>_<class>_objects; loaddb derives the sidecar name
		   * by stripping _objects and appending _internal_lob, so the sidecar must be per-class too. */
		  snprintf (sidecar_prefix, sizeof (sidecar_prefix), "%s_%s", ctxt.output_prefix,
			    sm_ch_name ((MOBJ) class_ptr));
		  if (internal_lob_unload_sidecar_open (output_dirname, sidecar_prefix) != NO_ERROR)
		    {
		      status = 1;
		      goto end;
		    }
		}

	      ret_val = process_class (ctxt, i, nthreads, data_format);

	      if (datafile_per_class && IS_CLASS_REQUESTED (i))
		{
		  close_object_file ();
		  internal_lob_unload_sidecar_close ();
		}

	      if (ret_val != NO_ERROR)
		{
		  if (!ignore_err_flag)
		    {
		      status = 1;
		      goto end;
		    }
		}
	    }
	}
    }
  while (!all_classes_processed ());

  total_objects = total_objects_atomic;
  failed_objects = failed_objects_atomic;
  if (failed_objects != 0)
    {
      status = 1;
      fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, UNLOADDB_MSG_OBJECTS_FAILED),
	       total_objects - failed_objects, total_objects);

      if (unloadlog_file != NULL)
	{
	  fprintf (unloadlog_file,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, UNLOADDB_MSG_OBJECTS_FAILED),
		   total_objects - failed_objects, total_objects);
	}
    }
  else if (verbose_flag)
    {
      fprintf (stdout, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, UNLOADDB_MSG_OBJECTS_DUMPED),
	       total_objects);
    }

  if (unloadlog_file != NULL)
    {
      if (failed_objects == 0)
	{
	  fprintf (unloadlog_file,
		   msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, UNLOADDB_MSG_OBJECTS_DUMPED),
		   total_objects);
	}
      fprintf (unloadlog_file, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB, UNLOADDB_MSG_LOG_LSA),
	       lsa.pageid, lsa.offset);
    }

  /* flush remaining buffer */

  if (!datafile_per_class)
    {
      close_object_file ();
    }

/* in case of both normal and error */
end:
  if (unloadlog_file != NULL)
    {
      fclose (unloadlog_file);
    }

  /*
   * Cleanup
   */
#if defined (SERVER_MODE)
  unload_fetchers_stop ();
  unload_Nfetchers = 0;
#endif
  free_and_init (unload_class_table);
  quit_thread_param ();
  extractobjects_cleanup ();

#if !defined (SERVER_MODE)
  /* restore previous signal handlers */
  (void) os_set_signal_handler (SIGINT, prev_intr_handler);
  (void) os_set_signal_handler (SIGTERM, prev_term_handler);
#if !defined (WINDOWS)
  (void) os_set_signal_handler (SIGQUIT, prev_quit_handler);
#endif
#endif /* !SERVER_MODE */

  return (status);
}


/*
 * gauge_alarm_handler - signal handler
 *    return: void
 *    sig(in): singal number
 */
static void
gauge_alarm_handler (int sig)
{
  if (sig == SIGALRM)
    {
      int64_t class_objects = class_objects_atomic;
      int64_t total_objects = total_objects_atomic;
      int64_t total_approximate_class_objects_tmp = total_approximate_class_objects;

      if (class_objects > approximate_class_objects)
	{
	  total_approximate_class_objects_tmp += (class_objects - approximate_class_objects);
	}

      fprintf (stdout, MSG_FORMAT "\r", gauge_class_name, class_objects,
	       (class_objects > 0 && approximate_class_objects >= class_objects)
	       ? (int) (100 * ((float) class_objects / (float) approximate_class_objects)) : 100,
	       (int) (100 * ((float) total_objects / (float) total_approximate_class_objects_tmp)));
      fflush (stdout);
#if defined (SERVER_MODE)
      /* the tool shows it now */
      csql_capture_send_now ();
#endif
    }
  else
    {
      ;
    }
#if !defined(WINDOWS) && !defined (SERVER_MODE)
  alarm (GAUGE_INTERVAL);
#endif
  return;
}


#if defined (SERVER_MODE)
/*
 * gauge_show - the gauge's line when its interval has passed; the session's thread prints, it owns the tool's output
 *    return: void
 */
static void
gauge_show (void)
{
  if (verbose_flag && UNIT_TEST_CHOICE ("unload.gauge", NULL, time (NULL) - gauge_shown_at > GAUGE_INTERVAL))
    {
      gauge_alarm_handler (SIGALRM);
      gauge_shown_at = time (NULL);
    }
}
#endif

static int
unload_printer (LC_COPYAREA * fetch_area, DESC_OBJ * desc_obj, TEXT_OUTPUT * obj_out)
{
  int i, error;
  RECDES recdes;		/* Record descriptor */
  LC_COPYAREA_MANYOBJS *mobjs;	/* Describe multiple objects in area */
  LC_COPYAREA_ONEOBJ *obj;	/* Describe on object in area */
#if defined(WINDOWS)
  struct _timeb timebuffer;
  time_t start = 0;
#endif

  error = NO_ERROR;
  mobjs = LC_MANYOBJS_PTR_IN_COPYAREA (fetch_area);
  obj = LC_START_ONEOBJ_PTR_IN_COPYAREA (mobjs);

  for (i = 0; i < mobjs->num_objs; ++i)
    {
      UNIT_TEST_STEP ("unload.p.row");
      /*
       * Process all objects for a requested class, but
       * only referenced objects for a referenced class.
       */
      ++class_objects_atomic;
      ++total_objects_atomic;
      LC_RECDES_TO_GET_ONEOBJ (fetch_area, obj, &recdes);
      TIMER_BEGIN ((g_sampling_records >= 0), &(g_thr_param[obj_out->ref_thread_param_idx].wi_to_obj_str[0]));
      error = desc_disk_to_obj (g_uci->class_, g_uci->class_ptr, &recdes, desc_obj, DESC_OOS_TEXT_LOCATOR);
      TIMER_END ((g_sampling_records >= 0), &(g_thr_param[obj_out->ref_thread_param_idx].wi_to_obj_str[0]));
      if (error == NO_ERROR)
	{
	  error = UNIT_TEST_CHOICE ("unload.print_error", obj_out, false) ? ER_FAILED
	    : process_object (desc_obj, &obj->oid, g_uci->referenced_class, obj_out);
	  if (error != NO_ERROR)
	    {
	      if (!ignore_err_flag)
		{
		  break;
		}
	      error = NO_ERROR;
	    }
	  else
	    {
	      /*
	       * A flush that fails loses the rows obj_out has gathered, not this one alone: a compressed section
	       * releases them all when it cannot compress them, see binary_compress_output (). So it is never
	       * ignored as the error of one object is.
	       */
	      UNIT_TEST_STEP (i + 1 < mobjs->num_objs ? "unload.p.flush_mid" : "unload.p.flush_last");
	      error = text_print_request_flush (obj_out, false);
	      if (error != NO_ERROR)
		{
		  break;
		}
	    }
	}
      else
	{
	  if (error == ER_TF_BUFFER_UNDERFLOW)
	    {
	      break;
	    }
	  ++failed_objects_atomic;
	}
      obj = LC_NEXT_ONEOBJ_PTR_IN_COPYAREA (obj);
#if defined (SERVER_MODE)
      if (!g_multi_thread_mode && (i % 10 == 0))
	{
	  gauge_show ();
	}
#endif
#if defined(WINDOWS)
      if (verbose_flag && (i % 10 == 0))
	{
	  _ftime (&timebuffer);
	  if (start == 0)
	    {
	      start = timebuffer.time;
	    }
	  else
	    {
	      if ((timebuffer.time - start) > GAUGE_INTERVAL)
		{
		  gauge_alarm_handler (SIGALRM);
		  start = timebuffer.time;
		}
	    }
	}
#endif
    }

  return error;
}

static THREAD_RET_T THREAD_CALLING_CONVENTION
unload_extractor_thread (void *param)
{
  UNLD_THR_PARAM *parg = (UNLD_THR_PARAM *) param;
  int thr_ret = NO_ERROR;
  pthread_t tid = pthread_self ();
  TEXT_OUTPUT *obj_out = &(parg->text_output);
  DESC_OBJ *desc_obj = make_desc_obj (g_uci->class_ptr, g_pre_alloc_varchar_size);

  if (desc_obj == NULL)
    {
      thr_ret = ER_FAILED;
    }

  if (thr_ret == NO_ERROR)
    {
      LC_COPYAREA_NODE *node = NULL;
#if !defined (SERVER_MODE)
      cuberr::context * er_context_p;

      // we need to register a context
      er_context_p = new cuberr::context ();
      er_context_p->register_thread_local ();
#endif

      while (UNIT_TEST_STEP ("unload.e.loop"), extractor_thread_proc_terminate == false)
	{
	  UNIT_TEST_STEP ("unload.e.get");
	  node = g_uci->cparea_lst_ref->get ();
	  if (node)
	    {
	      thr_ret = unload_printer (node->lc_copy_area, desc_obj, obj_out);
	      g_uci->cparea_lst_ref->add_freelist (node);
	      if (thr_ret != NO_ERROR)
		{
		  break;
		}
	    }
	  else if (UNIT_TEST_STEP ("unload.e.recheck"), extractor_thread_proc_terminate == false)
	    {
	      UNIT_TEST_STEP ("unload.e.wait");
	      TIMER_BEGIN ((g_sampling_records >= 0), &(parg->wi_get_list));

	      pthread_mutex_lock (&g_uci->mtx);
	      while (g_uci->signaled == false && g_uci->broadcasted == false)	/* check spurious wakeup */
		{
		  pthread_cond_wait (&g_uci->cond, &g_uci->mtx);
		}
	      g_uci->signaled = false;
	      pthread_mutex_unlock (&g_uci->mtx);

	      TIMER_END ((g_sampling_records >= 0), &(parg->wi_get_list));
	    }
	}

      UNIT_TEST_STEP ("unload.e.drain");
      node = g_uci->cparea_lst_ref->get ();
      while (node)
	{
	  if (thr_ret == NO_ERROR)
	    {
	      thr_ret = unload_printer (node->lc_copy_area, desc_obj, obj_out);
	    }
	  g_uci->cparea_lst_ref->add_freelist (node);
	  UNIT_TEST_STEP ("unload.e.drain");
	  node = g_uci->cparea_lst_ref->get ();
	}

#if !defined (SERVER_MODE)
      er_context_p->deregister_thread_local ();
      delete er_context_p;
      er_context_p = NULL;
#endif

      desc_free (desc_obj);
    }

  UNIT_TEST_STEP ("unload.e.exit");
  if (thr_ret != NO_ERROR)
    {
      error_occurred = true;
      /* the fetchers may wait for room in the list, which this thread no longer empties */
      g_uci->cparea_lst_ref->wake_up_adders ();
    }

#if defined (SERVER_MODE)
  return NULL;			/* to unload_server_thread () */
#elif defined(WINDOWS)
  pthread_exit ((THREAD_RET_T) thr_ret);
#else
  pthread_exit ((THREAD_RET_T) & thr_ret);
#endif
}


#if defined (SERVER_MODE)
/*
 * A run's extractor or writer thread in the server is a server thread: it has its own thread entry (private heap,
 * error context) and reads records as the server does. It borrows the run of the session's thread, which joins it
 * before the class is done, and prints into its own text, which the session's thread shows after the join: the
 * tool's output is the session thread's.
 */
struct unld_server_thread
{
  unld_main_vars *main_vars;
  unld_file_vars *file_vars;
  unld_obj_vars *obj_vars;
  UNLD_THR_PARAM *extractor;	/* NULL: the writer */
  pthread_t tid;
  char *said;
  size_t said_size;
  bool fatal;			/* ended where the client process would have exited */
  void *wire;			/* of the session's thread: the writer writes into the files of a tool of another host */
  thread_id_t session_tid;	/* of the session's thread: a value is printed in the session's time zone (emulate_tid) */
};

static THREAD_RET_T THREAD_CALLING_CONVENTION unload_writer_thread (void *param);

static THREAD_RET_T THREAD_CALLING_CONVENTION
unload_server_thread (void *param)
{
  unld_server_thread *th = (unld_server_thread *) param;
  cubthread::entry * entry_p = cubthread::get_manager ()->claim_entry ();

  (void) pthread_setname_np (pthread_self (), th->extractor != NULL ? "unload_extract" : "unload_write");
  unld_Main = th->main_vars;
  unld_File = th->file_vars;
  unld_Obj = th->obj_vars;
  csql_tool_wire_set (th->wire);
  if (entry_p == NULL || !util_server_thread_console (&th->said, &th->said_size))
    {
      th->fatal = true;
      error_occurred = true;
    }
  if (entry_p != NULL)
    {
      entry_p->register_id ();
      entry_p->type = TT_SERVER;
      entry_p->tran_index = -1;
      entry_p->emulate_tid = th->session_tid;
      entry_p->m_status = cubthread::entry::status::TS_RUN;
      entry_p->shutdown = false;
      entry_p->get_error_context ().register_thread_local ();
    }

  if (!th->fatal)
    {
      /* *INDENT-OFF* */
      try
      {
	if (th->extractor != NULL)
	  {
	    (void) unload_extractor_thread (th->extractor);
	  }
	else
	  {
	    (void) unload_writer_thread (NULL);
	  }
      }
      catch (...)
      {
	th->fatal = true;
	error_occurred = true;
      }
      /* *INDENT-ON* */
    }

  (void) util_server_thread_console (NULL, NULL);
  csql_tool_wire_set (NULL);
  unld_Main = NULL;
  unld_File = NULL;
  unld_Obj = NULL;
  if (entry_p != NULL)
    {
      entry_p->tran_index = NULL_TRAN_INDEX;
      entry_p->emulate_tid = thread_id_t ();
      entry_p->m_status = cubthread::entry::status::TS_DEAD;
      entry_p->get_error_context ().deregister_thread_local ();
      entry_p->unregister_id ();
      cubthread::get_manager ()->retire_entry (*entry_p);
    }
  UNIT_TEST_STEP ("unload.t.end");
  return NULL;
}
#endif /* SERVER_MODE */

/*
 * unload_fetch_part () - fetch the rows of one part of the class g_uci names and hand them over
 *    return: NO_ERROR, or an error code
 *    fetch_type(in): the version fetched
 *    nparts(in), part(in): the server reads the heap sectors whose id modulo nparts is part
 *    read_ahead_sectors(in): the upper bound of the server's read-ahead distance
 *    wi_fetch(in/out): the time spent in the fetch requests
 *
 * Note: without extractor threads (g_multi_thread_mode false) the rows are printed here; otherwise the copy areas go
 *	 to the list the extractor threads read.  Several fetchers may run it at once, one part each.
 */
static int
unload_fetch_part (LC_FETCH_VERSION_TYPE fetch_type, int nparts, int part, int read_ahead_sectors,
		   S_WAITING_INFO * wi_fetch)
{
  int error = NO_ERROR;
  int nobjects = 0;
  int nfetched = -1;
  int prev_nfetched = 0;	/* nfetched at the copy area before, for --sampling-test */
  OID last_oid;
  LC_COPYAREA *fetch_area;	/* Area where objects are received */
  LOCK lock = IS_LOCK;		/* Lock to acquire for the above purpose */
  TEXT_OUTPUT *obj_out = NULL;
  DESC_OBJ *desc_obj = NULL;
  OID *class_oid = g_uci->class_oid;
  HFID *hfid = g_uci->hfid;

  OID_SET_NULL (&last_oid);

  if (!g_multi_thread_mode)
    {
      obj_out = &(g_thr_param[0].text_output);
      desc_obj = make_desc_obj (g_uci->class_ptr, g_pre_alloc_varchar_size);
    }

  while ((UNIT_TEST_STEP ("unload.s.fetch"), nobjects != nfetched) && (error_occurred == false))
    {
      UNIT_TEST_STEP ("unload.s.fetching");
      TIMER_BEGIN ((g_sampling_records >= 0), wi_fetch);
      /* a split of 1 for a single fetcher too: the split count tells the server that unloaddb fetches, and it then
       * reads the heap in file order (xlocator_fetch_all ()).
       * Let the server expand OOS stubs (keep_oos_locators = false): ordinary OOS values come back inline, the only
       * form printable here, and an Internal LOB stub as its locator text, which
       * fprint_internal_lob_ref_if_locator () turns into a sidecar reference. */
#if defined (SERVER_MODE)
      if (unload_Fetcher_entry != NULL)
	{
	  error = unload_fetch_all_on_fetcher (unload_Fetcher_entry, hfid, &lock, fetch_type, class_oid, &nobjects,
					       &nfetched, &last_oid, &fetch_area, g_request_pages, nparts, part,
					       read_ahead_sectors);
	  if (error == NO_ERROR && fetch_area != NULL && UNIT_TEST_CHOICE ("fetch.f.part_last", NULL, false))
	    {
	      /* a unit test ends the part with this area, as its model's part of PartAreas areas */
	      nfetched = nobjects;
	    }
	}
      else
#endif
	{
	  error = locator_fetch_all (hfid, &lock, fetch_type, class_oid, &nobjects, &nfetched, &last_oid, &fetch_area,
				     g_request_pages, nparts, part, read_ahead_sectors, false);
	}
      TIMER_END ((g_sampling_records >= 0), wi_fetch);
      if (error == NO_ERROR && UNIT_TEST_CHOICE ("unload.fetch_error", NULL, false))
	{
	  /* a unit test's fetch fails as an interrupted one does */
	  if (fetch_area != NULL)
	    {
	      locator_free_copy_area (fetch_area);
	    }
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	  error = ER_FAILED;
	}
      if (error == NO_ERROR)
	{
	  if (fetch_area != NULL)
	    {
	      if (!g_multi_thread_mode)
		{
		  error = unload_printer (fetch_area, desc_obj, obj_out);
		  locator_free_copy_area (fetch_area);
		  if (error != NO_ERROR)
		    {
		      break;
		    }
		}
#if defined (SERVER_MODE)
	      else if (UNIT_TEST_STEP ("unload.s.add"), nparts == 1
		       && UNIT_TEST_CHOICE ("unload.list_full", g_uci->cparea_lst_ref,
					    g_uci->cparea_lst_ref->is_full ()))
		{
		  /* the extractors are behind: rather than wait for room, the session's thread, the class's lone fetcher,
		   * prints the area itself (the fetchers of -t wait in add (): the session's output is not theirs) */
		  if (desc_obj == NULL)
		    {
		      obj_out = g_uci->session_out;
		      desc_obj = make_desc_obj (g_uci->class_ptr, g_pre_alloc_varchar_size);
		    }
		  error = (desc_obj == NULL) ? ER_FAILED : unload_printer (fetch_area, desc_obj, obj_out);
		  locator_free_copy_area (fetch_area);
		  gauge_show ();
		  if (error != NO_ERROR)
		    {
		      break;
		    }
		}
#endif
	      else
		{
		  error = g_uci->cparea_lst_ref->add (fetch_area, true);
		  if (error != NO_ERROR)
		    {
		      locator_free_copy_area (fetch_area);
		      if (error == ER_FAILED)
			{
			  /* another thread failed and reports its own error: the unload fails, stop fetching */
			  error = NO_ERROR;
			}
		      break;
		    }
		  fetch_area = NULL;
		  UNIT_TEST_STEP ("unload.s.signal");
		  pthread_mutex_lock (&g_uci->mtx);
		  g_uci->signaled = true;
		  pthread_cond_signal (&g_uci->cond);
		  pthread_mutex_unlock (&g_uci->mtx);
#if defined (SERVER_MODE)
		  if (nparts == 1)
		    {
		      /* the gauge is the session's output */
		      gauge_show ();
		    }
#endif
		}

	      if (g_sampling_records > 0)
		{
		  /* nfetched counts the rows of this part: the fetchers of the class stop on the sum of theirs */
		  int64_t delta = nfetched - prev_nfetched;

		  prev_nfetched = nfetched;
		  if (class_fetched_atomic.fetch_add (delta) + delta >= g_sampling_records)
		    {
		      break;
		    }
		}
	    }
	  else
	    {
	      /* No more objects */
	      break;
	    }
	}
      else
	{
	  /* some error was occurred */
	  if (!ignore_err_flag)
	    {
	      break;
	    }
	  error = NO_ERROR;
	  ++failed_objects_atomic;
	}
    }

  if (desc_obj)
    {
      desc_free (desc_obj);
    }

  if (error != NO_ERROR)
    {
      UNIT_TEST_STEP ("unload.s.sfail");
      error_occurred = true;
    }

  return error;
}

/*
 * unload_max_fetchers () - the most fetchers a class takes, for the connections made at the start
 *    return: 1 when the main client fetches every class
 *    nthreads(in): -t
 *    data_format(in): --data-format; a class falls back to text only, which takes fewer
 *    max_npages(in): the heap pages of the largest class to unload (an estimate), -1 if not known
 *
 * Note: unload_plan_class () gives a class no more fetchers than these, so they follow the same rules.
 */
static int
unload_max_fetchers (int nthreads, int data_format, int max_npages)
{
  int per_fetcher = (data_format == OBJECT_FORMAT_TEXT) ? UNLOAD_THREADS_PER_FETCHER_TEXT
    : UNLOAD_THREADS_PER_FETCHER_BINARY;
  int nfetchers = (nthreads + per_fetcher / 2) / per_fetcher;

  nfetchers = MIN (nfetchers, UNLOAD_MAX_FETCHERS);
  if (g_fetcher_count > 0)
    {
      /* --fetcher-count bounds them */
      nfetchers = MIN (nfetchers, g_fetcher_count);
    }
  /* a unit test's small classes take the fetchers of -t */
  if (max_npages >= 0 && !UNIT_TEST_CHOICE ("fetch.f.small", NULL, false))
    {
      /* no class takes more: a fetcher for each UNLOAD_MIN_SECTORS_PER_FETCHER sectors of the largest */
      int nsectors = (max_npages + DISK_SECTOR_NPAGES - 1) / DISK_SECTOR_NPAGES;

      nfetchers = MIN (nfetchers, nsectors / UNLOAD_MIN_SECTORS_PER_FETCHER);
    }
  /* one extractor at least */
  nfetchers = MIN (nfetchers, nthreads);

  return MAX (nfetchers, 1);
}

/*
 * unload_plan_class () - share the threads of -t out for a class
 *    nthreads(in): -t, or 0 for a class unloaded by the main thread alone
 *    data_format(in): the format of the class
 *    npages(in): the heap pages of the class (an estimate), -1 if not known
 *    nconverters(out): the extractor threads of the class, 0 with nthreads 0
 *    nfetchers(out): the fetchers of the class, 1 for the main client
 *
 * Note: a class of few sectors is not split among fetchers, and a class of few copy areas (--use-request-pages
 *	 pages each) does not get more extractors than copy areas.
 */
static void
unload_plan_class (int nthreads, int data_format, int npages, int *nconverters, int *nfetchers)
{
  int per_fetcher = (data_format == OBJECT_FORMAT_TEXT) ? UNLOAD_THREADS_PER_FETCHER_TEXT
    : UNLOAD_THREADS_PER_FETCHER_BINARY;
  int nf = 1, nc = nthreads;

  if (nthreads > 0 && unload_Nfetchers > 1)
    {
      nf = (nthreads + per_fetcher / 2) / per_fetcher;
      nf = MIN (nf, unload_Nfetchers);
      if (npages >= 0 && !UNIT_TEST_CHOICE ("fetch.f.small", NULL, false))
	{
	  int nsectors = (npages + DISK_SECTOR_NPAGES - 1) / DISK_SECTOR_NPAGES;

	  nf = MIN (nf, nsectors / UNLOAD_MIN_SECTORS_PER_FETCHER);
	}
      nf = MAX (nf, 1);
      nc = nthreads - (nf - 1);
    }

  if (nc > 1 && npages >= 0)
    {
      /* a fetcher can end with a copy area of its own */
      int ncopyareas = npages / MAX (g_request_pages, 1) + nf;

      nc = MIN (nc, ncopyareas);
    }

  if (nc > 1 && UNIT_TEST_CHOICE ("fetch.f.small", NULL, false))
    {
      /* and one extractor */
      nc = 1;
    }

  *nconverters = nc;
  *nfetchers = nf;
}

/*
 * unload_fetcher () - fetch all the rows of the class g_uci names with the main client
 */
static int
unload_fetcher (LC_FETCH_VERSION_TYPE fetch_type)
{
#if defined(WINDOWS)
  S_WAITING_INFO *wi_fetch = NULL;
#else
  S_WAITING_INFO *wi_fetch = &(g_uci->wi_fetch);
#endif

  return unload_fetch_part (fetch_type, 1, 0, g_read_ahead_sectors, wi_fetch);
}

#if defined (SERVER_MODE)
/*
 * The fetchers of -t: each is a server thread of the run with a transaction of its own, assigned with the client ids
 * of the session (as a load worker of loaddb is), and reads its own part of every class: fetcher i of N reads the
 * heap sectors whose id modulo N is i.  The threads live through the whole unload; the session's thread hands them
 * one class at a time.  All read one snapshot: the session's transaction exports its own, pinned for the whole unload,
 * and each fetcher's transaction takes it over before it fetches anything (xlogtb_import_mvcc_snapshot ()).  A fetch
 * takes a concurrency slot of the session's core as a request does, and stops on an interrupt of the session's
 * transaction (a cancel of the tool, killtran).
 */
static THREAD_RET_T THREAD_CALLING_CONVENTION
unload_fetcher_thread (void *param)
{
  UNLOAD_FETCHER_SLOT *slot = (UNLOAD_FETCHER_SLOT *) param;
  cubthread::entry * entry_p = cubthread::get_manager ()->claim_entry ();
  unsigned int job = 0;
  int error = NO_ERROR;
  int nactive, read_ahead_sectors;
  LC_FETCH_VERSION_TYPE fetch_type;
  int fetch_error, fetch_error_severity = ER_ERROR_SEVERITY;
  char *fetch_error_msg;
  bool tran_assigned = false;

  (void) pthread_setname_np (pthread_self (), "unload_fetch");
  UNIT_TEST_STEP ("fetch.f.assign");
  unld_Main = slot->main_vars;
  unld_File = slot->file_vars;
  unld_Obj = slot->obj_vars;
  if (entry_p == NULL)
    {
      error = ER_FAILED;
    }
  else
    {
      entry_p->register_id ();
      entry_p->type = TT_SERVER;
      entry_p->tran_index = NULL_TRAN_INDEX;
      entry_p->m_status = cubthread::entry::status::TS_RUN;
      entry_p->shutdown = false;
      entry_p->get_error_context ().register_thread_local ();
      unload_Fetcher_entry = entry_p;

      LOG_TDES *session_tdes = LOG_FIND_TDES (unload_Fetchers.snapshot_tran_index);
      BOOT_CLIENT_CREDENTIAL fetcher_credential;

      assert (session_tdes != NULL);
      fetcher_credential.set_ids (session_tdes->client);
      if (UNIT_TEST_CHOICE ("fetch.f.assign", slot, false)
	  || logtb_assign_tran_index (entry_p, NULL_TRANID, TRAN_ACTIVE, &fetcher_credential, NULL,
				      session_tdes->wait_msecs, session_tdes->isolation) == NULL_TRAN_INDEX)
	{
	  error = (er_errid () != NO_ERROR) ? er_errid () : ER_FAILED;
	}
      else
	{
	  tran_assigned = true;
	  /* before anything is fetched: a fetcher reads the snapshot of the session only */
	  UNIT_TEST_STEP ("fetch.f.import");
	  slot->import_error = UNIT_TEST_CHOICE ("fetch.f.import_fails", slot, false) ? ER_MVCC_CANT_GET_SNAPSHOT
	    : xlogtb_import_mvcc_snapshot (entry_p, unload_Fetchers.snapshot_tran_index, unload_Fetchers.snapshot_trid);
	}
    }

  UNIT_TEST_STEP ("fetch.f.started");
  pthread_mutex_lock (&unload_Fetchers.mtx);
  slot->error = error;
  if (slot->import_error != NO_ERROR)
    {
      error = slot->import_error;
    }
  unload_Fetchers.nstarted++;
  pthread_cond_broadcast (&unload_Fetchers.cond);
  /* each wait for a job is a lock section of its own: the predicate is read again under the lock */
  pthread_mutex_unlock (&unload_Fetchers.mtx);
  while (error == NO_ERROR)
    {
      UNIT_TEST_STEP ("fetch.f.wait");
      pthread_mutex_lock (&unload_Fetchers.mtx);
      while (!unload_Fetchers.quit && unload_Fetchers.job == job)
	{
	  pthread_cond_wait (&unload_Fetchers.cond, &unload_Fetchers.mtx);
	}
      if (unload_Fetchers.quit)
	{
	  pthread_mutex_unlock (&unload_Fetchers.mtx);
	  break;
	}
      job = unload_Fetchers.job;
      if (slot->idx >= unload_Fetchers.nactive)
	{
	  /* not one of the fetchers of this class */
	  pthread_mutex_unlock (&unload_Fetchers.mtx);
	  continue;
	}
      nactive = unload_Fetchers.nactive;
      read_ahead_sectors = unload_Fetchers.read_ahead_sectors;
      fetch_type = unload_Fetchers.fetch_type;
      pthread_mutex_unlock (&unload_Fetchers.mtx);

      fetch_error = NO_ERROR;
      fetch_error_msg = NULL;
      UNIT_TEST_STEP ("fetch.f.job");
      /* *INDENT-OFF* */
      try
      {
	fetch_error = unload_fetch_part (fetch_type, nactive, slot->idx, read_ahead_sectors, &slot->wi_fetch);
      }
      catch (...)
      {
	/* as an extractor thread's (unload_server_thread ()): the unload fails, the server goes on; a throw that set
	 * no error still comes back to the session's thread as one */
	error_occurred = true;
	fetch_error = ER_FAILED;
	if (er_errid () == NO_ERROR)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
	  }
      }
      /* *INDENT-ON* */
      if (fetch_error != NO_ERROR)
	{
	  /* the error is in the error context of this thread: keep it for the session's thread to report */
	  fetch_error = er_errid ();
	  if (fetch_error != NO_ERROR)
	    {
	      fetch_error_severity = er_get_severity ();
	      fetch_error_msg = strdup (er_msg ());
	    }
	}
      /* what an error left in the context is not the next class's */
      er_clear ();

      UNIT_TEST_STEP ("fetch.f.report");
      pthread_mutex_lock (&unload_Fetchers.mtx);
      if (fetch_error != NO_ERROR && unload_Fetchers.fetch_error == NO_ERROR)
	{
	  /* the first one only: the others mostly follow from the same cause, and each is in the error log */
	  unload_Fetchers.fetch_error = fetch_error;
	  unload_Fetchers.fetch_error_severity = fetch_error_severity;
	  unload_Fetchers.fetch_error_msg = fetch_error_msg;
	  fetch_error_msg = NULL;
	}
      if (--unload_Fetchers.nbusy == 0)
	{
	  pthread_cond_broadcast (&unload_Fetchers.cond);
	}
      pthread_mutex_unlock (&unload_Fetchers.mtx);
      if (fetch_error_msg != NULL)
	{
	  free_and_init (fetch_error_msg);
	}
    }

  UNIT_TEST_STEP ("fetch.f.exit");
  if (tran_assigned)
    {
      /* the fetcher only read: its end gives its locks and the snapshot it took over back */
      (void) xtran_server_commit (entry_p, false);
      logtb_free_tran_index (entry_p, entry_p->tran_index);
    }
  unload_Fetcher_entry = NULL;
  unld_Main = NULL;
  unld_File = NULL;
  unld_Obj = NULL;
  if (entry_p != NULL)
    {
      entry_p->tran_index = NULL_TRAN_INDEX;
      entry_p->m_status = cubthread::entry::status::TS_DEAD;
      entry_p->get_error_context ().deregister_thread_local ();
      entry_p->unregister_id ();
      cubthread::get_manager ()->retire_entry (*entry_p);
    }
  UNIT_TEST_STEP ("fetch.f.end");
  return NULL;
}

/*
 * unload_fetch_all_on_fetcher () - xlocator_fetch_all () on a fetcher thread of -t, as the request of a sub-client
 *				    was served: a concurrency slot of the session's core around it, and its part of
 *				    the class's sectors in the thread entry
 */
static int
unload_fetch_all_on_fetcher (cubthread::entry * thread_p, const HFID * hfid, LOCK * lock,
			     LC_FETCH_VERSION_TYPE fetch_version_type, OID * class_oid, int *nobjects, int *nfetched,
			     OID * last_oid, LC_COPYAREA ** fetch_area, int request_pages, int nparts, int part,
			     int read_ahead_sectors)
{
  bool continue_checking = true;
  void *slot_pool;
  int error;

  *fetch_area = NULL;
  /* the session's transaction is the one a cancel or killtran interrupts */
  if (logtb_is_interrupted_tran (thread_p, false, &continue_checking, unload_Fetchers.snapshot_tran_index))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
      return ER_INTERRUPTED;
    }

  /* the slot pool of the session's core: css_request_slot_enter () finds it from the connection */
  thread_p->conn_entry = unload_Fetchers.conn_entry;
  slot_pool = css_request_slot_enter (thread_p);
  thread_p->conn_entry = NULL;

  thread_p->_unload_cnt_parallel_process = nparts;
  thread_p->_unload_parallel_process_idx = part;
  error =
    xlocator_fetch_all (thread_p, hfid, lock, fetch_version_type, class_oid, nobjects, nfetched, last_oid, fetch_area,
			request_pages, true, read_ahead_sectors, false);
  thread_p->_unload_cnt_parallel_process = NO_UNLOAD_PARALLEL_PROCESSIING;
  thread_p->_unload_parallel_process_idx = NO_UNLOAD_PARALLEL_PROCESSIING;

  css_request_slot_leave (thread_p, slot_pool);
  return error;
}

/*
 * unload_fetchers_stop () - let the fetcher threads end their transactions and exit
 */
static void
unload_fetchers_stop (void)
{
  int i;

  if (unload_Fetchers.slots == NULL)
    {
      return;
    }

  UNIT_TEST_STEP ("fetch.p.stop");
  pthread_mutex_lock (&unload_Fetchers.mtx);
  unload_Fetchers.quit = true;
  pthread_cond_broadcast (&unload_Fetchers.cond);
  pthread_mutex_unlock (&unload_Fetchers.mtx);

  UNIT_TEST_STEP ("fetch.p.join");

  for (i = 0; i < unload_Fetchers.nfetchers; i++)
    {
      if (unload_Fetchers.slots[i].tid != INVALID_THREAD_ID)
	{
	  pthread_join (unload_Fetchers.slots[i].tid, NULL);
	}
    }

  pthread_cond_destroy (&unload_Fetchers.cond);
  pthread_mutex_destroy (&unload_Fetchers.mtx);
  if (unload_Fetchers.fetch_error_msg != NULL)
    {
      free_and_init (unload_Fetchers.fetch_error_msg);
    }
  free_and_init (unload_Fetchers.slots);
  unload_Fetchers.nfetchers = 0;
}

/*
 * unload_fetchers_start () - start the fetcher threads of -t and wait for their transactions
 *    return: the fetchers running; 0 when the rows are fetched by the session's thread (one fetcher); -1 on an error
 *    nfetchers(in): the most fetchers a class takes, see unload_max_fetchers ()
 *
 * Note: the snapshot of the session is exported first, so the session's thread reads it too when a fetcher cannot
 *	 start and the others are stopped. But when a fetcher cannot take the snapshot over, the unload fails rather
 *	 than read with one of its own.
 */
static int
unload_fetchers_start (int nfetchers)
{
  cubthread::entry * session_p = thread_get_thread_entry_info ();
  int i, error = NO_ERROR, import_error = NO_ERROR;

  unload_Fetchers = unload_fetcher_pool ();
  if (nfetchers <= 1)
    {
      return 0;
    }

  unload_Fetchers.slots = (UNLOAD_FETCHER_SLOT *) calloc (nfetchers, sizeof (UNLOAD_FETCHER_SLOT));
  if (unload_Fetchers.slots == NULL)
    {
      return 0;
    }
  pthread_mutex_init (&unload_Fetchers.mtx, NULL);
  pthread_cond_init (&unload_Fetchers.cond, NULL);
  unload_Fetchers.nfetchers = nfetchers;
  unload_Fetchers.conn_entry = session_p->conn_entry;

  UNIT_TEST_STEP ("fetch.p.export");
  error = UNIT_TEST_CHOICE ("fetch.f.export_fails", NULL, false) ? ER_FAILED
    : log_export_mvcc_snapshot (&unload_Fetchers.snapshot_tran_index, &unload_Fetchers.snapshot_trid);
  if (error != NO_ERROR)
    {
      fprintf (stderr, "\nThe snapshot of the unload could not be shared with its fetchers (error %d).\n", error);
      pthread_cond_destroy (&unload_Fetchers.cond);
      pthread_mutex_destroy (&unload_Fetchers.mtx);
      free_and_init (unload_Fetchers.slots);
      unload_Fetchers.nfetchers = 0;
      return -1;
    }

  for (i = 0; i < nfetchers; i++)
    {
      unload_Fetchers.slots[i].idx = i;
      unload_Fetchers.slots[i].tid = INVALID_THREAD_ID;
      unload_Fetchers.slots[i].main_vars = unld_Main;
      unload_Fetchers.slots[i].file_vars = unld_File;
      unload_Fetchers.slots[i].obj_vars = unld_Obj;
    }
  for (i = 0; i < nfetchers; i++)
    {
      UNIT_TEST_STEP ("fetch.p.create");
      if (!UNIT_TEST_CHOICE ("fetch.f.create", &unload_Fetchers.slots[i], true)
	  || pthread_create (&unload_Fetchers.slots[i].tid, NULL, unload_fetcher_thread,
			     &unload_Fetchers.slots[i]) != 0)
	{
	  unload_Fetchers.slots[i].tid = INVALID_THREAD_ID;
	  error = ER_FAILED;
	  break;
	}
    }

  UNIT_TEST_STEP ("fetch.p.startwait");
  pthread_mutex_lock (&unload_Fetchers.mtx);
  while (unload_Fetchers.nstarted < i)
    {
      pthread_cond_wait (&unload_Fetchers.cond, &unload_Fetchers.mtx);
    }
  for (i = 0; i < nfetchers && error == NO_ERROR; i++)
    {
      error = unload_Fetchers.slots[i].error;
    }
  for (i = 0; i < nfetchers && import_error == NO_ERROR; i++)
    {
      import_error = unload_Fetchers.slots[i].import_error;
    }
  pthread_mutex_unlock (&unload_Fetchers.mtx);
  UNIT_TEST_STEP ("fetch.p.started");

  if (import_error != NO_ERROR)
    {
      fprintf (stderr, "\nThe fetchers of the unload could not take over its snapshot (error %d).\n", import_error);
      unload_fetchers_stop ();
      return -1;
    }

  if (error != NO_ERROR)
    {
      fprintf (stderr, "\nThe fetchers of the unload could not start (error %d); one fetcher is used.\n", error);
      unload_fetchers_stop ();
      return 0;
    }
  return nfetchers;
}

/*
 * unload_fetchers_run () - let the fetcher threads read the class g_uci names, and wait until they are done
 *    fetch_type(in): the version fetched
 *    nfetchers(in): the fetchers of the class, 2 up to those running
 *
 * Note: the fetch time reported is that of the slowest fetcher; the count is that of all.  When fetchers fail, the
 *	 error of the first one is set in the error context of the main thread, for unloaddb to print as with one fetcher.
 */
static void
unload_fetchers_run (LC_FETCH_VERSION_TYPE fetch_type, int nfetchers)
{
  int i;
  int fetch_error, fetch_error_severity;
  char *fetch_error_msg;

  assert (nfetchers > 1 && nfetchers <= unload_Fetchers.nfetchers);

  UNIT_TEST_STEP ("fetch.p.run");
  pthread_mutex_lock (&unload_Fetchers.mtx);
  for (i = 0; i < unload_Fetchers.nfetchers; i++)
    {
      TIMER_CLEAR (&unload_Fetchers.slots[i].wi_fetch);
    }
  unload_Fetchers.fetch_type = fetch_type;
  unload_Fetchers.nactive = nfetchers;
  /* --read-ahead-sectors bounds the read-ahead of the class: its fetchers share it */
  unload_Fetchers.read_ahead_sectors =
    (g_read_ahead_sectors == 0) ? 0 : MAX (MIN (g_read_ahead_sectors, 2), g_read_ahead_sectors / nfetchers);
  unload_Fetchers.nbusy = nfetchers;
  unload_Fetchers.job++;
  pthread_cond_broadcast (&unload_Fetchers.cond);
  pthread_mutex_unlock (&unload_Fetchers.mtx);

  UNIT_TEST_STEP ("fetch.p.busywait");
  pthread_mutex_lock (&unload_Fetchers.mtx);
  while (unload_Fetchers.nbusy > 0)
    {
      pthread_cond_wait (&unload_Fetchers.cond, &unload_Fetchers.mtx);
    }
  fetch_error = unload_Fetchers.fetch_error;
  fetch_error_severity = unload_Fetchers.fetch_error_severity;
  fetch_error_msg = unload_Fetchers.fetch_error_msg;
  unload_Fetchers.fetch_error = NO_ERROR;
  unload_Fetchers.fetch_error_msg = NULL;
  pthread_mutex_unlock (&unload_Fetchers.mtx);
  UNIT_TEST_STEP ("fetch.p.ran");

  if (fetch_error != NO_ERROR)
    {
      /* into the error context of the main thread, which reports the error of the unload as with one fetcher; the
       * fetcher logged it already */
      er_set_without_log (fetch_error, fetch_error_severity, fetch_error_msg);
      if (fetch_error_msg != NULL)
	{
	  free_and_init (fetch_error_msg);
	}
    }

#if !defined(WINDOWS)
  for (i = 0; i < unload_Fetchers.nfetchers; i++)
    {
      const S_WAITING_INFO *wi = &unload_Fetchers.slots[i].wi_fetch;
      S_WAITING_INFO *sum = &g_uci->wi_fetch;

      if (wi->ts_wait_sum.tv_sec > sum->ts_wait_sum.tv_sec
	  || (wi->ts_wait_sum.tv_sec == sum->ts_wait_sum.tv_sec && wi->ts_wait_sum.tv_nsec > sum->ts_wait_sum.tv_nsec))
	{
	  sum->ts_wait_sum = wi->ts_wait_sum;
	}
      sum->cnt += wi->cnt;
    }
#endif
}
#endif /* SERVER_MODE */

/*
 * unload_writer_thread - write the rows the extractor threads queue to the object file
 *    param(in): not used
 */
static THREAD_RET_T THREAD_CALLING_CONVENTION
unload_writer_thread (void *param)
{
  int thr_ret = NO_ERROR;
  int ret;
#if !defined (SERVER_MODE)
  cuberr::context * er_context_p;

  /* er_set () of what the thread calls needs an error context of the thread, as in unload_extractor_thread (); a
   * server thread has its entry's (unload_server_thread ()) */
  er_context_p = new cuberr::context ();
  er_context_p->register_thread_local ();
#endif

  while (UNIT_TEST_STEP ("unload.w.loop"), writer_thread_proc_terminate == false)
    {
      ret = flushing_write_blk_queue ();
      if (ret < 0)
	{
	  thr_ret = ER_IO_WRITE;
	  break;
	}

      TIMER_BEGIN ((g_sampling_records >= 0), &wi_w_blk_getQ);
      UNIT_TEST_STEP ("unload.w.wait");
      wait_write_blk_queue (&writer_thread_proc_terminate);
      TIMER_END ((g_sampling_records >= 0), &wi_w_blk_getQ);
    }

  if (thr_ret == NO_ERROR)
    {
      ret = flushing_write_blk_queue ();
      if (ret < 0)
	{
	  thr_ret = ER_IO_WRITE;
	}
    }

  UNIT_TEST_STEP ("unload.w.exit");
  if (thr_ret != NO_ERROR)
    {
      error_occurred = true;
      /* the extractors may wait for room in the queue, which this thread no longer empties */
      wake_up_write_blk_queue ();
    }

#if !defined (SERVER_MODE)
  er_context_p->deregister_thread_local ();
  delete er_context_p;
  er_context_p = NULL;
#endif

#if defined (SERVER_MODE)
  return NULL;			/* to unload_server_thread () */
#elif defined(WINDOWS)
  pthread_exit ((THREAD_RET_T) thr_ret);
#else
  pthread_exit ((THREAD_RET_T) & thr_ret);
#endif
}

int
print_object_header_for_class (extract_context & ctxt, SM_CLASS * class_ptr, OID * class_oid, TEXT_OUTPUT * obj_out)
{
  char owner_name[DB_MAX_USER_LENGTH] = { '\0' };
  char class_name[DB_MAX_CLASS_LENGTH] = { '\0' };
  char output_owner[DB_MAX_USER_LENGTH + 4] = { '\0' };
  SM_ATTRIBUTE *attribute;
  int v, error = NO_ERROR;

  v = 0;
  for (attribute = class_ptr->shared; attribute != NULL; attribute = (SM_ATTRIBUTE *) attribute->header.next)
    {
      if (DB_VALUE_TYPE (&attribute->default_value.value) == DB_TYPE_NULL)
	{
	  continue;
	}
      if (v == 0)
	{
	  SPLIT_USER_SPECIFIED_NAME (sm_ch_name ((MOBJ) class_ptr), owner_name, class_name);

	  PRINT_OWNER_NAME (owner_name, (ctxt.is_dba_user || ctxt.is_dba_group_member), output_owner,
			    sizeof (output_owner));

	  CHECK_PRINT_ERROR (text_print
			     (obj_out, NULL, 0, "%cclass %s%s%s%s shared (%s%s%s", '%',
			      output_owner, PRINT_IDENTIFIER (class_name), PRINT_IDENTIFIER (attribute->header.name)));
	}
      else
	{
	  CHECK_PRINT_ERROR (text_print (obj_out, NULL, 0, ", %s%s%s", PRINT_IDENTIFIER (attribute->header.name)));
	}

      ++v;
    }
  if (v)
    {
      CHECK_PRINT_ERROR (text_print (obj_out, ")\n", 2, NULL));
    }

  v = 0;
  for (attribute = class_ptr->shared; attribute != NULL; attribute = (SM_ATTRIBUTE *) attribute->header.next)
    {
      if (DB_VALUE_TYPE (&attribute->default_value.value) == DB_TYPE_NULL)
	{
	  continue;
	}
      if (v)
	{
	  CHECK_PRINT_ERROR (text_print (obj_out, " ", 1, NULL));
	}
      error = process_value (&attribute->default_value.value, obj_out);
      if (error != NO_ERROR)
	{
	  if (!ignore_err_flag)
	    {
	      goto exit_on_error;
	    }
	  error = NO_ERROR;
	}

      ++v;
    }
  if (v)
    {
      CHECK_PRINT_ERROR (text_print (obj_out, "\n", 1, NULL));
    }

  v = 0;
  for (attribute = class_ptr->class_attributes; attribute != NULL; attribute = (SM_ATTRIBUTE *) attribute->header.next)
    {
      if (DB_VALUE_TYPE (&attribute->default_value.value) == DB_TYPE_NULL)
	{
	  continue;
	}
      if (v == 0)
	{
	  SPLIT_USER_SPECIFIED_NAME (sm_ch_name ((MOBJ) class_ptr), owner_name, class_name);

	  PRINT_OWNER_NAME (owner_name, (ctxt.is_dba_user || ctxt.is_dba_group_member), output_owner,
			    sizeof (output_owner));

	  CHECK_PRINT_ERROR (text_print
			     (obj_out, NULL, 0, "%cclass %s%s%s%s class (%s%s%s", '%',
			      output_owner, PRINT_IDENTIFIER (class_name), PRINT_IDENTIFIER (attribute->header.name)));
	}
      else
	{
	  CHECK_PRINT_ERROR (text_print (obj_out, NULL, 0, ", %s%s%s", PRINT_IDENTIFIER (attribute->header.name)));
	}
      ++v;
    }
  if (v)
    {
      CHECK_PRINT_ERROR (text_print (obj_out, ")\n", 2, NULL));
    }

  v = 0;
  for (attribute = class_ptr->class_attributes; attribute != NULL; attribute = (SM_ATTRIBUTE *) attribute->header.next)
    {
      if (DB_VALUE_TYPE (&attribute->default_value.value) == DB_TYPE_NULL)
	{
	  continue;
	}
      if (v)
	{
	  CHECK_PRINT_ERROR (text_print (obj_out, " ", 1, NULL));
	}
      if ((error = process_value (&attribute->default_value.value, obj_out)) != NO_ERROR)
	{
	  if (!ignore_err_flag)
	    {
	      goto exit_on_error;
	    }
	  error = NO_ERROR;
	}

      ++v;
    }

  SPLIT_USER_SPECIFIED_NAME (sm_ch_name ((MOBJ) class_ptr), owner_name, class_name);

  PRINT_OWNER_NAME (owner_name, (ctxt.is_dba_user || ctxt.is_dba_group_member), output_owner, sizeof (output_owner));

  CHECK_PRINT_ERROR (text_print (obj_out, NULL, 0, (v) ? "\n%cclass %s%s%s%s ("	/* new line */
				 : "%cclass %s%s%s%s (", '%', output_owner, PRINT_IDENTIFIER (class_name)));

  v = 0;
  attribute = class_ptr->ordered_attributes;
  while (attribute)
    {
      if (attribute->header.name_space == ID_ATTRIBUTE)
	{
	  CHECK_PRINT_ERROR (text_print (obj_out, NULL, 0, (v) ? " %s%s%s"	/* space */
					 : "%s%s%s", PRINT_IDENTIFIER (attribute->header.name)));
	  ++v;
	}
      attribute = (SM_ATTRIBUTE *) attribute->order_link;
    }
  CHECK_PRINT_ERROR (text_print (obj_out, ")\n", 2, NULL));

exit_on_error:
  return error;
}

/*
 * process_class - dump one class in loader format
 *    return: NO_ERROR, if successful, error number, if not successful.
 *    cl_no(in): class object index for class_table
 */
static int
process_class (extract_context & ctxt, int cl_no, int nthreads, int data_format)
{
  int error = NO_ERROR;
  DB_OBJECT *class_ = class_table->mops[cl_no];
  int i = 0;
  SM_CLASS *class_ptr;
  HFID *hfid;
  OID *class_oid;
  int requested_class = 0;
  int referenced_class = 0;
  void (*prev_handler) (int sig) = NULL;
  unsigned int prev_alarm = 0;
  int64_t class_objects = 0;
  int64_t total_objects = 0;
#if defined(WINDOWS)
  struct _timeb timebuffer;
  time_t start = 0;
#endif
  int total;
  bool enabled_alarm = false;
  LC_FETCH_VERSION_TYPE fetch_type = latest_image_flag ? LC_FETCH_CURRENT_VERSION : LC_FETCH_MVCC_VERSION;
  UNLD_CLASS_PARAM unld_cls_info;
  pthread_t writer_tid;
  int class_npages;
  void *retval = NULL;
  class copyarea_list c_cparea_lst_class;
#if defined (SERVER_MODE)
  std::vector < unld_server_thread > server_threads (nthreads + 1);
  bool fetcher_fatal = false;
#endif

  /*
   * Only process classes that were requested or classes that were
   * referenced via requested classes.
   */
  if (IS_CLASS_PROCESSED (cl_no))
    {
      return NO_ERROR;		/* do nothing successfully */
    }

  // reset variable
  g_data_format = OBJECT_FORMAT_TEXT;
  unload_Class_nfetchers = 1;

  if (IS_CLASS_REQUESTED (cl_no))
    {
      requested_class = 1;
    }
  else
    {
      data_format = OBJECT_FORMAT_TEXT;
    }

  if (IS_CLASS_REFERENCED (cl_no))
    {
      referenced_class = 1;
    }

  if (!requested_class && !referenced_class)
    {
      return NO_ERROR;		/* do nothing successfully */
    }

  class_objects_atomic = 0;
  class_fetched_atomic = 0;
  MARK_CLASS_PROCESSED (cl_no);

  /* Get the class data */
  ws_find (class_, (MOBJ *) (&class_ptr));
  if (class_ptr == NULL)
    {
      goto exit_on_error;
    }

  TIMER_CLEAR (&wi_w_blk_getQ);
  TIMER_CLEAR (&wi_write_file);
  TIMER_CLEAR (&wi_unload_class);
  TIMER_BEGIN ((g_sampling_records >= 0), &wi_unload_class);

  if (data_format != OBJECT_FORMAT_TEXT && !datafile_per_class && referenced_class)
    {
      /*
       * Another class refers to the objects of this one, so each of its rows is written with the
       * instance number the references name, see process_object (). A binary section has no place
       * for it.
       */
      fprintf (stderr, "warning: %s%s%s is referenced by an object type.\n",
	       PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)));
      fprintf (stderr, "So for class %s%s%s, '--data-format' option is ignored.\n",
	       PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)));
      fflush (stderr);
      data_format = OBJECT_FORMAT_TEXT;
    }

  if (nthreads > 0 || data_format != OBJECT_FORMAT_TEXT)
    {
      const char *optmsg1 = "'--thread-count' option is ignored.";
      const char *optmsg2 = "'--data-format' option is ignored.";
      const char *optmsg3 = "'--thread-count' and '--data-format' options are ignored.";
      const char *optmsg = NULL;
      bool done = false;

      if (nthreads > 0 && data_format != OBJECT_FORMAT_TEXT)
	{
	  optmsg = optmsg3;
	}
      else if (nthreads > 0)
	{
	  optmsg = optmsg1;
	}
      else
	{
	  optmsg = optmsg2;
	}

      for (i = 0; i < class_ptr->att_count; i++)
	{
	  DB_TYPE db_type_in;
	  DB_TYPE db_type = class_ptr->attributes[i].type->get_id ();
	  switch (db_type)
	    {
	    case DB_TYPE_OID:
	    case DB_TYPE_OBJECT:
	      fprintf (stderr, "warning: %s%s%s has %s type.\n", PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)),
		       db_get_type_name (db_type));
	      nthreads = 0;
	      data_format = OBJECT_FORMAT_TEXT;
	      done = true;
	      break;

	    case DB_TYPE_BLOB:
	    case DB_TYPE_CLOB:
	      /* Internal LOB unload materializes OOS data into the sidecar file.  Keep it single-threaded so
	       * standalone page-buffer access and client/server requests both run through the utility thread.
	       * A binary section has no form for an internal LOB value either. */
	      fprintf (stderr, "warning: %s%s%s has %s type.\n", PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)),
		       db_get_type_name (db_type));
	      nthreads = 0;
	      data_format = OBJECT_FORMAT_TEXT;
	      done = true;
	      break;

	    case DB_TYPE_SET:
	    case DB_TYPE_MULTISET:
	    case DB_TYPE_SEQUENCE:
	      if (check_include_object_domain (class_ptr->attributes[i].domain, &db_type_in))
		{
		  if (db_type_in == DB_TYPE_NULL)
		    {
		      fprintf (stderr, "warning: %s%s%s has %s type of no element type.\n",
			       PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)), db_get_type_name (db_type));
		    }
		  else
		    {
		      fprintf (stderr, "warning: %s%s%s has %s type with %s type.\n",
			       PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)), db_get_type_name (db_type),
			       db_get_type_name (db_type_in));
		    }
		  nthreads = 0;
		  data_format = OBJECT_FORMAT_TEXT;
		  done = true;
		}
	      break;

	    default:
	      break;
	    }

	  if (done)
	    {
	      fprintf (stderr, "So for class %s%s%s, %s\n", PRINT_IDENTIFIER (sm_ch_name ((MOBJ) class_ptr)), optmsg);
	      fflush (stderr);
	      break;
	    }
	}
    }

  /* Before outputting individual records, common information needs to be output.
   * Let's print this information to a file immediately.
   */
  g_multi_thread_mode = false;

  class_oid = ws_oid (class_);

  error = print_object_header_for_class (ctxt, class_ptr, class_oid, &(g_thr_param[0].text_output));
  if (error != NO_ERROR)
    {
      goto exit_on_error;
    }

  /* written now, as a class without a heap has nothing more */
  error = text_print_request_flush (&(g_thr_param[0].text_output), true);
  if (error != NO_ERROR)
    {
      goto exit_on_end;
    }

  /* Find the heap where the instances are stored */
  hfid = sm_ch_heap ((MOBJ) class_ptr);
  if (hfid->vfid.fileid == NULL_FILEID)
    {
      goto exit_on_end;
    }

  /* Flush all the instances */
  if (locator_flush_all_instances (class_, DONT_DECACHE) != NO_ERROR)
    {
      goto exit_on_end;
    }

  /* Now start fetching all the instances */
  approximate_class_objects = 0;
  class_npages = -1;
  if (get_estimated_objs (hfid, &approximate_class_objects, false, &class_npages) < 0)
    {
      class_npages = -1;
      if (!ignore_err_flag)
	goto exit_on_error;
    }

  /* the threads of -t for this class: nthreads becomes its extractor threads */
  UNIT_TEST_STEP ("fetch.p.plan");
  unload_plan_class (nthreads, data_format, class_npages, &nthreads, &unload_Class_nfetchers);
#if defined (SERVER_MODE)
  /* a unit test gives the class the fetchers of its model's plan: the session's thread alone, or one fetcher less */
  if (unload_Class_nfetchers > 1 && UNIT_TEST_CHOICE ("fetch.f.self", NULL, false))
    {
      unload_Class_nfetchers = 1;
    }
  else if (unload_Class_nfetchers > 2 && UNIT_TEST_CHOICE ("fetch.f.fewer", NULL, false))
    {
      unload_Class_nfetchers--;
    }
#endif

  if (verbose_flag)
    {
      gauge_class_name = (char *) sm_ch_name ((MOBJ) class_ptr);
#if defined (SERVER_MODE)
      gauge_shown_at = time (NULL);
#elif !defined (WINDOWS)
      prev_handler = os_set_signal_handler (SIGALRM, gauge_alarm_handler);
      prev_alarm = alarm (GAUGE_INTERVAL);
      enabled_alarm = true;
#endif
    }

  if (data_format != OBJECT_FORMAT_TEXT)
    {
      CHECK_PRINT_ERROR (text_print (&(g_thr_param[0].text_output), NULL, 0, "%cformat %d %d %d %d\n", '%',
				     data_format, BIN_FORMAT_VERSION, binary_format_bit_platform (),
				     binary_format_endian ()));
    }

  error_occurred = false;
  assert (g_multi_thread_mode == false);
  error = text_print_request_flush (&(g_thr_param[0].text_output), true);
  if (error != NO_ERROR)
    {
      goto exit_on_end;
    }

  extractor_thread_proc_terminate = false;
  writer_thread_proc_terminate = false;
  g_multi_thread_mode = (nthreads > 0) ? true : false;
  TIMER_CLEAR (&(g_thr_param[0].wi_get_list));
  TIMER_CLEAR (&(g_thr_param[0].wi_add_Q));

  TIMER_CLEAR (&(g_thr_param[0].wi_to_obj_str[0]));
  TIMER_CLEAR (&(g_thr_param[0].wi_to_obj_str[1]));

  unld_cls_info.hfid = hfid;
  unld_cls_info.class_oid = class_oid;
  unld_cls_info.class_ptr = class_ptr;
  unld_cls_info.class_ = class_;
  unld_cls_info.pctxt = &ctxt;
  unld_cls_info.referenced_class = referenced_class;
  unld_cls_info.signaled = false;
  unld_cls_info.broadcasted = false;
#if !defined(WINDOWS)
  memset (&(unld_cls_info.wi_fetch), 0x00, sizeof (S_WAITING_INFO));
#endif

  c_cparea_lst_class.set_max_list (max_fetched_copyarea_list);
  unld_cls_info.cparea_lst_ref = &c_cparea_lst_class;
  unld_cls_info.session_out = &(g_thr_param[nthreads].text_output);
  g_uci = &unld_cls_info;
  g_data_format = data_format;

  if (g_multi_thread_mode)
    {
      if (pthread_mutex_init (&unld_cls_info.mtx, NULL) != 0)
	{
	  error = ER_FAILED;
	  goto exit_on_end;
	}
      else if (pthread_cond_init (&unld_cls_info.cond, NULL) != 0)
	{
	  pthread_mutex_destroy (&unld_cls_info.mtx);
	  error = ER_FAILED;
	  goto exit_on_end;
	}

#if defined (SERVER_MODE)
      for (i = 0; i <= nthreads; i++)
	{
	  server_threads[i].tid = INVALID_THREAD_ID;	/* not created */
	}
      UNIT_TEST_STEP ("unload.s.create");
#endif
      for (i = 0; i < nthreads; i++)
	{
	  g_thr_param[i].thread_idx = i;
	  g_thr_param[i].tid = INVALID_THREAD_ID;
	  assert (g_thr_param[i].text_output.ref_thread_param_idx == i);

	  TIMER_CLEAR (&(g_thr_param[i].wi_get_list));
	  TIMER_CLEAR (&(g_thr_param[i].wi_add_Q));

	  TIMER_CLEAR (&(g_thr_param[i].wi_to_obj_str[0]));
	  TIMER_CLEAR (&(g_thr_param[i].wi_to_obj_str[1]));

#if defined (SERVER_MODE)
	  /* the last one is the writer's */
	  /* *INDENT-OFF* */
	  server_threads[i] = { unld_Main, unld_File, unld_Obj, g_thr_param + i, INVALID_THREAD_ID, NULL, 0, false,
				csql_tool_wire_of_thread (), thread_get_thread_entry_info ()->get_id () };
	  /* *INDENT-ON* */
	  if (!UNIT_TEST_CHOICE ("unload.create", &server_threads[i], true)
	      || pthread_create (&server_threads[i].tid, NULL, unload_server_thread, &server_threads[i]) != 0)
	    {
	      perror ("pthread_create()\n");
	      server_threads[i].tid = INVALID_THREAD_ID;
	      server_threads[i].fatal = true;
	      error_occurred = true;
	      break;
	    }
	  UNIT_TEST_STEP ("unload.s.created");
#else
	  if (pthread_create (&(g_thr_param[i].tid), NULL, unload_extractor_thread, (void *) (g_thr_param + i)) != 0)
	    {
	      perror ("pthread_create()\n");
	      _exit (1);
	    }
#endif
	}

#if defined (SERVER_MODE)
      /* *INDENT-OFF* */
      server_threads[nthreads] = { unld_Main, unld_File, unld_Obj, NULL, INVALID_THREAD_ID, NULL, 0, false,
				   csql_tool_wire_of_thread (), thread_get_thread_entry_info ()->get_id () };
      /* *INDENT-ON* */
      UNIT_TEST_STEP ("unload.s.wcreate");
      if (!UNIT_TEST_CHOICE ("unload.wcreate", &server_threads[nthreads], true)
	  || pthread_create (&server_threads[nthreads].tid, NULL, unload_server_thread, &server_threads[nthreads]) != 0)
	{
	  perror ("pthread_create()\n");
	  server_threads[nthreads].tid = INVALID_THREAD_ID;
	  server_threads[nthreads].fatal = true;
	  error_occurred = true;
	}
#else
      if (pthread_create (&writer_tid, NULL, unload_writer_thread, NULL) != 0)
	{
	  perror ("pthread_create()\n");
	  _exit (1);
	}
#endif
    }

  YIELD_THREAD ();
#if defined (SERVER_MODE)
  /* the threads borrow this frame: nothing leaves it before they are joined */
  /* *INDENT-OFF* */
  try
  {
    if (unload_Class_nfetchers > 1 && g_multi_thread_mode)
      {
	unload_fetchers_run (fetch_type, unload_Class_nfetchers);
      }
    else
      {
	unload_fetcher (fetch_type);
      }
  }
  catch (...)
  {
    error_occurred = true;
    fetcher_fatal = true;
  }
  /* *INDENT-ON* */
#else
  unload_fetcher (fetch_type);
#endif

  if (!g_multi_thread_mode)
    {
      assert (g_thr_param[0].text_output.ref_thread_param_idx == 0);
      error = text_print_request_flush (&(g_thr_param[0].text_output), true);
    }
  else
    {
      UNIT_TEST_STEP ("unload.s.term");
      extractor_thread_proc_terminate = true;

      UNIT_TEST_STEP ("unload.s.bcast");
      pthread_mutex_lock (&unld_cls_info.mtx);
      unld_cls_info.broadcasted = true;
      pthread_cond_broadcast (&unld_cls_info.cond);
      pthread_mutex_unlock (&unld_cls_info.mtx);
      YIELD_THREAD ();

      for (i = 0; i < nthreads; i++)
	{
	  int _err;

#if defined (SERVER_MODE)
	  if (server_threads[i].tid == INVALID_THREAD_ID)
	    {
	      continue;
	    }
	  g_thr_param[i].tid = server_threads[i].tid;
#endif
	  UNIT_TEST_STEP ("unload.s.join");
	  pthread_join (g_thr_param[i].tid, &retval);
	  UNIT_TEST_STEP ("unload.s.rest");
	  if ((_err = text_print_request_flush (&(g_thr_param[i].text_output), true)) != NO_ERROR)
	    {
	      error = _err;
	    }
	  UNIT_TEST_STEP ("unload.s.rested");
	}

#if defined (SERVER_MODE)
      /* what this thread printed itself and still holds */
      UNIT_TEST_STEP ("unload.s.srest");
      if (text_print_request_flush (unld_cls_info.session_out, true) != NO_ERROR)
	{
	  error = ER_FAILED;
	}
#endif

      UNIT_TEST_STEP ("unload.s.wterm");
      writer_thread_proc_terminate = true;
      wake_up_write_blk_queue ();
#if defined (SERVER_MODE)
      UNIT_TEST_STEP ("unload.s.wjoin");
      if (server_threads[nthreads].tid != INVALID_THREAD_ID)
	{
	  pthread_join (server_threads[nthreads].tid, &retval);
	}
      for (i = 0; i <= nthreads; i++)
	{
	  if (server_threads[i].said != NULL)
	    {
	      fwrite (server_threads[i].said, 1, server_threads[i].said_size, stderr);
	      free (server_threads[i].said);
	    }
	  fetcher_fatal = fetcher_fatal || server_threads[i].fatal;
	}
#else
      pthread_join (writer_tid, &retval);
#endif

      if (error_occurred)
	{
	  /* the writer stopped at the failure, and the extractors may have queued blocks after that */
	  discard_write_blk_queue ();
	}

      g_multi_thread_mode = false;

      UNIT_TEST_STEP ("unload.s.leave");
      pthread_cond_destroy (&unld_cls_info.cond);
      pthread_mutex_destroy (&unld_cls_info.mtx);
    }
#if defined (SERVER_MODE)
  /* a unit test takes the fatal end at a class's end, as a fetch that threw */
  if (fetcher_fatal || UNIT_TEST_CHOICE ("fetch.p.fatal", NULL, false))
    {
      UNLD_FATAL_EXIT ();
    }
#endif

  if (data_format != OBJECT_FORMAT_TEXT && error == NO_ERROR && !error_occurred)
    {
      /* end of records marker followed by the new line which closes the section, unless the section failed */
      const BIN_REC_SIZE_TYPE end_of_records = BIN_END_OF_RECORDS;
      char section_end[sizeof (end_of_records) + 1];

      memcpy (section_end, &end_of_records, sizeof (end_of_records));
      section_end[sizeof (end_of_records)] = '\n';

      if (write_object_file_bytes (section_end, (int) sizeof (section_end)) != NO_ERROR && error == NO_ERROR)
	{
	  error = ER_IO_WRITE;
	}
    }

  TIMER_END ((g_sampling_records >= 0), &wi_unload_class);

  if (error_occurred && error == NO_ERROR)
    {
      error = ER_FAILED;
    }

  class_objects = class_objects_atomic;
  total_approximate_class_objects += (class_objects - approximate_class_objects);

exit_on_end:
  class_objects = class_objects_atomic;
  total_objects = total_objects_atomic;
  if (total_objects >= total_approximate_class_objects)
    {
      total = 100;
    }
  else
    {
      total = (int) (100 * ((float) total_objects / (float) total_approximate_class_objects));
    }
  if (verbose_flag)
    {
#if !defined(WINDOWS) && !defined (SERVER_MODE)
      if (enabled_alarm)
	{
	  alarm (prev_alarm);
	  (void) os_set_signal_handler (SIGALRM, prev_handler);
	}
#endif

      fprintf (stdout, MSG_FORMAT "\n", sm_ch_name ((MOBJ) class_ptr), class_objects, 100, total);
      fflush (stdout);
    }

  if (unloadlog_file != NULL)
    {
      fprintf (unloadlog_file, MSG_FORMAT "\n", sm_ch_name ((MOBJ) class_ptr), class_objects, 100, total);
    }

  if (g_sampling_records >= 0)
    {
      print_monitoring_info (sm_ch_name ((MOBJ) class_ptr), nthreads);
    }
  return error;

exit_on_error:

  CHECK_EXIT_ERROR (error);
  return error;

}

/*
 * process_object - dump one object in loader format
 *    return: NO_ERROR, if successful, error number, if not successful.
 *    desc_obj(in): object data
 *    obj_oid(in): object oid
 *    referenced_class(in): is referenced ?
 */
static int
process_object (DESC_OBJ * desc_obj, OID * obj_oid, int referenced_class, TEXT_OUTPUT * obj_out)
{
  int error = NO_ERROR;
  SM_CLASS *class_ptr;
  SM_ATTRIBUTE *attribute;
  DB_VALUE *value;
  OID *class_oid;
  int data;
  int v = 0;
  TEXT_BUFFER_BLK *rec_ptr = NULL;
  char *binary_size_ptr = NULL;

  TIMER_BEGIN ((g_sampling_records >= 0), &(g_thr_param[obj_out->ref_thread_param_idx].wi_to_obj_str[1]));
  class_ptr = desc_obj->class_;
  class_oid = ws_oid (desc_obj->classop);
  if (!datafile_per_class && referenced_class)
    {
      assert (g_data_format == OBJECT_FORMAT_TEXT);
      /* need to hash OID */
      if (g_multi_thread_mode)
	{
	  pthread_mutex_lock (&g_update_hash_cs_lock);
	  update_hash (obj_oid, class_oid, &data);
	  pthread_mutex_unlock (&g_update_hash_cs_lock);
	}
      else
	{
	  update_hash (obj_oid, class_oid, &data);
	}

      if (debug_flag)
	{
	  CHECK_PRINT_ERROR (text_print
			     (obj_out, NULL, 0, "%d/*%d.%d.%d*/: ", data, obj_oid->volid, obj_oid->pageid,
			      obj_oid->slotid));
	}
      else
	{
	  CHECK_PRINT_ERROR (text_print (obj_out, NULL, 0, "%d: ", data));
	}
    }

  if (g_data_format != OBJECT_FORMAT_TEXT)
    {
      CHECK_PRINT_ERROR (binary_reserve_row_size (obj_out, &rec_ptr, &binary_size_ptr));
    }

  attribute = class_ptr->ordered_attributes;
  for (attribute = class_ptr->ordered_attributes; attribute; attribute = attribute->order_link)
    {
      if (attribute->header.name_space != ID_ATTRIBUTE)
	continue;

      if (g_data_format == OBJECT_FORMAT_TEXT)
	{
	  if (v)
	    CHECK_PRINT_ERROR (text_print (obj_out, " ", 1, NULL));
	}

      value = &desc_obj->values[attribute->storage_order];

      if ((error = process_value (value, obj_out)) != NO_ERROR)
	{
	  if (!ignore_err_flag)
	    goto exit_on_error;
	}

      ++v;
    }

  if (g_data_format == OBJECT_FORMAT_TEXT)
    {
      CHECK_PRINT_ERROR (text_print (obj_out, "\n", 1, NULL));
    }
  else
    {
      int64_t row_size = 0;

      if (binary_fill_row_size (obj_out, rec_ptr, binary_size_ptr, &row_size) != NO_ERROR
	  || UNIT_TEST_CHOICE ("unload.row_too_large", obj_out, false))
	{
	  fprintf (stderr, msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB,
					   UNLOADDB_MSG_BINARY_ROW_TOO_LARGE), sm_ch_name ((MOBJ) class_ptr),
		   (long long) row_size, (long long) binary_max_record_size ());
	  fflush (stderr);
	  error = ER_FAILED;
	  goto exit_on_error;
	}
    }
  TIMER_END ((g_sampling_records >= 0), &(g_thr_param[obj_out->ref_thread_param_idx].wi_to_obj_str[1]));

  /* the caller flushes obj_out, see unload_printer () */
  return NO_ERROR;

exit_on_error:
  CHECK_EXIT_ERROR (error);
  TIMER_END ((g_sampling_records >= 0), &(g_thr_param[obj_out->ref_thread_param_idx].wi_to_obj_str[1]));

  return error;
}

/*
 * process_set - dump a set in loader format
 *    return: NO_ERROR, if successful, error number, if not successful.
 *    set(in): set
 * Note:
 *    Should only get here for class and shared attributes that have
 *    default values.
 */
static int
process_set (DB_SET * set, TEXT_OUTPUT * obj_out)
{
  int error = NO_ERROR;
  SET_ITERATOR *it = NULL;
  DB_VALUE *element_value;
  int check_nelem = 0;

  if (g_data_format == OBJECT_FORMAT_TEXT)
    {
      CHECK_PRINT_ERROR (text_print (obj_out, "{", 1, NULL));

      it = set_iterate (set);
      while ((element_value = set_iterator_value (it)) != NULL)
	{
	  if ((error = process_value (element_value, obj_out)) != NO_ERROR)
	    {
	      if (!ignore_err_flag)
		goto exit_on_error;
	    }

	  check_nelem++;

	  if (set_iterator_next (it))
	    {
	      CHECK_PRINT_ERROR (text_print (obj_out, ", ", 2, NULL));

	      if (check_nelem >= 10)
		{		/* set New-Line for each 10th elements */
		  CHECK_PRINT_ERROR (text_print (obj_out, "\n", 1, NULL));
		  check_nelem -= 10;
		}
	    }
	}
      CHECK_PRINT_ERROR (text_print (obj_out, "}", 1, NULL));
    }
  else
    {
      /*
       * The number of elements leads them, and each element follows as a column of its own.
       * See binary_to_collection () in src/loaddb/load_db_value_converter.cpp for the reader.
       */
      check_nelem = set_size (set);

      CHECK_PRINT_ERROR (binary_print (obj_out, (u_char *) & check_nelem, sizeof (check_nelem), DB_TYPE_SET));
      for (it = set_iterate (set); (element_value = set_iterator_value (it)) != NULL; set_iterator_next (it))
	{
	  if ((error = process_value (element_value, obj_out)) != NO_ERROR)
	    {
	      if (!ignore_err_flag)
		goto exit_on_error;
	    }
	}
    }

exit_on_end:
  if (it != NULL)
    {
      set_iterator_free (it);
    }
  return error;

exit_on_error:

  CHECK_EXIT_ERROR (error);
  goto exit_on_end;
}


/*
 * process_value - dump one value in loader format
 *    return: NO_ERROR, if successful, error number, if not successful.
 *    value(in): the value to process
 */
static int
process_value (DB_VALUE * value, TEXT_OUTPUT * obj_out)
{
  int error = NO_ERROR;

  switch (DB_VALUE_TYPE (value))
    {
    case DB_TYPE_OID:
    case DB_TYPE_OBJECT:
      {
	OID *ref_oid;
	int ref_data;
	OID ref_class_oid;
	DB_OBJECT *classop;
	SM_CLASS *class_ptr;
	int *cls_no_ptr, cls_no;

	assert (g_data_format == OBJECT_FORMAT_TEXT);

	if (DB_VALUE_TYPE (value) == DB_TYPE_OID)
	  {
	    ref_oid = db_get_oid (value);
	  }
	else
	  {
	    ref_oid = WS_OID (db_get_object (value));
	  }

	if (required_class_only || (ref_oid == (OID *) 0) || (OID_EQ (ref_oid, &null_oid)) || datafile_per_class)
	  {
	    CHECK_PRINT_ERROR (text_print (obj_out, "NULL", 4, NULL));
	    break;
	  }

	OID_SET_NULL (&ref_class_oid);

	error = locator_does_exist (ref_oid, NULL_CHN, IS_LOCK, &ref_class_oid, NULL_CHN, false, false, NULL,
				    TM_TRAN_READ_FETCH_VERSION ());
	if (error == LC_EXIST)
	  {
	    classop = is_class (ref_oid, &ref_class_oid);
	    if (classop != NULL)
	      {
		ws_find (classop, (MOBJ *) (&class_ptr));
		if (class_ptr == NULL)
		  {
		    goto exit_on_error;
		  }
		CHECK_PRINT_ERROR (text_print (obj_out, NULL, 0, "@%s", sm_ch_name ((MOBJ) class_ptr)));
		break;
	      }

	    /*
	     * Lock referenced class with S_LOCK
	     */
	    error = NO_ERROR;	/* clear */
	    classop = is_class (&ref_class_oid, WS_OID (sm_Root_class_mop));
	    if (classop != NULL)
	      {
		if (locator_fetch_class (classop, DB_FETCH_QUERY_READ) == NULL)
		  {
		    error = LC_ERROR;
		  }
	      }
	    else
	      {
		error = LC_ERROR;
	      }
	  }
	else if (error != LC_DOESNOT_EXIST)
	  {
	    error = LC_ERROR;
	  }
	else
	  {
	    CHECK_PRINT_ERROR (text_print (obj_out, "NULL", 4, NULL));
	    break;
	  }

	if (error != NO_ERROR)
	  {
	    if (!ignore_err_flag)
	      {
		goto exit_on_error;
	      }
	    else
	      {
		(void) text_print (obj_out, "NULL", 4, NULL);
		break;
	      }
	  }

	/*
	 * Output a reference indication if all classes are being processed,
	 * or if a class_list is being used and references are being included,
	 * or if a class_list is being used and the referenced class is a
	 * requested class.  Otherwise, output "NULL".
	 */

	/* figure out what it means for this to be NULL, I think this happens only for the reserved system classes like
	 * db_user that are not dumped.  This is a problem because trigger objects for one, like to point directly at
	 * the user object.  There will probably be others in time. */
	error = fh_get (cl_table, &ref_class_oid, (FH_DATA *) (&cls_no_ptr));
	if (error != NO_ERROR || cls_no_ptr == NULL)
	  {
	    CHECK_PRINT_ERROR (text_print (obj_out, "NULL", 4, NULL));
	  }
	else
	  {
	    cls_no = *cls_no_ptr;
	    if (!UNLD_G (input_filename) || include_references || (IS_CLASS_REQUESTED (cls_no)))
	      {
		update_hash (ref_oid, &ref_class_oid, &ref_data);

		int *temp;
		error = fh_get (cl_table, &ref_class_oid, (FH_DATA *) (&temp));
		if (error != NO_ERROR || temp == NULL)
		  {
		    CHECK_PRINT_ERROR (text_print (obj_out, "NULL", 4, NULL));
		  }
		else if (debug_flag)
		  {
		    CHECK_PRINT_ERROR (text_print
				       (obj_out, NULL, 0, "@%d|%d/*%d.%d.%d*/", *temp, ref_data, ref_oid->volid,
					ref_oid->pageid, ref_oid->slotid));
		  }
		else
		  {
		    CHECK_PRINT_ERROR (text_print (obj_out, NULL, 0, "@%d|%d", *temp, ref_data));
		  }
	      }
	    else
	      {
		CHECK_PRINT_ERROR (text_print (obj_out, "NULL", 4, NULL));
	      }
	  }
	break;
      }

    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      CHECK_PRINT_ERROR (process_set (db_get_set (value), obj_out));
      break;

    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
      {
	DB_ELO *elo;
	DB_TYPE dt = db_value_type (value);
	char dts;

	if (dt == DB_TYPE_BFILE)
	  {
	    dts = 'B';
	  }
	else
	  {
	    dts = 'C';
	  }

	elo = db_get_elo (value);

	if (elo != NULL)
	  {
	    if (elo->type == ELO_FBO)
	      {
		if (g_data_format == OBJECT_FORMAT_TEXT)
		  {
		    CHECK_PRINT_ERROR (text_print
				       (obj_out, NULL, 0, "^E'%c%" PRId64 "|%s|%s'", dts, elo->size, elo->locator,
					elo->meta_data != NULL ? elo->meta_data : ""));
		  }
		else
		  {
		    /*
		     * The text between the quotes of ^E'...' only. The type of the column already says it
		     * is an external LOB reference, and the reader hands the text to to_db_elo_ext (), the
		     * converter of the quoted text of the text form.
		     */
		    char tmp[512];
		    char *ptr = tmp;
		    int len = snprintf (NULL, 0, "%c%" PRId64 "|%s|%s", dts, elo->size, elo->locator,
					elo->meta_data != NULL ? elo->meta_data : "");
		    if (len >= (int) sizeof (tmp))
		      {
			ptr = (char *) malloc (len + 1);
			if (ptr == NULL)
			  {
			    error = ER_OUT_OF_VIRTUAL_MEMORY;
			    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, (size_t) (len + 1));
			    goto exit_on_error;
			  }
		      }

		    /* the size has to include the terminating null, or the closing quote is cut off */
		    snprintf (ptr, len + 1, "%c%" PRId64 "|%s|%s", dts, elo->size, elo->locator,
			      elo->meta_data != NULL ? elo->meta_data : "");
		    error = binary_print (obj_out, (u_char *) ptr, len, dt);
		    if (ptr != tmp)
		      {
			free_and_init (ptr);
		      }
		    if (error != NO_ERROR)
		      {
			goto exit_on_error;
		      }
		  }

	      }
	    else
	      {
		/* should not happen */
		assert (0);
	      }
	  }
	else
	  {
	    if (g_data_format == OBJECT_FORMAT_TEXT)
	      {
		CHECK_PRINT_ERROR (text_print (obj_out, "NULL", 4, NULL));
	      }
	    else
	      {
		CHECK_PRINT_ERROR (binary_print (obj_out, NULL, 0, dt));
	      }
	  }
	break;
      }

    default:
      if (g_data_format == OBJECT_FORMAT_TEXT)
	{
	  CHECK_PRINT_ERROR (desc_value_special_fprint (obj_out, value));
	}
      else
	{
	  CHECK_PRINT_ERROR (desc_value_special_fprint_binary (obj_out, value));
	}
      break;
    }

  return error;

exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;
}


/*
 * update_hash - update obj_table hash
 *    return: void
 *    object_oid(in): the object oid used as hash key
 *    class_oid(in): the oid of the object's class
 *    data(out): the value to associate with the oid
 * Note:
 *    If the object oid exists, return the data.  Otherwise, get the value for
 *    the class oid, increment it and use it for the data.  Store the data
 *    with the object oid  and class oid.  The data for the class id is the
 *    next number to use for the class.  If the class oid doesn't exist,
 *    initialize the data to 1.
 */
static void
update_hash (OID * object_oid, OID * class_oid, int *data)
{
  int *d;
  int error;

  error = fh_get (obj_table, object_oid, (FH_DATA *) (&d));
  if (error != NO_ERROR || d == NULL)
    {
      error = fh_get (obj_table, class_oid, (FH_DATA *) (&d));
      if (error != NO_ERROR || d == NULL)
	{
	  *data = 1;
	}
      else
	{
	  *data = *d + 1;
	}
      if (fh_put (obj_table, class_oid, data) != NO_ERROR)
	{
	  perror ("SYSTEM ERROR related with hash-file\n==>unloaddb is NOT completed");
	  UNLD_FATAL_EXIT ();
	}
      if (fh_put (obj_table, object_oid, data) != NO_ERROR)
	{
	  perror ("SYSTEM ERROR related with hash-file\n==>unloaddb is NOT completed");
	  UNLD_FATAL_EXIT ();
	}
    }
  else
    {
      *data = *d;
    }
}


/*
 * is_class - determine whether the object is actually a class.
 *    return: MOP for the object
 *    obj_oid(in): the object oid
 *    class_oid(in): the class oid
 */
static DB_OBJECT *
is_class (OID * obj_oid, OID * class_oid)
{
  if (OID_EQ (class_oid, WS_OID (sm_Root_class_mop)))
    {
      return ws_mop (obj_oid, NULL);
    }
  return 0;
}


/*
 * is_req_class - determine whether the class was requested in the input file
 *    return: 1 if true, otherwise 0.
 *    class(in): the class object
 */
int
is_req_class (DB_OBJECT * class_)
{
  int n;

  for (n = 0; n < class_table->num; ++n)
    {
      if (req_class_table[n] == class_)
	return 1;
    }
  return 0;
}


/*
 * all_classes_processed - compares class_requested with class_processed.
 *    return: 1 if true, otherwise 0.
 */
static int
all_classes_processed (void)
{
  int n;

  for (n = 0; n < (class_table->num + 7) / 8; ++n)
    {
      if ((class_requested[n] | class_referenced[n]) != class_processed[n])
	return 0;
    }
  return 1;
}

/*
 * get_requested_classes - read the class names from input_filename
 *    return: 0 for success, non-zero otherwise
 *    input_filename(in): the name of the input_file
 *    class_list(out): the class table to store classes in
 */
int
get_requested_classes (const char *input_filename, DB_OBJECT * class_list[])
{
  FILE *input_file;
  char buffer[LINE_MAX];
  int i = 0;			/* index of class_list */
  int error = NO_ERROR;

  if (input_filename == NULL)
    {
      return NO_ERROR;
    }

  input_file = fopen (input_filename, "r");
  if (input_file == NULL)
    {
      perror (input_filename);
      return ER_GENERIC_ERROR;
    }

  while (fgets ((char *) buffer, LINE_MAX, input_file) != NULL)
    {
      DB_OBJECT *class_ = NULL;
      MOP *sub_partitions = NULL;
      int is_partition = 0;
      int j = 0;		/* index of sub_partitions */
      const char *dot = NULL;
      char downcase_class_name[DB_MAX_IDENTIFIER_LENGTH];
      int len = 0;

      trim (buffer);

      len = STATIC_CAST (int, strlen (buffer));
      if (len < 1)
	{
	  /* empty string */
	  continue;
	}

      dot = strchr (buffer, '.');
      if (dot)
	{
	  /* user specified name */

	  /* user name of user specified name */
	  len = STATIC_CAST (int, dot - buffer);
	  if (len >= DB_MAX_USER_LENGTH)
	    {
	      PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB,
						     UNLOADDB_MSG_EXCEED_MAX_USER_LEN), DB_MAX_USER_LENGTH - 1);
	      fclose (input_file);
	      return ER_GENERIC_ERROR;
	    }

	  /* class name of user specified name */
	  len = STATIC_CAST (int, strlen (dot + 1));
	}

      if (len >= DB_MAX_IDENTIFIER_LENGTH - DB_MAX_USER_LENGTH)
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB,
						 UNLOADDB_MSG_EXCEED_MAX_LEN),
				 DB_MAX_IDENTIFIER_LENGTH - DB_MAX_USER_LENGTH - 1);
	  fclose (input_file);
	  return ER_GENERIC_ERROR;
	}

      sm_user_specified_name (buffer, downcase_class_name, DB_MAX_IDENTIFIER_LENGTH);

      class_ = locator_find_class (downcase_class_name);
      if (class_ == NULL && er_errid () == ER_INTERRUPTED)
	{
	  /* the tool's Ctrl-C, not a class of that name that does not exist */
	  fclose (input_file);
	  return ER_INTERRUPTED;
	}
      if (class_ != NULL)
	{
	  class_list[i] = class_;
	  error = sm_partitioned_class_type (class_, &is_partition, NULL, &sub_partitions);
	  if (error != NO_ERROR)
	    {
	      fclose (input_file);
	      return error;
	    }
	  if (is_partition == 1 && sub_partitions != NULL)
	    {
	      for (j = 0; sub_partitions[j]; j++)
		{
		  i++;
		  class_list[i] = sub_partitions[j];
		}
	    }
	  if (sub_partitions != NULL)
	    {
	      free_and_init (sub_partitions);
	    }
	  i++;
	}
      else
	{
	  PRINT_AND_LOG_ERR_MSG (msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_UNLOADDB,
						 UNLOADDB_MSG_CLASS_NOT_FOUND), downcase_class_name);
	}
    }				/* while */

  fclose (input_file);

  return error;
}

static int
create_filename (const char *output_dirname, const char *output_prefix, const char *suffix, char *output_filename_p,
		 const size_t filename_size)
{
  if (output_dirname == NULL)
    {
      output_dirname = ".";
    }

  size_t total = strlen (output_dirname) + strlen (output_prefix) + strlen (suffix) + 8;

  if (total > filename_size)
    {
      return -1;
    }

  snprintf (output_filename_p, filename_size - 1, "%s/%s%s", output_dirname, output_prefix, suffix);

  return 0;
}

static void
close_object_file ()
{

  if (g_fd_handle != INVALID_FILE_NO)
    {
#if defined (SERVER_MODE)
      util_server_close (g_fd_handle);
#else
      close (g_fd_handle);
#endif
      g_fd_handle = INVALID_FILE_NO;
    }
}

static bool
open_object_file (extract_context & ctxt, const char *output_dirname, const char *class_name)
{
  char out_fname[PATH_MAX];
  char tmp_name[DB_MAX_IDENTIFIER_LENGTH * 2];
  char *name_ptr = (char *) class_name;

  out_fname[0] = '\0';
  if (class_name && *class_name)
    {
      snprintf (out_fname, PATH_MAX - 1, "%s/%s_%s%s", output_dirname, ctxt.output_prefix, name_ptr, OBJECT_SUFFIX);
    }
  else
    {
      snprintf (out_fname, PATH_MAX - 1, "%s/%s%s", output_dirname, ctxt.output_prefix, OBJECT_SUFFIX);
    }

  snprintf (g_fd_name, sizeof (g_fd_name), "%s", out_fname);
#if defined (SERVER_MODE)
  /* a path of the tool's command line */
  g_fd_handle = util_server_open (out_fname, O_WRONLY | O_CREAT | O_TRUNC, CREAT_OBJECT_FILE_PERM);
#else
  g_fd_handle = open (out_fname, O_WRONLY | O_CREAT | O_TRUNC, CREAT_OBJECT_FILE_PERM);
#endif
  if (g_fd_handle == INVALID_FILE_NO)
    {
      fprintf (stderr, "%s: %s.\n\n", ctxt.exec_name, strerror (errno));
      return false;
    }

  return true;
}

//#define USE_CFG_FILE_TUNNING_TEST
#if defined(USE_CFG_FILE_TUNNING_TEST)
void
read_unload_cfg (int thr_max, int *io_buffer_size, int *fetched_list_size, int *writer_q_size)
{
  FILE *fp;
  char buf[1024];
  char *pv;
  int buffer_size, list_weight, q_weight;

  fp = fopen ("unloaddb.cfg", "rt");
  if (!fp)
    {
      return;
    }

  // io_buffer_size
  // list_weight
  // queue_weight

  buffer_size = list_weight = q_weight = -1;

  while (!feof (fp))
    {
      buf[0] = 0x00;
      fgets (buf, sizeof (buf), fp);

      if (buf[0] == '#')
	{
	  continue;
	}

      trim (buf);

      pv = strrchr (buf, '=');
      if (pv == NULL)
	{
	  continue;
	}

      *pv = 0x00;
      pv++;

      if (strcasecmp (buf, "io_buffer_size") == 0)
	{
	  buffer_size = atoi (pv);
	}
      else if (strcasecmp (buf, "list_weight") == 0)
	{
	  list_weight = atoi (pv);
	}
      else if (strcasecmp (buf, "queue_weight") == 0)
	{
	  q_weight = atoi (pv);
	}
    }
  fclose (fp);

  if (buffer_size > 0)
    {
      *io_buffer_size = buffer_size;
    }
  if (list_weight > 0)
    {
      *fetched_list_size = (thr_max * list_weight) + 1;
    }
  if (q_weight > 0)
    {
      *writer_q_size = (thr_max * q_weight) + 1;
    }
}
#endif

static bool
init_thread_param (const char *output_dirname, int nthreads)
{
  int i;
  int thr_max = (nthreads > 0) ? nthreads : 1;

  /* one more than the threads: the fetching thread's, for the areas it prints itself */
  g_thr_param = (UNLD_THR_PARAM *) calloc (thr_max + 1, sizeof (UNLD_THR_PARAM));
  if (g_thr_param == NULL)
    {
      assert (false);
      fprintf (stderr, "Failed to allocate memory. (%ld bytes)\n\n", ((size_t) thr_max * sizeof (UNLD_THR_PARAM)));
      return false;
    }

  for (i = 0; i <= thr_max; i++)
    {
      g_thr_param[i].text_output.ref_thread_param_idx = i;
    }

  /* There may be content that needs to be output even before calling process_class().
   * Let's output this area to a file immediately.
   */
  g_multi_thread_mode = false;

  int _blksize = 4096;
  g_io_buffer_size = 1024 * 1024;	/* 1 Mbyte */
#if !defined (WINDOWS)
  struct stat stbuf;
#if defined (SERVER_MODE)
  char dir_path[PATH_MAX];

  output_dirname = util_server_path (output_dirname, dir_path);
  /* a directory of another host is not looked at here */
  if (!util_server_tool_files ())
#endif
    if (stat (output_dirname, &stbuf) != -1)
      {
	_blksize = stbuf.st_blksize;
      }
#endif /* WINDOWS */

  int writer_q_size = 0;

  writer_q_size = (thr_max * 4) + 1;
  max_fetched_copyarea_list = (thr_max * 2) + 1;

#if defined(USE_CFG_FILE_TUNNING_TEST)
  read_unload_cfg (thr_max, &g_io_buffer_size, &max_fetched_copyarea_list, &writer_q_size);
#endif
  /*
   * Determine the IO buffer size by specifying a multiple of the
   * natural block size for the device.
   * NEED FUTURE OPTIMIZATION
   */
  g_io_buffer_size -= (g_io_buffer_size % _blksize);
  if (writer_q_size < 17)
    {
      writer_q_size = 17;
    }

#if defined(USE_CFG_FILE_TUNNING_TEST)
  fprintf (stderr, "Notice: read unloaddb.cfg, io_buffer_size=%d fetch list=%d wq_size=%d\n",
	   g_io_buffer_size, max_fetched_copyarea_list, writer_q_size);
#endif

  return init_queue_n_list_for_object_file (writer_q_size, (writer_q_size * 2));
}

static void
quit_thread_param ()
{
  if (g_thr_param)
    {
      free_and_init (g_thr_param);
    }
}

static void
print_monitoring_info (const char *class_name, int nthreads)
{
#if !defined(WINDOWS)
  FILE *fp = stdout;

  assert (g_sampling_records >= 0);

  if (verbose_flag == false)
    {
      int64_t class_objects = class_objects_atomic;
      fprintf (fp, ALIGN_SPACE_FMT "Records: %ld\n", class_name, class_objects);
    }

  fprintf (fp, ALIGN_SPACE_FMT "Elapsed: %12.6f sec\n", "",
	   wi_unload_class.ts_wait_sum.tv_sec + ((double) wi_unload_class.ts_wait_sum.tv_nsec / NANO_PREC_VAL));
  fprintf (fp, ALIGN_SPACE_FMT "Fetch  : %12.6f sec, count= %" PRId64 "\n", "",
	   g_uci->wi_fetch.ts_wait_sum.tv_sec + ((double) g_uci->wi_fetch.ts_wait_sum.tv_nsec / NANO_PREC_VAL),
	   g_uci->wi_fetch.cnt);

  fprintf (fp, ALIGN_SPACE_FMT "Write  : %12.6f sec\n", "",
	   wi_write_file.ts_wait_sum.tv_sec + ((double) wi_write_file.ts_wait_sum.tv_nsec / NANO_PREC_VAL));
  fprintf (fp, ALIGN_SPACE_FMT "Threads: extractors= %d, fetchers= %d\n", "", MAX (nthreads, 0),
	   unload_Class_nfetchers);

  if (nthreads <= 0)
    {
      return;
    }

  fprintf (fp, ALIGN_SPACE_FMT "Add L  : %12.6f sec, count= %" PRId64 "\n", "",
	   g_uci->cparea_lst_ref->m_wi_add_list.ts_wait_sum.tv_sec +
	   ((double) g_uci->cparea_lst_ref->m_wi_add_list.ts_wait_sum.tv_nsec / NANO_PREC_VAL),
	   g_uci->cparea_lst_ref->m_wi_add_list.cnt);


  S_WAITING_INFO winfo;

  memset (&winfo, 0x00, sizeof (S_WAITING_INFO));
  for (int i = 0; i < nthreads; i++)
    {
#if 0
      fprintf (fp, ALIGN_SPACE_FMT "Get L  : %12.6f sec, count= %" PRId64 "\n", "",
	       g_thr_param[i].wi_get_list.ts_wait_sum.tv_sec +
	       ((double) g_thr_param[i].wi_get_list.ts_wait_sum.tv_nsec / NANO_PREC_VAL),
	       g_thr_param[i].wi_get_list.cnt);
#endif
      timespec_addup (&(winfo.ts_wait_sum), &(g_thr_param[i].wi_get_list.ts_wait_sum));
      winfo.cnt += g_thr_param[i].wi_get_list.cnt;
    }

  fprintf (fp, ALIGN_SPACE_FMT "Get L  : %12.6f sec, count= %" PRId64 "\n", "",
	   (winfo.ts_wait_sum.tv_sec + ((double) winfo.ts_wait_sum.tv_nsec / NANO_PREC_VAL)) / nthreads,
	   (int64_t) (winfo.cnt / nthreads));


  memset (&winfo, 0x00, sizeof (S_WAITING_INFO));
  for (int i = 0; i < nthreads; i++)
    {
      timespec_addup (&(winfo.ts_wait_sum), &(g_thr_param[i].wi_add_Q.ts_wait_sum));
      winfo.cnt += g_thr_param[i].wi_add_Q.cnt;
    }

  fprintf (fp, ALIGN_SPACE_FMT "Add Q  : %12.6f sec, count= %" PRId64 "\n", "",
	   (winfo.ts_wait_sum.tv_sec + ((double) winfo.ts_wait_sum.tv_nsec / NANO_PREC_VAL)) / nthreads,
	   (int64_t) (winfo.cnt / nthreads));

  fprintf (fp, ALIGN_SPACE_FMT "Get Q  : %12.6f sec, count= %" PRId64 "\n", "",
	   (wi_w_blk_getQ.ts_wait_sum.tv_sec + ((double) wi_w_blk_getQ.ts_wait_sum.tv_nsec / NANO_PREC_VAL)),
	   (int64_t) (wi_w_blk_getQ.cnt));

  memset (&winfo, 0x00, sizeof (S_WAITING_INFO));
  for (int i = 0; i < nthreads; i++)
    {
      timespec_addup (&(winfo.ts_wait_sum), &(g_thr_param[i].wi_to_obj_str[0].ts_wait_sum));
      winfo.cnt += g_thr_param[i].wi_to_obj_str[0].cnt;
    }
  fprintf (fp, ALIGN_SPACE_FMT "to obj : %12.6f sec\n", "",
	   (winfo.ts_wait_sum.tv_sec + ((double) winfo.ts_wait_sum.tv_nsec / NANO_PREC_VAL)) / nthreads);

  memset (&winfo, 0x00, sizeof (S_WAITING_INFO));
  for (int i = 0; i < nthreads; i++)
    {
      timespec_addup (&(winfo.ts_wait_sum), &(g_thr_param[i].wi_to_obj_str[1].ts_wait_sum));
      winfo.cnt += g_thr_param[i].wi_to_obj_str[1].cnt;
    }
  fprintf (fp, ALIGN_SPACE_FMT "to str : %12.6f sec\n", "",
	   (winfo.ts_wait_sum.tv_sec + ((double) winfo.ts_wait_sum.tv_nsec / NANO_PREC_VAL)) / nthreads);
#endif
}

#if defined (SERVER_MODE) && defined (CUBRID_UNIT_TEST_ENABLED)
/* the run of the calling session thread, while it unloads */
void
bridge_unload_run (void **obj_vars, void **file_vars)
{
  *obj_vars = unld_Obj;
  *file_vars = unld_File;
}

/* the state the run's threads share, read under the locks that guard it; the class's part only while its threads
 * run (the session thread is in process_class) */
void
bridge_unload_state (void *obj_vars, void *file_vars, bool * ext_term, bool * wr_term, bool * err, bool * signaled,
		     bool * broadcasted, int *used)
{
  unld_obj_vars *saved_obj = unld_Obj;
  unld_file_vars *saved_file = unld_File;

  /* the run's variables are the calling thread's while it reads them, as for a thread the run lends them to */
  unld_Obj = (unld_obj_vars *) obj_vars;
  unld_File = (unld_file_vars *) file_vars;
  *ext_term = extractor_thread_proc_terminate;
  *wr_term = writer_thread_proc_terminate;
  *err = error_occurred;
  pthread_mutex_lock (&g_uci->mtx);
  *signaled = g_uci->signaled;
  *broadcasted = g_uci->broadcasted;
  pthread_mutex_unlock (&g_uci->mtx);
  *used = g_uci->cparea_lst_ref->bridge_used ();
  unld_Obj = saved_obj;
  unld_File = saved_file;
}

/* the pool's state (while it has its slots), error_occurred, and the list of the class (read_list: while the session
 * thread is in process_class; the room is set first when set_room is positive), read under the locks that guard them */
void
bridge_unload_fetchers (void *obj_vars, void *file_vars, int set_room, bool read_list, int *job, int *nbusy,
			int *nactive, bool * quit, int *nstarted, int *fetch_error, bool * err, int *used)
{
  unld_obj_vars *saved_obj = unld_Obj;
  unld_file_vars *saved_file = unld_File;

  unld_Obj = (unld_obj_vars *) obj_vars;
  unld_File = (unld_file_vars *) file_vars;
  *job = *nbusy = *nactive = *nstarted = *fetch_error = *used = -1;
  *quit = false;
  if (unload_Fetchers.slots != NULL)
    {
      pthread_mutex_lock (&unload_Fetchers.mtx);
      *job = (int) unload_Fetchers.job;
      *nbusy = unload_Fetchers.nbusy;
      *nactive = unload_Fetchers.nactive;
      *quit = unload_Fetchers.quit;
      *nstarted = unload_Fetchers.nstarted;
      *fetch_error = unload_Fetchers.fetch_error;
      pthread_mutex_unlock (&unload_Fetchers.mtx);
    }
  *err = error_occurred;
  if (read_list && g_uci != NULL)
    {
      if (set_room > 0)
	{
	  g_uci->cparea_lst_ref->bridge_set_max (set_room);
	}
      *used = g_uci->cparea_lst_ref->bridge_used ();
    }
  unld_Obj = saved_obj;
  unld_File = saved_file;
}
#endif /* SERVER_MODE && CUBRID_UNIT_TEST_ENABLED */
