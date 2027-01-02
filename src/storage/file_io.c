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
 * file_io.c - input/output module (at server)
 */

#ident "$Id$"

#include "config.h"

#include <atomic>
#include <stdlib.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <fcntl.h>
#include <errno.h>
#include <time.h>
#include <limits.h>
#include <sys/stat.h>
#include <assert.h>
#include <signal.h>
#include <dirent.h>

#if defined(WINDOWS)
#include <io.h>
#include <share.h>
#else /* WINDOWS */
#include <unistd.h>
#include <sys/param.h>
#include <sys/types.h>
#include <sys/uio.h>
#include <sys/vfs.h>
#if defined (SERVER_MODE)
#include <syslog.h>
#endif
#endif /* WINDOWS */

#ifdef _AIX
#include <sys/statfs.h>
#endif /* _AIX */

#if defined(SOLARIS)
#include <sys/statvfs.h>
#include <netdb.h>
#endif /* SOLARIS */

#if defined(HPUX)
#include <sys/scsi.h>
#include <aio.h>
#endif /* HPUX */

#include "porting.h"

#include "connection_globals.h"
#include "file_io.h"
#include "storage_common.h"
#include "memory_alloc.h"
#include "error_manager.h"
#include "system_parameter.h"
#include "util_func.h"
#include "perf_monitor.h"
#include "environment_variable.h"
#include "connection_error.h"
#include "log_common_impl.h"
#include "log_volids.hpp"
#include "fault_injection.h"
#include "es_posix.h"

#if defined(WINDOWS)
#include "wintcp.h"
#else /* WINDOWS */
#include "tcp.h"
#endif /* WINDOWS */

#if !defined (CS_MODE)
#include "boot_sr.h"
#include "double_write_buffer.hpp"
#include "page_buffer.h"
#include "log_manager.h"
#endif /* !defined (CS_MODE) */

#include "tsc_timer.h"

#if defined (SERVER_MODE) || defined (SA_MODE)
#include "thread_manager.hpp"	// for thread_get_thread_entry_info and thread_sleep
#endif // SERVER_MODE
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

/************************************************************************/
/* TODO: why is this in client module?                                  */
/************************************************************************/

/* Suppress GCC -Wformat-truncation warnings for PATH_MAX-based snprintf usage */
#if defined (__GNUC__)
#define DISABLE_FMT_TRUNC_WARNING \
  _Pragma("GCC diagnostic push") \
  _Pragma("GCC diagnostic ignored \"-Wformat-truncation\"")

#define ENABLE_FMT_TRUNC_WARNING \
  _Pragma("GCC diagnostic pop")
#else
#define DISABLE_FMT_TRUNC_WARNING
#define ENABLE_FMT_TRUNC_WARNING
#endif

#ifdef L_cuserid
#define FILEIO_USER_NAME_SIZE L_cuserid
#else /* L_cuserid */
#define FILEIO_USER_NAME_SIZE 9
#endif /* L_cuserid */

#if defined(WINDOWS)
#define GETPID()  GetCurrentProcessId()
#else /* WINDOWS */
#define GETPID()  getpid()
#endif /* WINDOWS */

#define FILEIO_MAX_WAIT_DBTXT              300

/* how long and how often to wait for a killed process that still holds a volume lock */
#define FILEIO_MAX_WAIT_EXITING_HOLDER_MSECS 60000
#define FILEIO_EXITING_HOLDER_POLL_MSECS     100

/* how long to read again a lockby file that its holder has emptied and not written yet */
#define FILEIO_MAX_WAIT_UNREADABLE_LOCKBY_MSECS 3000

#define FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE(rtn) \
  do { \
    if (fileio_Vol_info_header.volinfo == NULL \
        && fileio_initialize_volume_info_cache () < 0) \
      return (rtn); \
  } while (0)

#define FILEIO_END_OF_FILE                (1)

/* Minimum flush rate 40MB/s */
#define FILEIO_MIN_FLUSH_PAGES_PER_SEC    (41943040 / IO_PAGESIZE)
/* TODO: Growth/drop flush rate values can be tweaked. They have been set to
 * meet the needs of stressful workload. They have been set to drop slowly and
 * grow back quickly.
 * Please consider that token consumption depend on two factors:
 * 1. System IO capabilities.
 * 2. Flush thinking time.
 * If flush thinking time prevents it from consuming tokens, we might reduce
 * the numbers of token for next iterations unwillingly. A fast drop rate and
 * slow growth rate can make it impossible to recover from a "missed"
 * iteration (e.g. flush has been blocked on AIN list mutex).
 */
/* Rate of growing flush rate when tokens are consumed. */
#define FILEIO_PAGE_FLUSH_GROW_RATE            0.5
/* Rate of reducing flush rate when tokens are not consumed. */
#define FILEIO_PAGE_FLUSH_DROP_RATE	       0.1

#if defined(WINDOWS)
#define fileio_lock_file_write(fd, offset, whence, len) \
  fileio_lock_region(fd, F_TLOCK, offset, len)
#define fileio_lock_file_writew(fd, offset, whence, len) \
  fileio_lock_region(fd, F_LOCK, offset, len)
#define fileio_lock_file_read(fd, offset, whence, len) \
  fileio_lock_region(fd, F_TLOCK, offset, len)
#define fileio_lock_file_readw(fd, offset, whence, len) \
  fileio_lock_region(fd, F_LOCK, offset, len)
#define fileio_unlock_file(fd, offset, whence, len) \
  fileio_lock_region(fd, F_ULOCK, offset, len)
#else /* WINDOWS */
#define fileio_lock_file_read(fd, offset, whence, len) \
  fileio_lock_region(fd, F_SETLK, F_RDLCK, offset, whence, len)
#define fileio_lock_file_readw(fd, offset, whence, len) \
  fileio_lock_region(fd, F_SETLKW, F_RDLCK, offset, whence, len)
#define fileio_lock_file_write(fd, offset, whence, len) \
  fileio_lock_region(fd, F_SETLK, F_WRLCK, offset, whence, len)
#define fileio_lock_file_writew(fd, offset, whence, len) \
  fileio_lock_region(fd, F_SETLKW, F_WRLCK, offset, whence, len)
#define fileio_unlock_file(fd, offset, whence, len) \
  fileio_lock_region(fd, F_SETLK, F_UNLCK, offset, whence, len)
#endif /* WINDOWS */

#define FILEIO_VOLINFO_INCREMENT        32

/* number of bytes that fileio_initialize_pages writes directly to a volume between two synchronizations */
#define FILEIO_DIRECT_SYNC_SIZE         (16 * 1024 * 1024)

#if !defined(SERVER_MODE)
#define pthread_mutex_init(a, b)
#define pthread_mutex_destroy(a)
#define pthread_mutex_lock(a)	0
#define pthread_mutex_unlock(a)
#endif

typedef struct fileio_sys_volinfo FILEIO_SYSTEM_VOLUME_INFO;
typedef struct fileio_sys_volinfo_header FILEIO_SYSTEM_VOLUME_HEADER;
typedef struct fileio_volinfo FILEIO_VOLUME_INFO;
typedef struct fileio_volinfo_header FILEIO_VOLUME_HEADER;

/* Volume information structure for system volumes(volid < NULL_VOLID) */
struct fileio_sys_volinfo
{
  VOLID volid;
  int vdes;
  FILEIO_LOCKF_TYPE lockf_type;
  char vlabel[PATH_MAX];
#if defined(SERVER_MODE) && defined(WINDOWS)
  pthread_mutex_t sysvol_mutex;
#endif				/* SERVER_MODE && WINDOWS */
  FILEIO_SYSTEM_VOLUME_INFO *next;
};

/* System volume informations are linked as a list */
struct fileio_sys_volinfo_header
{
#if defined(SERVER_MODE)
  pthread_mutex_t mutex;
#endif				/* SERVER_MODE */
  int num_vols;
  FILEIO_SYSTEM_VOLUME_INFO anchor;
};

/* Volume information structure for perm/temp volumes */
struct fileio_volinfo
{
  VOLID volid;
  int vdes;
  FILEIO_LOCKF_TYPE lockf_type;
#if defined(SERVER_MODE) && defined(WINDOWS)
  pthread_mutex_t vol_mutex;	/* for fileio_read()/fileio_write() */
#endif				/* SERVER_MODE && WINDOWS */
  int temp_written_pages;	/* temporary pages written since the last writeback request */
  int temp_writeback_requested;	/* 1 while a writeback request waits for fileio_writeback_requested_volumes () */
  char vlabel[PATH_MAX];
};

typedef union fileio_apply_function_arg
{
  int vol_id;
  int vdes;
  const char *vol_label;
} APPLY_ARG;

/* Perm/temp volume informations are stored on array.
 * Direct access by volid is possible */
struct fileio_volinfo_header
{
#if defined(SERVER_MODE)
  pthread_mutex_t mutex;
#endif				/* SERVER_MODE */
  int max_perm_vols;		/* # of max. io_volinfo entries for perm. vol */
  int next_perm_volid;		/* # of used io_volinfo entries for perm. vol */
  int max_temp_vols;		/* # of max. io_volinfo entries for temp. vol */
  int next_temp_volid;		/* # of used io_volinfo entries for temp. vol */
  /* if volid of volume is equal to this value, */
  /* it is temp. volume */
  int num_volinfo_array;	/* # of io_volinfo entry chunks */
  FILEIO_VOLUME_INFO **volinfo;	/* array of pointer for io_volinfo chunks */
};

typedef bool (*VOLINFO_APPLY_FN) (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg);
typedef bool (*SYS_VOLINFO_APPLY_FN) (THREAD_ENTRY * thread_p, FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p,
				      APPLY_ARG * arg);

static FILEIO_SYSTEM_VOLUME_HEADER fileio_Sys_vol_info_header = {
#if defined(SERVER_MODE)
  PTHREAD_MUTEX_INITIALIZER,
#endif /* SERVER_MODE */
  0,
  {
   NULL_VOLID, NULL_VOLDES, FILEIO_NOT_LOCKF, "",
#if defined(SERVER_MODE) && defined(WINDOWS)
   PTHREAD_MUTEX_INITIALIZER,
#endif /* SERVER_MODE && WINDOWS */
   NULL}
};

/* Used when the system gives no memory, or the server ends because it can not open an archive of the log. One for the
 * archive that stays open to read, one for the archive that is made. Protected by the mutex of the header above. */
static FILEIO_SYSTEM_VOLUME_INFO fileio_Sys_vol_info_reserve[2];
static bool fileio_Is_sys_vol_info_reserve_used[2] = { false, false };

static FILEIO_VOLUME_HEADER fileio_Vol_info_header = {
#if defined(SERVER_MODE)
  PTHREAD_MUTEX_INITIALIZER,
#endif /* SERVER_MODE */
  0, 0, 0, LOG_MAX_DBVOLID, 0, NULL
};

/* Flush Control */
#if !defined(HAVE_ATOMIC_BUILTINS)
static pthread_mutex_t fileio_Flushed_page_counter_mutex = PTHREAD_MUTEX_INITIALIZER;
#endif
static int fileio_Flushed_page_count = 0;

static TOKEN_BUCKET fc_Token_bucket_s;
static TOKEN_BUCKET *fc_Token_bucket = NULL;
static FLUSH_STATS fc_Stats;

#if defined(SERVER_MODE) && defined(WINDOWS)
static pthread_mutex_t *fileio_get_volume_mutex (THREAD_ENTRY * thread_p, int vdes);
#endif
static int fileio_initialize_volume_info_cache (void);
static void fileio_make_volume_lock_name (char *vol_lockname, const char *vol_fullname);
static int fileio_max_permanent_volumes (int index, int num_permanent_volums);
static int fileio_min_temporary_volumes (int index, int num_temp_volums, int num_volinfo_array);
static FILEIO_SYSTEM_VOLUME_INFO *fileio_traverse_system_volume (THREAD_ENTRY * thread_p,
								 SYS_VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg);
static FILEIO_VOLUME_INFO *fileio_traverse_permanent_volume (THREAD_ENTRY * thread_p, VOLINFO_APPLY_FN apply_function,
							     APPLY_ARG * arg);
static FILEIO_VOLUME_INFO *fileio_reverse_traverse_permanent_volume (THREAD_ENTRY * thread_p,
								     VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg);
static FILEIO_VOLUME_INFO *fileio_traverse_temporary_volume (THREAD_ENTRY * thread_p, VOLINFO_APPLY_FN apply_function,
							     APPLY_ARG * arg);
static FILEIO_VOLUME_INFO *fileio_reverse_traverse_temporary_volume (THREAD_ENTRY * thread_p,
								     VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg);

static bool fileio_dismount_volume (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * ignore_arg);
static bool fileio_dismount_temporary_volume (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p,
					      APPLY_ARG * ignore_arg);
static bool fileio_dismount_volume_internal (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, bool sync);
#if !defined (CS_MODE)
static bool fileio_is_temporary_volume_descriptor (THREAD_ENTRY * thread_p, int vol_fd);
#endif /* !CS_MODE */
static bool fileio_is_volume_descriptor_equal (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p,
					       APPLY_ARG * arg);
static bool fileio_is_volume_id_gt (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg);
static bool fileio_is_volume_id_lt (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg);
static FILEIO_SYSTEM_VOLUME_INFO *fileio_find_system_volume (THREAD_ENTRY * thread_p,
							     SYS_VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg);
static bool fileio_is_system_volume_descriptor_equal (THREAD_ENTRY * thread_p,
						      FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p, APPLY_ARG * arg);
static bool fileio_is_system_volume_id_equal (THREAD_ENTRY * thread_p, FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p,
					      APPLY_ARG * arg);
static bool fileio_is_system_volume_label_equal (THREAD_ENTRY * thread_p, FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p,
						 APPLY_ARG * arg);
static bool fileio_synchronize_sys_volume (THREAD_ENTRY * thread_p, FILEIO_SYSTEM_VOLUME_INFO * vol_sys_info_p,
					   APPLY_ARG * arg);
static bool fileio_synchronize_volume (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg);
static FILEIO_SYSTEM_VOLUME_INFO *fileio_alloc_system_volume_info (void);
static void fileio_free_system_volume_info (FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p);
static int fileio_cache (VOLID volid, const char *vlabel, int vdes, FILEIO_LOCKF_TYPE lockf_type);
static void fileio_decache (THREAD_ENTRY * thread_p, int vdes);
static VOLID fileio_get_volume_id (int vdes);
static bool fileio_is_volume_label_equal (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg);
static int fileio_expand_permanent_volume_info (FILEIO_VOLUME_HEADER * header, int volid);
static int fileio_expand_temporary_volume_info (FILEIO_VOLUME_HEADER * header, int volid);
static bool fileio_is_terminated_process (int pid);
#if defined(LINUX)
static bool fileio_is_sigkill_in_mask (const char *mask);
#endif /* LINUX */
#if !defined(WINDOWS)
static bool fileio_is_exiting_process (int pid);
#endif /* !WINDOWS */

static ssize_t fileio_os_read (THREAD_ENTRY * thread_p, int vol_fd, void *io_page_p, size_t count, off_t offset);
static ssize_t fileio_os_write (THREAD_ENTRY * thread_p, int vol_fd, void *io_page_p, size_t count, off_t offset);
#if !defined (WINDOWS)
static ssize_t pwrite_with_injected_fault (THREAD_ENTRY * thread_p, int fd, const void *buf, size_t count,
					   off_t offset);
#endif

#if !defined(WINDOWS)
static FILEIO_LOCKF_TYPE fileio_lock (const char *db_fullname, const char *vlabel, int vdes, bool dowait);
static void fileio_unlock (const char *vlabel, int vdes, FILEIO_LOCKF_TYPE lockf_type);
static FILEIO_LOCKF_TYPE fileio_get_lockf_type (int vdes);
#endif /* !WINDOWS */

static int fileio_get_primitive_way_max (const char *path, long int *filename_max, long int *pathname_max);

#if !defined(WINDOWS)
static int fileio_get_lock (int fd, const char *vlabel);
static int fileio_release_lock (int fd);
static int fileio_lock_region (int fd, int cmd, int type, off_t offset, int whence, off_t len);
#endif /* !WINDOWS */

static void fileio_compensate_flush (THREAD_ENTRY * thread_p, int fd, int npage);
static int fileio_increase_flushed_page_count (int npages);
static int fileio_flush_control_get_token (THREAD_ENTRY * thread_p, int ntoken);
static int fileio_flush_control_get_desired_rate (TOKEN_BUCKET * tb);
static int fileio_synchronize_bg_archive_volume (THREAD_ENTRY * thread_p);

static int
fileio_increase_flushed_page_count (int npages)
{
  int flushed_page_count;

#if defined(HAVE_ATOMIC_BUILTINS)
  flushed_page_count = ATOMIC_INC_32 (&fileio_Flushed_page_count, npages);
#else
  (void) pthread_mutex_lock (&fileio_Flushed_page_counter_mutex);
  fileio_Flushed_page_count += npages;
  flushed_page_count = fileio_Flushed_page_count;
  pthread_mutex_unlock (&fileio_Flushed_page_counter_mutex);
#endif /* HAVE_ATOMIC_BUILTINS */

  return flushed_page_count;
}

static void
fileio_compensate_flush (THREAD_ENTRY * thread_p, int fd, int npage)
{
#if !defined(SERVER_MODE)
  return;
#else
  int rv;
  bool need_sync;
  int flushed_page_count;

  assert (npage > 0);

  if (npage <= 0)
    {
      return;
    }

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  rv = fileio_flush_control_get_token (thread_p, npage);
  if (rv != NO_ERROR)
    {
      return;
    }

  need_sync = false;

  flushed_page_count = fileio_increase_flushed_page_count (npage);
  if (flushed_page_count > prm_get_integer_value (PRM_ID_PB_SYNC_ON_NFLUSH))
    {
      need_sync = true;
      fileio_Flushed_page_count = 0;
    }

  if (need_sync)
    {
      fileio_synchronize_all (thread_p);
    }
#endif /* SERVER_MODE */
}

/*
 * fileio_find_volume_info_by_id () - Find the cached information of a mounted permanent or temporary volume
 *   return: volume information or NULL
 *   vol_id(in): volume identifier
 *
 * Note: Same lookup as fileio_get_volume_descriptor (); system volumes (log, DWB, backup) are not in this cache.
 */
static FILEIO_VOLUME_INFO *
fileio_find_volume_info_by_id (VOLID vol_id)
{
  int i, j;

  if (vol_id <= NULL_VOLID || fileio_Vol_info_header.volinfo == NULL)
    {
      return NULL;
    }

  if (vol_id < fileio_Vol_info_header.next_temp_volid)
    {
      if (vol_id >= fileio_Vol_info_header.max_perm_vols)
	{
	  return NULL;
	}
      i = vol_id / FILEIO_VOLINFO_INCREMENT;
      j = vol_id % FILEIO_VOLINFO_INCREMENT;
    }
  else
    {
      if ((LOG_MAX_DBVOLID - vol_id) >= fileio_Vol_info_header.max_temp_vols)
	{
	  return NULL;
	}
      i = fileio_Vol_info_header.num_volinfo_array - 1 - (LOG_MAX_DBVOLID - vol_id) / FILEIO_VOLINFO_INCREMENT;
      j = FILEIO_VOLINFO_INCREMENT - 1 - (LOG_MAX_DBVOLID - vol_id) % FILEIO_VOLINFO_INCREMENT;
    }

  if (fileio_Vol_info_header.volinfo[i] == NULL)
    {
      return NULL;
    }

  return &fileio_Vol_info_header.volinfo[i][j];
}

/*
 * fileio_start_writeback () - Ask the OS to start writing back the dirty pages of a volume, without waiting
 *   return: void
 *   vol_fd(in): volume descriptor
 */
static void
fileio_start_writeback (int vol_fd)
{
#if defined (__linux__)
  /* offset 0 and nbytes 0 cover the whole file; SYNC_FILE_RANGE_WRITE only starts writeback of the dirty pages, but
   * it can block while the device request queue is full */
  if (sync_file_range (vol_fd, 0, 0, SYNC_FILE_RANGE_WRITE) != 0)
    {
      er_log_debug (ARG_FILE_LINE, "fileio_start_writeback: sync_file_range failed on fd %d, errno %d\n", vol_fd,
		    errno);
    }
#endif /* __linux__ */
}

/*
 * fileio_writeback_temp_pages () - Count temporary pages written to a volume and, once temp_writeback_size worth of
 *                                  them were written, ask the OS to start writing back the volume
 *   return: true if the request was left to fileio_writeback_requested_volumes (); the caller must wake the thread that
 *           calls it
 *   vol_id(in): volume the temporary pages were just written to
 *   npages(in): number of pages just written
 *   defer(in): true to only mark the volume, so the caller does not wait on the device
 *
 * Note: Nothing synchronizes temporary pages: DWB does not take them, fileio_synchronize_all walks the permanent
 *       volumes only, and fileio_synchronize_volume skips a permanent volume with temporary purpose. The OS then
 *       keeps the pages as dirty page cache until its own writeback starts, so a large sort or index build can leave
 *       hundreds of MB that cannot be reclaimed until written. Once temp_writeback_size
 *       worth of temporary pages are written to a volume, start writeback of that volume without waiting for it to
 *       complete (the same call PostgreSQL makes for its *_flush_after parameters, which it does not apply to temporary
 *       files). This is only a hint: no durability is required for temporary pages, so a failure is ignored and a later
 *       write or read reports any real I/O error.
 */
bool
fileio_writeback_temp_pages (THREAD_ENTRY * thread_p, VOLID vol_id, int npages, bool defer)
{
#if defined (__linux__)
  int threshold = prm_get_integer_value (PRM_ID_TEMP_WRITEBACK_SIZE);
  FILEIO_VOLUME_INFO *vol_info_p;
  int count;

  if (threshold <= 0)
    {
      return false;
    }

  vol_info_p = fileio_find_volume_info_by_id (vol_id);
  if (vol_info_p == NULL || vol_info_p->vdes == NULL_VOLDES)
    {
      return false;
    }

  count = ATOMIC_INC_32 (&vol_info_p->temp_written_pages, npages);
  if (count < threshold)
    {
      return false;
    }

  /* only the thread that resets the counter makes the request; if another writer added pages in between, the CAS
   * fails and a later writer that sees the counter over the threshold resets it instead */
  if (!ATOMIC_CAS_32 (&vol_info_p->temp_written_pages, count, 0))
    {
      return false;
    }

  if (defer)
    {
      /* a request that is still waiting covers this one too */
      return ATOMIC_TAS_32 (&vol_info_p->temp_writeback_requested, 1) == 0;
    }

  fileio_start_writeback (vol_info_p->vdes);
#endif /* __linux__ */
  return false;
}

/*
 * fileio_writeback_requested_volume () - Start writeback of a volume if fileio_writeback_temp_pages () requested it
 *   return: false (to visit every volume)
 *   arg(in/out): arg->vdes counts the volumes requested
 */
static bool
fileio_writeback_requested_volume (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg)
{
  int vol_fd;

  /* every access to the flag is atomic: writers set it with ATOMIC_TAS_32 concurrently, so a plain read here would be a
   * data race */
  if (ATOMIC_TAS_32 (&vol_info_p->temp_writeback_requested, 0) == 0)
    {
      return false;
    }

  /* the volume may be dismounted meanwhile; a closed or reused descriptor only makes the hint useless */
  vol_fd = vol_info_p->vdes;
  if (vol_fd != NULL_VOLDES)
    {
      fileio_start_writeback (vol_fd);
    }
  arg->vdes++;

  return false;
}

/*
 * fileio_writeback_requested_volumes () - Start writeback of every volume that fileio_writeback_temp_pages () marked
 *   return: number of volumes requested
 *
 * Note: A volume marked while this runs is not followed by a wakeup that the caller can see (a daemon that is not
 *       sleeping ignores wakeups, and a marked volume does not wake it again), so the caller repeats until it
 *       returns 0.
 */
int
fileio_writeback_requested_volumes (THREAD_ENTRY * thread_p)
{
  APPLY_ARG arg = { 0 };

  if (prm_get_integer_value (PRM_ID_TEMP_WRITEBACK_SIZE) <= 0 || fileio_Vol_info_header.volinfo == NULL)
    {
      /* nothing is marked while the parameter is off; a mark left from before it was turned off waits until it is on */
      return 0;
    }

  /* the union member vdes is used as the counter of requested volumes */
  arg.vdes = 0;

  /* temporary volumes, and permanent volumes with temporary purpose */
  (void) fileio_traverse_temporary_volume (thread_p, fileio_writeback_requested_volume, &arg);
  (void) fileio_traverse_permanent_volume (thread_p, fileio_writeback_requested_volume, &arg);

  return arg.vdes;
}

/*
 * fileio_flush_control_initialize():
 *
 *   returns:
 *
 * Note:
 */
int
fileio_flush_control_initialize (void)
{
#if !defined(SERVER_MODE)
  return NO_ERROR;
#else
  TOKEN_BUCKET *tb;
  int rv = NO_ERROR;

  assert (fc_Token_bucket == NULL);
  tb = &fc_Token_bucket_s;

  rv = pthread_mutex_init (&tb->token_mutex, NULL);
  if (rv != NO_ERROR)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_PTHREAD_MUTEX_INIT, 0);
      return ER_CSS_PTHREAD_MUTEX_INIT;
    }
  tb->tokens = 0;
  tb->token_consumed = 0;

  rv = pthread_cond_init (&tb->waiter_cond, NULL);
  if (rv != 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_PTHREAD_COND_INIT, 0);
      return ER_CSS_PTHREAD_COND_INIT;
    }

  fc_Stats.num_tokens = 0;
  fc_Stats.num_log_pages = 0;
  fc_Stats.num_pages = 0;

  fc_Token_bucket = tb;
  return rv;
#endif
}

/*
 * fileio_flush_control_finalize():
 *
 *   returns:
 *
 * Note:
 */
void
fileio_flush_control_finalize (void)
{
#if !defined(SERVER_MODE)
  return;
#else
  TOKEN_BUCKET *tb;

  assert (fc_Token_bucket != NULL);
  if (fc_Token_bucket == NULL)
    {
      return;
    }

  tb = fc_Token_bucket;
  fc_Token_bucket = NULL;

  (void) pthread_mutex_destroy (&tb->token_mutex);
  (void) pthread_cond_destroy (&tb->waiter_cond);
#endif
}

/*
 * fileio_flush_control_get_token():
 *
 *   returns:
 *
 * Note:
 */
static int
fileio_flush_control_get_token (THREAD_ENTRY * thread_p, int ntoken)
{
#if !defined(SERVER_MODE)
  return NO_ERROR;
#else
  TOKEN_BUCKET *tb = fc_Token_bucket;
  int rv = NO_ERROR;
  int retry_count = 0;
  int nreq;
  bool log_cs_own = false;

  PERF_UTIME_TRACKER time_tracker = PERF_UTIME_TRACKER_INITIALIZER;

  if (tb == NULL)
    {
      return NO_ERROR;
    }

  assert (ntoken > 0);

  if (LOG_CS_OWN (thread_p))
    {
      log_cs_own = true;
    }

  nreq = ntoken;
  while (nreq > 0 && retry_count < 10)
    {
      /* try to get a token from share tokens */
      rv = pthread_mutex_lock (&tb->token_mutex);
      assert (rv == NO_ERROR);

      if (log_cs_own == true)
	{
	  fc_Stats.num_log_pages += nreq;
	}
      else
	{
	  fc_Stats.num_pages += nreq;
	}

      if (tb->tokens >= nreq)
	{
	  tb->tokens -= nreq;
	  tb->token_consumed += nreq;
	  pthread_mutex_unlock (&tb->token_mutex);
	  return NO_ERROR;
	}
      else if (tb->tokens > 0)
	{
	  nreq -= tb->tokens;
	  tb->token_consumed += tb->tokens;
	  tb->tokens = 0;
	}

      assert (nreq > 0);

      if (log_cs_own == true)
	{
	  pthread_mutex_unlock (&tb->token_mutex);
	  return NO_ERROR;
	}

      PERF_UTIME_TRACKER_START (thread_p, &time_tracker);

      /* Wait for signal */
      rv = pthread_cond_wait (&tb->waiter_cond, &tb->token_mutex);

      pthread_mutex_unlock (&tb->token_mutex);
      retry_count++;

      PERF_UTIME_TRACKER_BULK_TIME (thread_p, &time_tracker, PSTAT_PB_COMPENSATE_FLUSH, nreq);
    }

  /* I am very very unlucky (unlikely to happen) */
  er_log_debug (ARG_FILE_LINE, "Failed to get token within %d trial (req=%d, remained=%d)", retry_count, ntoken, nreq);
  return NO_ERROR;
#endif
}

/*
 * fileio_flush_control_add_tokens():
 *
 *   returns:
 *
 * Note:
 */
int
fileio_flush_control_add_tokens (THREAD_ENTRY * thread_p, INT64 diff_usec, int *token_gen, int *token_consumed)
{
#if !defined(SERVER_MODE)
  return NO_ERROR;
#else
  TOKEN_BUCKET *tb = fc_Token_bucket;
  int gen_tokens;
  int rv = NO_ERROR;

  assert (token_gen != NULL);

  if (tb == NULL)
    {
      return NO_ERROR;
    }

  /* add remaining tokens to shared tokens */
  rv = pthread_mutex_lock (&tb->token_mutex);

  *token_consumed = tb->token_consumed;
  tb->token_consumed = 0;

  perfmon_add_stat (thread_p, PSTAT_FC_NUM_PAGES, fc_Stats.num_pages);
  perfmon_add_stat (thread_p, PSTAT_FC_NUM_LOG_PAGES, fc_Stats.num_log_pages);
  perfmon_add_stat (thread_p, PSTAT_FC_TOKENS, fc_Stats.num_tokens);


  if (prm_get_bool_value (PRM_ID_ADAPTIVE_FLUSH_CONTROL) == true)
    {
      /* Get desired rate from evaluating changes in last iteration. */
      gen_tokens = fileio_flush_control_get_desired_rate (tb);
      /* Check new rate is not below minimum required. */
      gen_tokens = (int) MAX (gen_tokens, (double) FILEIO_MIN_FLUSH_PAGES_PER_SEC * (double) diff_usec / 1000000.0);
    }
  else
    {
      /* Always set maximum rate. */
      gen_tokens = (int) (prm_get_integer_value (PRM_ID_MAX_FLUSH_PAGES_PER_SECOND) * (double) diff_usec / 1000000.0);
    }

  *token_gen = gen_tokens;

  /* initialization statistics */
  fc_Stats.num_pages = 0;
  fc_Stats.num_log_pages = 0;
  fc_Stats.num_tokens = gen_tokens;

  tb->tokens = gen_tokens;

  /* signal to waiters */
  pthread_cond_broadcast (&tb->waiter_cond);
  pthread_mutex_unlock (&tb->token_mutex);
  return rv;

#endif
}

/*
 * fileio_flush_control_get_desired_rate () -
 *
 */
static int
fileio_flush_control_get_desired_rate (TOKEN_BUCKET * tb)
{
#if !defined (SERVER_MODE)
  return 0;
#else
  int dirty_rate = pgbuf_flush_control_from_dirty_ratio ();
  int adjust_rate = fc_Stats.num_tokens;	/* Start with previous rate. */

  if (tb->tokens > 0)
    {
      if (dirty_rate > 0)
	{
	  /* This is difficult situation. We did not consume all tokens but dirty rate goes up. Let's keep the number
	   * of tokens until dirty rate is no longer an issue. */
	}
      else
	{
	  /* Do not drop the tokens too fast. If for any reason flush has been completely stopped, tokens drop to
	   * minimum directly. */
	  adjust_rate -= (int) (tb->tokens * FILEIO_PAGE_FLUSH_DROP_RATE);
	}
    }
  else
    {
      /* We need to increase the rate. */
      adjust_rate += MAX (dirty_rate, (int) (fc_Stats.num_tokens * FILEIO_PAGE_FLUSH_GROW_RATE));
    }
  return adjust_rate;
#endif
}

/*
 * fileio_initialize_volume_info_cache () - Allocate/initialize
 *                                          volinfo_header.volinfo array
 *   return: 0 if success, or -1
 *
 * Note: This function is usually first called by
 *       fileio_find_volume_descriptor_with_label()(normal startup,
 *       backup/restore etc.) or fileio_mount()(database creation time)
 */
static int
fileio_initialize_volume_info_cache (void)
{
  int i, n;
  int rv;

  rv = pthread_mutex_lock (&fileio_Vol_info_header.mutex);

  if (fileio_Vol_info_header.volinfo == NULL)
    {
      n = (VOLID_MAX - 1) / FILEIO_VOLINFO_INCREMENT + 1;
      fileio_Vol_info_header.volinfo = (FILEIO_VOLUME_INFO **) malloc (sizeof (FILEIO_VOLUME_INFO *) * n);
      if (fileio_Vol_info_header.volinfo == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (FILEIO_VOLUME_INFO *) * n);
	  pthread_mutex_unlock (&fileio_Vol_info_header.mutex);
	  return -1;
	}
      fileio_Vol_info_header.num_volinfo_array = n;

      for (i = 0; i < fileio_Vol_info_header.num_volinfo_array; i++)
	{
	  fileio_Vol_info_header.volinfo[i] = NULL;
	}
    }

  pthread_mutex_unlock (&fileio_Vol_info_header.mutex);
  return 0;
}

static int
fileio_allocate_and_initialize_volume_info (FILEIO_VOLUME_HEADER * header_p, int idx)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  int i;

  header_p->volinfo[idx] = NULL;
  vol_info_p = (FILEIO_VOLUME_INFO *) malloc (sizeof (FILEIO_VOLUME_INFO) * FILEIO_VOLINFO_INCREMENT);
  if (vol_info_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
	      sizeof (FILEIO_VOLUME_INFO) * FILEIO_VOLINFO_INCREMENT);
      return ER_FAILED;
    }

  for (i = 0; i < FILEIO_VOLINFO_INCREMENT; i++)
    {
      vol_info_p[i].volid = NULL_VOLID;
      vol_info_p[i].vdes = NULL_VOLDES;
      vol_info_p[i].lockf_type = FILEIO_NOT_LOCKF;
      vol_info_p[i].temp_written_pages = 0;
      vol_info_p[i].temp_writeback_requested = 0;
      vol_info_p[i].vlabel[0] = '\0';
#if defined(WINDOWS)
      pthread_mutex_init (&vol_info_p[i].vol_mutex, NULL);
#endif /* WINDOWS */
    }

  header_p->volinfo[idx] = vol_info_p;
  return NO_ERROR;
}

/*
 * fileio_expand_permanent_volume_info () - Expand io_volinfo chunks to cache
 *                                          volid volume information
 *   return: 0 if success, or -1
 *   header(in):
 *   volid(in):
 *
 * Note: Permanent volume informations are stored from volid 0 to
 *       header->max_perm_vols. If header->max_perm_vols is less than volid,
 *       allocate new io_volinfo chunk.
 */
static int
fileio_expand_permanent_volume_info (FILEIO_VOLUME_HEADER * header_p, int volid)
{
  int from_idx, to_idx;
  int rv;

  rv = pthread_mutex_lock (&header_p->mutex);

  from_idx = (header_p->max_perm_vols / FILEIO_VOLINFO_INCREMENT);
  to_idx = (volid + 1) / FILEIO_VOLINFO_INCREMENT;

  /* check if to_idx chunks are used for temp volume information */
  if (to_idx >= (header_p->num_volinfo_array - 1 - header_p->max_temp_vols / FILEIO_VOLINFO_INCREMENT))
    {
      pthread_mutex_unlock (&header_p->mutex);
      return -1;
    }

  for (; from_idx <= to_idx; from_idx++)
    {
      if (fileio_allocate_and_initialize_volume_info (header_p, from_idx) != NO_ERROR)
	{
	  pthread_mutex_unlock (&header_p->mutex);
	  return -1;
	}

      header_p->max_perm_vols = (from_idx + 1) * FILEIO_VOLINFO_INCREMENT;
    }

  pthread_mutex_unlock (&header_p->mutex);
  return 0;
}

/*
 * fileio_expand_temporary_volume_info () - Expand io_volinfo chunks to cache
 *                                          volid volume information
 *   return: 0 if success, or -1
 *   header(in):
 *   volid(in):
 *
 * Note: Temporary volume informations are stored from volid LOG_MAX_DBVOLID to
 *       LOG_MAX_DBVOLID-header->max_temp_vols.
 *       If LOG_MAX_DBVOLID-header->max_temp_vols is greater than volid,
 *       allocate new io_volinfo chunk.
 */
static int
fileio_expand_temporary_volume_info (FILEIO_VOLUME_HEADER * header_p, int volid)
{
  int from_idx, to_idx;
  int rv;

  rv = pthread_mutex_lock (&header_p->mutex);

  from_idx = header_p->num_volinfo_array - 1 - (header_p->max_temp_vols / FILEIO_VOLINFO_INCREMENT);
  to_idx = header_p->num_volinfo_array - 1 - ((LOG_MAX_DBVOLID - volid) / FILEIO_VOLINFO_INCREMENT);

  /* check if to_idx chunks are used for perm. volume information */
  if (to_idx <= (header_p->max_perm_vols - 1) / FILEIO_VOLINFO_INCREMENT)
    {
      pthread_mutex_unlock (&header_p->mutex);
      return -1;
    }

  for (; from_idx >= to_idx; from_idx--)
    {
      if (fileio_allocate_and_initialize_volume_info (header_p, from_idx) != NO_ERROR)
	{
	  pthread_mutex_unlock (&header_p->mutex);
	  return -1;
	}

      header_p->max_temp_vols = (header_p->num_volinfo_array - from_idx) * FILEIO_VOLINFO_INCREMENT;
    }

  pthread_mutex_unlock (&header_p->mutex);
  return 0;
}

/* TODO: recoding to use APR
 *
 * fileio_ctime() - VARIANT OF NORMAL CTIME THAT ALWAYS REMOVES THE NEWLINE
 *   return: ptr to time string returned by ctime
 *   time_t(in):
 *   buf(in):
 *
 * Note: Strips the \n off the end of the string returned by ctime.
 *       this routine is really general purpose, there may be other users
 *       of ctime.
 */
char *
fileio_ctime (INT64 * clock_p, char *buffer_p)
{
  char *p, *t;
  time_t tmp_time;

  tmp_time = (time_t) (*clock_p);
  t = ctime_r (&tmp_time, buffer_p);

  p = strchr (t, '\n');
  if (p)
    {
      *p = '\0';
    }

  return (t);
}

/*
 * fileio_is_terminated_process () -
 *   return:
 *   pid(in):
 */
static bool
fileio_is_terminated_process (int pid)
{
#if defined(WINDOWS)
  HANDLE h_process;

  h_process = OpenProcess (PROCESS_QUERY_INFORMATION, FALSE, pid);
  if (h_process == NULL)
    {
      return true;
    }
  else
    {
      CloseHandle (h_process);
      return false;
    }
#else /* WINDOWS */
  if (kill (pid, 0) == -1)
    {
      return true;
    }
  else
    {
      return false;
    }
#endif /* WINDOWS */
}

#if defined(LINUX)
/*
 * fileio_is_sigkill_in_mask () - whether SIGKILL is set in a signal mask of /proc/<pid>/status
 *   return: true if SIGKILL is set
 *   mask(in): the hex digits of the mask, as in "SigPnd:\t0000000000000100"
 *
 * note: Only the hex digit that holds SIGKILL is read, so a mask of more than 64 signals cannot overflow.
 */
static bool
fileio_is_sigkill_in_mask (const char *mask)
{
  const int bit = SIGKILL - 1;
  size_t num_digits;
  char c;
  int digit;

  mask += strspn (mask, " \t");
  num_digits = strspn (mask, "0123456789abcdefABCDEF");

  /* the last hex digit holds signals 1 to 4 */
  if (num_digits <= (size_t) (bit / 4))
    {
      return false;
    }
  c = mask[num_digits - 1 - bit / 4];
  if (c >= '0' && c <= '9')
    {
      digit = c - '0';
    }
  else if (c >= 'a' && c <= 'f')
    {
      digit = c - 'a' + 10;
    }
  else
    {
      digit = c - 'A' + 10;
    }

  return ((digit >> (bit % 4)) & 1) != 0;
}
#endif /* LINUX */

#if !defined(WINDOWS)
/*
 * fileio_is_exiting_process () - whether a process has been killed and has not ended yet, or has just ended
 *   return: true if the process is a zombie, has a SIGKILL pending, or is gone
 *   pid(in): process id
 *
 * note: A process keeps its file locks until its last thread ends. After a kill -9, its main thread is
 *       a zombie while the other threads end, so kill (pid, 0) still finds it. Only Linux tells this.
 *       The process can also end right after kill (pid, 0) found it. Then its lock is gone too, so this returns
 *       true for the caller to try the lock again.
 */
static bool
fileio_is_exiting_process (int pid)
{
#if defined(LINUX)
  char path[64];
  char line[256];
  FILE *fp;
  bool is_state_read = false;
  bool is_exiting = false;

  if (pid <= 0)
    {
      return false;
    }

  snprintf (path, sizeof (path), "/proc/%d/status", pid);
  fp = fopen (path, "r");
  if (fp == NULL)
    {
      /* the process has ended after kill (pid, 0), unless /proc is not there at all */
      return (errno == ENOENT || errno == ESRCH) && kill (pid, 0) == -1 && errno == ESRCH;
    }

  while (fgets (line, sizeof (line), fp) != NULL)
    {
      if (strncmp (line, "State:", 6) == 0)
	{
	  const char *state = line + 6;

	  is_state_read = true;
	  while (*state == ' ' || *state == '\t')
	    {
	      state++;
	    }
	  if (*state == 'Z' || *state == 'X')
	    {
	      is_exiting = true;
	      break;
	    }
	}
      else if (strncmp (line, "SigPnd:", 7) == 0)
	{
	  /* a SIGKILL sent to the main thread only, as by tgkill */
	  if (fileio_is_sigkill_in_mask (line + 7))
	    {
	      is_exiting = true;
	      break;
	    }
	}
      else if (strncmp (line, "ShdPnd:", 7) == 0)
	{
	  /* a SIGKILL sent to the process, as by kill -9 */
	  is_exiting = fileio_is_sigkill_in_mask (line + 7);
	  break;
	}
    }

  if (is_state_read == false)
    {
      /* the process ended while it was read */
      is_exiting = true;
    }

  fclose (fp);
  return is_exiting;
#else /* LINUX */
  return false;
#endif /* LINUX */
}
#endif /* !WINDOWS */

#if !defined(WINDOWS)
/*
 * fileio_lock () - LOCKF A DATABASE VOLUME
 *   return:
 *   db_fullname(in): Name of the database where the volume belongs
 *   vlabel(in): Volume label
 *   vdes(in): Volume descriptor
 *   dowait(in): true when it is ok to wait for the lock (databases.txt)
 *
 */
static FILEIO_LOCKF_TYPE
fileio_lock (const char *db_full_name_p, const char *vol_label_p, int vol_fd, bool dowait)
{
  FILE *fp;
  char name_info_lock[PATH_MAX];
  char host[CUB_MAXHOSTNAMELEN];
  char host2[CUB_MAXHOSTNAMELEN];
  char user[FILEIO_USER_NAME_SIZE];
  char login_name[FILEIO_USER_NAME_SIZE];
  INT64 lock_time;
  long long tmp_lock_time;
  int pid;
  bool retry = true;
  int lockf_errno;
  FILEIO_LOCKF_TYPE result = FILEIO_LOCKF;
  int total_num_loops = 0;
  int num_loops = 0;
  int max_num_loops;
  int exiting_wait_msecs = 0;
  int unreadable_wait_msecs = 0;
  bool is_lockby_read;
  char io_timeval[CTIME_MAX], format_string[32];

  if (prm_get_bool_value (PRM_ID_IO_LOCKF_ENABLE) != true)
    {
      return FILEIO_LOCKF;
    }

#if defined(CUBRID_DEBUG)
  struct stat stbuf;

  /*
   * Make sure that advisory locks are used. An advisory lock is desired
   * since we are observing a voluntarily locking scheme.
   * Mandatory locks are know to be dangerous. If a runaway or otherwise
   * out-of-control process should hold a mandatory lock on the database
   * and fail to release that lock,  the entire database system could hang
   */
  if (fstat (vol_fd, &stbuf) != -1)
    {
      if ((stbuf.st_mode & S_ISGID) != 0 && (stbuf.st_mode & S_IRWXG) != S_IXGRP)
	{
	  er_log_debug (ARG_FILE_LINE, "A mandatory lock will be set on file = %s", vol_label_p);
	}
    }
#endif /* CUBRID_DEBUG */

  if (vol_label_p == NULL)
    {
      vol_label_p = "";
    }

  max_num_loops = FILEIO_MAX_WAIT_DBTXT;
  fileio_make_volume_lock_name (name_info_lock, vol_label_p);

  /*
   * NOTE: The lockby auxiliary file is created only after we have acquired
   *       the lock. This is important to avoid a possible synchronization
   *       problem with this secundary technique
   */

  sprintf (format_string, "%%%ds %%d %%%ds %%lld", FILEIO_USER_NAME_SIZE - 1, CUB_MAXHOSTNAMELEN - 1);

again:
  while (retry == true && fileio_lock_file_write (vol_fd, 0, SEEK_SET, 0) < 0)
    {
      if (errno == EINTR)
	{
	  /* Retry if the an interruption was signed */
	  retry = true;
	  continue;
	}
      lockf_errno = errno;
      retry = false;

      /* Volume seems to be mounted by someone else. Find out who has it. */
      fp = fopen (name_info_lock, "r");
      if (fp == NULL)
	{
	  (void) sleep (3);
	  num_loops += 3;
	  total_num_loops += 3;
	  fp = fopen (name_info_lock, "r");
	  if (fp == NULL && num_loops <= 3)
	    {
	      /*
	       * Note that we try to check for the lock only one more time,
	       * unless we have been waiting for a while
	       * (Case of dowait == false,
	       * note that num_loops is set to 0 when waiting for a lock).
	       */
	      retry = true;
	      continue;
	    }
	}

      is_lockby_read = (fp != NULL && fscanf (fp, format_string, user, &pid, host, &tmp_lock_time) == 4);
      if (is_lockby_read == false)
	{
	  strncpy_bufsize (user, "???");
	  strcpy (host, "???");
	  pid = 0;
	  lock_time = 0;
	}
      else
	{
	  lock_time = tmp_lock_time;
	}

      if (fp != NULL && is_lockby_read == false && unreadable_wait_msecs < FILEIO_MAX_WAIT_UNREADABLE_LOCKBY_MSECS)
	{
	  /*
	   * The holder empties the lockby file when it opens it to write, so it can be read before it is written.
	   * Try the lock again and read the file again instead of failing without knowing who holds the lock.
	   */
	  (void) fclose (fp);
	  usleep (FILEIO_EXITING_HOLDER_POLL_MSECS * 1000);
	  unreadable_wait_msecs += FILEIO_EXITING_HOLDER_POLL_MSECS;
	  if (dowait != false)
	    {
	      /* as in the wait for a lock below, so that a lockby file gone again gets one more look */
	      num_loops = 0;
	    }
	  retry = true;
	  goto again;
	}

      /* Make sure that the process holding the lock is not a run away process. A run away process is one of the
       * following: 1) If the lockby file exist and the following is true: same user, same host, and lockby process
       * does not exist any longer */
      if (fp == NULL)
	{
	  /* It is no more true that if the lockby file does not exist, then it is the run away process. When the user
	   * cannot get the file lock, it means that the another process who owns the database exists. */
	  fileio_ctime (&lock_time, io_timeval);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, vol_label_p, db_full_name_p, user, pid, host,
		  (lock_time == 0) ? "???" : io_timeval);
	  return FILEIO_NOT_LOCKF;
	}
      else
	{
	  (void) fclose (fp);
	  *host2 = '\0';
	  cuserid ((char *) login_name);

	  login_name[FILEIO_USER_NAME_SIZE - 1] = '\0';

	  if (!
	      (strcmp (user, login_name) == 0 && GETHOSTNAME (host2, CUB_MAXHOSTNAMELEN) == 0
	       && strcmp (host, host2) == 0 && fileio_is_terminated_process (pid) != 0 && errno == ESRCH))
	    {
	      if (strcmp (user, login_name) == 0 && strcmp (host, host2) == 0
		  && exiting_wait_msecs < FILEIO_MAX_WAIT_EXITING_HOLDER_MSECS && fileio_is_exiting_process (pid))
		{
		  /*
		   * The holder was killed but has not ended yet, as right after a kill -9 of a server.
		   * Its lock goes away when its last thread ends, so wait for that instead of failing.
		   */
		  usleep (FILEIO_EXITING_HOLDER_POLL_MSECS * 1000);
		  exiting_wait_msecs += FILEIO_EXITING_HOLDER_POLL_MSECS;
		  if (dowait != false)
		    {
		      num_loops = 0;
		    }
		  retry = true;
		  goto again;
		}

	      if (dowait != false)
		{
		  /*
		   * NOBODY USES dowait EXPECT DATABASE.TXT
		   *
		   * It would be nice if we could use a wait function to wait on a
		   * process that is not a child process.
		   * Wait until the process is gone if we are in the same machine,
		   * otherwise, continue looping.
		   */
		  while (fileio_is_volume_exist (name_info_lock) == true && num_loops < 60
			 && total_num_loops < max_num_loops)
		    {
		      if (strcmp (host, host2) == 0 && fileio_is_terminated_process (pid) != 0)
			{
			  break;
			}

		      (void) sleep (3);
		      num_loops += 3;
		      total_num_loops += 3;
		    }

		  if (total_num_loops < max_num_loops)
		    {
		      retry = true;
		      num_loops = 0;
		      goto again;
		    }
		}

	      /* not a run away process */
	      fileio_ctime (&lock_time, io_timeval);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, vol_label_p, db_full_name_p, user, pid,
		      host, io_timeval);
	      return FILEIO_NOT_LOCKF;
	    }
	  else if (exiting_wait_msecs < FILEIO_MAX_WAIT_EXITING_HOLDER_MSECS)
	    {
	      /*
	       * The process in the lockby file has ended, and so has its lock. If the lock is still held, another
	       * process has taken it and has not written the lockby file yet. Try the lock again instead of going on
	       * without it.
	       */
	      usleep (FILEIO_EXITING_HOLDER_POLL_MSECS * 1000);
	      exiting_wait_msecs += FILEIO_EXITING_HOLDER_POLL_MSECS;
	      if (dowait != false)
		{
		  num_loops = 0;
		}
	      retry = true;
	      goto again;
	    }
	  else
	    {
	      /* The lock is still held by a process that is not in the lockby file. Going on without the lock could
	       * mount the volume twice, so fail. */
#if defined(CUBRID_DEBUG)
	      er_log_debug (ARG_FILE_LINE,
			    "io_lock: a lock on volume = %s is held by a process that is not in its lockby file.\n"
			    " UNIX error = %s", vol_label_p, strerror (lockf_errno));
#endif /* CUBRID_DEBUG */
	      fileio_ctime (&lock_time, io_timeval);
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, vol_label_p, db_full_name_p, user, pid,
		      host, io_timeval);
	      return FILEIO_NOT_LOCKF;
	    }
	}
    }

  /* Create the information lock file and write the information about the lock */
  fp = fopen (name_info_lock, "w");
  if (fp != NULL)
    {
      if (GETHOSTNAME (host, CUB_MAXHOSTNAMELEN) != 0)
	{
	  strcpy (host, "???");
	}

      if (getuserid (login_name, FILEIO_USER_NAME_SIZE) == NULL)
	{
	  strncpy_bufsize (login_name, "???");
	}

      (void) fprintf (fp, "%s %d %s %ld", login_name, (int) GETPID (), host, time (NULL));
      (void) fclose (fp);
    }
  else
    {
      /* Unable to create the lockf file. */
      if (result == FILEIO_LOCKF)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, name_info_lock);
	  fileio_unlock (vol_label_p, vol_fd, result);
	  result = FILEIO_NOT_LOCKF;
	}
    }

  return result;
}

/*
 * fileio_lock_la_log_path () - LOCKF A applylogdb logpath lock
 *   return:
 *   db_fullname(in): Name of the database where the volume belongs
 *   lock_path(in): Lock file path
 *   vdes(in): Volume descriptor
 *   last_deleted_arv_num(out):
 *
 */
FILEIO_LOCKF_TYPE
fileio_lock_la_log_path (const char *db_full_name_p, const char *lock_path_p, int vol_fd, int *last_deleted_arv_num)
{
  FILE *fp;
  char host[CUB_MAXHOSTNAMELEN];
  char user[FILEIO_USER_NAME_SIZE];
  char login_name[FILEIO_USER_NAME_SIZE];
  INT64 lock_time;
  long long tmp_lock_time;
  int pid;
  bool retry = true;
  int lockf_errno;
  FILEIO_LOCKF_TYPE result = FILEIO_LOCKF;
  int num_loops = 0;
  char io_timeval[64], format_string[32];

#if defined(CUBRID_DEBUG)
  struct stat stbuf;

  /*
   * Make sure that advisory locks are used. An advisory lock is desired
   * since we are observing a voluntarily locking scheme.
   * Mandatory locks are know to be dangerous. If a runaway or otherwise
   * out-of-control process should hold a mandatory lock on the database
   * and fail to release that lock,  the entire database system could hang
   */
  if (fstat (vol_fd, &stbuf) != -1)
    {
      if ((stbuf.st_mode & S_ISGID) != 0 && (stbuf.st_mode & S_IRWXG) != S_IXGRP)
	{
	  er_log_debug (ARG_FILE_LINE, "A mandatory lock will be set on file = %s", vol_label_p);
	}
    }
#endif /* CUBRID_DEBUG */

  if (lock_path_p == NULL)
    {
      lock_path_p = "";
    }

  /*
   * NOTE: The lockby auxiliary file is created only after we have acquired
   *       the lock. This is important to avoid a possible synchronization
   *       problem with this secundary technique
   */
  sprintf (format_string, "%%d %%%ds %%d %%%ds %%lld", FILEIO_USER_NAME_SIZE - 1, CUB_MAXHOSTNAMELEN - 1);

  while (retry == true && fileio_lock_file_write (vol_fd, 0, SEEK_SET, 0) < 0)
    {
      if (errno == EINTR)
	{
	  /* Retry if the an interruption was signed */
	  retry = true;
	  continue;
	}
      lockf_errno = errno;
      retry = false;

      /* Volume seems to be mounted by someone else. Find out who has it. */
      fp = fopen (lock_path_p, "r");
      if (fp == NULL)
	{
	  (void) sleep (3);
	  num_loops += 3;
	  fp = fopen (lock_path_p, "r");
	  if (fp == NULL && num_loops <= 3)
	    {
	      retry = true;
	      continue;
	    }
	}

      if (fp == NULL || fscanf (fp, format_string, last_deleted_arv_num, user, &pid, host, &tmp_lock_time) != 5)
	{
	  strncpy_bufsize (user, "???");
	  strcpy (host, "???");
	  pid = 0;
	  lock_time = 0;
	  *last_deleted_arv_num = -1;
	}
      else
	{
	  lock_time = tmp_lock_time;
	}

      if (fp != NULL)
	{
	  (void) fclose (fp);
	}
#if defined(CUBRID_DEBUG)
      er_log_debug (ARG_FILE_LINE,
		    "io_lock: WARNING ignoring a run away lock on volume = %s\n. lockd deamon may not be"
		    " working right.\n UNIX error = %s", lock_path_p, strerror (lockf_errno));
#endif /* CUBRID_DEBUG */

      memset (io_timeval, 0, sizeof (io_timeval));
      fileio_ctime (&lock_time, io_timeval);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, lock_path_p, db_full_name_p, user, pid, host,
	      (lock_time == 0) ? "???" : io_timeval);
      return FILEIO_NOT_LOCKF;
    }

  /* Create the information lock file and write the information about the lock */
  fp = fdopen (vol_fd, "w+");
  if (fp != NULL)
    {
      if (fscanf (fp, format_string, last_deleted_arv_num, user, &pid, host, &tmp_lock_time) != 5)
	{
	  *last_deleted_arv_num = -1;
	}

      fseek (fp, 0, SEEK_SET);

      if (GETHOSTNAME (host, CUB_MAXHOSTNAMELEN) != 0)
	{
	  strcpy (host, "???");
	}

      if (getuserid (login_name, FILEIO_USER_NAME_SIZE) == NULL)
	{
	  strncpy_bufsize (login_name, "???");
	}

      if (*last_deleted_arv_num < 0)
	{
	  *last_deleted_arv_num = -1;
	}

      (void) fprintf (fp, "%-10d %s %d %s %ld", *last_deleted_arv_num, login_name, (int) GETPID (), host, time (NULL));
      fflush (fp);
    }
  else
    {
      /* Unable to create the lockf file. */
      if (result == FILEIO_LOCKF)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, lock_path_p);
	  result = FILEIO_NOT_LOCKF;
	}
    }

  return result;
}

/*
 * fileio_lock_la_dbname () - LOCKF A applylogdb database lock
 *   return:
 *
 *   lockf_vdes(in): lock file descriptor
 *   db_name(in): database name
 *   log_path(in): log file path
 *
 */
FILEIO_LOCKF_TYPE
fileio_lock_la_dbname (int *lockf_vdes, char *db_name, char *log_path)
{
  int error = NO_ERROR;
  int fd = NULL_VOLDES;
  int pid;
  int r;
  FILEIO_LOCKF_TYPE result = FILEIO_LOCKF;
  FILE *fp = NULL;
  char lock_dir[PATH_MAX], lock_path[PATH_MAX];
  char tmp_db_name[DB_MAX_IDENTIFIER_LENGTH], tmp_log_path[PATH_MAX];
  char format_string[PATH_MAX];

  envvar_vardir_file (lock_dir, sizeof (lock_dir), "APPLYLOGDB");
  if (snprintf (lock_path, sizeof (lock_path) - 1, "%s/%s", lock_dir, db_name) < 0)
    {
      assert (false);
      result = FILEIO_NOT_LOCKF;
      goto error_return;
    }

  if (access (lock_dir, F_OK) < 0)
    {
      /* create parent directory if not exist */
      if (mkdir (lock_dir, 0777) < 0 && errno == ENOENT)
	{
	  char pdir[PATH_MAX];

	  if (cub_dirname_r (lock_dir, pdir, PATH_MAX) > 0 && access (pdir, F_OK) < 0)
	    {
	      mkdir (pdir, 0777);
	    }
	}
    }

  if (access (lock_dir, F_OK) < 0)
    {
      if (mkdir (lock_dir, 0777) < 0)
	{
	  er_log_debug (ARG_FILE_LINE, "unable to create dir (%s)", lock_dir);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_DIRECTORY_DOESNOT_EXIST, 1, lock_dir);
	  result = FILEIO_NOT_LOCKF;
	  goto error_return;
	}
    }

  snprintf (format_string, sizeof (format_string), "%%d %%%ds %%%ds", DB_MAX_IDENTIFIER_LENGTH - 1, PATH_MAX - 1);

  fd = fileio_open (lock_path, O_RDWR | O_CREAT, 0644);
  if (fd == NULL_VOLDES)
    {
      er_log_debug (ARG_FILE_LINE, "unable to open lock_file (%s)", lock_path);
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, lock_path);

      result = FILEIO_NOT_LOCKF;
      goto error_return;
    }

  fp = fopen (lock_path, "r");
  if (fp)
    {
      fseek (fp, (off_t) 0, SEEK_SET);

      r = fscanf (fp, format_string, &pid, tmp_db_name, tmp_log_path);
      if (r == 3)
	{
	  assert_release (strcmp (db_name, tmp_db_name) == 0);

	  if (strcmp (db_name, tmp_db_name) || strcmp (log_path, tmp_log_path))
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, lock_path, db_name, "-", pid, "-", "-");

	      fclose (fp);

	      result = FILEIO_NOT_LOCKF;
	      goto error_return;
	    }
	}

      fclose (fp);
    }
  else
    {
      er_log_debug (ARG_FILE_LINE, "unable to open lock_file (%s)", lock_path);
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, lock_path);

      result = FILEIO_NOT_LOCKF;
      goto error_return;
    }

  if (fileio_lock_file_write (fd, 0, SEEK_SET, 0) < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, lock_path, db_name, "-", 0, "-", "-");

      result = FILEIO_NOT_LOCKF;
      goto error_return;
    }

  fp = fopen (lock_path, "w+");
  if (fp)
    {
      fseek (fp, (off_t) 0, SEEK_SET);

      pid = getpid ();
      fprintf (fp, "%-10d %s %s", pid, db_name, log_path);
      fflush (fp);
      fclose (fp);
    }
  else
    {
      error = fileio_release_lock (fd);
      assert_release (error == NO_ERROR);

      er_log_debug (ARG_FILE_LINE, "unable to open lock_file (%s)", lock_path);
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, lock_path);

      result = FILEIO_NOT_LOCKF;
      goto error_return;
    }

  (*lockf_vdes) = fd;

  return result;

error_return:

  if (fd != NULL_VOLDES)
    {
      fileio_close (fd);
      fd = NULL_VOLDES;
    }

  (*lockf_vdes) = fd;

  return result;
}

/*
 * fileio_unlock_la_dbname () - UNLOCKF A applylogdb database lock
 *   return:
 *
 *   lockf_vdes(in): lock file descriptor
 *   db_name(in): database name
 *   clear_owner(in): clear lock owner
 *
 */
FILEIO_LOCKF_TYPE
fileio_unlock_la_dbname (int *lockf_vdes, char *db_name, bool clear_owner)
{
  FILEIO_LOCKF_TYPE result;
  int error;
  off_t end_offset;
  FILE *fp = NULL;
  char lock_dir[PATH_MAX], lock_path[PATH_MAX];

  envvar_vardir_file (lock_dir, sizeof (lock_dir), "APPLYLOGDB");
  if (snprintf (lock_path, sizeof (lock_path) - 1, "%s/%s", lock_dir, db_name) < 0)
    {
      assert (false);
      return FILEIO_NOT_LOCKF;
    }

  if (access (lock_dir, F_OK) < 0)
    {
      er_log_debug (ARG_FILE_LINE, "lock directory does not exist (%s)", lock_dir);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_DIRECTORY_DOESNOT_EXIST, 1, lock_dir);
      return FILEIO_NOT_LOCKF;
    }

  assert_release ((*lockf_vdes) != NULL_VOLDES);
  if ((*lockf_vdes) == NULL_VOLDES)
    {
      return FILEIO_NOT_LOCKF;
    }

  if (clear_owner)
    {
      fp = fopen (lock_path, "w+");
      if (fp == NULL)
	{
	  er_log_debug (ARG_FILE_LINE, "unable to open lock_file (%s)", lock_path);
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, lock_path);

	  return FILEIO_LOCKF;
	}

      fseek (fp, (off_t) 0, SEEK_END);
      end_offset = ftell (fp);
      fseek (fp, (off_t) 0, SEEK_SET);

      if (end_offset > 0)
	{
	  fprintf (fp, "%*s", (int) end_offset, " ");
	}
      fflush (fp);
      fclose (fp);
    }

  error = fileio_release_lock ((*lockf_vdes));
  if (error == NO_ERROR)
    {
      result = FILEIO_NOT_LOCKF;
    }
  else
    {
      assert_release (error == NO_ERROR);
      result = FILEIO_LOCKF;
    }

  if (result == FILEIO_NOT_LOCKF)
    {
      fileio_close ((*lockf_vdes));
      (*lockf_vdes) = NULL_VOLDES;
    }

  return result;
}

static void
fileio_check_lockby_file (char *name_info_lock_p)
{
  /*
   * Either we did not acuire the lock through flock or seek has failed.
   * Use secundary technique for verification.
   * Make sure that current process has the lock, that is, check if
   * these are the consecuences of a run away process. If the lockby file
   * indicates that current process has the lock, remove the lockby file
   * to indicate that the process does not have the lock any longer.
   */
  FILE *fp;
  int pid;
  char login_name[FILEIO_USER_NAME_SIZE];
  char user[FILEIO_USER_NAME_SIZE];
  char host[CUB_MAXHOSTNAMELEN];
  char host2[CUB_MAXHOSTNAMELEN];
  char format_string[32];

  fp = fopen (name_info_lock_p, "r");
  if (fp != NULL)
    {
      sprintf (format_string, "%%%ds %%d %%%ds", FILEIO_USER_NAME_SIZE - 1, CUB_MAXHOSTNAMELEN - 1);
      if (fscanf (fp, format_string, user, &pid, host) != 3)
	{
	  strncpy_bufsize (user, "???");
	  strcpy (host, "???");
	  pid = 0;
	}
      (void) fclose (fp);

      /* Check for same process, same user, same host */
      getuserid (login_name, FILEIO_USER_NAME_SIZE);

      if (pid == GETPID () && strcmp (user, login_name) == 0 && GETHOSTNAME (host2, CUB_MAXHOSTNAMELEN) == 0
	  && strcmp (host, host2) == 0)
	{
	  (void) remove (name_info_lock_p);
	}
    }
}

/*
 * fileio_unlock () - UNLOCK A DATABASE VOLUME
 *   return: void
 *   vlabel(in): Volume label
 *   vdes(in): Volume descriptor
 *   lockf_type(in): Type of lock
 *
 * Note: The volume associated with the given name is unlocked and the
 *       lock information file is removed.
 *       If the Unix system complains that the volume is not locked by
 *       the requested process, the information lock file is consulted
 *       to verify for run a way process. If the requested process is
 *       identical to the one recorded in the information lock, the
 *       function returns without any error, otherwise, an error is set
 *       and an error condition is returned.
 */
static void
fileio_unlock (const char *vol_label_p, int vol_fd, FILEIO_LOCKF_TYPE lockf_type)
{
  char name_info_lock[PATH_MAX];

  if (prm_get_bool_value (PRM_ID_IO_LOCKF_ENABLE) == true)
    {
      if (vol_label_p == NULL)
	{
	  vol_label_p = "";
	}

      strcpy (name_info_lock, vol_label_p);
      fileio_make_volume_lock_name (name_info_lock, vol_label_p);

      /*
       * We must remove the lockby file before we call flock to unlock the file.
       * Otherwise, we may remove the file when is locked by another process
       * Case of preemption and another process acquiring the lock.
       */

      if (lockf_type != FILEIO_LOCKF)
	{
	  fileio_check_lockby_file (name_info_lock);
	}
      else
	{
	  (void) remove (name_info_lock);
	  fileio_unlock_file (vol_fd, 0, SEEK_SET, 0);
	}
    }
}
#endif /* !WINDOWS */

/*
 * fileio_initialize_pages () - Initialize the first npages of the given volume with the
 *                    content of given page
 *   return: io_pgptr on success, NULL on failure
 *   vdes(in): Volume descriptor
 *   io_pgptr(in): Initialization content of all pages
 *   npages(in): Number of pages to initialize
 *   ensure_metadata(in): Include metadata when syncing.
 *   kbytes_to_be_written_per_sec : size to add volume per sec
 *   direct_volid(in): NULL_VOLID to write the pages through DWB when it is created. Otherwise, the identifier of the
 *                     volume, whose pages are then written directly; the caller must synchronize the volume.
 */
void *
fileio_initialize_pages (THREAD_ENTRY * thread_p, int vol_fd, FILEIO_PAGE * io_page_p, DKNPAGES start_pageid,
			 DKNPAGES npages, size_t page_size, bool ensure_metadata, int kbytes_to_be_written_per_sec,
			 VOLID direct_volid)
{
  PAGEID page_id;
  bool skip_flush = false;
#if defined (SERVER_MODE)
  int count_of_page_for_a_sleep = 10;
  INT64 allowed_millis_for_a_sleep = 0;	/* time which is time for writing unit of page and sleeping in a sleep */
  INT64 previous_elapsed_millis;	/* time which is previous time for writing unit of page and sleep */
  INT64 time_to_sleep;

  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL tv_diff;

  INT64 page_count_per_sec;
#endif

#if defined (SERVER_MODE)
  if (kbytes_to_be_written_per_sec > 0)
    {
      page_count_per_sec = kbytes_to_be_written_per_sec / (IO_PAGESIZE / ONE_K);

      if (page_count_per_sec < count_of_page_for_a_sleep)
	{
	  page_count_per_sec = count_of_page_for_a_sleep;
	}
      allowed_millis_for_a_sleep = count_of_page_for_a_sleep * 1000 / page_count_per_sec;

      tsc_getticks (&start_tick);
    }
#endif

#if !defined (CS_MODE)
  skip_flush = dwb_is_created ();
#endif

  for (page_id = start_pageid; page_id < npages + start_pageid; page_id++)
    {
#if !defined(CS_MODE)
      /* check for interrupts from user (i.e. Ctrl-C) */
      if ((page_id % FILEIO_CHECK_FOR_INTERRUPT_INTERVAL) == 0)
	{
	  if (logtb_get_check_interrupt (thread_p) && pgbuf_is_log_check_for_interrupts (thread_p))
	    {
	      return NULL;
	    }
#if defined (SA_MODE)
	  /* createdb formats its first volumes before there is a transaction to interrupt */
	  if (boot_is_init_server_canceled ())
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_INTERRUPTED, 0);
	      return NULL;
	    }
#endif /* SA_MODE */
	}
#endif /* !CS_MODE */

#if !defined(NDEBUG)
      /* skip volume header page to find abnormal update */
      if (page_id == 0)
	{
	  continue;
	}
#endif

      if (direct_volid != NULL_VOLID)
	{
	  /* the same contents as fileio_write_or_add_to_dwb writes */
	  io_page_p->prv.volid = direct_volid;
	  io_page_p->prv.pageid = page_id;
	  if (fileio_write (thread_p, vol_fd, io_page_p, page_id, page_size, FILEIO_WRITE_NO_COMPENSATE_WRITE) == NULL)
	    {
	      return NULL;
	    }

	  /* one synchronization of a large volume at the end would delay the commits of the other transactions */
	  if ((page_id + 1) % (FILEIO_DIRECT_SYNC_SIZE / page_size) == 0
	      && fileio_synchronize (thread_p, vol_fd, fileio_get_volume_label_by_fd (vol_fd, PEEK), false) != vol_fd)
	    {
	      return NULL;
	    }
	}
      else if (fileio_write_or_add_to_dwb (thread_p, vol_fd, io_page_p, page_id, page_size, ensure_metadata) == NULL)
	{
	  return NULL;
	}

#if defined (SERVER_MODE)
      if (kbytes_to_be_written_per_sec > 0 && (page_id + 1) % count_of_page_for_a_sleep == 0)
	{
	  tsc_getticks (&end_tick);
	  tsc_elapsed_time_usec (&tv_diff, end_tick, start_tick);

	  previous_elapsed_millis = (tv_diff.tv_sec * 1000LL) + (tv_diff.tv_usec / 1000LL);

	  /* calculate time to sleep through subtracting */
	  time_to_sleep = allowed_millis_for_a_sleep - previous_elapsed_millis;
	  if (time_to_sleep > 0)
	    {
	      thread_sleep ((double) time_to_sleep);
	    }

	  tsc_getticks (&start_tick);
	}
#endif
    }

  return io_page_p;
}

/*
 * fileio_open () - Same as Unix open, but with retry during interrupts
 *   return: volume descriptor identifier on success, NULL_VOLDES on failure
 *   vlabel(in): Volume label
 *   flags(in): open the volume as specified by the flags
 *   mode(in): used when the volume is created
 */
int
fileio_open (const char *vol_label_p, int flags, int mode)
{
  int vol_fd;

  do
    {
#if defined(WINDOWS)
      vol_fd = open (vol_label_p, flags | _O_BINARY, mode);
#else /* WINDOWS */
      vol_fd = open (vol_label_p, flags, mode);
#endif /* WINDOWS */
    }
  while (vol_fd == NULL_VOLDES && errno == EINTR);

#if !defined(WINDOWS)
  if (vol_fd > NULL_VOLDES)
    {
      int high_vol_fd;
      int range = MAX_NTRANS + 10;

      /* move fd to the over max_clients range */
      high_vol_fd = fcntl (vol_fd, F_DUPFD, range);
      if (high_vol_fd != -1)
	{
	  close (vol_fd);
	  vol_fd = high_vol_fd;
	}
    }

  if (prm_get_bool_value (PRM_ID_DBFILES_PROTECT) == true && vol_fd > 0)
    {
      fileio_get_lock (vol_fd, vol_label_p);
    }
#endif /* !WINDOWS */

  return vol_fd;
}

#if !defined(WINDOWS)
/*
 * fileio_set_permission () -
 *   return:
 *   vlabel(in):
 */
int
fileio_set_permission (const char *vol_label_p)
{
  int mode;
  struct stat buf;
  int error = NO_ERROR;

  if (stat (vol_label_p, &buf) < 0)
    {
      error = ER_IO_CANNOT_GET_PERMISSION;
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, vol_label_p);
      return error;
    }

  /* get currently set mode */
  mode = buf.st_mode;
  /* remove group execute permission from mode */
  mode &= ~(S_IEXEC >> 3);
  /* set 'set group id bit' in mode */
  mode |= S_ISGID;

  if (chmod (vol_label_p, mode) < 0)
    {
      error = ER_IO_CANNOT_CHANGE_PERMISSION;
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, vol_label_p);
      return error;
    }

  return error;
}

/*
 * fileio_get_lock () -
 *   return:
 *   fd(in):
 *   vlabel(in):
 */
static int
fileio_get_lock (int fd, const char *vol_label_p)
{
  int error = NO_ERROR;

  if (fileio_lock_file_read (fd, 0, SEEK_SET, 0) < 0)
    {
      error = ER_IO_GET_LOCK_FAIL;
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 2, vol_label_p, fd);
    }

  return error;
}

/*
 * fileio_release_lock () -
 *   return:
 *   fd(in):
 */
static int
fileio_release_lock (int fd)
{
  int error = NO_ERROR;

  if (fileio_unlock_file (fd, 0, SEEK_SET, 0) < 0)
    {
      error = ER_IO_RELEASE_LOCK_FAIL;
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 1, fd);
    }

  return error;
}
#endif /* !WINDOWS */

/*
 * fileio_close () - Close the volume associated with the given volume descriptor
 *   return: void
 *   vdes(in): Volume descriptor
 */
void
fileio_close (int vol_fd)
{
#if !defined(WINDOWS)
  if (prm_get_bool_value (PRM_ID_DBFILES_PROTECT) == true)
    {
      fileio_release_lock (vol_fd);
    }
#endif /* !WINDOWS */

  if (close (vol_fd) != 0)
    {
      er_set_with_oserror (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_IO_DISMOUNT_FAIL, 1,
			   fileio_get_volume_label_by_fd (vol_fd, PEEK));
    }
}

/*
 * fileio_create () - Create the volume (or file) without initializing it
 *   return: volume descriptor identifier on success, NULL_VOLDES on failure
 *   db_fullname(in): Name of the database where the volume belongs
 *   vlabel(in): Volume label
 *   volid(in): Volume identifier
 *   dolock(in): Lock the volume from other Unix processes
 *   dosync(in): synchronize the writes on the volume ?
 */
int
fileio_create (THREAD_ENTRY * thread_p, const char *db_full_name_p, const char *vol_label_p, VOLID vol_id,
	       bool is_do_lock, bool is_do_sync)
{
  int tmp_vol_desc = NULL_VOLDES;
  int vol_fd;
  FILEIO_LOCKF_TYPE lockf_type = FILEIO_NOT_LOCKF;
#if defined(WINDOWS)
  int sh_flag;
#else
  int o_sync;
#endif /* WINDOWS */

#if !defined(CS_MODE)
  /* Make sure that the volume is not already mounted. if it is, dismount the volume. */
  vol_fd = fileio_find_volume_descriptor_with_label (vol_label_p);
  if (vol_fd != NULL_VOLDES)
    {
      fileio_dismount (thread_p, vol_fd);
    }
#endif /* !CS_MODE */

#if defined(WINDOWS)
  sh_flag = is_do_lock ? _SH_DENYWR : _SH_DENYNO;

  vol_fd = _sopen (vol_label_p, FILEIO_DISK_FORMAT_MODE | O_BINARY, sh_flag, FILEIO_DISK_PROTECTION_MODE);
  if (vol_fd == NULL_VOLDES)
    {
      if (sh_flag == _SH_DENYRW && errno != ENOENT)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, vol_label_p, db_full_name_p,
			       "-", 0, "-", "-");
	}
      else
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_FORMAT_FAIL, 3, vol_label_p, -1, -1LL);
	}
    }

#else /* !WINDOWS */

  o_sync = (is_do_sync != false) ? O_SYNC : 0;

  /* If the file exist make sure that nobody else is using it, before it is truncated */
  if (is_do_lock != false)
    {
      tmp_vol_desc = fileio_open (vol_label_p, O_RDWR | o_sync, 0);
      if (tmp_vol_desc != NULL_VOLDES)
	{
	  /* The volume (file) already exist. Make sure that nobody is using it before the old one is destroyed */
	  lockf_type = fileio_lock (db_full_name_p, vol_label_p, tmp_vol_desc, false);
	  if (lockf_type == FILEIO_NOT_LOCKF)
	    {
	      /* Volume seems to be mounted by someone else */
	      fileio_close (tmp_vol_desc);
	      return NULL_VOLDES;
	    }
	}
    }

  vol_fd = fileio_open (vol_label_p, FILEIO_DISK_FORMAT_MODE | o_sync, FILEIO_DISK_PROTECTION_MODE);
  if (vol_fd == NULL_VOLDES)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_FORMAT_FAIL, 3, vol_label_p, -1, -1LL);
    }

  if (tmp_vol_desc != NULL_VOLDES)
    {
      if (lockf_type != FILEIO_NOT_LOCKF)
	{
	  fileio_unlock (vol_label_p, tmp_vol_desc, lockf_type);
	}
      fileio_close (tmp_vol_desc);
    }
#endif /* WINDOWS */

  perfmon_inc_stat (thread_p, PSTAT_FILE_NUM_CREATES);

  if (vol_fd != NULL_VOLDES)
    {
#if !defined(WINDOWS)
      if (is_do_lock == true)
	{
	  lockf_type = fileio_lock (db_full_name_p, vol_label_p, vol_fd, false);

	  if (lockf_type == FILEIO_NOT_LOCKF)
	    {
	      /* This should not happen, the volume seems to be mounted by someone else */
	      fileio_dismount (thread_p, vol_fd);
	      fileio_unformat (thread_p, vol_label_p);
	      vol_fd = NULL_VOLDES;

	      return vol_fd;
	    }
	}
#endif /* !WINDOWS */

#if !defined(CS_MODE)
      if (fileio_cache (vol_id, vol_label_p, vol_fd, lockf_type) != vol_fd)
	{
	  /* This should not happen, the volume seems to be mounted by someone else */
	  fileio_dismount (thread_p, vol_fd);
	  fileio_unformat (thread_p, vol_label_p);
	  vol_fd = NULL_VOLDES;

	  return vol_fd;
	}
#endif /* !CS_MODE */
    }

  er_log_debug (ARG_FILE_LINE, "Created volume %s\n", vol_label_p);

  return vol_fd;
}

/*
 * fileio_format () - Format a volume of npages and mount the volume
 *   return: volume descriptor identifier on success, NULL_VOLDES on failure
 *   db_fullname(in): Name of the database where the volume belongs
 *   vlabel(in): Volume label
 *   volid(in): Volume identifier
 *   npages(in): Number of pages
 *   sweep_clean(in): Clean the newly formatted volume
 *   dolock(in): Lock the volume from other Unix processes
 *   dosync(in): synchronize the writes on the volume ?
 *   kbytes_to_be_written_per_sec : size to add volume per sec
 *
 * Note: If sweep_clean is true, every page is initialized with recovery
 *       information. In addition a volume can be optionally locked.
 *       For example, the active log volume is locked to prevent
 *       several server processes from accessing the same database.
 */
int
fileio_format (THREAD_ENTRY * thread_p, const char *db_full_name_p, const char *vol_label_p, VOLID vol_id,
	       DKNPAGES npages, bool is_sweep_clean, bool is_do_lock, bool is_do_sync, size_t page_size,
	       int kbytes_to_be_written_per_sec, bool reuse_file)
{
  int vol_fd;
  char io_page_buf[IO_MAX_PAGE_SIZE + MAX_ALIGNMENT];
  FILEIO_PAGE *io_page_p = (FILEIO_PAGE *) PTR_ALIGN (io_page_buf, MAX_ALIGNMENT);
  off_t offset;
  DKNPAGES max_npages;
  struct stat buf;
  bool is_raw_device = false;
  VOLID direct_volid = NULL_VOLID;

  /* Check for bad number of pages...and overflow */
  if (npages <= 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_FORMAT_BAD_NPAGES, 2, vol_label_p, npages);
      return NULL_VOLDES;
    }

  if (fileio_is_volume_exist (vol_label_p) == true && reuse_file == false)
    {
      /* The volume that we are trying to create already exist. Remove it and try again */
      if (lstat (vol_label_p, &buf) != 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, vol_label_p);
	}

      if (!S_ISLNK (buf.st_mode))
	{
	  fileio_unformat (thread_p, vol_label_p);
	}
      else
	{
	  if (stat (vol_label_p, &buf) != 0)
	    {
	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, vol_label_p);
	    }

	  is_raw_device = S_ISCHR (buf.st_mode);
	}
    }

  if (is_raw_device)
    {
      max_npages = (DKNPAGES) VOL_MAX_NPAGES (page_size);
    }
  else
    {
      max_npages = fileio_get_number_of_partition_free_pages (vol_label_p, page_size);
    }

  offset = FILEIO_GET_FILE_SIZE (page_size, npages - 1);

  /*
   * Make sure that there is enough pages on the given partition before we
   * create and initialize the volume.
   * We should also check for overflow condition.
   */
  if (npages > max_npages || (offset < npages && npages > 1))
    {
      if (offset < npages)
	{
	  /* Overflow */
	  offset = FILEIO_GET_FILE_SIZE (page_size, VOL_MAX_NPAGES (page_size));
	}

      if (max_npages >= 0)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_FORMAT_OUT_OF_SPACE, 5, vol_label_p, npages, (offset / 1024),
		  max_npages, FILEIO_GET_FILE_SIZE (page_size / 1024, max_npages));
	}
      else
	{
	  /* There was an error in fileio_get_number_of_partition_free_pages */
	  ;
	}

      return NULL_VOLDES;
    }

  assert (page_size <= IO_MAX_PAGE_SIZE);
  memset ((char *) io_page_p, 0, page_size);
  (void) fileio_initialize_res (thread_p, io_page_p, (PGLENGTH) page_size);

#if !defined (CS_MODE)
  if (is_sweep_clean && dwb_is_created ())
    {
      bool all_sync;

      /* Sweep the new volume without DWB, which would synchronize it for every block. Torn pages do not matter here:
       * nothing refers to the volume until this function has synchronized it, and a crash before that removes the volume
       * or formats it again.
       *
       * The identifier may have belonged to a volume that was removed. Flush DWB while no volume is mounted with it, or
       * the pages of the removed volume that are still in DWB would overwrite the new volume. */
      if (dwb_flush_force (thread_p, &all_sync) != NO_ERROR)
	{
	  return NULL_VOLDES;
	}
      direct_volid = vol_id;
    }
#endif /* !CS_MODE */

  vol_fd = fileio_create (thread_p, db_full_name_p, vol_label_p, vol_id, is_do_lock, is_do_sync);
  FI_TEST (thread_p, FI_TEST_FILE_IO_FORMAT, 0);
  if (vol_fd != NULL_VOLDES)
    {
      if (fileio_synchronize_directory (thread_p, vol_label_p) != NO_ERROR)
	{
	  fileio_dismount (thread_p, vol_fd);
	  fileio_unformat (thread_p, vol_label_p);
	  return NULL_VOLDES;
	}

      /* initialize the pages of the volume. */

      /* initialize at least two pages, the header page and the last page. in case of is_sweep_clean == true, every
       * page of the volume will be written. */

      if (fileio_write_or_add_to_dwb (thread_p, vol_fd, io_page_p, 0, page_size, false) == NULL)
	{
	  if (er_errid () != ER_INTERRUPTED)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE, 2, 0, vol_label_p);
	    }

	  fileio_dismount (thread_p, vol_fd);
	  fileio_unformat (thread_p, vol_label_p);
	  return NULL_VOLDES;
	}

#if defined(HPUX)
      if ((is_sweep_clean == true
	   && !fileio_initialize_pages (vol_fd, io_page_p, npages, page_size, false,
					kbytes_to_be_written_per_sec)) ||
	  (is_sweep_clean == false
	   && !fileio_write (vol_fd, io_page_p, npages - 1, page_size, FILEIO_WRITE_DEFAULT_WRITE)))
#else /* HPUX */
      if (!((fileio_write_or_add_to_dwb (thread_p, vol_fd, io_page_p, npages - 1, page_size, true) ==
	     io_page_p) && (is_sweep_clean == false
			    || fileio_initialize_pages (thread_p, vol_fd, io_page_p, 0, npages, page_size,
							false, kbytes_to_be_written_per_sec,
							direct_volid) == io_page_p)))
#endif /* !HPUX */
	{
	  /* It is likely that we run of space. The partition where the volume was created has been used since we
	   * checked above. */

	  max_npages = fileio_get_number_of_partition_free_pages (vol_label_p, page_size);

	  if (er_errid () != ER_INTERRUPTED && er_errid () != ER_IO_SYNC)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_FORMAT_OUT_OF_SPACE, 5, vol_label_p, npages,
		      (offset / 1024), max_npages, (long long) ((page_size / 1024) * max_npages));
	    }

	  fileio_dismount (thread_p, vol_fd);
	  fileio_unformat (thread_p, vol_label_p);
	  return NULL_VOLDES;
	}

      /* DWB synchronizes only the volumes of the pages that it wrote */
      if (direct_volid != NULL_VOLID && fileio_synchronize (thread_p, vol_fd, vol_label_p, true) != vol_fd)
	{
	  fileio_dismount (thread_p, vol_fd);
	  fileio_unformat (thread_p, vol_label_p);
	  return NULL_VOLDES;
	}
    }
  else
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANNOT_CREATE_VOL, 3, vol_label_p, db_full_name_p,
			   er_get_msglog_filename ());
    }

  return vol_fd;
}

#if !defined (CS_MODE)
/*
 * fileio_expand_to () -  Expand a volume to the given number of pages.
 *
 *  return:
 *
 *    error code or NO_ERROR
 *
 *
 *  arguments:
 *
 *    vol_id      : Volume identifier
 *    size_npages : New size in pages
 *    voltype     : temporary or permanent volume type
 *
 *
 *  How it works:
 *
 *    A new size for file is provided. The new size is expected to be bigger than current size (with the exception of
 *    recovery cases). This approach replaced extending by a given size to fix recovery errors (file extension could
 *    be executed twice).
 *
 *    Enough disk space is checked first before doing extend.
 *
 *  Notes:
 *
 *    Pages are not sweep_clean/initialized if they are part of temporary volumes.
 *
 *    No checking for temporary volumes is performed by this function.
 *
 *    On WINDOWS && SERVER MODE io_mutex lock must be obtained before calling lseek. Otherwise, expanding can
 *    interfere with fileio_read and fileio_write calls. This caused corruptions in the temporary file, random pages
 *    being written at the end of file instead of being written at their designated places.
 */
int
fileio_expand_to (THREAD_ENTRY * thread_p, VOLID vol_id, DKNPAGES size_npages, DB_VOLTYPE voltype)
{
  int vol_fd;
  const char *vol_label_p;
  FILEIO_PAGE *io_page_p;
  DKNPAGES max_npages;
  size_t max_size;
  PAGEID start_pageid;
  size_t current_size;
  PAGEID last_pageid;
  size_t new_size;
  size_t desired_extend_size;
  size_t max_extend_size;
#if defined(WINDOWS) && defined(SERVER_MODE)
  int rv;
  pthread_mutex_t *io_mutex;
  static pthread_mutex_t io_mutex_instance = PTHREAD_MUTEX_INITIALIZER;
#endif /* WINDOWS && SERVER_MODE */

  int error_code = NO_ERROR;

  assert (size_npages > 0);

  vol_fd = fileio_get_volume_descriptor (vol_id);
  vol_label_p = fileio_get_volume_label (vol_id, PEEK);

  if (vol_fd == NULL_VOLDES || vol_label_p == NULL)
    {
      assert (false);		/* I don't think we can accept this case */
      return ER_FAILED;
    }

  max_npages = fileio_get_number_of_partition_free_pages (vol_label_p, IO_PAGESIZE);
  if (max_npages < 0)
    {
      ASSERT_ERROR_AND_SET (error_code);
      return error_code;
    }

#if defined(WINDOWS) && defined(SERVER_MODE)
  io_mutex = fileio_get_volume_mutex (thread_p, vol_fd);
  if (io_mutex == NULL)
    {
      io_mutex = &io_mutex_instance;
    }

  rv = pthread_mutex_lock (io_mutex);
  if (rv != 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 0);
      return ER_FAILED;
    }
#endif /* WINDOWS && SERVER_MODE */

  /* get current size */
  current_size = lseek (vol_fd, 0, SEEK_END);
#if defined(WINDOWS) && defined(SERVER_MODE)
  pthread_mutex_unlock (io_mutex);
#endif /* WINDOWS && SERVER_MODE */
  /* The size is not always a multiple of IO_PAGESIZE, also while the server runs. The pages of an expansion go
   * through the double write buffer, so the file grows after the expansion returned, when the flush thread appends
   * them; a buffered write moves the file size a file system page at a time, and the lseek () above of the next
   * expansion of the volume may see the size in the middle of an IO page (CBRD-28812). A crash during an expansion
   * leaves a part of a page at the end too, which the first expansion after the restart sees. start_pageid below
   * rounds the size down, so the page that was being written is initialized again, with the same contents. */

  /* compute new size */
  new_size = ((size_t) size_npages) * IO_PAGESIZE;

  if (new_size <= current_size)
    {
      /* this is possible in limited cases. we cannot link file expand to a page, so sometimes we may expand but volume
       * header does not reflect this change. also, once expanded, we don't undo the expansion.
       * however next time volume wants to expand (this case), it just notices file is already expanded and all is
       * good. */
      er_log_debug (ARG_FILE_LINE, "skip extending volume %d with current size %zu to new size %zu\n",
		    vol_id, current_size, new_size);
      return NO_ERROR;
    }

  /* overflow safety check */
  /* is this necessary? we dropped support for 32-bits systems. for now, I'll leave this check */
  max_size = ((size_t) VOL_MAX_NPAGES (IO_PAGESIZE)) * IO_PAGESIZE;
  new_size = MIN (new_size, max_size);

  /* consider disk free space */
  desired_extend_size = new_size - current_size;
  max_extend_size = ((size_t) max_npages) * IO_PAGESIZE;

  if (max_extend_size < desired_extend_size)
    {
      const size_t ONE_KILO = 1024;
      error_code = ER_IO_EXPAND_OUT_OF_SPACE;

      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_EXPAND_OUT_OF_SPACE, 5, vol_label_p,
	      desired_extend_size / IO_PAGESIZE, new_size / ONE_KILO, max_npages,
	      FILEIO_GET_FILE_SIZE (IO_PAGESIZE / ONE_KILO, max_npages));
    }

  /* init page */
  io_page_p = (FILEIO_PAGE *) db_private_alloc (thread_p, IO_PAGESIZE);
  if (io_page_p == NULL)
    {
      /* TBD: remove memory allocation manual checks. */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) IO_PAGESIZE);
      return ER_OUT_OF_VIRTUAL_MEMORY;
    }

  memset (io_page_p, 0, IO_PAGESIZE);
  (void) fileio_initialize_res (thread_p, io_page_p, IO_PAGESIZE);

  start_pageid = (PAGEID) (current_size / IO_PAGESIZE);
  last_pageid = ((PAGEID) (new_size / IO_PAGESIZE) - 1);

  if (voltype == DB_TEMPORARY_VOLTYPE)
    {
      /* Write the last page */
      if (fileio_write_or_add_to_dwb (thread_p, vol_fd, io_page_p, last_pageid, IO_PAGESIZE, false) != io_page_p)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	}
    }
  else
    {
      /* support generic volume only */
      assert_release (voltype == DB_PERMANENT_VOLTYPE);

      if (fileio_initialize_pages (thread_p, vol_fd, io_page_p, start_pageid, last_pageid - start_pageid + 1,
				   IO_PAGESIZE, true, -1, NULL_VOLID) == NULL)
	{
	  ASSERT_ERROR_AND_SET (error_code);
	}
    }

  db_private_free (thread_p, io_page_p);

  return error_code;
}
#endif /* not CS_MODE */

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * fileio_truncate () -  TRUNCATE A TEMPORARY VOLUME
 *   return: npages
 *   volid(in):  Volume identifier
 *   npages_to_resize(in):  Number of pages to resize
 */
DKNPAGES
fileio_truncate (VOLID vol_id, DKNPAGES npages_to_resize)
{
  int vol_fd;
  const char *vol_label_p;
  off_t length;
  bool is_retry = true;

  vol_fd = fileio_get_volume_descriptor (vol_id);
  vol_label_p = fileio_get_volume_label (vol_id, PEEK);

  if (vol_fd == NULL_VOLDES || vol_label_p == NULL)
    {
      return -1;
    }

  if (npages_to_resize <= 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_FORMAT_BAD_NPAGES, 2, vol_label_p, npages_to_resize);
      return -1;
    }

  length = FILEIO_GET_FILE_SIZE (IO_PAGESIZE, npages_to_resize);
  while (is_retry == true)
    {
      is_retry = false;
      if (ftruncate (vol_fd, length))
	{
	  if (errno == EINTR)
	    {
	      is_retry = true;
	    }
	  else
	    {
	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_TRUNCATE, 2, npages_to_resize,
				   fileio_get_volume_label_by_fd (vol_fd, PEEK));
	      return -1;
	    }
	}
    }
  return npages_to_resize;
}
#endif

/*
 * fileio_unformat () - DESTROY A VOLUME
 *   return: void
 *   vlabel(in): Label of volume to unformat
 *
 * Note: If the volume is mounted, it is dismounted. Then, the volume is
 *       destroyed/unformatted.
 */
void
fileio_unformat (THREAD_ENTRY * thread_p, const char *vol_label_p)
{
  fileio_unformat_and_rename (thread_p, vol_label_p, NULL);
}

#if !defined (CS_MODE)
/*
 * fileio_is_temporary_volume_descriptor () - Find if the descriptor belongs to a temporary volume
 *   return: true if vol_fd is a mounted temporary volume
 *   vol_fd(in): Volume descriptor
 */
static bool
fileio_is_temporary_volume_descriptor (THREAD_ENTRY * thread_p, int vol_fd)
{
  APPLY_ARG arg = { 0 };

  if (fileio_Vol_info_header.volinfo == NULL)
    {
      return false;
    }

  arg.vdes = vol_fd;
  return fileio_traverse_temporary_volume (thread_p, fileio_is_volume_descriptor_equal, &arg) != NULL;
}
#endif /* !CS_MODE */

/*
 * fileio_unformat_and_rename () - DESTROY A VOLUME
 *   return: void
 *   vol_label(in): Label of volume to unformat
 *   new_vlabel(in): New volume label. if NULL, volume will be deleted
 *
 * Note: If the volume is mounted, it is dismounted. Then, the volume is
 *       destroyed/unformatted.
 */
void
fileio_unformat_and_rename (THREAD_ENTRY * thread_p, const char *vol_label_p, const char *new_label_p)
{
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif
#if !defined(CS_MODE)
  int vol_fd;
  char vlabel_p[PATH_MAX];

  /* Dismount the volume if it is mounted */
  vol_fd = fileio_find_volume_descriptor_with_label (vol_label_p);
  if (vol_fd != NULL_VOLDES)
    {
      /* if vol_label_p is a pointer of global vinfo->vlabel, It can be reset in fileio_dismount */
      strcpy (vlabel_p, vol_label_p);
      vol_label_p = vlabel_p;
      if (new_label_p == NULL && fileio_is_temporary_volume_descriptor (thread_p, vol_fd))
	{
	  /* A temporary volume to be removed does not need to be synchronized. */
	  fileio_dismount_without_fsync (thread_p, vol_fd);
	}
      else
	{
	  fileio_dismount (thread_p, vol_fd);
	}
    }
#endif /* !CS_MODE */

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  if (new_label_p == NULL)
    {
      (void) remove (vol_label_p);
    }
  else
    {
      if (os_rename_file (vol_label_p, new_label_p) != NO_ERROR)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_RENAME_FAIL, 2, vol_label_p, new_label_p);
	}
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }

  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  er_log_debug (ARG_FILE_LINE, "Destroyed volume %s\n", vol_label_p);
}

/*
 * fileio_copy_volume () - COPY A DISK
 *   return: volume descriptor identifier on success, NULL_VOLDES on failure
 *   from_vdes(in): From Volume descriptor
 *   npages(in): From Volume descriptor
 *   to_vlabel(in): To Volume label
 *   to_volid(in): Volume identifier assigned to the copy
 *   reset_rcvinfo(in): Reset recovery information?
 *
 * Note: Format a new volume with the number of given pages and copy
 *       the contents of the volume associated with from_vdes onto the
 *       new generated volume. The recovery information kept in every
 *       page may be optionally initialized.
 */
int
fileio_copy_volume (THREAD_ENTRY * thread_p, int from_vol_desc, DKNPAGES npages, const char *to_vol_label_p,
		    VOLID to_vol_id, bool is_reset_recovery_info)
{
  PAGEID page_id;
  FILEIO_PAGE *malloc_io_page_p = NULL;
  int to_vol_desc;

  /*
   * Create the to_volume. Don't initialize the volume with recovery
   * information since it generated/created when the content of the pages are
   * copied.
   */

#if defined(HPUX)
  /* HP-UX shows the poor performance in fileio_format(). */
  to_vol_desc = fileio_create (NULL, to_vol_label_p, to_vol_id, false, false);
#else /* HPUX */
  to_vol_desc =
    fileio_format (thread_p, NULL, to_vol_label_p, to_vol_id, npages, false, false, false, IO_PAGESIZE, 0, false);
#endif /* HPUX */
  if (to_vol_desc == NULL_VOLDES)
    {
      return NULL_VOLDES;
    }

  /* Don't read the pages from the page buffer pool but directly from disk */
  malloc_io_page_p = (FILEIO_PAGE *) malloc (IO_PAGESIZE);
  if (malloc_io_page_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) IO_PAGESIZE);
      goto error;
    }

  if (is_reset_recovery_info == false)
    {
      /* Copy the volume as it is */
      for (page_id = 0; page_id < npages; page_id++)
	{
	  if (fileio_read (thread_p, from_vol_desc, malloc_io_page_p, page_id, IO_PAGESIZE) == NULL
	      || fileio_write_or_add_to_dwb (thread_p, to_vol_desc, malloc_io_page_p, page_id, IO_PAGESIZE,
					     false) == NULL)
	    {
	      goto error;
	    }
	}
    }
  else
    {
      /* Reset the recovery information. Just like if this was a formatted volume */
      for (page_id = 0; page_id < npages; page_id++)
	{
	  if (fileio_read (thread_p, from_vol_desc, malloc_io_page_p, page_id, IO_PAGESIZE) == NULL)
	    {
	      goto error;
	    }
	  else
	    {
	      fileio_reset_page_lsa (malloc_io_page_p, IO_PAGESIZE);
	      if (fileio_write_or_add_to_dwb (thread_p, to_vol_desc, malloc_io_page_p, page_id, IO_PAGESIZE, false) ==
		  NULL)
		{
		  goto error;
		}
	    }
	}
    }

#if !defined(CS_MODE)
  if (dwb_synchronize (thread_p, to_vol_desc, to_vol_label_p) != to_vol_desc)
#else
  if (fileio_synchronize (thread_p, to_vol_desc, to_vol_label_p, true) != to_vol_desc)
#endif
    {
      goto error;
    }

  free_and_init (malloc_io_page_p);
  return to_vol_desc;

error:
  fileio_dismount (thread_p, to_vol_desc);
  fileio_unformat (thread_p, to_vol_label_p);
  if (malloc_io_page_p != NULL)
    {
      free_and_init (malloc_io_page_p);
    }

  return NULL_VOLDES;
}

/*
 * fileio_reset_volume () - Reset the recovery information (LSA) of all pages of given
 *                  volume with given reset_lsa
 *   return:
 *   vdes(in): Volume descriptor
 *   vlabel(in): Volume label
 *   npages(in): Number of pages of volume to reset
 *   reset_lsa(in): The reset recovery information LSA
 */
int
fileio_reset_volume (THREAD_ENTRY * thread_p, int vol_fd, const char *vlabel, DKNPAGES npages,
		     const LOG_LSA * reset_lsa_p)
{
  PAGEID page_id;
  FILEIO_PAGE *malloc_io_page_p;
  int success = NO_ERROR;
  bool skip_flush = false;

  malloc_io_page_p = (FILEIO_PAGE *) malloc (IO_PAGESIZE);
  if (malloc_io_page_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) IO_PAGESIZE);
      return ER_FAILED;
    }

  for (page_id = 0; page_id < npages; page_id++)
    {
      if (fileio_read (thread_p, vol_fd, malloc_io_page_p, page_id, IO_PAGESIZE) != NULL)
	{
	  fileio_set_page_lsa (malloc_io_page_p, reset_lsa_p, IO_PAGESIZE);

	  if (fileio_write_or_add_to_dwb (thread_p, vol_fd, malloc_io_page_p, page_id, IO_PAGESIZE, false) == NULL)
	    {
	      success = ER_FAILED;
	      break;
	    }
	}
      else
	{
	  success = ER_FAILED;
	  break;
	}
    }
  free_and_init (malloc_io_page_p);

#if !defined(CS_MODE)
  /* This also writes out the DWB copy of the header page before disk_format writes the final header page directly
   * (after restart, the page buffer does not use DWB for a volume with temporary purposes). */
  if (dwb_synchronize (thread_p, vol_fd, vlabel) != vol_fd)
    {
      success = ER_FAILED;
    }
  /* dwb_synchronize synchronizes only the volumes of the pages in DWB. Synchronize the pages written directly by
   * fileio_write_or_add_to_dwb. */
  else if (dwb_is_created () && pgbuf_is_temporary_purpose_volume (fileio_get_volume_id (vol_fd))
	   && fileio_synchronize (thread_p, vol_fd, vlabel, true) != vol_fd)
    {
      success = ER_FAILED;
    }
#else
  if (fileio_synchronize (thread_p, vol_fd, vlabel, true) != vol_fd)
    {
      success = ER_FAILED;
    }
#endif

  return success;
}

/*
 * fileio_mount () - Mount the volume associated with the given name and permanent
 *               identifier
 *   return: volume descriptor identifier on success, NULL_VOLDES on failure
 *   db_fullname(in): Name of the database where the volume belongs
 *   vlabel(in): Volume label
 *   volid(in): Permanent Volume identifier
 *   lockwait(in): Lock the volume from other Unix processes
 *   dosync(in): synchronize the writes on the volume ?
 */
int
fileio_mount (THREAD_ENTRY * thread_p, const char *db_full_name_p, const char *vol_label_p, VOLID vol_id, int lock_wait,
	      bool is_do_sync)
{
#if defined(WINDOWS)
  int vol_fd;
  int sh_flags;

#if !defined(CS_MODE)
  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLDES);

  /* Is volume already mounted ? */
  vol_fd = fileio_find_volume_descriptor_with_label (vol_label_p);
  if (vol_fd != NULL_VOLDES)
    {
      return vol_fd;
    }
#endif /* !CS_MODE */

  sh_flags = lock_wait > 0 ? _SH_DENYWR : _SH_DENYNO;

  vol_fd = _sopen (vol_label_p, _O_RDWR | _O_BINARY, sh_flags, 0600);
  if (vol_fd == NULL_VOLDES)
    {
      if (sh_flags == _SH_DENYWR && errno != ENOENT)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_LOCKED, 6, vol_label_p, db_full_name_p,
			       "-", 0, "-", "-");
	}
      else
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, vol_label_p);
	}
      return NULL_VOLDES;
    }

#if !defined(CS_MODE)
  /* Cache mounting information */
  if (fileio_cache (vol_id, vol_label_p, vol_fd, FILEIO_NOT_LOCKF) != vol_fd)
    {
      fileio_dismount (thread_p, vol_fd);
      return NULL_VOLDES;
    }
#endif /* !CS_MODE */

  return vol_fd;

#else /* WINDOWS */
  int vol_fd;
  int o_sync;
  FILEIO_LOCKF_TYPE lockf_type = FILEIO_NOT_LOCKF;
  bool is_do_wait;
  struct stat stat_buf;
  time_t last_modification_time = 0;
  off_t last_size = 0;

#if !defined(CS_MODE)
  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLDES);

  /* Is volume already mounted ? */
  vol_fd = fileio_find_volume_descriptor_with_label (vol_label_p);
  if (vol_fd != NULL_VOLDES)
    {
      return vol_fd;
    }
#endif /* !CS_MODE */

  o_sync = (is_do_sync != false) ? O_SYNC : 0;

  /* OPEN THE DISK VOLUME PARTITION OR FILE SIMULATED VOLUME */
start:
  vol_fd = fileio_open (vol_label_p, O_RDWR | o_sync, 0600);
  if (vol_fd == NULL_VOLDES)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, vol_label_p);
      return NULL_VOLDES;
    }

  is_do_wait = (lock_wait > 1) ? true : false;
  if (is_do_wait)
    {
      if (fstat (vol_fd, &stat_buf) != 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, vol_label_p);
	  fileio_close (vol_fd);
	  return NULL_VOLDES;
	}
      last_modification_time = stat_buf.st_mtime;
      last_size = stat_buf.st_size;
    }

#if _POSIX_C_SOURCE >= 200112L
  if (vol_id >= LOG_DBFIRST_VOLID && prm_get_integer_value (PRM_ID_DATA_FILE_ADVISE) != 0)
    {
      int advise_flag = 0;
      int advise_error;
      off_t amount = 0;		/* entire volume */
      switch (prm_get_integer_value (PRM_ID_DATA_FILE_ADVISE))
	{
	case 1:
	  advise_flag = POSIX_FADV_NORMAL;
	  break;
	case 2:
	  advise_flag = POSIX_FADV_SEQUENTIAL;
	  break;
	case 3:
	  advise_flag = POSIX_FADV_RANDOM;
	  break;
	case 4:
	  advise_flag = POSIX_FADV_NOREUSE;
	  break;
	case 5:
	  advise_flag = POSIX_FADV_WILLNEED;
	  break;
	case 6:
	  advise_flag = POSIX_FADV_DONTNEED;
	  break;
	}

      advise_error = posix_fadvise (vol_fd, 0, amount, advise_flag);
      if (advise_error != 0)
	{
	  /* posix_fadvise () returns the error number instead of setting errno */
	  errno = advise_error;
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, vol_label_p);
	  fileio_close (vol_fd);
	  return NULL_VOLDES;
	}
    }
#endif /* _POSIX_C_SOURCE >= 200112L */

  /* LOCK THE DISK */
  if (lock_wait != 0)
    {
      lockf_type = fileio_lock (db_full_name_p, vol_label_p, vol_fd, is_do_wait);
      if (lockf_type == FILEIO_NOT_LOCKF)
	{
	  /* Volume seems to be mounted by someone else */
	  fileio_close (vol_fd);
	  return NULL_VOLDES;
	}
      else if (lockf_type == FILEIO_LOCKF && is_do_wait == true)
	{
	  /* may need to reopen the file */
	  if (fstat (vol_fd, &stat_buf) != 0)
	    {
	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, vol_label_p);
	      fileio_dismount (thread_p, vol_fd);
	      return NULL_VOLDES;
	    }

	  if (last_modification_time != stat_buf.st_mtime || last_size != stat_buf.st_size)
	    {
	      /* somebody changed the file before the file lock was acquired */
	      fileio_dismount (thread_p, vol_fd);
	      goto start;
	    }
	}
    }

#if !defined(CS_MODE)
  /* Cache mounting information */
  if (fileio_cache (vol_id, vol_label_p, vol_fd, lockf_type) != vol_fd)
    {
      fileio_dismount (thread_p, vol_fd);
      return NULL_VOLDES;
    }
#endif /* !CS_MODE */

  if (prm_get_bool_value (PRM_ID_DBFILES_PROTECT) == true && vol_fd > 0)
    {
      fileio_set_permission (vol_label_p);
    }

  return vol_fd;
#endif /* WINDOWS */
}

/*
 * fileio_dismount () - Dismount the volume associated with the given volume
 *                  descriptor
 *   return: void
 *   vdes(in): Volume descriptor
 */
void
fileio_dismount (THREAD_ENTRY * thread_p, int vol_fd)
{
  const char *vlabel;
#if !defined(WINDOWS)
  FILEIO_LOCKF_TYPE lockf_type;
#endif /* !WINDOWS */
  /*
   * Make sure that all dirty pages of the volume are forced to disk. This
   * is needed since a close of a file and program exist, does not imply
   * that the dirty pages of the file (or files that the program opened) are
   * forced to disk.
   */
  vlabel = fileio_get_volume_label_by_fd (vol_fd, PEEK);

#if !defined(CS_MODE)
  (void) dwb_synchronize (thread_p, vol_fd, vlabel);
#else
  (void) fileio_synchronize (thread_p, vol_fd, vlabel, true);
#endif

#if !defined(WINDOWS)
  lockf_type = fileio_get_lockf_type (vol_fd);
  if (lockf_type != FILEIO_NOT_LOCKF)
    {
      fileio_unlock (vlabel, vol_fd, lockf_type);
    }
#endif /* !WINDOWS */

  fileio_close (vol_fd);

  /* Decache volume information even during errors */
  fileio_decache (thread_p, vol_fd);
}

/*
 * fileio_dismount_without_fsync () -
 *   return:
 *   vdes(in):
 */
void
fileio_dismount_without_fsync (THREAD_ENTRY * thread_p, int vol_fd)
{
#if !defined (WINDOWS)
  FILEIO_LOCKF_TYPE lockf_type;

  lockf_type = fileio_get_lockf_type (vol_fd);
  if (lockf_type != FILEIO_NOT_LOCKF)
    {
      fileio_unlock (fileio_get_volume_label_by_fd (vol_fd, PEEK), vol_fd, lockf_type);
    }
#endif /* !WINDOWS */

  fileio_close (vol_fd);

  /* Decache volume information even during errors */
  fileio_decache (thread_p, vol_fd);
}

static int
fileio_max_permanent_volumes (int index, int num_permanent_volums)
{
  if (index < (num_permanent_volums - 1) / FILEIO_VOLINFO_INCREMENT)
    {
      return FILEIO_VOLINFO_INCREMENT - 1;
    }
  else
    {
      return (num_permanent_volums - 1) % FILEIO_VOLINFO_INCREMENT;
    }
}

static int
fileio_min_temporary_volumes (int index, int num_temp_volums, int num_volinfo_array)
{
  if (index > (num_volinfo_array - 1 - (num_temp_volums - 1) / FILEIO_VOLINFO_INCREMENT))
    {
      return 0;
    }
  else
    {
      return FILEIO_VOLINFO_INCREMENT - 1 - (num_temp_volums - 1) % FILEIO_VOLINFO_INCREMENT;
    }
}

static FILEIO_SYSTEM_VOLUME_INFO *
fileio_traverse_system_volume (THREAD_ENTRY * thread_p, SYS_VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg)
{
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;
  int rv;

  rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);

  for (sys_vol_info_p = &fileio_Sys_vol_info_header.anchor;
       sys_vol_info_p != NULL && sys_vol_info_p->vdes != NULL_VOLDES; sys_vol_info_p = sys_vol_info_p->next)
    {
      if ((*apply_function) (thread_p, sys_vol_info_p, arg) == true)
	{
	  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
	  return sys_vol_info_p;
	}
    }
  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);

  return NULL;
}

static FILEIO_VOLUME_INFO *
fileio_traverse_permanent_volume (THREAD_ENTRY * thread_p, VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg)
{
  int i, j, max_j;
  FILEIO_VOLUME_HEADER *header_p;
  FILEIO_VOLUME_INFO *vol_info_p;

  header_p = &fileio_Vol_info_header;

  for (i = 0; i <= (header_p->next_perm_volid - 1) / FILEIO_VOLINFO_INCREMENT; i++)
    {
      max_j = fileio_max_permanent_volumes (i, header_p->next_perm_volid);

      for (j = 0; j <= max_j; j++)
	{
	  vol_info_p = &header_p->volinfo[i][j];
	  if ((*apply_function) (thread_p, vol_info_p, arg) == true)
	    {
	      return vol_info_p;
	    }
	}
    }

  return NULL;
}

static FILEIO_VOLUME_INFO *
fileio_reverse_traverse_permanent_volume (THREAD_ENTRY * thread_p, VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg)
{
  int i, j, max_j;
  FILEIO_VOLUME_HEADER *header_p;
  FILEIO_VOLUME_INFO *vol_info_p;

  header_p = &fileio_Vol_info_header;

  for (i = (header_p->next_perm_volid - 1) / FILEIO_VOLINFO_INCREMENT; i >= 0; i--)
    {
      max_j = fileio_max_permanent_volumes (i, header_p->next_perm_volid);

      for (j = max_j; j >= 0; j--)
	{
	  vol_info_p = &header_p->volinfo[i][j];
	  if ((*apply_function) (thread_p, vol_info_p, arg) == true)
	    {
	      return vol_info_p;
	    }
	}
    }

  return NULL;
}

static FILEIO_VOLUME_INFO *
fileio_traverse_temporary_volume (THREAD_ENTRY * thread_p, VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg)
{
  int i, j, min_j, num_temp_vols;
  FILEIO_VOLUME_HEADER *header_p;
  FILEIO_VOLUME_INFO *vol_info_p;

  header_p = &fileio_Vol_info_header;
  num_temp_vols = LOG_MAX_DBVOLID - header_p->next_temp_volid;

  for (i = header_p->num_volinfo_array - 1;
       i > (header_p->num_volinfo_array - 1
	    - (num_temp_vols + FILEIO_VOLINFO_INCREMENT - 1) / FILEIO_VOLINFO_INCREMENT); i--)
    {
      min_j = fileio_min_temporary_volumes (i, num_temp_vols, header_p->num_volinfo_array);

      for (j = FILEIO_VOLINFO_INCREMENT - 1; j >= min_j; j--)
	{
	  vol_info_p = &header_p->volinfo[i][j];
	  if ((*apply_function) (thread_p, vol_info_p, arg) == true)
	    {
	      return vol_info_p;
	    }
	}
    }

  return NULL;
}

static FILEIO_VOLUME_INFO *
fileio_reverse_traverse_temporary_volume (THREAD_ENTRY * thread_p, VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg)
{
  int i, j, min_j, num_temp_vols;
  FILEIO_VOLUME_HEADER *header_p;
  FILEIO_VOLUME_INFO *vol_info_p;

  header_p = &fileio_Vol_info_header;
  num_temp_vols = (LOG_MAX_DBVOLID) - header_p->next_temp_volid;

  for (i = (header_p->num_volinfo_array - ((num_temp_vols + FILEIO_VOLINFO_INCREMENT - 1) / FILEIO_VOLINFO_INCREMENT));
       i < header_p->num_volinfo_array; i++)
    {
      min_j = fileio_min_temporary_volumes (i, num_temp_vols, header_p->num_volinfo_array);

      for (j = min_j; j < FILEIO_VOLINFO_INCREMENT; j++)
	{
	  vol_info_p = &header_p->volinfo[i][j];
	  if ((*apply_function) (thread_p, vol_info_p, arg) == true)
	    {
	      return vol_info_p;
	    }
	}
    }

  return NULL;
}

static bool
fileio_dismount_volume (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * ignore_arg)
{
  return fileio_dismount_volume_internal (thread_p, vol_info_p, true);
}

/*
 * fileio_dismount_temporary_volume () - Dismount a temporary volume without synchronizing it
 *   return: false (continue the traversal)
 *
 * Note: Temporary volumes are removed at the next restart, so their contents are never needed on disk.
 */
static bool
fileio_dismount_temporary_volume (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * ignore_arg)
{
  return fileio_dismount_volume_internal (thread_p, vol_info_p, false);
}

static bool
fileio_dismount_volume_internal (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, bool sync)
{
  if (vol_info_p->vdes != NULL_VOLDES)
    {
      if (sync)
	{
#if !defined(CS_MODE)
	  (void) dwb_synchronize (thread_p, vol_info_p->vdes, vol_info_p->vlabel);
#else
	  (void) fileio_synchronize (thread_p, vol_info_p->vdes, vol_info_p->vlabel, true);
#endif
	}

#if !defined(WINDOWS)
      if (vol_info_p->lockf_type != FILEIO_NOT_LOCKF)
	{
	  fileio_unlock (vol_info_p->vlabel, vol_info_p->vdes, vol_info_p->lockf_type);
	}
#endif /* !WINDOWS */

      fileio_close (vol_info_p->vdes);
    }

#if defined(WINDOWS) && defined(SERVER_MODE)
  pthread_mutex_destroy (&vol_info_p->vol_mutex);
#endif /* WINDOWS && SERVER_MODE */

  return false;
}

/*
 * fileio_dismount_all () - Dismount all mounted volumes
 *   return: void
 */
void
fileio_dismount_all (THREAD_ENTRY * thread_p)
{
  FILEIO_SYSTEM_VOLUME_HEADER *sys_header_p;
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p, *tmp_sys_vol_info_p;
  FILEIO_VOLUME_HEADER *vol_header_p;
  int i, num_perm_vols, num_temp_vols;
  int rv;
  APPLY_ARG ignore_arg = { 0 };

  /* First, traverse sys volumes */
  sys_header_p = &fileio_Sys_vol_info_header;
  rv = pthread_mutex_lock (&sys_header_p->mutex);

  for (sys_vol_info_p = &sys_header_p->anchor; sys_vol_info_p != NULL;)
    {
      if (sys_vol_info_p->vdes != NULL_VOLDES)
	{
	  /* System volume. No need to sync DWB. */
	  (void) fileio_synchronize (thread_p, sys_vol_info_p->vdes, sys_vol_info_p->vlabel, true);

#if !defined(WINDOWS)
	  if (sys_vol_info_p->lockf_type != FILEIO_NOT_LOCKF)
	    {
	      fileio_unlock (sys_vol_info_p->vlabel, sys_vol_info_p->vdes, sys_vol_info_p->lockf_type);
	    }
#endif /* !WINDOWS */

	  fileio_close (sys_vol_info_p->vdes);
	}

      tmp_sys_vol_info_p = sys_vol_info_p;
      sys_vol_info_p = sys_vol_info_p->next;
      if (tmp_sys_vol_info_p != &sys_header_p->anchor)
	{
#if defined(SERVER_MODE) && defined(WINDOWS)
	  pthread_mutex_destroy (&tmp_sys_vol_info_p->sysvol_mutex);

#endif /* WINDOWS */
	  fileio_free_system_volume_info (tmp_sys_vol_info_p);
	}
    }

  pthread_mutex_unlock (&sys_header_p->mutex);

  /* Second, traverse perm/temp volumes */
  vol_header_p = &fileio_Vol_info_header;
  rv = pthread_mutex_lock (&vol_header_p->mutex);
  num_perm_vols = vol_header_p->next_perm_volid;

  (void) fileio_traverse_permanent_volume (thread_p, fileio_dismount_volume, &ignore_arg);

  vol_header_p->max_perm_vols = 0;
  vol_header_p->next_perm_volid = 0;

  num_temp_vols = LOG_MAX_DBVOLID - vol_header_p->next_temp_volid;

  (void) fileio_traverse_temporary_volume (thread_p, fileio_dismount_temporary_volume, &ignore_arg);

  vol_header_p->max_temp_vols = 0;
  vol_header_p->next_temp_volid = LOG_MAX_DBVOLID;

  if (vol_header_p->volinfo != NULL)
    {
      for (i = 0; i <= (VOLID_MAX - 1) / FILEIO_VOLINFO_INCREMENT; i++)
	{
	  if (vol_header_p->volinfo[i] != NULL)
	    {
	      free_and_init (vol_header_p->volinfo[i]);
	    }

	}
    }

  free_and_init (vol_header_p->volinfo);

  pthread_mutex_unlock (&vol_header_p->mutex);
}

/*
 * fileio_map_mounted () - Map over the data volumes
 *   return:
 *   fun(in): Function to call on volid and args
 *   args(in): argumemts for fun
 *
 * Note : Map over all data volumes (i.e., the log volumes are skipped),
 *        by calling the given function on every volume. If the function
 *        returns false the mapping is stopped.
 */
bool
fileio_map_mounted (THREAD_ENTRY * thread_p, bool (*fun) (THREAD_ENTRY * thread_p, VOLID vol_id, void *args),
		    void *args)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  FILEIO_VOLUME_HEADER *header_p;
  int i, j, max_j, min_j, num_temp_vols;

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (false);

  header_p = &fileio_Vol_info_header;
  for (i = 0; i <= (header_p->next_perm_volid - 1) / FILEIO_VOLINFO_INCREMENT; i++)
    {
      max_j = fileio_max_permanent_volumes (i, header_p->next_perm_volid);

      for (j = 0; j <= max_j; j++)
	{
	  vol_info_p = &header_p->volinfo[i][j];
	  if (vol_info_p->vdes != NULL_VOLDES)
	    {
	      if (((*fun) (thread_p, vol_info_p->volid, args)) == false)
		{
		  return false;
		}
	    }
	}
    }

  num_temp_vols = LOG_MAX_DBVOLID - header_p->next_temp_volid;
  for (i = header_p->num_volinfo_array - 1;
       i > (header_p->num_volinfo_array - 1
	    - (num_temp_vols + FILEIO_VOLINFO_INCREMENT - 1) / FILEIO_VOLINFO_INCREMENT); i--)
    {
      min_j = fileio_min_temporary_volumes (i, num_temp_vols, header_p->num_volinfo_array);

      for (j = FILEIO_VOLINFO_INCREMENT - 1; j >= min_j; j--)
	{
	  vol_info_p = &header_p->volinfo[i][j];
	  if (vol_info_p->vdes != NULL_VOLDES)
	    {
	      if (((*fun) (thread_p, vol_info_p->volid, args)) == false)
		{
		  return false;
		}
	    }
	}
    }

  return true;
}

static bool
fileio_is_volume_descriptor_equal (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg)
{
  if (vol_info_p->vdes == NULL_VOLDES)
    {
      return false;
    }
  return (vol_info_p->vdes == arg->vdes);
}

static bool
fileio_is_volume_id_equal (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg)
{
  if (vol_info_p->volid == NULL_VOLID)
    {
      return false;
    }
  return (vol_info_p->volid == arg->vol_id);
}

static bool
fileio_is_volume_id_gt (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg)
{
  if (vol_info_p->volid == NULL_VOLID)
    {
      return false;
    }
  return (vol_info_p->volid > arg->vol_id);
}

static bool
fileio_is_volume_id_lt (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg)
{
  if (vol_info_p->volid == NULL_VOLID)
    {
      return false;
    }
  return (vol_info_p->volid < arg->vol_id);
}

static FILEIO_SYSTEM_VOLUME_INFO *
fileio_find_system_volume (THREAD_ENTRY * thread_p, SYS_VOLINFO_APPLY_FN apply_function, APPLY_ARG * arg)
{
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;

  for (sys_vol_info_p = &fileio_Sys_vol_info_header.anchor;
       sys_vol_info_p != NULL && sys_vol_info_p->vdes != NULL_VOLDES; sys_vol_info_p = sys_vol_info_p->next)
    {
      if ((*apply_function) (thread_p, sys_vol_info_p, arg) == true)
	{
	  return sys_vol_info_p;
	}
    }

  return NULL;
}

static bool
fileio_is_system_volume_descriptor_equal (THREAD_ENTRY * thread_p, FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p,
					  APPLY_ARG * arg)
{
  return (sys_vol_info_p->vdes == arg->vdes);
}

static bool
fileio_is_system_volume_id_equal (THREAD_ENTRY * thread_p, FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p, APPLY_ARG * arg)
{
  return (sys_vol_info_p->volid == arg->vol_id);
}

static bool
fileio_is_system_volume_label_equal (THREAD_ENTRY * thread_p, FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p,
				     APPLY_ARG * arg)
{
  return (util_compare_filepath (sys_vol_info_p->vlabel, arg->vol_label) == 0);
}

/*
 * fileio_page_hexa_dump () - Hexa dump the page.
 *   return: nothing.
 *   data(in): source data to dump
 *   length(in): The length of the data.
 */
void
fileio_page_hexa_dump (const char *src_data, int length)
{
  char *log_block_string, *dest_ptr;
  const size_t size = length * 4;
  int line_no, i;

  dest_ptr = log_block_string = (char *) malloc (size);
  if (log_block_string == NULL)
    {
      return;
    }

  for (i = 0, line_no = 0; i < length; i++, src_data++)
    {
      if (i % 32 == 0)
	{
	  dest_ptr += sprintf (dest_ptr, "\n%05d: ", line_no++);
	}

      dest_ptr += sprintf (dest_ptr, "%02X ", (unsigned char) (*src_data));
    }

  dest_ptr += sprintf (dest_ptr, "\n");

  assert ((size_t) (dest_ptr - log_block_string) < size);

  er_log_debug (ARG_FILE_LINE, "fileio_page_hexa_dump: data = %s\n", log_block_string);

  free_and_init (log_block_string);
}

#if !defined (WINDOWS)
/*
 * pwrite_write_with_injected_fault () - Write buffer to file descriptor with fault injection.
 *   return:
 *   thread_p(in): thread entry
 *   fd(in): file descriptor
 *   buf(in):  buffer to write
 *   count(in): count bytes to write
 *   offset(in): offset into file
 */
static ssize_t
pwrite_with_injected_fault (THREAD_ENTRY * thread_p, int fd, const void *buf, size_t count, off_t offset)
{
  static bool init = false;
  const int mod_factor = 25000;
  const int block_size = 4096;
  int count_blocks;
  ssize_t r, written_nbytes;
  off_t unit_offset;
  bool fi_partial_write1_on, fi_partial_write2_on;

  if (init == false)
    {
      srand ((unsigned int) time (NULL));
      init = true;
    }

  fi_partial_write1_on = FI_INSERTED (FI_TEST_FILE_IO_WRITE_PARTS1);
  fi_partial_write2_on = FI_INSERTED (FI_TEST_FILE_IO_WRITE_PARTS2);

  if ((fi_partial_write1_on || fi_partial_write2_on) && ((rand () % mod_factor) == 0))
    {
      // simulate partial write
      count_blocks = count / block_size;
      written_nbytes = 0;
      for (int i = 0; i < count_blocks; i++)
	{
	  if (fi_partial_write1_on)
	    {
	      unit_offset = i * block_size;
	    }
	  else
	    {
	      // reverse order
	      unit_offset = ((count_blocks - 1) - i) * block_size;
	    }

	  r = pwrite (fd, ((char *) buf) + unit_offset, block_size, offset + unit_offset);
	  written_nbytes += r;
	  if (r != block_size)
	    {
	      return written_nbytes;
	    }

	  // randomly exits to remain page is partially written
	  if ((rand () % count_blocks - 1) == 0)
	    {
	      char msg[1024];
	      char *vlabel;

	      vlabel = fileio_get_volume_label_by_fd (fd, PEEK);
	      sprintf (msg, "fault injected to write a page to offset (%ld) of '%s'\n", offset,
		       vlabel ? vlabel : "unknown volume");
	      er_print_callstack (ARG_FILE_LINE, "FAULT INJECTION: RANDOM EXIT\n");
	      er_set (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_FAILED_ASSERTION, 1, msg);

	      // exit handler
	      (void) fileio_synchronize (thread_p, fd, vlabel, false);

#if !defined(NDEBUG)
	      if (prm_get_bool_value (PRM_ID_ER_LOG_DEBUG))
		{
		  fileio_page_hexa_dump ((const char *) buf, count);

#if defined (SERVER_MODE) || defined (SA_MODE)
		  /* Verify page correctness before the crash, for proper recovery purpose. */
		  if (fileio_is_permanent_volume_descriptor (thread_p, fd))
		    {
		      /* Permanent data volume. */
		      int error_code;
		      bool is_page_corrupted;

		      error_code = fileio_page_check_corruption (thread_p, (FILEIO_PAGE *) buf, &is_page_corrupted);
		      assert (error_code == NO_ERROR && is_page_corrupted == false);
		    }
		  else
		    {
		      /* sys volume ? */
		      int rv;
		      FILEIO_SYSTEM_VOLUME_INFO *sys_volinfo;
		      APPLY_ARG arg = { 0 };

		      rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
		      arg.vdes = fd;
		      sys_volinfo =
			fileio_find_system_volume (thread_p, fileio_is_system_volume_descriptor_equal, &arg);
		      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
		      if (sys_volinfo)
			{
			  logpb_debug_check_log_page (thread_p, (void *) buf);
			}
		    }
#endif /* defined (SERVER_MODE) || (SA_MODE) */
		}

#endif /* defined (NDEBUG) */
	      // exit
	      _exit (0);
	    }
	}

      return written_nbytes;
    }

  return pwrite (fd, buf, count, offset);
}
#endif

#if defined(HPUX) && !defined(IA64)
/*
 * pread () -
 *   return:
 *   fd(in):
 *   buf(in):
 *   nbytes(in):
 *   offset(in):
 *
 * Note: Like HP-UX 11, the positioned I/O may not directly available in some
 *       systems. In that case, use the following simulated positioned I/O
 *       routines.
 */
ssize_t
pread (int fd, void *buf, size_t nbytes, off_t offset)
{
  struct aiocb io;
  const struct aiocb *list[1];
  int err;

  io.aio_fildes = fd;
  io.aio_offset = offset;
  io.aio_buf = buf;
  io.aio_nbytes = nbytes;
  io.aio_reqprio = 0;
  io.aio_sigevent.sigev_notify = SIGEV_NONE;

  err = aio_read (&io);		/* atomically reads at offset */
  if (err != 0)
    {
      return (err);
    }

  list[0] = &io;

  err = aio_suspend (list, 1, NULL);	/* wait for IO to complete */
  if (err != 0)
    {
      return (err);
    }

  return aio_return (&io);
}

/*
 * pwrite () -
 *   return:
 *   fd(in):
 *   buf(in):
 *   nbytes(in):
 *   offset(in):
 */
ssize_t
pwrite (int fd, const void *buf, size_t nbytes, off_t offset)
{
  struct aiocb io;
  const struct aiocb *list[1];
  int err;

  io.aio_fildes = fd;
  io.aio_offset = offset;
  io.aio_buf = buf;
  io.aio_nbytes = nbytes;
  io.aio_reqprio = 0;
  io.aio_sigevent.sigev_notify = SIGEV_NONE;

  err = aio_write (&io);	/* atomically writes at offset */
  if (err != 0)
    {
      return (err);
    }

  list[0] = &io;

  err = aio_suspend (list, 1, NULL);	/* wait for IO to complete */
  if (err != 0)
    {
      return (err);
    }

  return aio_return (&io);
}
#elif defined(WINDOWS) && defined(SERVER_MODE)
/*
 * fileio_get_volume_mutex () - FIND VOLUME MUTEX GIVEN DESCRIPTOR
 *   return: I/O volume mutex
 *   vdes(in): Volume descriptor
 */
static pthread_mutex_t *
fileio_get_volume_mutex (THREAD_ENTRY * thread_p, int vdes)
{
  FILEIO_VOLUME_INFO *volinfo;
  FILEIO_SYSTEM_VOLUME_INFO *sys_volinfo;
  int rv;
  APPLY_ARG arg = { 0 };

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL);

  /* perm/temp volume ? */

  arg.vdes = vdes;
  volinfo = fileio_traverse_permanent_volume (thread_p, fileio_is_volume_descriptor_equal, &arg);
  if (volinfo)
    {
      return &volinfo->vol_mutex;
    }

  arg.vdes = vdes;
  volinfo = fileio_traverse_temporary_volume (thread_p, fileio_is_volume_descriptor_equal, &arg);
  if (volinfo)
    {
      return &volinfo->vol_mutex;
    }

  /* sys volume ? */
  rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);

  arg.vdes = vdes;
  sys_volinfo = fileio_find_system_volume (thread_p, fileio_is_system_volume_descriptor_equal, &arg);
  if (sys_volinfo)
    {
      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
      return &sys_volinfo->sysvol_mutex;
    }

  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
  return NULL;
}
#endif /* WINDOWS && SERVER_MODE */

/*
 * fileio_os_read () - helper for fileio_read
 *   return: the number of bytes read is returned. On error, error code.
 *   vol_fd(in): Volume descriptor
 *   io_page_p(out): Address where content of page is stored. Must be of page_size long
 *   count(in): the number of bytes to be read
 *   offset(in): starting file offset
 */
static ssize_t
fileio_os_read (THREAD_ENTRY * thread_p, int vol_fd, void *io_page_p, size_t count, off_t offset)
{
#if !defined (SERVER_MODE)
  /* Locate the desired page */
  if (lseek (vol_fd, offset, SEEK_SET) != offset)
    {
      return ER_FAILED;
    }

  /* Read the desired page */
  return read (vol_fd, io_page_p, count);
#elif defined (WINDOWS)
  // TODO: replace it with ReadFile
  ssize_t nbytes;
  int rv;
  pthread_mutex_t *io_mutex;
  static pthread_mutex_t io_mutex_instance = PTHREAD_MUTEX_INITIALIZER;

  io_mutex = fileio_get_volume_mutex (thread_p, vol_fd);
  if (io_mutex == NULL)
    {
      io_mutex = &io_mutex_instance;
    }

  rv = pthread_mutex_lock (io_mutex);
  if (rv != 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_PTHREAD_MUTEX_LOCK, 0);
      return ER_FAILED;
    }

  /* Locate the desired page */
  if (lseek (vol_fd, offset, SEEK_SET) != offset)
    {
      pthread_mutex_unlock (io_mutex);
      return ER_FAILED;
    }

  /* Read the desired page */
  nbytes = read (vol_fd, io_page_p, (unsigned int) count);
  if (pthread_mutex_unlock (io_mutex) != 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_PTHREAD_MUTEX_UNLOCK, 0);
      return ER_FAILED;
    }

  return nbytes;
#else /* WINDOWS */
  return pread (vol_fd, io_page_p, count, offset);
#endif
}

/*
 * fileio_read () - READ A PAGE FROM DISK
 *   return:
 *   vol_fd(in): Volume descriptor
 *   io_page_p(out): Address where content of page is stored. Must be of page_size long
 *   page_id(in): Page identifier
 *   page_size(in): Page size
 *
 * Note: Read the content of the page described by page_id onto the
 *       given io_page_p buffer. The io_page_p must be page_size long.
 */

void *
fileio_read (THREAD_ENTRY * thread_p, int vol_fd, void *io_page_p, PAGEID page_id, size_t page_size)
{
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif
  off_t offset = FILEIO_GET_FILE_SIZE (page_size, page_id);
  ssize_t nbytes;
  bool is_retry = true;

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  while (is_retry == true)
    {
      is_retry = false;

      nbytes = fileio_os_read (thread_p, vol_fd, io_page_p, page_size, offset);
      if (nbytes != (ssize_t) page_size)
	{
	  if (nbytes == 0)
	    {
	      /* This is an end of file. We are trying to read beyond the allocated disk space */
	      er_set (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_PB_BAD_PAGEID, 2, page_id,
		      fileio_get_volume_label_by_fd (vol_fd, PEEK));
	      return NULL;
	    }

	  if (errno == EINTR)
	    {
	      is_retry = true;
	    }
	  else
	    {
	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, page_id,
				   fileio_get_volume_label_by_fd (vol_fd, PEEK));
	      return NULL;
	    }
	}
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }

  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  perfmon_inc_stat (thread_p, PSTAT_FILE_NUM_IOREADS);
  return io_page_p;
}

/*
 * fileio_write_or_add_to_dwb () - Write a page to disk if DWb disabled, otherwise add it to DWB
 *   return: io_page_p on success, NULL on failure
 *   vol_fd(in): Volume descriptor
 *   io_page_p(in): In-memory address where the current content of page resides
 *   page_id(in): Page identifier
 *   page_size(in): Page size
 *   ensure_metadata(in): Include metadata when syncing.
 *
 */
void *
fileio_write_or_add_to_dwb (THREAD_ENTRY * thread_p, int vol_fd, FILEIO_PAGE * io_page_p, PAGEID page_id,
			    size_t page_size, bool ensure_metadata)
{
#if !defined (CS_MODE)
  bool skip_flush = false;
  DWB_SLOT *p_dwb_slot = NULL;
  VPID vpid;
  FILEIO_VOLUME_INFO *vol_info_p;
  APPLY_ARG arg = { 0 };
  int error_code;
  FILEIO_WRITE_MODE write_mode;
  bool is_temp_purpose = false;

  assert (vol_fd != NULL_VOLDES && io_page_p != NULL);

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL);

  arg.vdes = vol_fd;
  vol_info_p = fileio_traverse_permanent_volume (thread_p, fileio_is_volume_descriptor_equal, &arg);

  skip_flush = dwb_is_created ();
  if (!skip_flush)
    {
      /* Volumes with temporary purposes are not synchronized by the compensating synchronization of the permanent
       * volumes (fileio_synchronize_all), so their writes must not count toward it either. */
      if (vol_info_p != NULL)
	{
	  is_temp_purpose = pgbuf_is_temporary_purpose_volume (vol_info_p->volid);
	}
      else
	{
	  is_temp_purpose = fileio_is_temporary_volume_descriptor (thread_p, vol_fd);
	}
    }
  else
    {
      if (vol_info_p)
	{
	  /* Permanent volumes - uses DWB. */
	  VPID_SET (&vpid, vol_info_p->volid, page_id);

	  io_page_p->prv.volid = vol_info_p->volid;
	  io_page_p->prv.pageid = page_id;

	  /* The pages of a volume with temporary purposes are not used by recovery, so they are written directly by
	   * the same rule as the page buffer (see pgbuf_bcb_flush_with_wal; false until the database is restarted).
	   * Unlike the page buffer, this function still puts the header page to DWB. The caller must synchronize the
	   * volume after writing such pages, since DWB synchronizes only the volumes of its own pages
	   * (see fileio_reset_volume). */
	  if (page_id == DISK_VOLHEADER_PAGE || !pgbuf_is_temporary_purpose_volume (vol_info_p->volid))
	    {
	      error_code = dwb_add_page (thread_p, io_page_p, &vpid, ensure_metadata, &p_dwb_slot);
	      if (error_code != NO_ERROR)
		{
		  return NULL;
		}
	      else if (p_dwb_slot != NULL)
		{
		  /* The page was successfully added to DWB. It will be written later. */
		  return io_page_p;
		}
	    }

	  /* DWB disabled or temporary purpose page, write the page. */
	}
      /* Not permanent volume - write the page. */
    }

  write_mode = (skip_flush || is_temp_purpose) ? FILEIO_WRITE_NO_COMPENSATE_WRITE : FILEIO_WRITE_DEFAULT_WRITE;

  return fileio_write (thread_p, vol_fd, io_page_p, page_id, page_size, write_mode);
#else
  return fileio_write (thread_p, vol_fd, io_page_p, page_id, page_size, FILEIO_WRITE_DEFAULT_WRITE);
#endif
}

/*
 * fileio_os_write () - helper for fileio_write
 *   return: the number of bytes written is returned. On error, error code.
 *   vol_fd(in): Volume descriptor
 *   io_page_p(in): In-memory address where the current content of page resides
 *   count(in): the number of bytes to be written
 *   offset(in): starting file offset
 *
 */
static ssize_t
fileio_os_write (THREAD_ENTRY * thread_p, int vol_fd, void *io_page_p, size_t count, off_t offset)
{
#if !defined (SERVER_MODE)
  if (lseek (vol_fd, offset, SEEK_SET) != offset)
    {
      return ER_FAILED;
    }

  /* write the page */
  return write (vol_fd, io_page_p, count);
#elif defined (WINDOWS)
  // TODO: replace it with WriteFile
  int rv, nbytes;
  pthread_mutex_t *io_mutex;
  static pthread_mutex_t io_mutex_instance = PTHREAD_MUTEX_INITIALIZER;

  io_mutex = fileio_get_volume_mutex (thread_p, vol_fd);
  if (io_mutex == NULL)
    {
      io_mutex = &io_mutex_instance;
    }

  rv = pthread_mutex_lock (io_mutex);
  if (rv != 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_PTHREAD_MUTEX_LOCK, 0);
      return ER_FAILED;
    }

  if (lseek (vol_fd, offset, SEEK_SET) != offset)
    {
      pthread_mutex_unlock (io_mutex);
      return ER_FAILED;
    }

  /* write the page */
  nbytes = write (vol_fd, io_page_p, (unsigned int) count);

  pthread_mutex_unlock (io_mutex);

  return (ssize_t) nbytes;
#elif defined (NDEBUG)
  /* release mode */
  return pwrite (vol_fd, io_page_p, count, offset);
#else
  /* server debugging mode */
  return pwrite_with_injected_fault (thread_p, vol_fd, io_page_p, count, offset);
#endif
}

/*
 * fileio_write () - WRITE A PAGE TO DISK
 *   return: io_page_p on success, NULL on failure
 *   vol_fd(in): Volume descriptor
 *   io_page_p(in): In-memory address where the current content of page resides
 *   page_id(in): Page identifier
 *   page_size(in): Page size
 *   write_mode(in): FILEIO_WRITE_NO_COMPENSATE_WRITE skips page flush
 *
 * Note:  Write the content of the page described by page_id to disk. The content of the page is stored onto io_page_p
 *        buffer which is page_size long.
 */
void *
fileio_write (THREAD_ENTRY * thread_p, int vol_fd, void *io_page_p, PAGEID page_id, size_t page_size,
	      FILEIO_WRITE_MODE write_mode)
{
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif
  ssize_t nbytes_written;
  off_t offset = FILEIO_GET_FILE_SIZE (page_size, page_id);
  bool is_retry = true;

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  while (is_retry == true)
    {
      is_retry = false;

      nbytes_written = fileio_os_write (thread_p, vol_fd, io_page_p, page_size, offset);
      if (nbytes_written != (ssize_t) page_size)
	{
	  if (errno == EINTR)
	    {
	      is_retry = true;
	    }
	  else if (errno == ENOSPC)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE_OUT_OF_SPACE, 2, page_id,
		      fileio_get_volume_label_by_fd (vol_fd, PEEK));

#if defined (SERVER_MODE) && !defined (WINDOWS)
	      syslog (LOG_ALERT, "[CUBRID] %s () at %s:%d %m", __func__, __FILE__, __LINE__);
#endif
	      return NULL;
	    }
	  else
	    {
	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE, 2, page_id,
				   fileio_get_volume_label_by_fd (vol_fd, PEEK));
	      return NULL;
	    }
	}
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }

  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  if (write_mode == FILEIO_WRITE_DEFAULT_WRITE)
    {
      fileio_compensate_flush (thread_p, vol_fd, 1);
    }

  perfmon_inc_stat (thread_p, PSTAT_FILE_NUM_IOWRITES);

  return io_page_p;
}

/*
 * fileio_read_pages () -
 */
void *
fileio_read_pages (THREAD_ENTRY * thread_p, int vol_fd, char *io_pages_p, PAGEID page_id, int num_pages,
		   size_t page_size)
{
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif
  off_t offset;
  ssize_t nbytes_read;
  size_t nbytes_to_be_read;

  assert (num_pages > 0);

  offset = FILEIO_GET_FILE_SIZE (page_size, page_id);
  nbytes_to_be_read = ((size_t) page_size) * ((size_t) num_pages);

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  while (nbytes_to_be_read > 0)
    {
      nbytes_read = fileio_os_read (thread_p, vol_fd, io_pages_p, nbytes_to_be_read, offset);
      if (nbytes_read <= 0)
	{
	  if (nbytes_read == 0)
	    {
	      return NULL;
	    }

	  switch (errno)
	    {
	    case EINTR:
	    case EAGAIN:
	      continue;
#if !defined(WINDOWS)
	    case EOVERFLOW:
	      return NULL;
#endif /* !WINDOWS */
	    default:
	      {
		er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, page_id,
				     fileio_get_volume_label_by_fd (vol_fd, PEEK));
		return NULL;
	      }
	    }
	}

      offset += nbytes_read;
      io_pages_p += nbytes_read;
      nbytes_to_be_read -= nbytes_read;
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }

  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  perfmon_inc_stat (thread_p, PSTAT_FILE_NUM_IOREADS);
  return io_pages_p;
}

/*
 * fileio_write_pages () - write the content of several contiguous pages to disk
 *   return: io_page_p on success, NULL on failure
 *   thread_p(in): Thread entry
 *   vol_fd(in): Volume descriptor
 *   io_page_p(in): In-memory address where the pages resides
 *   page_id(in): First page identifier
 *   num_pages(in): Number of pages to flush
 *   page_size(in): Page size
 *   write_mode(in): FILEIO_WRITE_NO_COMPENSATE_WRITE skips page flush
 */
void *
fileio_write_pages (THREAD_ENTRY * thread_p, int vol_fd, char *io_pages_p, PAGEID page_id, int num_pages,
		    size_t page_size, FILEIO_WRITE_MODE write_mode)
{
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif
  off_t offset;
  ssize_t nbytes_written;
  size_t nbytes_to_be_written;

  assert (num_pages > 0);

  offset = FILEIO_GET_FILE_SIZE (page_size, page_id);
  nbytes_to_be_written = ((size_t) page_size) * ((size_t) num_pages);

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  while (nbytes_to_be_written > 0)
    {
      nbytes_written = fileio_os_write (thread_p, vol_fd, io_pages_p, nbytes_to_be_written, offset);
      if (nbytes_written <= 0)
	{
	  if (nbytes_written == 0)
	    {
	      return NULL;
	    }

	  switch (errno)
	    {
	    case EINTR:
	    case EAGAIN:
	      continue;
#if !defined(WINDOWS)
	    case EOVERFLOW:
	      return NULL;
#endif /* !WINDOWS */
	    case ENOSPC:
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE_OUT_OF_SPACE, 2, page_id,
		      fileio_get_volume_label_by_fd (vol_fd, PEEK));
	      return NULL;
	    default:
	      {
		er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE, 2, page_id,
				     fileio_get_volume_label_by_fd (vol_fd, PEEK));
		return NULL;
	      }
	    }
	}

      offset += nbytes_written;
      io_pages_p += nbytes_written;
      nbytes_to_be_written -= nbytes_written;
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }

  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  if (write_mode == FILEIO_WRITE_DEFAULT_WRITE)
    {
      fileio_compensate_flush (thread_p, vol_fd, num_pages);
    }

  perfmon_add_stat (thread_p, PSTAT_FILE_NUM_IOWRITES, num_pages);
  return io_pages_p;
}

/*
 * fileio_writev () - WRITE A SET OF CONTIGUOUS PAGES TO DISK
 *   return: io_pgptr on success, NULL on failure
 *   vol_fd(in): Volume descriptor
 *   arrayof_io_pgptr(in): An array address to address where the current content of pages reside
 *   start_page_id(in): Page identifier of first page
 *   npages(in): Number of consecutive pages
 *   page_size(in): Page size
 *
 * Note: Write the content of the consecutive pages described by start_pageid to disk. The content of the pages are
 *       address by the io_pgptr array. Each io_pgptr buffer is page size long.
 *
 *            io_pgptr[0]  -->> start_pageid
 *            io_pgptr[1]  -->> start_pageid + 1
 *                        ...
 *            io_pgptr[npages - 1] -->> start_pageid + npages - 1
 */
void *
fileio_writev (THREAD_ENTRY * thread_p, int vol_fd, void **io_page_array, PAGEID start_page_id, DKNPAGES npages,
	       size_t page_size)
{
  int i;
  FILEIO_WRITE_MODE write_mode = FILEIO_WRITE_DEFAULT_WRITE;

#if !defined (CS_MODE)
  write_mode = dwb_is_created () == true ? FILEIO_WRITE_NO_COMPENSATE_WRITE : FILEIO_WRITE_DEFAULT_WRITE;
#endif

  for (i = 0; i < npages; i++)
    {
      if (fileio_write (thread_p, vol_fd, io_page_array[i], start_page_id + i, page_size, write_mode) == NULL)
	{
	  return NULL;
	}
    }

  return io_page_array[0];
}

bool
fileio_fsync_pending (void)
{
#if defined (SERVER_MODE)
// *INDENT-OFF*
  static std::atomic<uint64_t> counter (0);
// *INDENT-ON*
#else
  static uint64_t counter (0);
#endif
  uint64_t prev_counter;
  int threshold;

  threshold = prm_get_integer_value (PRM_ID_SUPPRESS_FSYNC);
  if (threshold <= 0)
    {
      return false;
    }

#if defined (SERVER_MODE)
  prev_counter = counter.fetch_add (1, std::memory_order_relaxed);
#else
  prev_counter = counter++;
#endif

  if (!((prev_counter + 1) % (uint64_t) threshold))
    {
      return false;
    }
  return true;
}

/*
 * fileio_read_ahead_hint () - tell the OS that these pages of a volume are read soon
 *   vol_fd(in): volume descriptor
 *   page_id(in): first page
 *   num_pages(in): number of consecutive pages
 *   page_size(in): page size
 *
 * Note: A hint: nothing is read into the caller's memory and nothing is reported back. The OS reads the pages
 *       into its cache without making the caller wait; the reads that follow copy from there.
 */
void
fileio_read_ahead_hint (int vol_fd, PAGEID page_id, int num_pages, size_t page_size)
{
#if defined (LINUX)
  (void) posix_fadvise (vol_fd, FILEIO_GET_FILE_SIZE (page_size, page_id), (off_t) num_pages * page_size,
			POSIX_FADV_WILLNEED);
#endif /* LINUX */
}

/*
 * fileio_synchronize () - Synchronize a database volume's state with that on disk
 *   return: vdes or NULL_VOLDES
 *   vol_fd(in): Volume descriptor
 *   vlabel(in): Volume label
 *   ensure_metadata(in): Include metadata when syncing.
 */
int
fileio_synchronize (THREAD_ENTRY * thread_p, int vol_fd, const char *vlabel, bool ensure_metadata)
{
#if defined (EnableThreadMonitoring)
  TSC_TICKS start_tick, end_tick;
  TSCTIMEVAL elapsed_time;
#endif
  int error = NO_ERROR;

  /* should fsync ? */
  if (fileio_fsync_pending ())
    {
      return vol_fd;
    }

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&start_tick);
    }
#endif

  error = ensure_metadata ? fsync (vol_fd) : fdatasync (vol_fd);

#if defined (EnableThreadMonitoring)
  if (0 < prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD))
    {
      tsc_getticks (&end_tick);
      tsc_elapsed_time_usec (&elapsed_time, end_tick, start_tick);
    }
#endif

  if (error != NO_ERROR)
    {
      /* sync error is not alwasy handled and I am not sure a proper safe handling is possible: raise as fatal error */
      er_set_with_oserror (ER_FATAL_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_SYNC, 1, (vlabel ? vlabel : "Unknown"));
      return NULL_VOLDES;
    }

#if defined (EnableThreadMonitoring)
  if (MONITOR_WAITING_THREAD (elapsed_time))
    {
      er_set (ER_WARNING_SEVERITY, ARG_FILE_LINE, ER_MNT_WAITING_THREAD, 3, __func__,
	      prm_get_integer_value (PRM_ID_MNT_WAITING_THREAD), TO_MSEC (elapsed_time));
    }
#endif

  perfmon_inc_stat (thread_p, PSTAT_FILE_NUM_IOSYNCHES);
  return vol_fd;
}

/*
 * fileio_synchronize_directory () - Synchronize a directory where the volume is located 
 *   return: ER_FAILED or NO_ERROR 
 *   label(in): Volume label
 */
int
fileio_synchronize_directory (THREAD_ENTRY * thread_p, const char *label)
{
  char path[PATH_MAX + 1];
  int fd;

  (void) fileio_get_directory_path (path, label);

  /* get the fd for the parent directory */
  fd = fileio_open (path, O_RDONLY, FILEIO_DISK_PROTECTION_MODE);
  if (fd == NULL_VOLDES)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, path);
      return ER_FAILED;
    }
  if (fileio_synchronize (thread_p, fd, path, true) == NULL_VOLDES)
    {
      fileio_close (fd);
      return ER_FAILED;
    }
  fileio_close (fd);

  return NO_ERROR;
}

/*
 * fileio_synchronize_bg_archive_volume () -
 *   return:
 */
static int
fileio_synchronize_bg_archive_volume (THREAD_ENTRY * thread_p)
{
  APPLY_ARG arg = { 0 };

  arg.vol_id = LOG_DBLOG_BG_ARCHIVE_VOLID;
  (void) fileio_traverse_system_volume (thread_p, fileio_synchronize_sys_volume, &arg);
  return NO_ERROR;
}

/*
 * fileio_synchronize_sys_volume () -
 *   return:
 *   vol_info_p(in):
 */
static bool
fileio_synchronize_sys_volume (THREAD_ENTRY * thread_p, FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p, APPLY_ARG * arg)
{
  bool found = false;

  if (sys_vol_info_p->vdes != NULL_VOLDES)
    {
      /* sync when match is found or arg.vol_id is given as NULL_VOLID for all sys volumes. */
      if (arg->vol_id == NULL_VOLID)
	{
	  /* fall through */
	  ;
	}
      else if (sys_vol_info_p->volid == arg->vol_id)
	{
	  found = true;
	}
      else
	{
	  /* irrelevant volume */
	  return false;
	}


      /* System volume. No need to sync DWB. */
      fileio_synchronize (thread_p, sys_vol_info_p->vdes, sys_vol_info_p->vlabel, false);
    }

  return found;
}

/*
 * fileio_synchronize_volume () -
 *   return:
 *   vol_info_p(in):
 *
 * Note : This function does not synchronize DWB.
 */
static bool
fileio_synchronize_volume (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg)
{
  bool found = false;

  if (vol_info_p->vdes != NULL_VOLDES)
    {
      /* sync when match is found or arg.vol_id is given as NULL_VOLID for all sys volumes. */
      if (arg->vol_id == NULL_VOLID)
	{
	  /* fall through */
	  ;
	}
      else if (vol_info_p->volid == arg->vol_id)
	{
	  found = true;
	}
      else
	{
	  /* irrelevant volume */
	  return false;
	}

#if !defined (CS_MODE)
      /* The contents of a volume with temporary purposes are not used by recovery. Its header page is synchronized
       * where it is written (see disk_sync_if_temporary_purpose). False until restart recovery is finished. */
      if (pgbuf_is_temporary_purpose_volume (vol_info_p->volid))
	{
	  return found;
	}
#endif /* !CS_MODE */

      fileio_synchronize (thread_p, vol_info_p->vdes, vol_info_p->vlabel, false);
    }

  return found;
}

/*
 * fileio_synchronize_all () - Synchronize all database volumes with disk
 *   return:
 */
int
fileio_synchronize_all (THREAD_ENTRY * thread_p)
{
  int success = NO_ERROR;
  bool all_sync = false;
  APPLY_ARG arg = { 0 };
#if defined (SERVER_MODE) || defined (SA_MODE)
  PERF_UTIME_TRACKER time_track;

  PERF_UTIME_TRACKER_START (thread_p, &time_track);
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

  arg.vol_id = NULL_VOLID;

  er_stack_push ();

#if !defined (CS_MODE)
  /* Flush DWB before volume data. */
  success = dwb_flush_force (thread_p, &all_sync);
#endif

  /* Check whether the volumes were flushed. */
  if (success == NO_ERROR && all_sync == false)
    {
      /* Flush volume data. */
      (void) fileio_traverse_permanent_volume (thread_p, fileio_synchronize_volume, &arg);

      if (er_errid () == ER_IO_SYNC)
	{
	  success = ER_FAILED;
	}
    }

  er_stack_pop ();

#if defined (SERVER_MODE) || defined (SA_MODE)
  PERF_UTIME_TRACKER_TIME (thread_p, &time_track, PSTAT_FILE_IOSYNC_ALL);
#endif /* defined (SERVER_MODE) || defined (SA_MODE) */

  return success;
}

#if defined(ENABLE_UNUSED_FUNCTION)
/*
 * fileio_read_user_area () - READ A PORTION OF THE USER AREA OF THE GIVEN PAGE
 *   return: area on success, NULL on failure
 *   vdes(in): Volume descriptor
 *   pageid(in): Page identifier
 *   start_offset(in): Start offset of interested content in page
 *   nbytes(in): Length of the content of page to copy
 *   area(out):
 *
 * Note: Copy a portion of the content of the user area of the page described
 *       by pageid onto the given area. The area must be big enough to hold
 *       the needed content
 */
void *
fileio_read_user_area (THREAD_ENTRY * thread_p, int vol_fd, PAGEID page_id, off_t start_offset, size_t nbytes,
		       void *area_p)
{
  off_t offset;
  bool is_retry = true;
  FILEIO_PAGE *io_page_p;
#if defined(WINDOWS) && defined(SERVER_MODE)
  pthread_mutex_t io_mutex;
  int rv;
  int actual_nread;
#endif /* WINDOWS && SERVER_MODE */

  io_page_p = (FILEIO_PAGE *) malloc (IO_PAGESIZE);
  if (io_page_p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) IO_PAGESIZE);
      return NULL;
    }

  /* Find the offset intop the user area on the desired page */
  offset = FILEIO_GET_FILE_SIZE (IO_PAGESIZE, page_id);

  while (is_retry == true)
    {
      is_retry = false;

#if !defined(SERVER_MODE)
      /* Locate the desired page */
      if (lseek (vol_fd, offset, SEEK_SET) != offset)
	{
	  if (io_page_p != NULL)
	    {
	      free_and_init (io_page_p);
	    }

	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, page_id,
			       fileio_get_volume_label (fileio_get_volume_id (vol_fd), PEEK));
	  return NULL;
	}

      /* Read the desired page */
      if (read (vol_fd, io_page_p, IO_PAGESIZE) != IO_PAGESIZE)
#elif defined(WINDOWS)
      io_mutex = fileio_get_volume_mutex (thread_p, vol_fd);
      rv = pthread_mutex_lock (&io_mutex);
      if (rv != 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, rv, 0);
	  return NULL;
	}

      /* Locate the desired page */
      if (lseek (vol_fd, offset, SEEK_SET) != offset)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, page_id,
			       fileio_get_volume_label (fileio_get_volume_id (vol_fd), PEEK));
	  pthread_mutex_unlock (&io_mutex);
	  return NULL;
	}

      /* Read the desired page */
      actual_nread = read (vol_fd, io_page_p, IO_PAGESIZE);
      if (pthread_mutex_unlock (&io_mutex) != 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_CSS_PTHREAD_MUTEX_UNLOCK, 0);
	  return NULL;
	}
      if (actual_nread != IO_PAGESIZE)
#else /* WINDOWS */
      if (pread (vol_fd, io_page_p, IO_PAGESIZE, offset) != IO_PAGESIZE)
#endif /* WINDOWS */
	{
	  if (errno == EINTR)
	    {
	      is_retry = true;
	    }
	  else
	    {
	      if (io_page_p != NULL)
		{
		  free_and_init (io_page_p);
		}

	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_READ, 2, page_id,
				   fileio_get_volume_label_by_fd (vol_fd, PEEK));
	      return NULL;
	    }
	}
    }

  memcpy (area_p, io_page_p->page + start_offset, nbytes);

  free_and_init (io_page_p);

  perfmon_inc_stat (thread_p, PSTAT_FILE_NUM_IOREADS);
  return area_p;
}

/*
 * fileio_write_user_area () - READ A PORTION OF THE USER AREA OF THE GIVEN PAGE
 *   return: area on success, NULL on failure
 *   vdes(in): Volume descriptor
 *   pageid(in): Page identifier
 *   start_offset(in): Start offset of interested content in page
 *   nbytes(in): Length of the content of page to copy
 *   area(out):
 *
 * Note: Copy a portion of the content of the user area of the page described
 *       by pageid onto the given area. The area must be big enough to hold
 *       the needed content
 */
void *
fileio_write_user_area (THREAD_ENTRY * thread_p, int vol_fd, PAGEID page_id, off_t start_offset, int nbytes,
			void *area_p)
{
  off_t offset;
  bool is_retry = true;
  FILEIO_PAGE *io_page_p = NULL;
  void *write_p;
  struct stat stat_buf;
#if defined(WINDOWS) && defined(SERVER_MODE)
  int actual_nwrite, rv;
  pthread_mutex_t io_mutex;
#endif /* WINDOWS && SERVER_MODE */

  if (fstat (vol_fd, &stat_buf) != 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE, 2, page_id,
			   fileio_get_volume_label_by_fd (vol_fd, PEEK));
      return NULL;
    }

#if defined(WINDOWS)
  /* Find the offset intop the user area on the desired page */
  offset = (FILEIO_GET_FILE_SIZE (IO_PAGESIZE, page_id) + offsetof (FILEIO_PAGE, page));

  /* Add the starting offset */
  offset += start_offset;

  write_p = area_p;
#else /* WINDOWS */
  if (S_ISREG (stat_buf.st_mode))	/* regular file */
    {
      /* Find the offset intop the user area on the desired page */
      offset = (FILEIO_GET_FILE_SIZE (IO_PAGESIZE, page_id) + offsetof (FILEIO_PAGE, page));

      /* Add the starting offset */
      offset += start_offset;

      write_p = area_p;

    }
  else if (S_ISCHR (stat_buf.st_mode))	/* Raw device */
    {
      offset = FILEIO_GET_FILE_SIZE (IO_PAGESIZE, page_id);
      if (nbytes != DB_PAGESIZE)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE, 2, page_id,
			       fileio_get_volume_label_by_fd (vol_fd, PEEK));
	  return NULL;

	}

      io_page_p = (FILEIO_PAGE *) malloc (IO_PAGESIZE);
      if (io_page_p == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) IO_PAGESIZE);
	  return NULL;
	}

      (void) fileio_initialize_res (thread_p, io_page_p, IO_PAGESIZE);
      memcpy (io_page_p->page, area_p, nbytes);

      write_p = (void *) io_page_p;
      nbytes = IO_PAGESIZE;
    }
  else
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE, 2, page_id,
			   fileio_get_volume_label_by_fd (vol_fd, PEEK));
      return NULL;
    }
#endif /* WINDOWS */

  while (is_retry == true)
    {
      is_retry = false;

      nbytes_written = fileio_os_write (thread_p, vol_fd, write_p, nbytes, offset);
      if (nbytes_written != nbytes)
	{
	  if (errno == EINTR)
	    {
	      is_retry = true;
	    }
	  else if (errno == ENOSPC)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE_OUT_OF_SPACE, 2, page_id,
		      fileio_get_volume_label_by_fd (vol_fd, PEEK));
	      goto error;
	    }
	  else
	    {
	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_WRITE, 2, page_id,
				   fileio_get_volume_label_by_fd (vol_fd, PEEK));
	      goto error;
	    }
	}
    }

  if (io_page_p != NULL)
    {
      free_and_init (io_page_p);
    }

  fileio_compensate_flush (thread_p, vol_fd, 1);
  perfmon_inc_stat (thread_p, PSTAT_FILE_NUM_IOWRITES);
  return area_p;

error:
  if (io_page_p != NULL)
    {
      free_and_init (io_page_p);
    }

  return NULL;
}
#endif

/*
 * fileio_get_number_of_volume_pages () - Find the size of the volume in number of pages
 *   return: Num pages
 *   vol_fd(in): Volume descriptor
 */
DKNPAGES
fileio_get_number_of_volume_pages (int vol_fd, size_t page_size)
{
  off_t offset;

  offset = lseek (vol_fd, 0L, SEEK_END);
  return (DKNPAGES) (offset / page_size);

}

/*
 * fileio_get_number_of_partition_free_pages () - Find the number of free pages in the given
 *                               OS disk partition
 *   return: number of free pages
 *   path(in): Path to disk partition
 *
 * Note: The number of pages is in the size of the database system not
 *       the size of the OS system.
 */
int
fileio_get_number_of_partition_free_pages (const char *path_p, size_t page_size)
{
#if defined(WINDOWS)
  return (free_space (path_p, (int) IO_PAGESIZE));
#else /* WINDOWS */
  int vol_fd;
  INT64 npages_of_partition = -1;
#if defined(SOLARIS)
  struct statvfs buf;
#else /* SOLARIS */
  struct statfs buf;
#endif /* SOLARIS */

#if defined(SOLARIS)
  if (statvfs (path_p, &buf) == -1)
#elif defined(AIX)
  if (statfs ((char *) path_p, &buf) == -1)
#else /* AIX */
  if (statfs (path_p, &buf) == -1)
#endif /* AIX */
    {
      if (errno == ENOENT
	  && ((vol_fd = fileio_open (path_p, FILEIO_DISK_FORMAT_MODE, FILEIO_DISK_PROTECTION_MODE)) != NULL_VOLDES))
	{
	  /* The given file did not exist. We create it for temporary consumption then it is removed */
	  npages_of_partition = fileio_get_number_of_partition_free_pages (path_p, page_size);

	  /* Close the file and remove it */
	  fileio_close (vol_fd);
	  (void) remove (path_p);
	}
      else
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, path_p);
	}
    }
  else
    {
      const size_t f_avail_size = buf.f_bsize * buf.f_bavail;
      npages_of_partition = f_avail_size / page_size;
      if (npages_of_partition < 0 || npages_of_partition > INT_MAX)
	{
	  npages_of_partition = INT_MAX;
	}
    }

  if (npages_of_partition < 0)
    {
      return -1;
    }
  else
    {
      assert (npages_of_partition <= INT_MAX);

      return (int) npages_of_partition;
    }
#endif /* WINDOWS */
}

/*
 * fileio_get_number_of_partition_free_pages () - document me!
 *
 * return      : Number of free sectors
 * path_p (in) : Path to disk partition
 */
DKNSECTS
fileio_get_number_of_partition_free_sectors (const char *path_p)
{
#if defined(WINDOWS)
  return (DKNSECTS) free_space (path_p, IO_SECTORSIZE);
#else /* WINDOWS */
  int vol_fd;
  INT64 nsectors_of_partition = -1;
#if defined(SOLARIS)
  struct statvfs buf;
#else /* SOLARIS */
  struct statfs buf;
#endif /* SOLARIS */

#if defined(SOLARIS)
  if (statvfs (path_p, &buf) == -1)
#elif defined(AIX)
  if (statfs ((char *) path_p, &buf) == -1)
#else /* AIX */
  if (statfs (path_p, &buf) == -1)
#endif /* AIX */
    {
      if (errno == ENOENT
	  && ((vol_fd = fileio_open (path_p, FILEIO_DISK_FORMAT_MODE, FILEIO_DISK_PROTECTION_MODE)) != NULL_VOLDES))
	{
	  /* The given file did not exist. We create it for temporary consumption then it is removed */
	  nsectors_of_partition = fileio_get_number_of_partition_free_sectors (path_p);

	  /* Close the file and remove it */
	  fileio_close (vol_fd);
	  (void) remove (path_p);
	}
      else
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_MOUNT_FAIL, 1, path_p);
	}
    }
  else
    {
      const size_t f_avail_size = buf.f_bsize * buf.f_bavail;
      nsectors_of_partition = f_avail_size / IO_SECTORSIZE;
      if (nsectors_of_partition < 0 || nsectors_of_partition > INT_MAX)
	{
	  nsectors_of_partition = INT_MAX;
	}
    }

  if (nsectors_of_partition < 0)
    {
      return -1;
    }
  else
    {
      assert (nsectors_of_partition <= INT_MAX);

      return (DKNSECTS) nsectors_of_partition;
    }
#endif /* WINDOWS */
}

/*
 * fileio_rename () - Rename the volume from "old_vlabel" to "new_vlabel"
 *   return: new_vlabel or NULL in case of error
 *   volid(in): Volume Identifier
 *   old_vlabel(in): Old volume label
 *   new_vlabel(in): New volume label
 */
const char *
fileio_rename (VOLID vol_id, const char *old_label_p, const char *new_label_p)
{
#if defined(CUBRID_DEBUG)
  if (fileio_get_volume_descriptor (vol_id) != NULL_VOLDES)
    {
      er_log_debug (ARG_FILE_LINE, "io_rename: SYSTEM ERROR..The volume %s must be dismounted to rename a volume...",
		    old_label_p);
      return NULL;
    }
#endif /* CUBRID_DEBUG */

  if (os_rename_file (old_label_p, new_label_p) != NO_ERROR)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_IO_RENAME_FAIL, 2, old_label_p, new_label_p);
      return NULL;
    }
  return new_label_p;
}

/*
 * fileio_is_volume_exist () - Find if a volume exist
 *   return: true/false
 *   vlabel(in): Volume label
 */
bool
fileio_is_volume_exist (const char *vol_label_p)
{
  int vol_fd;

#if !defined(CS_MODE)
  /* Is volume already mounted ? */
  vol_fd = fileio_find_volume_descriptor_with_label (vol_label_p);
  if (vol_fd != NULL_VOLDES)
    {
      return true;
    }
#endif /* !CS_MODE */

  /* Check the existance of the file by opening the file */
  vol_fd = fileio_open (vol_label_p, O_RDONLY, 0);
  if (vol_fd == NULL_VOLDES)
    {
      if (errno == ENOENT)
	{
	  return false;
	}
    }
  else
    {
      fileio_close (vol_fd);
    }

  return true;
}

/*
 * fileio_is_volume_exist_and_file () - Find if a volume exist and is a regular file
 *   return: true/false
 *   vlabel(in): Volume label
 *
 * Note:  This is to differentiate between directories, raw devices, and files.
 */
bool
fileio_is_volume_exist_and_file (const char *vol_label_p)
{
  int vol_fd;
  struct stat stbuf;

  /* Is volume already mounted ? */
  vol_fd = fileio_find_volume_descriptor_with_label (vol_label_p);
  if (vol_fd != NULL_VOLDES)
    {
      return true;
    }

  if (stat (vol_label_p, &stbuf) != -1 && S_ISREG (stbuf.st_mode))
    {
      return true;
    }

  return false;
}

static char *
fileio_check_file_exist (char *name_p, char *new_guess_path_p, int check_size, int *max_name_size_p)
{
  char *tmp_name_p;
  int vol_fd = NULL_VOLDES;

  tmp_name_p = name_p - (*max_name_size_p - check_size + 1);
  *tmp_name_p = '\0';

  vol_fd = fileio_open (new_guess_path_p, O_RDONLY, 0);
  if (vol_fd == NULL_VOLDES)
    {
      vol_fd = fileio_open (new_guess_path_p, FILEIO_DISK_FORMAT_MODE, FILEIO_DISK_PROTECTION_MODE);
      if (vol_fd == NULL_VOLDES && errno == ENAMETOOLONG)
	{
	  *max_name_size_p = check_size + 1;
	  name_p = tmp_name_p;
	}
      else
	{
	  if (vol_fd != NULL_VOLDES)
	    {
	      fileio_close (vol_fd);
	      (void) remove (new_guess_path_p);
	    }
	  *tmp_name_p = 'x';
	}
    }
  else
    {
      *tmp_name_p = 'x';
      if (vol_fd != NULL_VOLDES)
	{
	  fileio_close (vol_fd);
	}
    }

  return name_p;
}

static char *
fileio_check_file_is_same (char *name_p, char *new_guess_path_p, int check_size, int *max_name_size_p, struct stat *buf)
{
  char *tmp_name_p;

  tmp_name_p = name_p - (*max_name_size_p - check_size + 1);
  *tmp_name_p = '\0';

  if (stat (new_guess_path_p, &buf[1]) == 0 && buf[0].st_ino == buf[1].st_ino)
    {
      *max_name_size_p = check_size + 1;
      name_p = tmp_name_p;
    }
  else
    {
      *tmp_name_p = 'x';
    }

  return name_p;
}

/*
 * fileio_get_primitive_way_max () - Find the longest names of files and
 *                                          path names that can be given for
 *                                          the given file system (path) in a
 *                                          primitive way
 *   return: filename max
 *   path(in): Path to directory or file name
 *   filename_max(out): the longest name that could be given
 *   pathname_max(out): the longest path that could be given
 *
 * Note: This function should only be used when the values cannot be
 *       determine using pathconf.
 */
static int
fileio_get_primitive_way_max (const char *path_p, long int *file_name_max_p, long int *path_name_max_p)
{
  static char last_guess_path[PATH_MAX] = { '\0' };
  static int max_name_size = -1;
  char new_guess_path[PATH_MAX];
  char *name_p;
  int check256, check14;
  bool is_remove = false;
  int vol_fd = NULL_VOLDES;
  struct stat buf[2];
  int i;
  int success;

  *file_name_max_p = NAME_MAX;
  *path_name_max_p = PATH_MAX;

  if (*file_name_max_p > *path_name_max_p)
    {
      *file_name_max_p = *path_name_max_p;
    }

  /* Verify the above compilation guesses */

  strncpy_bufsize (new_guess_path, path_p);
  name_p = strrchr (new_guess_path, '/');
#if defined(WINDOWS)
  {
    char *tmp_name = strrchr (new_guess_path, '\\');
    if (name_p < tmp_name)
      name_p = tmp_name;
  }
#endif /* WINDOWS */

  if (name_p != NULL)
    {
      *++name_p = '\0';
    }
  else
    {
      name_p = new_guess_path;
    }

  if (max_name_size != -1 && strcmp (last_guess_path, new_guess_path) == 0)
    {
      return *file_name_max_p = max_name_size;
    }

  for (max_name_size = 1, i = (int) strlen (new_guess_path) + 1;
       max_name_size < *file_name_max_p && i < *path_name_max_p; max_name_size++, i++)
    {
      *name_p++ = 'x';
    }

  *name_p++ = '\0';

  /* Start from the back until you find a file which is different. The assumption is that the files do not exist. */

  check256 = 1;
  check14 = 1;
  while (max_name_size > 1)
    {
      vol_fd = fileio_open (new_guess_path, O_RDONLY, 0);
      if (vol_fd != NULL_VOLDES)
	{
	  /* The file already exist */
	  is_remove = false;
	  break;
	}
      else
	{
	  /* The file did not exist. Create the file and at the end remove the file */
	  is_remove = true;
	  vol_fd = fileio_open (new_guess_path, FILEIO_DISK_FORMAT_MODE, FILEIO_DISK_PROTECTION_MODE);
	  if (vol_fd != NULL_VOLDES)
	    {
	      break;
	    }

	  if (errno != ENAMETOOLONG)
	    {
	      goto error;
	    }

	  /*
	   * Name truncation is not allowed. Most Unix systems accept
	   * filename of 256 or 14.
	   * Assume one of this for now
	   */
	  if (max_name_size > 257 && check256 == 1)
	    {
	      check256 = 0;
	      name_p = fileio_check_file_exist (name_p, new_guess_path, 256, &max_name_size);
	    }
	  else if (max_name_size > 15 && check14 == 1)
	    {
	      check14 = 0;
	      name_p = fileio_check_file_exist (name_p, new_guess_path, 14, &max_name_size);
	    }
	  *name_p-- = '\0';
	  max_name_size--;
	}
    }

  strncpy (last_guess_path, new_guess_path, PATH_MAX);

  if (vol_fd != NULL_VOLDES)
    {
      fileio_close (vol_fd);
      if (stat (new_guess_path, &buf[0]) == -1)
	{
	  goto error;
	}
    }
  else
    {
      goto error;
    }

  /*
   * Most Unix system are either 256 or 14. Do a quick check to see if 15
   * is the same than current value. If it is, set maxname to 15 and decrement
   * name.
   */

  check256 = 1;
  check14 = 1;
  for (; max_name_size > 1; max_name_size--)
    {
      *name_p-- = '\0';
      if ((success = stat (new_guess_path, &buf[1])) == 0 && buf[0].st_ino == buf[1].st_ino)
	{
	  /*
	   * Same file. Most Unix system allow either 256 or 14 for filenames.
	   * Perform a quick check to see if we can speed up the checking
	   * process
	   */

	  if (max_name_size > 257 && check256 == 1)
	    {
	      check256 = 0;
	      name_p = fileio_check_file_is_same (name_p, new_guess_path, 256, &max_name_size, buf);
	      /* Check if the name with 257 is the same. If it is advance the to 256 */
	    }
	  else if (max_name_size > 15 && check14 == 1)
	    {
	      check14 = 0;
	      name_p = fileio_check_file_is_same (name_p, new_guess_path, 14, &max_name_size, buf);
	    }
	}
      else
	{
	  if (success == 0)
	    {
	      continue;
	    }
	  else if (errno == ENOENT)
	    {
	      /* The file did not exist or the file is different. Therefore, previous maxname is the maximum name */
	      max_name_size++;
	      break;
	    }

	  goto error;
	}
    }

  /* The length has been found */
  if (is_remove == true)
    {
      (void) remove (last_guess_path);
    }

  name_p = strrchr (last_guess_path, '/');
#if defined(WINDOWS)
  {
    char *tmp_name = strrchr (last_guess_path, '\\');
    if (name_p < tmp_name)
      {
	name_p = tmp_name;
      }
  }
#endif /* WINDOWS */
  if (name_p != NULL)
    {
      *++name_p = '\0';
    }

  /* Plus 2 since we start with zero and we need to include null character */
  max_name_size = max_name_size + 2;

  return *file_name_max_p = max_name_size;

error:
  if (is_remove == true)
    {
      (void) remove (last_guess_path);
    }

  max_name_size = -1;
  *path_name_max_p = -1;
  *file_name_max_p = -1;

  return -1;
}

/*
 * fileio_get_max_name () - Find the longest names of files and path
 *                                 names that can be given for the given file
 *                                 system (path)
 *   return: filename max
 *   path(in): Path to directory or file name
 *   filename_max(out): the longest name that could be given
 *   pathname_max(out): the longest path that could be given
 *
 * Note: The main goal of this function is to respect the limits that
 *       the database system is using at compile time (e.g., variables
 *       defined with PATH_MAX) and at run time. For example, if
 *       the constant FILENAME_MAX cannot be used to detect long names
 *       since this value at compilation time may be different from the
 *       value at execution time (e.g., at other installation). If we
 *       use the compiled value, it may be possible that we will be
 *       removing a file when a new one is created when truncation of
 *       filenames is allowed at the running file system.
 *       In addition, it is possible that such limits may differ across
 *       file systems, device boundaries. For example, Unix System V
 *       uses a maximum of 14 characters for file names, and Unix BSD
 *       uses 255. On this implementations, we are forced to use 14
 *       characters.
 *       The functions returns the minimum of the compilation and run
 *       time for both filename and pathname.
 */
int
fileio_get_max_name (const char *given_path_p, long int *file_name_max_p, long int *path_name_max_p)
{
  char new_path[PATH_MAX];
  const char *path_p;
  char *name_p;
  struct stat stbuf;

  /* Errno need to be reset to find out if the values are not handle */
  errno = 0;
  path_p = given_path_p;

  *file_name_max_p = pathconf ((char *) path_p, _PC_NAME_MAX);
  *path_name_max_p = pathconf ((char *) path_p, _PC_PATH_MAX);

  if ((*file_name_max_p < 0 || *path_name_max_p < 0) && (errno == ENOENT || errno == EINVAL))
    {
      /*
       * The above values may not be accepted for that path. The path may be
       * a file instead of a directory, try it with the directory since some
       * implementations cannot answer the above question when the path is a
       * file
       */

      if (stat (path_p, &stbuf) != -1 && ((stbuf.st_mode & S_IFMT) != S_IFDIR))
	{
	  /* Try it with the directory instead */
	  strncpy_bufsize (new_path, given_path_p);
	  name_p = strrchr (new_path, '/');
#if defined(WINDOWS)
	  {
	    char *tmp_name = strrchr (new_path, '\\');
	    if (name_p < tmp_name)
	      name_p = tmp_name;
	  }
#endif /* WINDOWS */
	  if (name_p != NULL)
	    {
	      *name_p = '\0';
	    }
	  path_p = new_path;

	  *file_name_max_p = pathconf ((char *) path_p, _PC_NAME_MAX);
	  *path_name_max_p = pathconf ((char *) path_p, _PC_PATH_MAX);

	  path_p = given_path_p;
	}
    }

  if (*file_name_max_p < 0 || *path_name_max_p < 0)
    {
      /* If errno is zero, the values are indeterminate */
      (void) fileio_get_primitive_way_max (path_p, file_name_max_p, path_name_max_p);
    }

  /* Make sure that we do not overpass compilation structures */
  if (*file_name_max_p < 0 || *file_name_max_p > NAME_MAX)
    {
      *file_name_max_p = NAME_MAX;
    }

  if (*path_name_max_p < 0 || *path_name_max_p > PATH_MAX)
    {
      *path_name_max_p = PATH_MAX;
    }

  return *file_name_max_p;
}

/*
 * fileio_get_base_file_name () - Find start of basename in given filename
 *   return: basename
 *   fullname(in): Fullname of file
 */
const char *
fileio_get_base_file_name (const char *full_name_p)
{
  const char *no_path_name_p;

  no_path_name_p = strrchr (full_name_p, PATH_SEPARATOR);
#if defined(WINDOWS)
  {
    const char *nn_tmp = strrchr (full_name_p, '/');
    if (no_path_name_p < nn_tmp)
      {
	no_path_name_p = nn_tmp;
      }
  }
#endif /* WINDOWS */
  if (no_path_name_p == NULL)
    {
      no_path_name_p = full_name_p;
    }
  else
    {
      no_path_name_p++;		/* Skip to the name */
    }

  return no_path_name_p;
}

/*
 * fileio_get_directory_path () - Find directory path of given file. That is copy all but the
 *                basename of filename
 *   return: path
 *   path(out): The path of the file
 *   fullname(in): Fullname of file
 */
char *
fileio_get_directory_path (char *path_p, const char *full_name_p)
{
  const char *base_p;
  size_t path_size;

  base_p = fileio_get_base_file_name (full_name_p);

  assert (base_p >= full_name_p);

  if (base_p == full_name_p)
    {
      /* Same pointer, the file does not contain a path/directory portion. Use the current directory */
      if (getcwd (path_p, PATH_MAX) == NULL)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CWD_FAIL, 0);
	  *path_p = '\0';
	}
    }
  else
    {
      path_size = (size_t) (base_p - full_name_p - 1);
      if (path_size > PATH_MAX)
	{
	  path_size = PATH_MAX;
	}
      memcpy (path_p, full_name_p, path_size);
      path_p[path_size] = '\0';
    }

  return path_p;
}

/*
 * fileio_get_volume_max_suffix () -
 *   return:
 */
int
fileio_get_volume_max_suffix (void)
{
  return FILEIO_MAX_SUFFIX_LENGTH;
}

/*
 * fileio_make_volume_lock_name () - Build the name of volumes
 *   return: void
 *   vol_lockname(out):
 *   vol_fullname(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
static void
fileio_make_volume_lock_name (char *vol_lock_name_p, const char *vol_full_name_p)
{
  sprintf (vol_lock_name_p, "%s%s", vol_full_name_p, FILEIO_VOLLOCK_SUFFIX);
}

/*
 * fileio_make_volume_info_name () - Build the name of volumes
 *   return: void
 *   volinfo_name(out):
 *   db_fullname(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_volume_info_name (char *vol_info_name_p, const char *db_full_name_p)
{
  sprintf (vol_info_name_p, "%s%s", db_full_name_p, FILEIO_VOLINFO_SUFFIX);
}

/*
 * fileio_make_volume_ext_name () - Build the name of volumes
 *   return: void
 *   volext_fullname(out):
 *   ext_path(in):
 *   ext_name(in):
 *   volid(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_volume_ext_name (char *vol_ext_full_name_p, const char *ext_path_p, const char *ext_name_p, VOLID vol_id)
{
  sprintf (vol_ext_full_name_p, "%s%s%s%s%03d", ext_path_p, FILEIO_PATH_SEPARATOR (ext_path_p), ext_name_p,
	   FILEIO_VOLEXT_PREFIX, vol_id);
}

/*
 * fileio_make_volume_ext_given_name () - Build the name of volumes
 *   return: void
 *   volext_fullname(out):
 *   ext_path(in):
 *   ext_name(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_volume_ext_given_name (char *vol_ext_full_name_p, const char *ext_path_p, const char *ext_name_p)
{
  sprintf (vol_ext_full_name_p, "%s%s%s", ext_path_p, FILEIO_PATH_SEPARATOR (ext_path_p), ext_name_p);
}

/*
 * fileio_make_volume_temp_name () - Build the name of volumes
 *   return: void
 *   voltmp_fullname(out):
 *   tmp_path(in):
 *   tmp_name(in):
 *   volid(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_volume_temp_name (char *vol_tmp_full_name_p, const char *tmp_path_p, const char *tmp_name_p, VOLID vol_id)
{
  sprintf (vol_tmp_full_name_p, "%s%c%s%s%03d", tmp_path_p, PATH_SEPARATOR, tmp_name_p, FILEIO_VOLTMP_PREFIX, vol_id);
}

/*
 * fileio_make_log_active_name () - Build the name of volumes
 *   return: void
 *   logactive_name(out):
 *   log_path(in):
 *   dbname(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_log_active_name (char *log_active_name_p, const char *log_path_p, const char *db_name_p)
{
  sprintf (log_active_name_p, "%s%s%s%s", log_path_p, FILEIO_PATH_SEPARATOR (log_path_p), db_name_p,
	   FILEIO_SUFFIX_LOGACTIVE);

}

/*
 * fileio_make_log_archive_name () - Build the name of volumes
 *   return: void
 *   logarchive_name(out):
 *   log_path(in):
 *   dbname(in):
 *   arvnum(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_log_archive_name (char *log_archive_name_p, const char *log_path_p, const char *db_name_p,
			      int archive_number)
{
  sprintf (log_archive_name_p, "%s%s%s%s%03d", log_path_p, FILEIO_PATH_SEPARATOR (log_path_p), db_name_p,
	   FILEIO_SUFFIX_LOGARCHIVE, archive_number);
}

/*
 * fileio_make_removed_log_archive_name () - Build the name of removed volumes
 *   return: void
 *   logarchive_name(out):
 *   log_path(in):
 *   dbname(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_removed_log_archive_name (char *log_archive_name_p, const char *log_path_p, const char *db_name_p)
{
  sprintf (log_archive_name_p, "%s%s%s%s.removed", log_path_p, FILEIO_PATH_SEPARATOR (log_path_p), db_name_p,
	   FILEIO_SUFFIX_LOGARCHIVE);
}

/*
 * fileio_make_log_archive_temp_name () -
 *   return: void
 *   logarchive_name_p(out):
 *   log_path_p(in):
 *   db_name_p(in):
 *
 * Note:
 */
void
fileio_make_log_archive_temp_name (char *log_archive_temp_name_p, const char *log_path_p, const char *db_name_p)
{
  const char *fmt_string_p;

  fmt_string_p = "%s%s%s%s";

  snprintf (log_archive_temp_name_p, PATH_MAX - 1, fmt_string_p, log_path_p, FILEIO_PATH_SEPARATOR (log_path_p),
	    db_name_p, FILEIO_SUFFIX_TMP_LOGARCHIVE);
}

/*
 * fileio_make_log_info_name () - Build the name of volumes
 *   return: void
 *   loginfo_name(out):
 *   log_path(in):
 *   dbname(in):
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_log_info_name (char *log_info_name_p, const char *log_path_p, const char *db_name_p)
{
  sprintf (log_info_name_p, "%s%s%s%s", log_path_p, FILEIO_PATH_SEPARATOR (log_path_p), db_name_p,
	   FILEIO_SUFFIX_LOGINFO);
}

/*
 * fileio_make_dwb_name () - Build the name of DWB volume
 *   return: void
 *   dwb_name_p(out): the name of DWB volume
 *   dwb_path_p(in): double write buffer path
 *   dbname(in): database name
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_dwb_name (char *dwb_name_p, const char *dwb_path_p, const char *db_name_p)
{
  sprintf (dwb_name_p, "%s%s%s%s", dwb_path_p, FILEIO_PATH_SEPARATOR (dwb_path_p), db_name_p, FILEIO_SUFFIX_DWB);
}

/*
 * fileio_make_keys_name () - Build the name of KEYS file  (for TDE Master Key)
 *   return: void
 *   keys_name_p(out): the name of KEYS file
 *   db_full_name_p(in): database full path
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_keys_name (char *keys_name_p, const char *db_full_name_p)
{
  sprintf (keys_name_p, "%s%s", db_full_name_p, FILEIO_SUFFIX_KEYS);
}

/*
 * fileio_make_keys_name_given_path () - Build the name of KEYS file (for TDE Master Key)
 *   return: void
 *   keys_name_p(out): the bname of KEYS file
 *   keys_path_p(in): the directory path of KEYS file
 *   db_name_p(in): database name
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_keys_name_given_path (char *keys_name_p, const char *keys_path_p, const char *db_name_p)
{
  sprintf (keys_name_p, "%s%s%s%s", keys_path_p, FILEIO_PATH_SEPARATOR (keys_path_p), db_name_p, FILEIO_SUFFIX_KEYS);
}

#ifdef UNSTABLE_TDE_FOR_REPLICATION_LOG
/*
 * fileio_make_ha_sock_name () - Build the name of HA socket name (for sharing TDE Data keys)
 *   return: void
 *   keys_name_p(out): the name of KEYS volume
 *   dbname(in): database name
 *
 * Note: The caller must have enough space to store the name of the volume
 *       that is constructed(sprintf). It is recommended to have at least
 *       DB_MAX_PATH_LENGTH length.
 */
void
fileio_make_ha_sock_name (char *sock_path_p, const char *base_path_p, const char *sock_name_p)
{
  sprintf (sock_path_p, "%s%s%s", base_path_p, FILEIO_PATH_SEPARATOR (base_path_p), sock_name_p);
}
#endif /* UNSTABLE_TDE_FOR_REPLICATION_LOG */

/*
 * fileio_alloc_system_volume_info () - an entry for the list of system volumes; NULL when there is no memory
 *
 * NOTE: The caller holds the mutex of the list, here and in fileio_free_system_volume_info ().
 */
static FILEIO_SYSTEM_VOLUME_INFO *
fileio_alloc_system_volume_info (void)
{
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;

  sys_vol_info_p = (FILEIO_SYSTEM_VOLUME_INFO *) malloc (sizeof (FILEIO_SYSTEM_VOLUME_INFO));
  for (int i = 0; sys_vol_info_p == NULL && i < DIM (fileio_Sys_vol_info_reserve); i++)
    {
      if (!fileio_Is_sys_vol_info_reserve_used[i])
	{
	  fileio_Is_sys_vol_info_reserve_used[i] = true;
	  sys_vol_info_p = &fileio_Sys_vol_info_reserve[i];
	}
    }
  return sys_vol_info_p;
}

static void
fileio_free_system_volume_info (FILEIO_SYSTEM_VOLUME_INFO * sys_vol_info_p)
{
  for (int i = 0; i < DIM (fileio_Sys_vol_info_reserve); i++)
    {
      if (sys_vol_info_p == &fileio_Sys_vol_info_reserve[i])
	{
	  fileio_Is_sys_vol_info_reserve_used[i] = false;
	  return;
	}
    }
  free (sys_vol_info_p);
}

/*
 * fileio_cache () - Cache information related to a mounted volume
 *   return: vdes on success, NULL_VOLDES on failure
 *   volid(in): Permanent volume identifier
 *   vlabel(in): Name/label of the volume
 *   vdes(in): I/O volume descriptor
 *   lockf_type(in): Type of lock
 */
static int
fileio_cache (VOLID vol_id, const char *vol_label_p, int vol_fd, FILEIO_LOCKF_TYPE lockf_type)
{
  bool is_permanent_volume;
  FILEIO_VOLUME_INFO *vol_info_p;
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;
  int i, j, rv;

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLDES);

  if (vol_id > NULL_VOLID)
    {
      /* perm volume */
      if (vol_id < fileio_Vol_info_header.next_temp_volid)
	{
	  i = vol_id / FILEIO_VOLINFO_INCREMENT;
	  j = vol_id % FILEIO_VOLINFO_INCREMENT;
	  if (vol_id >= fileio_Vol_info_header.max_perm_vols
	      && fileio_expand_permanent_volume_info (&fileio_Vol_info_header, vol_id) < 0)
	    {
	      return NULL_VOLDES;
	    }
	  is_permanent_volume = true;
	}
      else
	{
	  /* volid is the next temp volume id */
	  i = (fileio_Vol_info_header.num_volinfo_array - 1 - (LOG_MAX_DBVOLID - vol_id) / FILEIO_VOLINFO_INCREMENT);
	  j = (FILEIO_VOLINFO_INCREMENT - 1 - (LOG_MAX_DBVOLID - vol_id) % FILEIO_VOLINFO_INCREMENT);
	  if (((LOG_MAX_DBVOLID - vol_id) >= fileio_Vol_info_header.max_temp_vols)
	      && fileio_expand_temporary_volume_info (&fileio_Vol_info_header, vol_id) < 0)
	    {
	      return NULL_VOLDES;
	    }
	  is_permanent_volume = false;
	}

      vol_info_p = &fileio_Vol_info_header.volinfo[i][j];
      vol_info_p->volid = vol_id;
      vol_info_p->vdes = vol_fd;
      vol_info_p->lockf_type = lockf_type;
      strncpy_bufsize (vol_info_p->vlabel, vol_label_p);
      /* modify next volume id */
      rv = pthread_mutex_lock (&fileio_Vol_info_header.mutex);
      if (is_permanent_volume)
	{
	  if (fileio_Vol_info_header.next_perm_volid <= vol_id)
	    {
	      fileio_Vol_info_header.next_perm_volid = vol_id + 1;
	    }
	}
      else
	{
	  if (fileio_Vol_info_header.next_temp_volid >= vol_id)
	    {
	      fileio_Vol_info_header.next_temp_volid = vol_id - 1;
	    }
	}
      pthread_mutex_unlock (&fileio_Vol_info_header.mutex);
    }
  else
    {
      if (vol_id == LOG_DBDWB_VOLID)
	{
	  /* Do not cache DWB. */
	  return vol_fd;
	}

      /* system volume */
      rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
      if (fileio_Sys_vol_info_header.anchor.vdes != NULL_VOLDES)
	{
	  sys_vol_info_p = fileio_alloc_system_volume_info ();
	  if (sys_vol_info_p == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1,
		      sizeof (FILEIO_SYSTEM_VOLUME_INFO));
	      vol_fd = NULL_VOLDES;
	    }
	  else
	    {
	      sys_vol_info_p->volid = vol_id;
	      sys_vol_info_p->vdes = vol_fd;
	      sys_vol_info_p->lockf_type = lockf_type;
	      strncpy_bufsize (sys_vol_info_p->vlabel, vol_label_p);
	      sys_vol_info_p->next = fileio_Sys_vol_info_header.anchor.next;
	      fileio_Sys_vol_info_header.anchor.next = sys_vol_info_p;
	      fileio_Sys_vol_info_header.num_vols++;
#if defined(WINDOWS)
	      pthread_mutex_init (&sys_vol_info_p->sysvol_mutex, NULL);
#endif /* WINDOWS */
	    }
	}
      else
	{
	  sys_vol_info_p = &fileio_Sys_vol_info_header.anchor;
	  sys_vol_info_p->volid = vol_id;
	  sys_vol_info_p->vdes = vol_fd;
	  sys_vol_info_p->lockf_type = lockf_type;
	  sys_vol_info_p->next = NULL;
	  strncpy_bufsize (sys_vol_info_p->vlabel, vol_label_p);
#if defined(WINDOWS)
	  pthread_mutex_init (&sys_vol_info_p->sysvol_mutex, NULL);
#endif /* WINDOWS */
	  fileio_Sys_vol_info_header.num_vols++;
	}

      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
    }

  return vol_fd;
}

/*
 * fileio_decache () - Decache volume information. Used when the volume is
 *                 dismounted
 *   return: void
 *   vdes(in): I/O Volume descriptor
 */
static void
fileio_decache (THREAD_ENTRY * thread_p, int vol_fd)
{
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p, *prev_sys_vol_info_p;
  FILEIO_VOLUME_INFO *vol_info_p;
  int vol_id, prev_vol;
  int rv;
  APPLY_ARG arg = { 0 };

  rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
  /* sys volume ? */
  for ((sys_vol_info_p = &fileio_Sys_vol_info_header.anchor, prev_sys_vol_info_p = NULL);
       (sys_vol_info_p != NULL && sys_vol_info_p->vdes != NULL_VOLDES);
       prev_sys_vol_info_p = sys_vol_info_p, sys_vol_info_p = sys_vol_info_p->next)
    {
      if (sys_vol_info_p->vdes == vol_fd)
	{
	  if (prev_sys_vol_info_p == NULL)
	    {
	      if (fileio_Sys_vol_info_header.anchor.next != NULL)
		{
		  /* copy next volinfo to anchor. */
		  sys_vol_info_p = fileio_Sys_vol_info_header.anchor.next;
		  fileio_Sys_vol_info_header.anchor.volid = sys_vol_info_p->volid;
		  fileio_Sys_vol_info_header.anchor.vdes = sys_vol_info_p->vdes;
		  fileio_Sys_vol_info_header.anchor.lockf_type = sys_vol_info_p->lockf_type;
		  strncpy (fileio_Sys_vol_info_header.anchor.vlabel, sys_vol_info_p->vlabel, PATH_MAX);
		  fileio_Sys_vol_info_header.anchor.next = sys_vol_info_p->next;
#if defined(SERVER_MODE) && defined(WINDOWS)
		  pthread_mutex_destroy (&sys_vol_info_p->sysvol_mutex);
#endif /* WINDOWS */
		  fileio_free_system_volume_info (sys_vol_info_p);
		}
	      else
		{
		  fileio_Sys_vol_info_header.anchor.volid = NULL_VOLID;
		  fileio_Sys_vol_info_header.anchor.vdes = NULL_VOLDES;
		  fileio_Sys_vol_info_header.anchor.lockf_type = FILEIO_NOT_LOCKF;
		  fileio_Sys_vol_info_header.anchor.vlabel[0] = '\0';
		  fileio_Sys_vol_info_header.anchor.next = NULL;
#if defined(SERVER_MODE) && defined(WINDOWS)
		  pthread_mutex_destroy (&fileio_Sys_vol_info_header.anchor.sysvol_mutex);
#endif /* WINDOWS */
		}
	    }
	  else
	    {
	      prev_sys_vol_info_p->next = sys_vol_info_p->next;
#if defined(SERVER_MODE) && defined(WINDOWS)
	      pthread_mutex_destroy (&sys_vol_info_p->sysvol_mutex);
#endif /* WINDOWS */
	      fileio_free_system_volume_info (sys_vol_info_p);
	    }
	  fileio_Sys_vol_info_header.num_vols--;
	  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
	  return;
	}
    }
  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
  arg.vdes = vol_fd;
  vol_info_p = fileio_traverse_permanent_volume (thread_p, fileio_is_volume_descriptor_equal, &arg);
  if (vol_info_p)
    {
      vol_id = vol_info_p->volid;

      /* update next_perm_volid, if needed */
      rv = pthread_mutex_lock (&fileio_Vol_info_header.mutex);
      if (fileio_Vol_info_header.next_perm_volid == vol_id + 1)
	{
	  fileio_Vol_info_header.next_perm_volid = fileio_find_previous_perm_volume (thread_p, vol_id) + 1;
	}
      pthread_mutex_unlock (&fileio_Vol_info_header.mutex);

      vol_info_p->volid = NULL_VOLID;
      vol_info_p->vdes = NULL_VOLDES;
      vol_info_p->lockf_type = FILEIO_NOT_LOCKF;
      vol_info_p->vlabel[0] = '\0';
#if defined(SERVER_MODE) && defined(WINDOWS)
      pthread_mutex_destroy (&vol_info_p->vol_mutex);
#endif /* WINDOWS */
      return;
    }

  arg.vdes = vol_fd;
  vol_info_p = fileio_traverse_temporary_volume (thread_p, fileio_is_volume_descriptor_equal, &arg);
  if (vol_info_p)
    {
      vol_id = vol_info_p->volid;

      /* update next_temp_volid, if needed */
      rv = pthread_mutex_lock (&fileio_Vol_info_header.mutex);
      if (fileio_Vol_info_header.next_temp_volid == vol_id - 1)
	{
	  prev_vol = fileio_find_previous_temp_volume (thread_p, vol_id);
	  /* if prev_vol is NULL_VOLID, this volume is last volume */
	  fileio_Vol_info_header.next_temp_volid = (prev_vol != NULL_VOLID) ? (prev_vol - 1) : (LOG_MAX_DBVOLID);
	}

      pthread_mutex_unlock (&fileio_Vol_info_header.mutex);

      vol_info_p->volid = NULL_VOLID;
      vol_info_p->vdes = NULL_VOLDES;
      vol_info_p->lockf_type = FILEIO_NOT_LOCKF;
      vol_info_p->vlabel[0] = '\0';
#if defined(SERVER_MODE) && defined(WINDOWS)
      pthread_mutex_destroy (&vol_info_p->vol_mutex);
#endif /* WINDOWS */
      return;
    }
}

/*
 * fileio_get_volume_label ()
 *  - Find the name of a mounted volume given its permanent volume identifier
 *   return: Volume label
 *   volid(in): Permanent volume identifier
 */
char *
fileio_get_volume_label (VOLID vol_id, bool is_peek)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;
  char *vol_label_p = NULL;
  int i, j, rv;
  APPLY_ARG arg = { 0 };

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL);
  if (vol_id > NULL_VOLID)
    {
      /* perm volume */
      if (vol_id < fileio_Vol_info_header.next_temp_volid)
	{
	  if (vol_id >= fileio_Vol_info_header.max_perm_vols)
	    {
	      return NULL;
	    }

	  i = vol_id / FILEIO_VOLINFO_INCREMENT;
	  j = vol_id % FILEIO_VOLINFO_INCREMENT;
	}
      else
	{
	  /* volid is the next temp volume id */
	  if ((LOG_MAX_DBVOLID - vol_id) >= fileio_Vol_info_header.max_temp_vols)
	    {
	      return NULL;
	    }

	  i = fileio_Vol_info_header.num_volinfo_array - 1 - (LOG_MAX_DBVOLID - vol_id) / FILEIO_VOLINFO_INCREMENT;
	  j = FILEIO_VOLINFO_INCREMENT - 1 - (LOG_MAX_DBVOLID - vol_id) % FILEIO_VOLINFO_INCREMENT;
	}
      vol_info_p = &fileio_Vol_info_header.volinfo[i][j];
      vol_label_p = (char *) vol_info_p->vlabel;
    }
  else
    {
      /* system volume */
      rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
      arg.vol_id = vol_id;
      sys_vol_info_p = fileio_find_system_volume (NULL, fileio_is_system_volume_id_equal, &arg);
      if (sys_vol_info_p)
	{
	  vol_label_p = (char *) sys_vol_info_p->vlabel;
	}

      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
    }

  if (!is_peek)
    {
      char *ret = strdup (vol_label_p);

      if (ret == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) strlen (vol_label_p));
	}

      return ret;
    }

  return vol_label_p;
}

/*
 * fileio_get_volume_label_by_fd ()
 *   - Find the name of a mounted volume given its file descriptor
 *   return: Volume label
 *   vol_fd(in): volume descriptor
 */
char *
fileio_get_volume_label_by_fd (int vol_fd, bool is_peek)
{
  return fileio_get_volume_label (fileio_get_volume_id (vol_fd), is_peek);
}


/*
 * fileio_get_volume_id () - Find volume identifier of a mounted volume given its
 *               descriptor
 *   return: The volume identifier
 *   vdes(in): I/O volume descriptor
 */
static VOLID
fileio_get_volume_id (int vol_fd)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;
  VOLID vol_id = NULL_VOLID;
  int rv;
  APPLY_ARG arg = { 0 };

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLID);
  /* sys volume ? */
  rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
  arg.vdes = vol_fd;
  sys_vol_info_p = fileio_find_system_volume (NULL, fileio_is_system_volume_descriptor_equal, &arg);
  if (sys_vol_info_p)
    {
      vol_id = sys_vol_info_p->volid;
      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
      return vol_id;
    }

  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);

  arg.vdes = vol_fd;
  vol_info_p = fileio_traverse_permanent_volume (NULL, fileio_is_volume_descriptor_equal, &arg);
  if (vol_info_p)
    {
      return vol_info_p->volid;
    }

  arg.vdes = vol_fd;
  vol_info_p = fileio_traverse_temporary_volume (NULL, fileio_is_volume_descriptor_equal, &arg);
  if (vol_info_p)
    {
      return vol_info_p->volid;
    }

  return vol_id;
}

static bool
fileio_is_volume_label_equal (THREAD_ENTRY * thread_p, FILEIO_VOLUME_INFO * vol_info_p, APPLY_ARG * arg)
{
  return (util_compare_filepath (vol_info_p->vlabel, arg->vol_label) == 0);
}

/*
 * fileio_find_volume_id_with_label () - Find the volume identifier given the volume label of
 *                      a mounted volume
 *   return: The volume identifier
 *   vlabel(in): Volume Name/label
 */
VOLID
fileio_find_volume_id_with_label (THREAD_ENTRY * thread_p, const char *vol_label_p)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;
  VOLID vol_id = NULL_VOLID;
  int rv;
  APPLY_ARG arg = { 0 };

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLID);
  rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
  arg.vol_label = vol_label_p;
  sys_vol_info_p = fileio_find_system_volume (thread_p, fileio_is_system_volume_label_equal, &arg);
  if (sys_vol_info_p)
    {
      vol_id = sys_vol_info_p->volid;
      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
      return vol_id;
    }

  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);

  arg.vol_label = vol_label_p;
  vol_info_p = fileio_traverse_permanent_volume (thread_p, fileio_is_volume_label_equal, &arg);
  if (vol_info_p)
    {
      return vol_info_p->volid;
    }

  arg.vol_label = vol_label_p;
  vol_info_p = fileio_traverse_temporary_volume (thread_p, fileio_is_volume_label_equal, &arg);
  if (vol_info_p)
    {
      return vol_info_p->volid;
    }

  return vol_id;
}

bool
fileio_is_temp_volume (THREAD_ENTRY * thread_p, VOLID volid)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  APPLY_ARG arg = { 0 };

  if (volid == NULL_VOLID)
    {
      return false;
    }

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (false);

  arg.vol_id = volid;
  vol_info_p = fileio_traverse_temporary_volume (thread_p, fileio_is_volume_id_equal, &arg);
  if (vol_info_p)
    {
      assert (fileio_get_volume_descriptor (volid) != NULL_VOLDES);
      return true;
    }

  return false;
}

/*
 * fileio_is_permanent_volume_descriptor () - Check whether is permanent volume descriptor.
 *   return: I/O volume descriptor
 *   vol_fd(in): Volume descriptor to check.
 */
bool
fileio_is_permanent_volume_descriptor (THREAD_ENTRY * thread_p, int vol_fd)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  APPLY_ARG arg = { 0 };

  if (vol_fd == NULL_VOLDES)
    {
      return false;
    }

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (false);

  arg.vdes = vol_fd;
  vol_info_p = fileio_traverse_permanent_volume (thread_p, fileio_is_volume_descriptor_equal, &arg);
  if (vol_info_p)
    {
      return true;
    }

  return false;
}

VOLID
fileio_find_next_perm_volume (THREAD_ENTRY * thread_p, VOLID volid)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  APPLY_ARG arg = { 0 };

  if (volid == NULL_VOLID)
    {
      return NULL_VOLID;
    }

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLID);

  arg.vol_id = volid;
  vol_info_p = fileio_traverse_permanent_volume (thread_p, fileio_is_volume_id_gt, &arg);
  if (vol_info_p)
    {
      assert (fileio_get_volume_descriptor (volid) != NULL_VOLDES);
      return vol_info_p->volid;
    }

  return NULL_VOLID;
}

VOLID
fileio_find_previous_perm_volume (THREAD_ENTRY * thread_p, VOLID volid)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  APPLY_ARG arg = { 0 };

  if (volid == NULL_VOLID)
    {
      return NULL_VOLID;
    }

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLID);

  arg.vol_id = volid;
  vol_info_p = fileio_reverse_traverse_permanent_volume (thread_p, fileio_is_volume_id_lt, &arg);
  if (vol_info_p)
    {
      assert (fileio_get_volume_descriptor (volid) != NULL_VOLDES);
      return vol_info_p->volid;
    }

  return NULL_VOLID;
}

VOLID
fileio_find_previous_temp_volume (THREAD_ENTRY * thread_p, VOLID volid)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  APPLY_ARG arg = { 0 };

  if (volid == NULL_VOLID)
    {
      return NULL_VOLID;
    }

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLID);

  arg.vol_id = volid;
  vol_info_p = fileio_reverse_traverse_temporary_volume (thread_p, fileio_is_volume_id_gt, &arg);
  if (vol_info_p)
    {
      assert (fileio_get_volume_descriptor (volid) != NULL_VOLDES);
      return vol_info_p->volid;
    }

  return NULL_VOLID;
}

/*
 * fileio_get_volume_descriptor () - Find the volume descriptor given the volume permanent
 *              identifier
 *   return: I/O volume descriptor
 *   volid(in): Permanent volume identifier
 */
int
fileio_get_volume_descriptor (VOLID vol_id)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;
  int vol_fd = NULL_VOLDES;
  int i, j, rv;
  APPLY_ARG arg = { 0 };

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLDES);
  if (vol_id > NULL_VOLID)
    {
      /* perm volume */
      if (vol_id < fileio_Vol_info_header.next_temp_volid)
	{
	  if (vol_id >= fileio_Vol_info_header.max_perm_vols)
	    {
	      return NULL_VOLDES;
	    }
	  i = vol_id / FILEIO_VOLINFO_INCREMENT;
	  j = vol_id % FILEIO_VOLINFO_INCREMENT;
	}
      else
	{
	  /* volid is the next temp volume id */
	  if ((LOG_MAX_DBVOLID - vol_id) >= fileio_Vol_info_header.max_temp_vols)
	    {
	      return NULL_VOLDES;
	    }
	  i = fileio_Vol_info_header.num_volinfo_array - 1 - (LOG_MAX_DBVOLID - vol_id) / FILEIO_VOLINFO_INCREMENT;
	  j = FILEIO_VOLINFO_INCREMENT - 1 - (LOG_MAX_DBVOLID - vol_id) % FILEIO_VOLINFO_INCREMENT;
	}
      vol_info_p = &fileio_Vol_info_header.volinfo[i][j];
      vol_fd = vol_info_p->vdes;
    }
  else
    {
      rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
      arg.vol_id = vol_id;
      sys_vol_info_p = fileio_find_system_volume (NULL, fileio_is_system_volume_id_equal, &arg);
      if (sys_vol_info_p)
	{
	  vol_fd = sys_vol_info_p->vdes;
	}

      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
    }

  return vol_fd;
}

/*
 * fileio_find_volume_descriptor_with_label () - Find the volume descriptor given the volume label/name
 *   return: Volume Name/label
 *   vlabel(in): I/O volume descriptor
 */
int
fileio_find_volume_descriptor_with_label (const char *vol_label_p)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;
  int vol_fd = NULL_VOLDES;
  int rv;
  APPLY_ARG arg = { 0 };

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (NULL_VOLDES);
  rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
  arg.vol_label = vol_label_p;
  sys_vol_info_p = fileio_find_system_volume (NULL, fileio_is_system_volume_label_equal, &arg);
  if (sys_vol_info_p)
    {
      vol_fd = sys_vol_info_p->vdes;
      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
      return vol_fd;
    }

  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);

  arg.vol_label = vol_label_p;
  vol_info_p = fileio_traverse_permanent_volume (NULL, fileio_is_volume_label_equal, &arg);
  if (vol_info_p)
    {
      return vol_info_p->vdes;
    }

  arg.vol_label = vol_label_p;
  vol_info_p = fileio_traverse_temporary_volume (NULL, fileio_is_volume_label_equal, &arg);
  if (vol_info_p)
    {
      return vol_info_p->vdes;
    }

  return vol_fd;
}

/*
 * fileio_get_lockf_type () - Find the lock type applied to a mounted volume
 *   return: lockf_type
 *   vdes(in): I/O volume descriptor
 */
static FILEIO_LOCKF_TYPE
fileio_get_lockf_type (int vol_fd)
{
  FILEIO_VOLUME_INFO *vol_info_p;
  FILEIO_SYSTEM_VOLUME_INFO *sys_vol_info_p;
  FILEIO_LOCKF_TYPE lockf_type = FILEIO_NOT_LOCKF;
  int rv;
  APPLY_ARG arg = { 0 };

  FILEIO_CHECK_AND_INITIALIZE_VOLUME_HEADER_CACHE (FILEIO_NOT_LOCKF);
  rv = pthread_mutex_lock (&fileio_Sys_vol_info_header.mutex);
  arg.vdes = vol_fd;
  sys_vol_info_p = fileio_find_system_volume (NULL, fileio_is_system_volume_descriptor_equal, &arg);
  if (sys_vol_info_p)
    {
      lockf_type = sys_vol_info_p->lockf_type;
      pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);
      return lockf_type;
    }
  pthread_mutex_unlock (&fileio_Sys_vol_info_header.mutex);

  arg.vdes = vol_fd;
  vol_info_p = fileio_traverse_permanent_volume (NULL, fileio_is_volume_descriptor_equal, &arg);
  if (vol_info_p)
    {
      return vol_info_p->lockf_type;
    }

  arg.vdes = vol_fd;
  vol_info_p = fileio_traverse_temporary_volume (NULL, fileio_is_volume_descriptor_equal, &arg);
  if (vol_info_p)
    {
      return vol_info_p->lockf_type;
    }

  return lockf_type;
}

/*
 * fileio_get_zip_method_string () - return the string name of the compression method
 *   return: pointer to string containing name of zip_method
 *   zip_method(in): the compression method to convert
 */
const char *
fileio_get_zip_method_string (FILEIO_ZIP_METHOD zip_method)
{
  switch (zip_method)
    {
    case FILEIO_ZIP_NONE_METHOD:
      return ("NONE");

    case FILEIO_ZIP_LZO1X_METHOD:
      return ("LZO1X");

    case FILEIO_ZIP_LZ4_METHOD:
      return ("LZ4");

    case FILEIO_ZIP_ZLIB_METHOD:
      return ("ZLIB");

    default:
      return ("UNKNOWN");
    }
}

/*
 * fileio_get_zip_level_string () - return the string name of the compression level
 *   return: pointer to string containing name of zip_level
 *   zip_level(in): the compression level to convert
 */
const char *
fileio_get_zip_level_string (FILEIO_ZIP_LEVEL zip_level)
{
  switch (zip_level)
    {
    case FILEIO_ZIP_NONE_LEVEL:
      return ("NONE");

    case FILEIO_ZIP_1_LEVEL:
      return ("ZIP LEVEL 1");

    default:
      return ("UNKNOWN");
    }
}

#if !defined(WINDOWS)
/*
 * fileio_symlink () -
 *   return:
 *   src(in):
 *   dest(in):
 *   overwrite(in):
 */
int
fileio_symlink (const char *src_p, const char *dest_p, int overwrite)
{
  if (overwrite && fileio_is_volume_exist (dest_p))
    {
      unlink (dest_p);
    }

  if (symlink (src_p, dest_p) == -1)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_BO_CANNOT_CREATE_LINK, 2, src_p, dest_p);
      return ER_FAILED;
    }

  return NO_ERROR;
}

/*
 * fileio_lock_region () -
 *   return:
 *   fd(in):
 *   cmd(in):
 *   type(in):
 *   offset(in):
 *   whence(in):
 *   len(in):
 */
static int
fileio_lock_region (int fd, int cmd, int type, off_t offset, int whence, off_t len)
{
  struct flock lock;

  lock.l_type = type;		/* F_RDLOCK, F_WRLOCK, F_UNLOCK */
  lock.l_start = offset;	/* byte offset, relative to l_whence */
  lock.l_whence = whence;	/* SEEK_SET, SEEK_CUR, SEEK_END */
  lock.l_len = len;		/* #bytes (O means to EOF) */
  return fcntl (fd, cmd, &lock);
}
#endif /* !WINDOWS */

#if defined(ENABLE_UNUSED_FUNCTION)
#if defined(SERVER_MODE)
/*
 * fileio_os_sysconf () -
 *   return:
 */
int
fileio_os_sysconf (void)
{
  long nprocs = -1;

#if defined(_SC_NPROCESSORS_ONLN)
  nprocs = sysconf (_SC_NPROCESSORS_ONLN);
#elif defined(_SC_NPROC_ONLN)
  nprocs = sysconf (_SC_NPROC_ONLN);
#elif defined(_SC_CRAY_NCPU)
  nprocs = sysconf (_SC_CRAY_NCPU);
#elif defined(WINDOWS)
  {
    SYSTEM_INFO sysinfo;
    /* determine the base of virtual memory */
    GetSystemInfo (&sysinfo);
    nprocs = sysinfo.dwNumberOfProcessors;
  }
#else /* WINDOWS */
  ;				/* give up */
#endif /* WINDOWS */
  return (nprocs > 1) ? (int) nprocs : 1;
}
#endif /* SERVER_MODE */
#endif

/*
 * fileio_initialize_res () -
 *   return:
 */
void
fileio_initialize_res (THREAD_ENTRY * thread_p, FILEIO_PAGE * io_page, PGLENGTH page_size)
{
  fileio_init_lsa_of_page (io_page, page_size);
  io_page->prv.pageid = -1;
  io_page->prv.volid = -1;

  io_page->prv.ptype = '\0';
  io_page->prv.pflag = '\0';
  io_page->prv.p_reserve_1 = 0;
  io_page->prv.p_reserve_2 = 0;
  io_page->prv.tde_nonce = 0;
}


/*
 * fileio_page_check_corruption - Check whether the page is corrupted.
 *   return: error code
 *   thread_p (in): thread entry
 *   io_page (in): the page
 *   is_page_corrupted (out): true, if the page is corrupted.
 */
int
fileio_page_check_corruption (THREAD_ENTRY * thread_p, FILEIO_PAGE * io_page, bool * is_page_corrupted)
{
  assert (io_page != NULL && is_page_corrupted != NULL);

  *is_page_corrupted = !fileio_is_page_sane (io_page, IO_PAGESIZE);

  return NO_ERROR;
}

bool
fileio_is_formatted_page (THREAD_ENTRY * thread_p, const char *io_page, PGLENGTH page_size)
{
  char *ref_page;
  bool is_formatted = false;

  ref_page = (char *) malloc (page_size);
  if (ref_page == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) page_size);
      return false;
    }

  memset ((char *) ref_page, 0, page_size);
  (void) fileio_initialize_res (thread_p, (FILEIO_PAGE *) ref_page, page_size);

  if (memcmp (io_page, ref_page, page_size) == 0)
    {
      is_formatted = true;
    }

  free_and_init (ref_page);
  return is_formatted;
}

/*
 * fileio_lob_remove_dir () - Remove LOB directory(OS level).
 *
 * return: error code.
 * path (in): An absolute path under the LOB directory.
 */
int
fileio_lob_remove_dir (char *path)
{
#if defined(SERVER_MODE) || defined(SA_MODE)
  DIR *dir_p;
  struct dirent *dir_entry;
  struct stat statbuf;
  char sub_path[PATH_MAX];
  int result = 0;

  dir_p = opendir (path);
  if (dir_p == NULL)
    {
      return ER_ES_INVALID_PATH;
    }

  while ((dir_entry = readdir (dir_p)) != NULL && result == 0)
    {
      if (strcmp (dir_entry->d_name, ".") == 0 || strcmp (dir_entry->d_name, "..") == 0)
	{
	  continue;
	}

#if defined (__GNUC__)
      DISABLE_FMT_TRUNC_WARNING
#endif
	snprintf (sub_path, PATH_MAX, "%s%c%s", path, PATH_SEPARATOR, dir_entry->d_name);

#if defined (__GNUC__)
      ENABLE_FMT_TRUNC_WARNING
#endif
	if (stat (sub_path, &statbuf) != 0)
	{
	  continue;
	}

      if (S_ISDIR (statbuf.st_mode))
	{
	  result = fileio_lob_remove_dir (sub_path);
	}
      else
	{
	  result = unlink (sub_path);
	}
    }
  if (result != 0)
    {
      return ER_FAILED;
    }

  result = closedir (dir_p);
  if (result != 0)
    {
      return ER_FAILED;
    }

  result = rmdir (path);
  if (result != 0)
    {
      return ER_FAILED;
    }

  return NO_ERROR;
#else /* SERVER_MODE || SA_MODE */
  return ER_FAILED;		/* Not supported in CS_MODE because it handles server-side external storage. */
#endif /* SERVER_MODE || SA_MODE */
}

/*
 * fileio_lob_remove_matching_dir () - Remove LOB subdirectories whose names match the given keyword by calling
 *                                    fileio_lob_remove_dir().
 *
 * return: error code.
 * keyword (in): If the keyword ends in '_', every directory under the LOB path whose name starts with it is removed
 *               (e.g. the table-level keyword "<h>_<v>_<f>_", or the temporary dir keyword "ces_temp_").
 *               Otherwise only the directory with exactly that name is removed (e.g. "<h>_<v>_<f>_<a>").
 *
 * Note: A prefix match on an attribute-level name would also remove the directories of other attributes of the
 *       table whose names start with it.
 */
int
fileio_lob_remove_matching_dir (const char *keyword)
{
#if defined(SERVER_MODE) || defined(SA_MODE)
  DIR *dir_p;
  struct dirent *dir_entry;
  struct stat statbuf;
  char sub_path[PATH_MAX];
  int result = 0;
  size_t keyword_len = strlen (keyword);
  bool is_prefix_match = keyword_len > 0 && keyword[keyword_len - 1] == '_';

  dir_p = opendir (es_base_dir);
  if (dir_p == NULL)
    {
      /*
       * If opendir() failed (e.g., when es_base_dir is an invalid path),
       * ignore the error in order to start the server nomally.
       * This approach follows the design of es_init().
       */
      return NO_ERROR;
    }

  while ((dir_entry = readdir (dir_p)) != NULL && result == 0)
    {
      if (strcmp (dir_entry->d_name, ".") == 0 || strcmp (dir_entry->d_name, "..") == 0)
	{
	  continue;
	}

      if (is_prefix_match ? strncmp (dir_entry->d_name, keyword, keyword_len) == 0
	  : strcmp (dir_entry->d_name, keyword) == 0)
	{
#if defined (__GNUC__)
	  DISABLE_FMT_TRUNC_WARNING
#endif
	    snprintf (sub_path, PATH_MAX, "%s%c%s", es_base_dir, PATH_SEPARATOR, dir_entry->d_name);

#if defined (__GNUC__)
	  ENABLE_FMT_TRUNC_WARNING
#endif
	    if (stat (sub_path, &statbuf) != 0)
	    {
	      continue;
	    }
	  if (S_ISDIR (statbuf.st_mode))
	    {
	      result = fileio_lob_remove_dir (sub_path);
	    }
	  else
	    {
	      /* This case should never happen. */
	    }
	}
    }
  if (result != 0)
    {
      return ER_FAILED;
    }

  result = closedir (dir_p);
  if (result != 0)
    {
      return ER_FAILED;
    }

  return NO_ERROR;
#else /* SERVER_MODE || SA_MODE */
  return ER_FAILED;		/* Not supported in CS_MODE because it handles server-side external storage. */
#endif /* SERVER_MODE || SA_MODE */
}
