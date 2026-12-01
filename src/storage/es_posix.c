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
 * es_posix.c - POSIX FS API for external storage supports (at server)
 */

#include "config.h"

#include <stdio.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <assert.h>
#if defined(WINDOWS)
#include <io.h>
#define S_ISDIR(m) ((m) & S_IFDIR)
typedef int mode_t;
#else
#include <unistd.h>
#include <sys/vfs.h>
#include <string.h>
#endif /* !WINDOWS */

#include "porting.h"
#include "thread_compat.hpp"
#include "error_manager.h"
#include "system_parameter.h"
#include "error_code.h"
#include "es_posix.h"
#if defined (SERVER_MODE)
#include "thread_entry.hpp"
#include "thread_manager.hpp"	// for thread_get_thread_entry_info
#endif // SERVER_MODE
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define ES_POSIX_COPY_BUFSIZE		(4096 * 4)	/* 16K */

#if defined (SA_MODE) || defined (SERVER_MODE)
/* es_posix_base_dir - */
char es_base_dir[PATH_MAX] = { 0 };

static int es_get_unique_name (char *dirname1, char *dirname2, const char *dir_prefix, const char *metaname,
			       char *filename);
static int es_make_file_name (char *filename, const char *metaname, const char *key);
static const char *es_path_key (const char *path);
static int es_make_parent_dirs (const char *abs_path);
static int es_rename_file_no_replace (const char *src_path, char *dst_path);

static int es_abs_open (const char *abs_path, int flags);
static int es_abs_open (const char *abs_path, int flags, mode_t mode);
static int es_make_abs_path (char *abs_path, const char *src_path);


/*
 * es_posix_get_unique_name - make unique path string for external file
 *
 * return: error code, ER_ES_INVALID_PATH or NO_ERROR
 * dirname1(out): first level directory name which is generated
 * dirname2(out): second level directory name which is generated
 * dir_prefix(in): prefix of the generated directory names (ES_POSIX_TEMP_DIR_PREFIX or ES_POSIX_DIR_PREFIX)
 * metaname(in): meta name, the first part of the file name
 * filename(out): generated file name
 */
static int
es_get_unique_name (char *dirname1, char *dirname2, const char *dir_prefix, const char *metaname, char *filename)
{
  UINT64 unum;
  int hashval;
  int r;
  int ret;
  char key[NAME_MAX];

#if defined(SERVER_MODE)
  THREAD_ENTRY *thread_p;

  thread_p = thread_get_thread_entry_info ();
  assert (thread_p != NULL);

  r = rand_r (&thread_p->rand_seed);
#else
  r = rand ();
#endif

  /* defensive, we don't want minus in filename */
  r = r < 0 ? r * (-1) : r;

  /* get unique numbers */
  unum = es_get_unique_num ();

  /* make a file name & a dir name */
  snprintf (key, NAME_MAX, "%020llu_%04d", (unsigned long long) unum, r % 10000);
  ret = es_make_file_name (filename, metaname, key);
  if (ret != NO_ERROR)
    {
      return ret;
    }

  hashval = es_name_hash_func (ES_POSIX_HASH1, filename);
  snprintf (dirname1, NAME_MAX, "%s%03d", dir_prefix, hashval);

  hashval = es_name_hash_func (ES_POSIX_HASH2, filename);
  snprintf (dirname2, NAME_MAX, "%s%03d", dir_prefix, hashval);

  return NO_ERROR;
}

/*
 * es_make_file_name - make a file name "<meta>.<key>" that fits in a char[NAME_MAX] buffer
 *
 * return: error code, ER_ES_INVALID_PATH or NO_ERROR
 * filename(out): generated file name
 * metaname(in): meta name, truncated if the name would be too long
 * key(in): key of the file
 *
 * Note: The key (the text after the last '.') identifies the file in the lob locator tree of the transaction, so it is
 *       never truncated: a truncated key could collide with the key of another file. Only the meta is truncated.
 */
static int
es_make_file_name (char *filename, const char *metaname, const char *key)
{
  size_t key_len, meta_len;

  assert (metaname != NULL);
  if (metaname == NULL)
    {
      metaname = "";
    }

  key_len = strlen (key);
  if (key_len + 2 > NAME_MAX)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, key);
      return ER_ES_INVALID_PATH;
    }

  meta_len = strlen (metaname);
  if (meta_len > NAME_MAX - 2 - key_len)
    {
      meta_len = NAME_MAX - 2 - key_len;
    }

  snprintf (filename, NAME_MAX, "%.*s.%s", (int) meta_len, metaname, key);

  assert (strlen (filename) <= NAME_MAX - 1);
  assert (strcmp (strrchr (filename, '.') + 1, key) == 0);

  return NO_ERROR;
}

/*
 * es_path_key - get the key of a file path, the text after the last '.' of the file name
 *
 * return: pointer to the key in path, or NULL if the file name has no key
 * path(in): file path
 */
static const char *
es_path_key (const char *path)
{
  const char *name, *dot;

  name = strrchr (path, PATH_SEPARATOR);
  name = (name == NULL) ? path : name + 1;

  dot = strrchr (name, '.');
  return (dot == NULL) ? NULL : dot + 1;
}

/*
 * es_make_parent_dirs - create the parent directory of a file path, and its parent if it is missing too
 *
 * return: error code, ER_ES_GENERAL or NO_ERROR
 * abs_path(in): absolute file path
 *
 * Note: The second level covers <prefix>/ces_NNN when the table-level <prefix> dir is missing (e.g. lost or created
 *       by an older build). The lob base dir itself is never created.
 */
static int
es_make_parent_dirs (const char *abs_path)
{
  char dirbuf[PATH_MAX];
  char *p;
  int ret;

  strlcpy (dirbuf, abs_path, PATH_MAX);
  p = strrchr (dirbuf, PATH_SEPARATOR);
  if (p == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, abs_path);
      return ER_ES_INVALID_PATH;
    }
  *p = '\0';

  ret = mkdir (dirbuf, 0744);
  if (ret < 0 && errno == ENOENT)
    {
      p = strrchr (dirbuf, PATH_SEPARATOR);
      if (p != NULL)
	{
	  *p = '\0';
	  if (strcmp (dirbuf, es_base_dir) != 0 && (mkdir (dirbuf, 0744) == 0 || errno == EEXIST))
	    {
	      *p = PATH_SEPARATOR;
	      ret = mkdir (dirbuf, 0744);
	    }
	  else
	    {
	      *p = PATH_SEPARATOR;
	    }
	}
    }

  if (ret < 0 && errno != EEXIST)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", dirbuf);
      return ER_ES_GENERAL;
    }

  return NO_ERROR;
}

/*
 * es_rename_file_no_replace - rename a file, failing if the target already exists
 *
 * return: error code
 * src_path(in): file path to rename, relative or absolute
 * dst_path(in/out): target file path, relative or absolute; set to src_path if both name the same file
 *
 * Note: A relocated file keeps its key, so the target name is normally new. If it exists anyway, replacing it would
 *       silently destroy the file of another LOB, so this fails instead (os_rename_file replaces).
 *       If source and target are the same path (a file relocated back to where it already is), nothing is done.
 */
static int
es_rename_file_no_replace (const char *src_path, char *dst_path)
{
  const char *abs_src_path = src_path, *abs_dst_path = dst_path;
  char src_buf[PATH_MAX], dst_buf[PATH_MAX];
  int ret;

  if (es_make_abs_path (src_buf, src_path) > 0)
    {
      abs_src_path = src_buf;
    }

  if (es_make_abs_path (dst_buf, dst_path) > 0)
    {
      abs_dst_path = dst_buf;
    }

  if (strcmp (abs_src_path, abs_dst_path) == 0)
    {
      strcpy (dst_path, src_path);
      return NO_ERROR;
    }

  ret = es_make_parent_dirs (abs_dst_path);
  if (ret != NO_ERROR)
    {
      return ret;
    }

#if defined (WINDOWS)
  /* without MOVEFILE_REPLACE_EXISTING, MoveFileEx fails if the target exists */
  if (!MoveFileEx (abs_src_path, abs_dst_path, MOVEFILE_COPY_ALLOWED))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", abs_dst_path);
      return ER_ES_GENERAL;
    }
#else /* WINDOWS */
  {
    struct stat sbuf;

    if (stat (abs_dst_path, &sbuf) == 0)
      {
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", abs_dst_path);
	return ER_ES_GENERAL;
      }
    else if (errno != ENOENT)
      {
	er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", abs_dst_path);
	return ER_ES_GENERAL;
      }
  }

  if (rename (abs_src_path, abs_dst_path) < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", abs_src_path);
      return ER_ES_GENERAL;
    }
#endif /* !WINDOWS */

  return NO_ERROR;
}

/*
 * es_posix_make_dirs -
 *
 * return: error code, ER_ES_GENERAL or NO_ERROR
 * dirname1(in): first level directory name
 * dirname2(in): second level directory name
 */
int
es_make_dirs (const char *dirname1, const char *dirname2)
{
  char dirbuf[PATH_MAX];
  int ret;

#if defined (CUBRID_OWFS_POSIX_TWO_DEPTH_DIRECTORY)
retry:
  if (snprintf (dirbuf, PATH_MAX - 1, "%s%c%s%c%s", es_base_dir, PATH_SEPARATOR, dirname1, PATH_SEPARATOR, dirname2)
      < 0)
    {
      assert (false);
      return ER_ES_INVALID_PATH;
    }
  ret = mkdir (dirbuf, 0755);
  if (ret < 0 && errno == ENOENT)
    {
      n = snprintf (dirbuf, PATH_MAX - 1, "%s%c%s", es_base_dir, PATH_SEPARATOR, dirname1);
      ret = mkdir (dirbuf, 0755);
      if (ret == 0 || errno == EEXIST)
	{
	  goto retry;
	}
    }
#else
  if (snprintf (dirbuf, PATH_MAX - 1, "%s%c%s", es_base_dir, PATH_SEPARATOR, dirname1) < 0)
    {
      assert (false);
      return ER_ES_INVALID_PATH;
    }
  ret = mkdir (dirbuf, 0744);
#endif

  if (ret < 0 && errno != EEXIST)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", dirbuf);
      return ER_ES_GENERAL;
    }
  return NO_ERROR;
}

/*
 * es_abs_open -
 *
 * return: return code of file open
 * path(in): file path for open, relative or absolute
 *           if relative, (lob_base_path) + path will be opened
 */

static int
es_abs_open (const char *path, int flags)
{
  const char *abs_path = path;
  char path_buf[PATH_MAX];
  int ret = NO_ERROR;

  if ((ret = es_make_abs_path (path_buf, path)) < 0)
    {
      return ret;
    }

  if (ret > 0)
    {
      abs_path = path_buf;
    }

  return open (abs_path, flags);
}

static int
es_abs_open (const char *path, int flags, mode_t mode)
{
  const char *abs_path = path;
  char path_buf[PATH_MAX];
  int ret = NO_ERROR;

  if ((ret = es_make_abs_path (path_buf, path)) < 0)
    {
      return ret;
    }

  if (ret > 0)
    {
      abs_path = path_buf;
    }

  return open (abs_path, flags, mode);
}

/*
 * es_make_abs_path -
 *
 * return: return code, 0: already absolute path
 * path(in): file path for open, relative or absolute
 *           if relative, (lob_base_path) + path will be opened
 */
static int
es_make_abs_path (char *dst, const char *src)
{
  int ret = 0;

  if ((IS_ABS_PATH (src)) == false)
    {
      ret = snprintf (dst, PATH_MAX, "%s%c%s", es_base_dir, PATH_SEPARATOR, src);
    }

  return ret;
}
#endif /* SA_MODE || SERVER_MODE */


/*
 * es_posix_init - initialize posix module
 * 		   set the directory for external files
 *
 * return: error code, ER_ES_GENERAL or NO_ERRROR
 * basedir(in): base directory path
 */
int
es_posix_init (const char *base_path)
{
#if defined(SA_MODE) || defined(SERVER_MODE)
  int ret;
  struct stat sbuf;

  ret = stat (base_path, &sbuf);
  if (ret != 0 || !S_ISDIR (sbuf.st_mode))
    {
      /* failed to open base dir */
      er_set_with_oserror (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", base_path);
      return ER_ES_GENERAL;
    }

  /* set base dir */
  strlcpy (es_base_dir, base_path, PATH_MAX);
  return NO_ERROR;
#else /* SA_MODE || SERVER_MODE */
  return NO_ERROR;
#endif /* CS_MODE */
}

/*
 * es_posix_final - finalize posix module
 *
 * return: none
 */
void
es_posix_final (void)
{
  return;
}

#if defined(SA_MODE) || defined(SERVER_MODE)
/*
 * xes_posix_create_file - create a new external file with auto generated name
 *
 * return: error code, ER_ES_GENERAL or NO_ERRROR
 * new_path(out): file path newly created
 */
int
xes_posix_create_file (char *new_path)
{
  int fd;
  int ret, n;
  char dirname1[NAME_MAX], dirname2[NAME_MAX], filename[NAME_MAX];

retry:
  /* a new file is not referenced by any committed record yet, so it goes to a dedicated transient dir that is swept
   * at boot and shutdown; it is moved out of it when it is written to a record (see xes_posix_move_file_with_prefix
   * and xes_posix_rename_file) */
  ret = es_get_unique_name (dirname1, dirname2, ES_POSIX_TEMP_DIR_PREFIX, ES_POSIX_TEMP_FILE_PREFIX, filename);
  if (ret != NO_ERROR)
    {
      return ret;
    }
#if defined (CUBRID_OWFS_POSIX_TWO_DEPTH_DIRECTORY)
  n = snprintf (new_path, PATH_MAX - 1, "%s%c%s%c%s%c%s", es_base_dir, PATH_SEPARATOR, dirname1, PATH_SEPARATOR,
		dirname2, PATH_SEPARATOR, filename);
#else
  /* default */
  n = snprintf (new_path, PATH_MAX - 1, "%s%c%s", dirname1, PATH_SEPARATOR, filename);
#endif
  if (n < 0)
    {
      assert (false);
      return ER_ES_INVALID_PATH;
    }

  es_log ("xes_posix_create_file(): %s\n", new_path);

#if defined (WINDOWS)
  fd = es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, S_IRWXU);
#else /* WINDOWS */
  fd = es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH | O_LARGEFILE);
#endif /* !WINDOWS */
  if (fd < 0)
    {
      if (errno == ENOENT)
	{
	  ret = es_make_dirs (dirname1, dirname2);
	  if (ret != NO_ERROR)
	    {
	      return ret;
	    }
#if defined (WINDOWS)
	  fd = es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, S_IRWXU);
#else /* WINDOWs */
	  fd = es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH | O_LARGEFILE);
#endif /* !WINDOWS */
	}
    }

  if (fd < 0)
    {
      if (errno == EEXIST)
	{
	  goto retry;
	}
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", new_path);
      return ER_ES_GENERAL;
    }
  close (fd);
  return NO_ERROR;
}

/*
 * xes_posix_write_file - write to the external file
 *
 * return: error code, ER_ES_GENERAL or NO_ERRROR
 * path(in): file path
 */
ssize_t
xes_posix_write_file (const char *path, const void *buf, size_t count, off_t offset)
{
  struct stat pstat;
  int fd;
  ssize_t nbytes;
  size_t total = 0;
  const char *abs_path = path;
  char path_buf[PATH_MAX];

  if (es_make_abs_path (path_buf, path) > 0)
    {
      abs_path = path_buf;
    }

  es_log ("xes_posix_write_file(%s, count %d offset %ld)\n", abs_path, count, offset);

  /*
   * TODO: This block of codes prevents partial update or writing at advanced
   * position or something like that.
   * This restriction is introduced due to OwFS's capability.
   * We need to reconsider about this specification.
   */
  if (stat (abs_path, &pstat) < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", abs_path);
      return ER_ES_GENERAL;
    }
  if (offset != pstat.st_size)
    {
      char buf[PATH_MAX];
      snprintf (buf, PATH_MAX, "offset error %s", path);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", buf);
      return ER_ES_GENERAL;
    }

#if defined (WINDOWS)
  fd = es_abs_open (abs_path, O_WRONLY | O_APPEND | O_BINARY, S_IRWXU);
#else /* WINDOWs */
  fd = es_abs_open (abs_path, O_WRONLY | O_APPEND, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH | O_LARGEFILE);
#endif /* !WINDOWS */
  if (fd < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", path);
      return ER_ES_GENERAL;
    }

  while (count > 0)
    {
      if (lseek (fd, offset, SEEK_SET) != offset)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", path);
	  close (fd);
	  return ER_ES_GENERAL;
	}

      nbytes = write (fd, buf, (unsigned) count);
      if (nbytes <= 0)
	{
	  switch (errno)
	    {
	    case EINTR:
	    case EAGAIN:
	      continue;
	    default:
	      {
		er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", path);
		close (fd);
		return ER_ES_GENERAL;
	      }
	    }
	}

      offset += nbytes;
      count -= nbytes;
      buf = (char *) buf + nbytes;
      total += nbytes;
    }
  close (fd);

  return total;
}

/*
 * xes_posix_read_file - read from the external file
 *
 * return: error code, ER_ES_GENERAL or NO_ERRROR
 * path(in): file path
 */
ssize_t
xes_posix_read_file (const char *path, void *buf, size_t count, off_t offset)
{
  int fd;
  ssize_t nbytes;
  size_t total = 0;

  es_log ("xes_posix_read_file(%s, count %d offset %ld)\n", path, count, offset);

#if defined (WINDOWS)
  fd = es_abs_open (path, O_RDONLY | O_BINARY);
#else /* WINDOWS */
  fd = es_abs_open (path, O_RDONLY | O_LARGEFILE);
#endif /* !WINDOWS */
  if (fd < 0)
    {
      if (errno == ENOENT)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_FILE_NOT_FOUND, 1, path);
	  return ER_ES_FILE_NOT_FOUND;
	}
      else
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", path);
	  return ER_ES_GENERAL;
	}
    }

  while (count > 0)
    {
      if (lseek (fd, offset, SEEK_SET) != offset)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", path);
	  close (fd);
	  return ER_ES_GENERAL;
	}

      nbytes = read (fd, buf, (unsigned) count);
      if (nbytes < 0)
	{
	  switch (errno)
	    {
	    case EINTR:
	    case EAGAIN:
	      continue;
	    default:
	      {
		er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", path);
		close (fd);
		return ER_ES_GENERAL;
	      }
	    }
	}
      if (nbytes == 0)
	{
	  break;
	}

      offset += nbytes;
      count -= nbytes;
      buf = (char *) buf + nbytes;
      total += nbytes;
    }
  close (fd);

  return total;
}

/*
 * xes_posix_delete_file - delete the external file
 *
 * return: error code, ER_ES_GENERAL or NO_ERRROR
 * path(in): file path
 */
int
xes_posix_delete_file (const char *path)
{
  int ret;
  const char *abs_path = path;
  char buf[PATH_MAX];

  if (es_make_abs_path (buf, path) > 0)
    {
      abs_path = buf;
    }

  es_log ("xes_posix_delete_file(%s)\n", abs_path);

  ret = unlink (abs_path);
  if (ret < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", abs_path);
      return ER_ES_GENERAL;
    }

  return NO_ERROR;
}

/*
 * xes_posix_copy_file - copy the external file to new one
 *
 * return: error code, ER_ES_GENERAL or NO_ERRROR
 * src_path(in): file path to be copied
 * new_path(out): file path newly created
 */
int
xes_posix_copy_file (const char *src_path, char *metaname, char *new_path)
{
  int rd_fd, wr_fd, n;
  ssize_t ret;
  char dirname1[NAME_MAX], dirname2[NAME_MAX], filename[NAME_MAX];
  char buf[ES_POSIX_COPY_BUFSIZE];

  /* open a source file */
#if defined (WINDOWS)
  rd_fd = es_abs_open (src_path, O_RDONLY | O_BINARY);
#else /* WINDOWS */
  rd_fd = es_abs_open (src_path, O_RDONLY | O_LARGEFILE);
#endif /* !WINDOWS */
  if (rd_fd < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
      return ER_ES_GENERAL;
    }

retry:
  /* create a target file */
  ret = es_get_unique_name (dirname1, dirname2, ES_POSIX_DIR_PREFIX, metaname, filename);
  if (ret != NO_ERROR)
    {
      close (rd_fd);
      return (int) ret;
    }
#if defined (CUBRID_OWFS_POSIX_TWO_DEPTH_DIRECTORY)
  n = snprintf (new_path, PATH_MAX - 1, "%s%c%s%c%s%c%s", es_base_dir, PATH_SEPARATOR, dirname1, PATH_SEPARATOR,
		dirname2, PATH_SEPARATOR, filename);
#else
  /* default */
  n = snprintf (new_path, PATH_MAX - 1, "%s%c%s", dirname1, PATH_SEPARATOR, filename);
#endif
  if (n < 0)
    {
      close (rd_fd);

      assert (false);
      return ER_ES_INVALID_PATH;
    }

  es_log ("xes_posix_copy_file(%s, %s): %s\n", src_path, metaname, new_path);

#if defined (WINDOWS)
  wr_fd = es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, S_IRWXU);
#else /* WINDOWS */
  wr_fd = es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH | O_LARGEFILE);
#endif /* !WINDOWS */
  if (wr_fd < 0)
    {
      if (errno == ENOENT)
	{
	  ret = es_make_dirs (dirname1, dirname2);
	  if (ret != NO_ERROR)
	    {
	      close (rd_fd);
	      return ER_ES_GENERAL;
	    }
#if defined (WINDOWS)
	  wr_fd = es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL | O_BINARY, S_IRWXU);
#else /* WINDOWS */
	  wr_fd =
	    es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH | O_LARGEFILE);
#endif /* !WINDOWS */
	}
    }

  if (wr_fd < 0)
    {
      if (errno == EEXIST)
	{
	  goto retry;
	}
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", new_path);
      close (rd_fd);
      return ER_ES_GENERAL;
    }

  /* copy data */
  do
    {
      ret = read (rd_fd, buf, ES_POSIX_COPY_BUFSIZE);
      if (ret == 0)
	{
	  break;		/* end of file */
	}
      else if (ret < 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
	  break;
	}

      ret = write (wr_fd, buf, (unsigned) ret);
      if (ret <= 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", new_path);
	  break;
	}
    }
  while (ret > 0);

  close (rd_fd);
  close (wr_fd);

  return (ret < 0) ? ER_ES_GENERAL : NO_ERROR;
}

/*
 * xes_posix_copy_file_with_prefix - Similar to xes_posix_copy_file(), but handles only the ES_POSIX type and performs file copy
                              while adding a prefix to the destination path.
 *
 * return: error code
 * src_path(in): path of the original source file
 * metaname(in) : meta name combined with in_uri
 * prefix(in): prefix that will be added to the destination path when copying
 * new_path(out): new path of the copied file
 */
int
xes_posix_copy_file_with_prefix (const char *src_path, char *metaname, const char *prefix, char *new_path)
{
  int rd_fd, wr_fd, n = 0;
  ssize_t ret;
  char dirname1[NAME_MAX], dirname2[NAME_MAX], filename[NAME_MAX];
  char buf[ES_POSIX_COPY_BUFSIZE];
  char abs_path_buf[PATH_MAX];

  /* Check the existence of the source file by trying to open it */
  rd_fd = es_abs_open (src_path, O_RDONLY | O_LARGEFILE);
  if (rd_fd < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
      return ER_ES_GENERAL;
    }

retry:
  /* create a target file */
  ret = es_get_unique_name (dirname1, dirname2, ES_POSIX_DIR_PREFIX, metaname, filename);
  if (ret != NO_ERROR)
    {
      close (rd_fd);
      return (int) ret;
    }

  n = snprintf (new_path, PATH_MAX - 1, "%s%c%s%c%s", prefix, PATH_SEPARATOR, dirname1, PATH_SEPARATOR, filename);
  if (n < 0 || n >= PATH_MAX - 1)
    {
      close (rd_fd);
      return ER_ES_INVALID_PATH;
    }

  es_log ("xes_posix_copy_file_with_prefix(%s, %s): %s\n", src_path, metaname, new_path);

  /* check file existence */
  wr_fd = es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH | O_LARGEFILE);
  if (wr_fd < 0)
    {
      if (errno == ENOENT)
	{
	  const char *abs_new_path = new_path;

	  if (es_make_abs_path (abs_path_buf, new_path) > 0)
	    {
	      abs_new_path = abs_path_buf;
	    }

	  /* creates <prefix> too if it is missing */
	  ret = es_make_parent_dirs (abs_new_path);
	  if (ret != NO_ERROR)
	    {
	      close (rd_fd);
	      return (int) ret;
	    }

	  wr_fd =
	    es_abs_open (new_path, O_WRONLY | O_CREAT | O_EXCL, S_IRUSR | S_IWUSR | S_IRGRP | S_IROTH | O_LARGEFILE);
	}
    }

  if (wr_fd < 0)
    {
      if (errno == EEXIST)
	{
	  goto retry;
	}
      close (rd_fd);

      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", new_path);
      return ER_ES_GENERAL;
    }

  /* copy data */
  do
    {
      ret = read (rd_fd, buf, ES_POSIX_COPY_BUFSIZE);
      if (ret == 0)
	{
	  break;		/* end of file */
	}
      else if (ret < 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
	  break;
	}

      ret = write (wr_fd, buf, (unsigned) ret);
      if (ret <= 0)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", new_path);
	  break;
	}
    }
  while (ret > 0);

  close (rd_fd);
  close (wr_fd);

  return (ret < 0) ? ER_ES_GENERAL : NO_ERROR;
}

/*
 * xes_posix_rename_file - relocate a file out of its current directory, renaming it according to the metaname
 *
 * return: error code
 * src_path(in): file path to rename
 * metaname(in) : meta name combined with src_path
 * new_path(out): new file path, ces_NNN/<metaname>.<key of src_path>
 *
 * Note: Used when a record written by the client (object template) path references the file. The file must leave
 *       the transient dir (ces_temp_NNN), which is swept at boot and shutdown, so it is moved to a permanent base-level
 *       ces_NNN dir. The key is preserved because the lob locator tree of the transaction is keyed by it.
 */
int
xes_posix_rename_file (const char *src_path, const char *metaname, char *new_path)
{
  char dirname1[NAME_MAX], filename[NAME_MAX];
  const char *key;
  int ret, n;

  key = es_path_key (src_path);
  if (key == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, src_path);
      return ER_ES_INVALID_PATH;
    }

  ret = es_make_file_name (filename, metaname, key);
  if (ret != NO_ERROR)
    {
      return ret;
    }

  snprintf (dirname1, NAME_MAX, "%s%03d", ES_POSIX_DIR_PREFIX, (int) es_name_hash_func (ES_POSIX_HASH1, filename));

  n = snprintf (new_path, PATH_MAX - 1, "%s%c%s", dirname1, PATH_SEPARATOR, filename);
  if (n < 0 || n >= PATH_MAX - 1)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, src_path);
      return ER_ES_INVALID_PATH;
    }

  es_log ("xes_posix_rename_file(%s, %s): %s\n", src_path, metaname, new_path);

  return es_rename_file_no_replace (src_path, new_path);
}

/*
 * xes_posix_move_file_with_prefix - Moves a LOB file from the source path to a destination directory defined by the prefix.
 *
 * return: error code
 * src_path(in): Source file path
 * metaname(in) : Metadata used for the new file name
 * prefix(in) : prefix to be added to the destination path when moving the file
 * new_path(out): Resulting path of the moved file, <prefix>/ces_NNN/<metaname>.<key of src_path>
 *
 * Note: The key is preserved because the lob locator tree of the transaction is keyed by it; a new key would make
 *       later lookups of the moved file miss its entry.
 */
int
xes_posix_move_file_with_prefix (const char *src_path, const char *metaname, const char *prefix, char *new_path)
{
  char dirname1[NAME_MAX], filename[NAME_MAX];
  const char *key;
  int ret, n;

  key = es_path_key (src_path);
  if (key == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, src_path);
      return ER_ES_INVALID_PATH;
    }

  ret = es_make_file_name (filename, metaname, key);
  if (ret != NO_ERROR)
    {
      return ret;
    }

  snprintf (dirname1, NAME_MAX, "%s%03d", ES_POSIX_DIR_PREFIX, (int) es_name_hash_func (ES_POSIX_HASH1, filename));

  n = snprintf (new_path, PATH_MAX, "%s%c%s%c%s", prefix, PATH_SEPARATOR, dirname1, PATH_SEPARATOR, filename);
  if (n < 0 || n >= PATH_MAX)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, src_path);
      return ER_ES_INVALID_PATH;
    }
  es_log ("xes_posix_move_file_with_prefix(%s, %s): %s\n", src_path, metaname, new_path);

  /* creates <prefix> too if it is missing */
  return es_rename_file_no_replace (src_path, new_path);
}

/*
 * xes_posix_restore_file - move a file back to the exact path it had at a savepoint
 *
 * return: error code
 * cur_path(in): current file path
 * target_path(in): file path to restore
 */
int
xes_posix_restore_file (const char *cur_path, const char *target_path)
{
  char target_buf[PATH_MAX];

  strlcpy (target_buf, target_path, PATH_MAX);

  es_log ("xes_posix_restore_file(%s): %s\n", cur_path, target_buf);

  return es_rename_file_no_replace (cur_path, target_buf);
}

/*
 * es_make_lob_dir_name - make the name of the LOB directory of a table attribute
 *
 * return: error code
 * buf(out): directory name
 * size(in): size of buf
 * hpgid, volid, fileid(in): HFID of the table (HFID_AS_ARGS)
 * attrid(in): attribute id, or -1 to make the keyword that matches the directories of all attributes of the table
 *
 * Note: The fields are separated by '_' so that the names of different tables/attributes never prefix each other.
 *       An attribute-level name never ends in '_', the table-level keyword always does; fileio_lob_remove_matching_dir
 *       matches a keyword ending in '_' followed by decimal digits only, and any other keyword exactly.
 */
int
es_make_lob_dir_name (char *buf, size_t size, int hpgid, int volid, int fileid, int attrid)
{
  int n;

  if (attrid == -1)
    {
      n = snprintf (buf, size, "%d_%d_%d_", hpgid, volid, fileid);
    }
  else
    {
      assert (attrid >= 0);
      n = snprintf (buf, size, "%d_%d_%d_%d", hpgid, volid, fileid, attrid);
    }

  if (n < 0 || (size_t) n >= size)
    {
      assert (false);
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, "");
      return ER_ES_INVALID_PATH;
    }

  assert (attrid == -1 || buf[n - 1] != '_');

  return NO_ERROR;
}

/*
 * xes_posix_get_file_size - get the size of the external file
 *
 * return: file size, or ER_ES_GENERAL
 * path(in): file path
 */
off_t
xes_posix_get_file_size (const char *path)
{
  int ret;
  struct stat pstat;
  const char *abs_path = path;
  char buf[PATH_MAX];

  if (es_make_abs_path (buf, path) > 0)
    {
      abs_path = buf;
    }

  es_log ("xes_posix_get_file_size(%s)\n", abs_path);

  ret = stat (abs_path, &pstat);
  if (ret < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", abs_path);
      return -1;
    }

  return pstat.st_size;
}
#endif /* SA_MODE || SERVER_MODE */

/*
 * es_local_read_file - read from the local file
 *
 * return: error code, ER_ES_GENERAL or NO_ERRROR
 * path(in): file path
 */
int
es_local_read_file (const char *path, void *buf, size_t count, off_t offset)
{
  int fd;
  ssize_t nbytes;
  size_t total = 0;

  es_log ("es_local_read_file(%s, count %d offset %ld)\n", path, count, offset);

#if defined (WINDOWS)
  fd = open (path, O_RDONLY | O_BINARY);
#else /* WINDOWS */
  fd = open (path, O_RDONLY | O_LARGEFILE);
#endif /* !WINDOWS */
  if (fd < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "LOCAL", path);
      return ER_ES_GENERAL;
    }

  while (count > 0)
    {
      if (lseek (fd, offset, SEEK_SET) != offset)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "LOCAL", path);
	  close (fd);
	  return ER_ES_GENERAL;
	}

      nbytes = read (fd, buf, (unsigned) count);
      if (nbytes < 0)
	{
	  switch (errno)
	    {
	    case EINTR:
	    case EAGAIN:
	      continue;
	    default:
	      {
		er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "LOCAL", path);
		close (fd);
		return ER_ES_GENERAL;
	      }
	    }
	}
      if (nbytes == 0)
	{
	  break;
	}

      offset += nbytes;
      count -= nbytes;
      buf = (char *) buf + nbytes;
      total += nbytes;
    }
  close (fd);

  return (int) total;
}

/*
 * es_local_get_file_size - get the size of the external file
 *
 * return: file size, or ER_ES_GENERAL
 * path(in): file path
 */
off_t
es_local_get_file_size (const char *path)
{
  int ret;
  struct stat pstat;

  es_log ("es_local_get_file_size(%s)\n", path);

  ret = stat (path, &pstat);
  if (ret < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "LOCAL", path);
      return -1;
    }

  return pstat.st_size;
}
