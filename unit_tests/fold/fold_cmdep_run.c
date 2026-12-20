/*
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

/* fold_cmdep_run <libcmdep.so> <script> - test_fold_cmdep.cpp: runs CUBRID Manager database tasks of libcmdep in order
 * and prints each task's return code, error buffer and output nvplist, one pair per line, so that two builds compare
 * line by line.
 * Script: "@<task symbol>" starts a task, each following "name<TAB>value" line goes into its input nvplist
 * ("name" alone adds a NULL value), "#" lines are comments. The results go to stdout; what a task itself prints on
 * stdout (a COMMIT trigger's PRINT, UPDATE STATISTICS' summary of the in-process client) goes to stderr. */
#include <dlfcn.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

typedef void *(*nv_create_f) (int, const char *, const char *, const char *, const char *);
typedef int (*nv_add_f) (void *, const char *, const char *);
typedef int (*nv_lookup_f) (void *, int, char **, char **);
typedef void (*nv_destroy_f) (void *);
typedef int (*task_f) (void *, void *, char *);

static nv_create_f nv_create;
static nv_add_f nv_add_nvp;
static nv_lookup_f nv_lookup;
static nv_destroy_f nv_destroy;
static FILE *res;

static void
run (void *h, const char *task, void *in)
{
  task_f fn = (task_f) dlsym (h, task);
  void *out = nv_create (5, NULL, "\n", ":", "\n");
  char err[5000] = "";
  if (fn == NULL)
    {
      fprintf (res, "@%s missing\n", task);
      return;
    }
  int rc = fn (in, out, err);
  fflush (stdout);
  fprintf (res, "@%s rc=%d err=%s\n", task, rc, err);
  char *n, *v;
  /* nvplist_t starts with { nvpair **nvpairs; int nvplist_size; int nvplist_leng; } (cm_dep.h); nv_lookup has no bound */
  /* *INDENT-OFF* */
  int leng = ((struct { void **p; int size; int leng; } *) out)->leng;
  /* *INDENT-ON* */
  for (int i = 0; i < leng && nv_lookup (out, i, &n, &v) == 1; i++)
    {
      fprintf (res, "%s:%s\n", n ? n : "(null)", v ? v : "(null)");
    }
  fflush (res);
  nv_destroy (out);
}

int
main (int argc, char **argv)
{
  if (argc != 3)
    {
      fprintf (stderr, "usage: fold_cmdep_run <libcmdep.so> <script>\n");
      return 2;
    }
  res = fdopen (dup (STDOUT_FILENO), "w");
  dup2 (STDERR_FILENO, STDOUT_FILENO);
  void *h = dlopen (argv[1], RTLD_NOW | RTLD_LOCAL);
  if (h == NULL)
    {
      printf ("dlopen %s\n", dlerror ());
      return 2;
    }
  nv_create = (nv_create_f) dlsym (h, "nv_create");
  nv_add_nvp = (nv_add_f) dlsym (h, "nv_add_nvp");
  nv_lookup = (nv_lookup_f) dlsym (h, "nv_lookup");
  nv_destroy = (nv_destroy_f) dlsym (h, "nv_destroy");
  FILE *fp = fopen (argv[2], "r");
  if (fp == NULL)
    {
      perror (argv[2]);
      return 2;
    }
  char line[4096], task[256] = "";
  void *in = NULL;
  while (fgets (line, sizeof (line), fp))
    {
      line[strcspn (line, "\n")] = '\0';
      if (line[0] == '#' || line[0] == '\0')
	{
	  continue;
	}
      if (line[0] == '@')
	{
	  if (in != NULL)
	    {
	      run (h, task, in);
	      nv_destroy (in);
	    }
	  snprintf (task, sizeof (task), "%s", line + 1);
	  in = nv_create (5, NULL, "\n", ":", "\n");
	  continue;
	}
      char *tab = strchr (line, '\t');
      if (tab != NULL)
	{
	  *tab = '\0';
	}
      nv_add_nvp (in, line, tab ? tab + 1 : NULL);
    }
  if (in != NULL)
    {
      run (h, task, in);
      nv_destroy (in);
    }
  fclose (fp);
  dlclose (h);
  return 0;
}
