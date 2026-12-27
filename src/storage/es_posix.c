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
#include <ctype.h>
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
#include "log_impl.h"		// for logtb_am_i_dba_client
#endif // SERVER_MODE
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#define ES_POSIX_COPY_BUFSIZE		(4096 * 4)	/* 16K */
/* a file name is "<meta>.<20 digits>_<4 digits>" (es_get_unique_name); the meta part gets what is left of NAME_MAX */
#define ES_POSIX_UNIQUE_SUFFIX_LEN	(1 + 20 + 1 + 4)
#define ES_POSIX_META_COMPONENT_SIZE	(NAME_MAX - ES_POSIX_UNIQUE_SUFFIX_LEN)

#if defined (SA_MODE) || defined (SERVER_MODE)
/* es_posix_base_dir - */
char es_base_dir[PATH_MAX] = { 0 };

static void es_get_unique_name (char *dirname1, char *dirname2, const char *dir_prefix, const char *metaname,
				char *filename);
static void es_rename_path (const char *src, char *tgt, char *metaname);
static void es_make_meta_component (char *dst, size_t size, const char *metaname);
static bool es_is_lob_file_path (const char *path);

static int es_abs_open (const char *abs_path, int flags);
static int es_abs_open (const char *abs_path, int flags, mode_t mode);
static int es_make_abs_path (char *abs_path, const char *src_path);
static int es_os_rename_file_abs (const char *src, const char *dst);


/*
 * es_posix_get_unique_name - make unique path string for external file
 *
 * return: none
 * dirname1(out): first level directory name which is generated
 * dirname2(out): second level directory name which is generated
 * dir_prefix(in): prefix of the generated directory names (ES_POSIX_TEMP_DIR_PREFIX or ES_POSIX_DIR_PREFIX)
 * metaname(in): meta name, the first part of the file name
 * filename(out): generated file name
 */
static void
es_get_unique_name (char *dirname1, char *dirname2, const char *dir_prefix, const char *metaname, char *filename)
{
  UINT64 unum;
  int hashval;
  int r;
  char meta[ES_POSIX_META_COMPONENT_SIZE];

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

  /* make a file name & a dir name; keep room for the unique suffix ".<20 digits>_<4 digits>" */
  es_make_meta_component (meta, sizeof (meta), metaname);
  snprintf (filename, NAME_MAX, "%s.%020llu_%04d", meta, (unsigned long long) unum, r % 10000);

  hashval = es_name_hash_func (ES_POSIX_HASH1, filename);
  snprintf (dirname1, NAME_MAX, "%s%03d", dir_prefix, hashval);

  hashval = es_name_hash_func (ES_POSIX_HASH2, filename);
  snprintf (dirname2, NAME_MAX, "%s%03d", dir_prefix, hashval);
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
 * es_make_dirs_with_prefix - make a directory under the LOB directory of a table attribute
 *
 * return: error code, ER_ES_GENERAL, ER_ES_INVALID_PATH or NO_ERROR
 * prefix(in): the LOB directory of a table attribute, relative to the LOB base path
 * dirname(in): the directory to make under prefix
 *
 * Note: prefix is made when the attribute is created (xlob_create_dir ()), but an attribute of a database made
 *       before the LOB directory names had separators has its directory under the old name only.
 *       Then prefix is made here.
 */
static int
es_make_dirs_with_prefix (const char *prefix, const char *dirname)
{
  char prefix_buf[PATH_MAX], dirbuf[PATH_MAX];
  int n, ret;

  n = snprintf (prefix_buf, PATH_MAX, "%s%c%s", es_base_dir, PATH_SEPARATOR, prefix);
  if (n < 0 || n >= PATH_MAX)
    {
      assert (false);
      return ER_ES_INVALID_PATH;
    }
  n = snprintf (dirbuf, PATH_MAX, "%s%c%s", prefix_buf, PATH_SEPARATOR, dirname);
  if (n < 0 || n >= PATH_MAX)
    {
      assert (false);
      return ER_ES_INVALID_PATH;
    }

  ret = mkdir (dirbuf, 0744);
  if (ret < 0 && errno == ENOENT)
    {
      ret = mkdir (prefix_buf, 0744);
      if (ret < 0 && errno != EEXIST)
	{
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", prefix_buf);
	  return ER_ES_GENERAL;
	}
      ret = mkdir (dirbuf, 0744);
    }

  if (ret < 0 && errno != EEXIST)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", dirbuf);
      return ER_ES_GENERAL;
    }
  return NO_ERROR;
}

/*
 * es_rename_path -
 *
 * return:
 * src(in): source path to be converted
 * metaname(in): new file name hint replacing a part of the src
 * tgt(out): target path
 */
static void
es_rename_path (const char *src, char *tgt, char *metaname)
{
  const char *s;
  char *t;
  char meta[ES_POSIX_META_COMPONENT_SIZE];

  assert (metaname != NULL);

  /*
   * src: /.../ces_000/ces_tmp.123456789
   *                  ^
   *                  s
   */
  s = strrchr (src, PATH_SEPARATOR);
  assert (s != NULL);
  strcpy (tgt, src);
  if (s == NULL)
    {
      return;
    }
  /*
   * tgt: /.../ces_000/ces_tmp.123456789
   *                  ^
   *                  t
   */
  t = tgt + (s - src) + 1;

  /*
   * tgt: /.../ces_000/ces_tmp.123456789
   *                          ^
   *                          s
   */
  s = strchr (s, '.');
  assert (s != NULL);
  if (s == NULL)
    {
      return;
    }

  es_make_meta_component (meta, sizeof (meta), metaname);
  snprintf (t, PATH_MAX - (t - tgt), "%s%s", meta, s);
}

/*
 * es_abs_open -
 *
 * return: return code of file open
 * path(in): file path for open, relative or absolute
 *           if relative, (lobfile_base_path) + path will be opened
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
 *           if relative, (lobfile_base_path) + path will be opened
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

/*
 * es_make_meta_component - make the meta part of a file name from a meta name
 *
 * return: none
 * dst(out): one file name component
 * size(in): size of dst
 * metaname(in): a class name from the client, or the meta part of a locator ("/ces_temp")
 *
 * NOTE: leading separators are dropped and the others become '_', so the meta name cannot
 *       move the file to another directory.
 */
static void
es_make_meta_component (char *dst, size_t size, const char *metaname)
{
  size_t i = 0;

  assert (size > 0);

  if (metaname != NULL)
    {
      while (IS_PATH_SEPARATOR (*metaname))
	{
	  metaname++;
	}
      for (; *metaname != '\0' && i + 1 < size; metaname++)
	{
	  dst[i++] = IS_PATH_SEPARATOR (*metaname) ? '_' : *metaname;
	}
    }
  dst[i] = '\0';
}

/*
 * es_is_lob_file_path - is the end of the path "ces_<digits>/<meta>.<20 digits>_<4 digits>", or the same name
 *                       under "ces_temp_<digits>"
 *
 * return: true if the last two components have the form es_posix_create_file and
 *         xes_posix_copy_file make, or are such a directory and a name of
 *         NAME_MAX - 1 bytes, which is what older servers left for a long meta name
 * path(in): file path
 */
static bool
es_is_lob_file_path (const char *path)
{
  const char *name, *dir, *tail;
  size_t name_len;
  int i;

  name = strrchr (path, PATH_SEPARATOR);
  if (name == NULL || name == path)
    {
      return false;
    }
  for (dir = name - 1; dir > path && *(dir - 1) != PATH_SEPARATOR; dir--)
    {
      ;
    }
  name++;

  /* directory: ces_temp_<digits> or ces_<digits>; the longer prefix first, since it starts with the other */
  if (strncmp (dir, ES_POSIX_TEMP_DIR_PREFIX, strlen (ES_POSIX_TEMP_DIR_PREFIX)) == 0)
    {
      dir += strlen (ES_POSIX_TEMP_DIR_PREFIX);
    }
  else if (strncmp (dir, ES_POSIX_DIR_PREFIX, strlen (ES_POSIX_DIR_PREFIX)) == 0)
    {
      dir += strlen (ES_POSIX_DIR_PREFIX);
    }
  else
    {
      return false;
    }
  if (dir == name - 1)
    {
      return false;
    }
  for (; dir < name - 1; dir++)
    {
      if (!isdigit ((unsigned char) *dir))
	{
	  return false;
	}
    }

  /* file: <meta>.<20 digits>_<4 digits>, where meta is empty for a LOB without meta data */
  name_len = strlen (name);
  if (name_len == NAME_MAX - 1)
    {
      /* the servers before es_make_meta_component cut the name of a long meta name at NAME_MAX */
      return true;
    }
  tail = name + name_len;
  for (i = 0; tail > name && isdigit ((unsigned char) *(tail - 1)); i++)
    {
      tail--;
    }
  if (tail > name && *(tail - 1) == '-')
    {
      /* the Windows servers before CBRD-26028 wrote a negative number with %04d: "-016", "-7166" */
      tail--;
      if (i != 3 && i != 4)
	{
	  return false;
	}
    }
  else if (i != 4)
    {
      return false;
    }
  /* what is left before the last number: ".<20 digits>_" */
  if (tail - name < 1 + 20 + 1 || *(tail - 1) != '_' || *(tail - 22) != '.')
    {
      return false;
    }
  for (i = 2; i <= 21; i++)
    {
      if (!isdigit ((unsigned char) *(tail - i)))
	{
	  return false;
	}
    }

  return true;
}

/*
 * es_posix_check_client_path_internal - check a path a client sent in an external storage request
 *
 * return: NO_ERROR, ER_ES_INVALID_PATH, or ER_ES_GENERAL when the links cannot be resolved
 * path(in): path from the request
 * resolve_link(in): resolve the links of an absolute path outside lob_base_path
 * need_base_dir(in): refuse a relative path when the server has no lob_base_path to resolve it under
 * io_path(out): PATH_MAX bytes or NULL, see es_posix_check_client_path
 *
 * NOTE: every path must end with a LOB file name es_is_lob_file_path accepts.
 *       A relative path is resolved under lob_base_path and must not climb out with "..".
 *       An absolute path must be under lob_base_path, or name such a LOB file: the servers
 *       before relative locators wrote the absolute path into the locator, and unloaddb/loaddb
 *       carry it to a database whose lob_base_path is another directory. When resolve_link
 *       is true, such a path must still have that form once its links are resolved; a path
 *       that does not exist passes, and opening it fails as before the check.
 *       A session of DBA passes any path, as before the check, except where need_base_dir refuses it.
 */
static int
es_posix_check_client_path_internal (const char *path, bool resolve_link, bool need_base_dir, char *io_path)
{
  const char *p, *e;
  size_t base_len;

  if (path == NULL || path[0] == '\0' || strlen (path) >= PATH_MAX)
    {
      goto invalid;
    }

  if (need_base_dir && es_base_dir[0] == '\0' && !IS_ABS_PATH (path))
    {
      /* the path would lead to the root directory, for DBA too and whatever its name is */
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, path);
      return ER_ES_INVALID_PATH;
    }

  for (p = path; *p != '\0'; p = (*e == '\0') ? e : e + 1)
    {
      for (e = p; *e != '\0' && !IS_PATH_SEPARATOR (*e); e++)
	{
	  ;
	}
      if (e - p == 2 && p[0] == '.' && p[1] == '.')
	{
	  goto invalid;
	}
    }

  /* every path of a locator ends with a name es_get_unique_name makes, or one older servers cut */
  if (!es_is_lob_file_path (path))
    {
      goto invalid;
    }

  if (io_path != NULL)
    {
      strcpy (io_path, path);
    }

  if (!IS_ABS_PATH (path))
    {
      /* es_make_abs_path cuts a longer path at PATH_MAX, and what is left may name another file */
      if (strlen (es_base_dir) + 1 + strlen (path) >= PATH_MAX)
	{
	  goto invalid;
	}
      return NO_ERROR;
    }

  base_len = strlen (es_base_dir);
  while (base_len > 1 && IS_PATH_SEPARATOR (es_base_dir[base_len - 1]))
    {
      base_len--;
    }
  /* a server started without lob_base_path has none; the rows that name an absolute path can still be deleted */
  if (base_len > 0 && strncmp (path, es_base_dir, base_len) == 0 && IS_PATH_SEPARATOR (path[base_len]))
    {
      return NO_ERROR;
    }

  if (!resolve_link)
    {
      return NO_ERROR;
    }
  else
    {
      char resolved[PATH_MAX];

      if (realpath (path, resolved) == NULL)
	{
	  if (errno == ENOENT)
	    {
	      /* nothing to resolve: opening path fails as it did before the check, ER_ES_FILE_NOT_FOUND
	       * for a read, which callers such as lob_to_bit_char tell from ER_ES_GENERAL */
	      return NO_ERROR;
	    }
	  /* a path that cannot be resolved (loop, no access) is an I/O error as stat () gave before
	   * the check, not a refused path */
	  er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", path);
	  return ER_ES_GENERAL;
	}

      /* the name must not be a link to a file of another form, such as the key file */
      if (es_is_lob_file_path (resolved))
	{
	  /* open the resolved file, so relinking the name the client sent does not move the open. This
	   * does not close the window between realpath () and open (): an OS user who owns a directory
	   * on the resolved path can still swap its last component for a link in between */
	  if (io_path != NULL)
	    {
	      strcpy (io_path, resolved);
	    }
	  return NO_ERROR;
	}
    }

invalid:
#if defined (SERVER_MODE)
  /* DBA may name any file of the server host, as a loaddb input with an external LOB (^E) does; see CBRD-28554 */
  if (path != NULL && path[0] != '\0' && strlen (path) < PATH_MAX
      && logtb_am_i_dba_client (thread_get_thread_entry_info ()))
    {
      if (io_path != NULL)
	{
	  strcpy (io_path, path);
	}
      return NO_ERROR;
    }
#endif /* SERVER_MODE */
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, path != NULL ? path : "");
  return ER_ES_INVALID_PATH;
}

/*
 * es_posix_check_client_path - check a path the server will open for a client
 *
 * return: NO_ERROR, ER_ES_INVALID_PATH, or ER_ES_GENERAL when an absolute path outside
 *         lob_base_path cannot be resolved
 * path(in): path from the request
 * io_path(out): PATH_MAX bytes, the path to open: path itself, or the path its links resolve
 *               to when it is absolute outside lob_base_path. NULL when the caller opens
 *               nothing through links (unlink, rename): the links are then not resolved, and
 *               the path is judged as es_posix_check_client_locator_path judges it.
 */
int
es_posix_check_client_path (const char *path, char *io_path)
{
  return es_posix_check_client_path_internal (path, io_path != NULL, true, io_path);
}

/*
 * es_posix_check_client_locator_path - check a path a client registers as a LOB locator
 *
 * return: NO_ERROR or ER_ES_INVALID_PATH
 * path(in): path of the locator
 *
 * NOTE: the server only unlinks or renames a locator file at the end of the transaction, and
 *       neither follows a link in the last component. The file may be gone already: deleting
 *       a row whose LOB file was removed registers the locator of that file. A server without
 *       lob_base_path passes a relative locator, so that its rows can still be deleted;
 *       es_delete_file and es_rename_file do not touch the file there.
 */
int
es_posix_check_client_locator_path (const char *path)
{
  return es_posix_check_client_path_internal (path, false, false, NULL);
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

  /* set base dir, even if it cannot be opened now: a LOB file made under it then fails with its path (CBRD-28899),
   * not under the root directory with an empty base dir */
  strlcpy (es_base_dir, base_path, PATH_MAX);

  ret = stat (base_path, &sbuf);
  if (ret != 0 || !S_ISDIR (sbuf.st_mode))
    {
      /* failed to open base dir */
      er_set_with_oserror (ER_NOTIFICATION_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", base_path);
      return ER_ES_GENERAL;
    }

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
  /* a new file goes to a dedicated transient dir that is swept at boot and shutdown */
  es_get_unique_name (dirname1, dirname2, ES_POSIX_TEMP_DIR_PREFIX, ES_POSIX_TEMP_FILE_PREFIX, filename);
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

  es_log ("xes_posix_write_file(%s, count %llu offset %lld)\n", abs_path,
	  (unsigned long long) count, (long long) offset);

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

  es_log ("xes_posix_read_file(%s, count %llu offset %lld)\n", path, (unsigned long long) count, (long long) offset);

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
  es_get_unique_name (dirname1, dirname2, ES_POSIX_DIR_PREFIX, metaname, filename);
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

  /* Check the existence of the source file by trying to open it */
  rd_fd = es_abs_open (src_path, O_RDONLY | O_LARGEFILE);
  if (rd_fd < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
      return ER_ES_GENERAL;
    }

retry:
  /* create a target file */
  es_get_unique_name (dirname1, dirname2, ES_POSIX_DIR_PREFIX, metaname, filename);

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
	  ret = es_make_dirs_with_prefix (prefix, dirname1);
	  if (ret != NO_ERROR)
	    {
	      close (rd_fd);

	      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
	      return ER_ES_GENERAL;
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
 * xes_posix_rename_file - convert a locator & file path according to the metaname
 *
 * return: error code, ER_ES_GENERAL or NO_ERRROR
 * src_path(in): file path to rename
 * metaname(in) : meta name combined with src_path
 * new_path(out): new file path
 *
 * Note: a renamed file belongs to a record, so it does not stay in ces_temp_NNN, which is removed when the server
 *       starts and stops.
 */
int
xes_posix_rename_file (const char *src_path, const char *metaname, char *new_path)
{
  int ret;

  es_rename_path ((char *) src_path, new_path, (char *) metaname);

  if (strncmp (new_path, ES_POSIX_TEMP_DIR_PREFIX, strlen (ES_POSIX_TEMP_DIR_PREFIX)) == 0)
    {
      const char *rest = new_path + strlen (ES_POSIX_TEMP_DIR_PREFIX);
      char dirname[NAME_MAX];

      /* ces_temp_NNN/<metaname>.<key> -> ces_NNN/<metaname>.<key> */
      memmove (new_path + strlen (ES_POSIX_DIR_PREFIX), rest, strlen (rest) + 1);
      snprintf (dirname, NAME_MAX, "%.*s", (int) (strchr (new_path, PATH_SEPARATOR) - new_path), new_path);
      ret = es_make_dirs (dirname, NULL);
      if (ret != NO_ERROR)
	{
	  return ret;
	}
    }

  es_log ("xes_posix_rename_file(%s, %s): %s\n", src_path, metaname, new_path);

  ret = es_os_rename_file_abs (src_path, new_path);
  if (ret < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
      return ER_ES_GENERAL;
    }

  return NO_ERROR;
}

/*
 * xes_posix_move_file_with_prefix - Moves a LOB file from the source path to a destination directory defined by the prefix.
 *
 * return: error code
 * src_path(in): Source file path
 * metaname(in) : Metadata used for the new file name
 * prefix(in) : prefix to be added to the destination path when moving the file
 * new_path(out): Resulting path of the moved file
 */
int
xes_posix_move_file_with_prefix (const char *src_path, const char *metaname, const char *prefix, char *new_path)
{
  ssize_t ret;
  char dirname1[NAME_MAX], dirname2[NAME_MAX], filename[NAME_MAX];
  char abs_path[PATH_MAX];
  struct stat pstat;

  /* rename moves a link or a directory itself. Under lob_base_path the links are not resolved any more, so only a
   * regular file may come there */
  if (es_make_abs_path (abs_path, src_path) < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
      return ER_ES_GENERAL;
    }
  if (lstat (IS_ABS_PATH (src_path) ? src_path : abs_path, &pstat) == 0 && !S_ISREG (pstat.st_mode))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_INVALID_PATH, 1, src_path);
      return ER_ES_INVALID_PATH;
    }

  /* Create a target file */
  es_get_unique_name (dirname1, dirname2, ES_POSIX_DIR_PREFIX, metaname, filename);

  ret = snprintf (new_path, PATH_MAX, "%s%c%s%c%s", prefix, PATH_SEPARATOR, dirname1, PATH_SEPARATOR, filename);
  if (ret < 0 || ret >= PATH_MAX)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", new_path);
      return ER_ES_INVALID_PATH;
    }
  es_log ("xes_posix_move_file_with_prefix(%s, %s): %s\n", src_path, metaname, new_path);

  /* Try create directory */
  ret = es_make_dirs_with_prefix (prefix, dirname1);
  if (ret != NO_ERROR)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", new_path);
      return ER_ES_GENERAL;
    }

  ret = es_os_rename_file_abs (src_path, new_path);
  if (ret != NO_ERROR)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_ES_GENERAL, 2, "POSIX", src_path);
      return ER_ES_GENERAL;
    }

  return NO_ERROR;
}

static int
es_os_rename_file_abs (const char *src, const char *dst)
{
  const char *abs_dst_path = dst, *abs_src_path = src;
  char dst_buf[PATH_MAX], src_buf[PATH_MAX];

  if (es_make_abs_path (src_buf, src) > 0)
    {
      abs_src_path = src_buf;
    }

  if (es_make_abs_path (dst_buf, dst) > 0)
    {
      abs_dst_path = dst_buf;
    }

  return os_rename_file (abs_src_path, abs_dst_path);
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
 *       matches a keyword ending in '_' as a prefix and any other keyword exactly.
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

  es_log ("es_local_read_file(%s, count %llu offset %lld)\n", path, (unsigned long long) count, (long long) offset);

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
