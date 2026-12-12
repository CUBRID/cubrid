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
 * memory_alloc.c - Memory allocation module
 */

#ident "$Id$"

#include "config.h"

#include <stdlib.h>
#include <string.h>
#include <assert.h>

#include "set_object.h"
#include "misc_string.h"
#include "object_domain.h"
#include "dbtype.h"
#include "memory_alloc.h"
#include "util_func.h"
#include "error_manager.h"
#include "intl_support.h"
#include "resource_tracker.hpp"
#include "customheaps.h"
#if defined (SERVER_MODE) || defined (SA_MODE)
#include "memory_context.h"
#endif /* SERVER_MODE || SA_MODE */
#if !defined (SERVER_MODE)
#include "quick_fit.h"
#endif /* SERVER_MODE */
#if defined (SERVER_MODE)
#include "thread_entry.hpp"
#endif // SERVER_MODE
#if defined (SERVER_MODE)
#include "thread_manager.hpp"	// for thread_get_thread_entry_info
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"
#endif // SERVER_MODE

#define DEFAULT_OBSTACK_CHUNK_SIZE      32768	/* 1024 x 32 */

#if !defined (SERVER_MODE)
extern unsigned int db_on_server;
HL_HEAPID private_heap_id = 0;
#endif /* SERVER_MODE */

#if defined (SERVER_MODE)
static HL_HEAPID db_private_get_heapid_from_thread (REFPTR (THREAD_ENTRY, thread_p));
#endif // SERVER_MODE

/*
 * ansisql_strcmp - String comparison according to ANSI SQL
 *   return: an integer value which is less than zero
 *           if s is lexicographically less than t,
 *           equal to zero if s is equal to t,
 *           and greater than zero if s is greater than zero.
 *   s(in): first string to be compared
 *   t(in): second string to be compared
 *
 * Note: The contents of the null-terminated string s are compared with
 *       the contents of the null-terminated string t, using the ANSI
 *       SQL semantics. That is, if the lengths of the strings are not
 *       the same, the shorter string is considered to be extended
 *       with the blanks on the right, so that both strings have the
 *       same length.
 */
int
ansisql_strcmp (const char *s, const char *t)
{
  for (; *s == *t; s++, t++)
    {
      if (*s == '\0')
	{
	  return 0;
	}
    }

  if (*s == '\0')
    {
      while (*t != '\0')
	{
	  if (*t++ != ' ')
	    {
	      return -1;
	    }
	}
      return 0;
    }
  else if (*t == '\0')
    {
      while (*s != '\0')
	{
	  if (*s++ != ' ')
	    {
	      return 1;
	    }
	}
      return 0;
    }
  else
    {
      return (*(unsigned const char *) s < *(unsigned const char *) t) ? -1 : 1;
    }
}

/*
 * ansisql_strcasecmp - Case-insensitive string comparison according to ANSI SQL
 *   return: an integer value which is less than zero
 *           if s is lexicographically less than t,
 *           equal to zero if s is equal to t,
 *           and greater than zero if s is greater than zero.
 *   s(in): first string to be compared
 *   t(in): second string to be compared
 *
 * Note: The contents of the null-terminated string s are compared with
 *       the contents of the null-terminated string t, using the ANSI
 *       SQL semantics. That is, if the lengths of the strings are not
 *       the same, the shorter string is considered to be extended
 *       with the blanks on the right, so that both strings have the
 *       same length.
 */
int
ansisql_strcasecmp (const char *s, const char *t)
{
  size_t s_length, t_length, min_length;
  int cmp_val;

  s_length = strlen (s);
  t_length = strlen (t);

  min_length = s_length < t_length ? s_length : t_length;

  cmp_val = intl_identifier_ncasecmp (s, t, (int) min_length);

  /* If not equal for shorter length, return */
  if (cmp_val)
    {
      return cmp_val;
    }

  /* If equal and same size, return */
  if (s_length == t_length)
    {
      return 0;
    }

  /* If equal for shorter length and not same size, look for trailing blanks */
  s += min_length;
  t += min_length;

  if (*s == '\0')
    {
      while (*t != '\0')
	{
	  if (*t++ != ' ')
	    {
	      return -1;
	    }
	}
      return 0;
    }
  else
    {
      while (*s != '\0')
	{
	  if (*s++ != ' ')
	    {
	      return 1;
	    }
	}
      return 0;
    }
}

/*
 * db_alignment () -
 *   return:
 *   n(in):
 */
int
db_alignment (int n)
{
  if (n >= (int) sizeof (double))
    {
      return (int) sizeof (double);
    }
  else if (n >= (int) sizeof (void *))
    {
      return (int) sizeof (void *);
    }
  else if (n >= (int) sizeof (int))
    {
      return (int) sizeof (int);
    }
  else if (n >= (int) sizeof (short))
    {
      return (int) sizeof (short);
    }
  else
    {
      return 1;
    }
}

/*
 * db_align_to () - Return the least multiple of 'alignment' that is greater
 * than or equal to 'n'.
 *   return:
 *   n(in):
 *   alignment(in):
 */
int
db_align_to (int n, int alignment)
{
  /*
   * Return the least multiple of 'alignment' that is greater than or
   * equal to 'n'.  'alignment' must be a power of 2.
   */
  return (n + alignment - 1) & ~(alignment - 1);
}

/*
 * db_create_ostk_heap () - create an obstack heap
 *   return: memory heap identifier
 *   chunk_size(in):
 */
HL_HEAPID
db_create_ostk_heap (int chunk_size)
{
  return hl_register_ostk_heap (chunk_size);
}

/*
 * db_destroy_ostk_heap () - destroy an obstack heap
 *   return:
 *   heap_id(in): memory heap identifier to destroy
 */
void
db_destroy_ostk_heap (HL_HEAPID heap_id)
{
  hl_unregister_ostk_heap (heap_id);
}

/*
 * db_ostk_alloc () - call allocation function for the obstack heap
 *   return: allocated memory pointer
 *   heap_id(in): memory heap identifier
 *   size(in): size to allocate
 */
void *
db_ostk_alloc (HL_HEAPID heap_id, size_t size)
{
  void *ptr = NULL;
  if (heap_id && size > 0)
    {
      ptr = hl_ostk_alloc (heap_id, size);
    }
  return ptr;
}

#if defined (ENABLE_UNUSED_FUNCTION)
/*
 * db_ostk_free () - call free function for the ostk heap
 *   return:
 *   heap_id(in): memory heap identifier
 *   ptr(in): memory pointer to free
 */
void
db_ostk_free (HL_HEAPID heap_id, void *ptr)
{
  if (heap_id && ptr)
    {
      hl_ostk_free (heap_id, ptr);
    }
}
#endif /* ENABLE_UNUSED_FUNCTION */

/*
 * db_create_private_heap () - create a thread specific heap
 *   return: memory heap identifier
 */
HL_HEAPID
db_create_private_heap (void)
{
  HL_HEAPID heap_id = 0;
#if defined (SERVER_MODE)
  heap_id = hl_register_lea_heap ();
#else /* SERVER_MODE */
  if (db_on_server)
    {
      heap_id = hl_register_lea_heap ();
    }
#endif /* SERVER_MODE */
  return heap_id;
}

/*
 * db_clear_private_heap () - the end of a request: clear a thread specific heap
 *   return:
 *   heap_id(in): memory heap identifier to clear
 *
 * The request's bracket closes first (memctx_request_end ()): the outermost end resets the request context, which
 * served the request's memory, and the private heap is cleared only if it served something since it was last cleared
 * (above memctx_bypass_size, a context out of blocks, memory_context off, or an allocation outside any bracket).  A
 * nested end -- SA's method call, whose enter made a private heap of its own -- clears that heap as before.
 */
void
db_clear_private_heap (THREAD_ENTRY * thread_p, HL_HEAPID heap_id)
{
#if defined (SERVER_MODE) || defined (SA_MODE)
  MEMCTX_THREAD *ts = memctx_get_thread_state (thread_p);
  const bool closed = memctx_request_end (thread_p);
#endif /* SERVER_MODE || SA_MODE */

  if (heap_id == 0)
    {
#if defined (SERVER_MODE)
      heap_id = db_private_get_heapid_from_thread (thread_p);
#else /* SERVER_MODE */
      heap_id = private_heap_id;
#endif /* SERVER_MODE */
    }

  if (heap_id)
    {
#if defined (SERVER_MODE) || defined (SA_MODE)
      if (closed)
	{
	  if (!ts->lea_dirty)
	    {
	      return;
	    }
	  ts->lea_dirty = false;
	}
#endif /* SERVER_MODE || SA_MODE */
      hl_clear_lea_heap (heap_id);
    }
}

/*
 * db_change_private_heap () - change private heap
 *    return: old private heap id
 *    heap_id(in): heap id
 */
HL_HEAPID
db_change_private_heap (THREAD_ENTRY * thread_p, HL_HEAPID heap_id)
{
  HL_HEAPID old_heap_id;

#if defined (SERVER_MODE)
  old_heap_id = db_private_set_heapid_to_thread (thread_p, heap_id);
#else /* SERVER_MODE */
  old_heap_id = private_heap_id;
  if (db_on_server)
    {
      private_heap_id = heap_id;
    }
#endif
  return old_heap_id;
}

/*
 * db_replace_private_heap () - replace a thread specific heap
 *   return: old memory heap identifier
 *
 */
HL_HEAPID
db_replace_private_heap (THREAD_ENTRY * thread_p)
{
  HL_HEAPID old_heap_id, heap_id;

#if defined (SERVER_MODE)
  old_heap_id = db_private_get_heapid_from_thread (thread_p);
#else /* SERVER_MODE */
  old_heap_id = private_heap_id;
#endif /* SERVER_MODE */

#if defined (SERVER_MODE)
  heap_id = db_create_private_heap ();
  db_private_set_heapid_to_thread (thread_p, heap_id);
#else /* SERVER_MODE */
  if (db_on_server)
    {
      heap_id = db_create_private_heap ();
      private_heap_id = heap_id;
    }
#endif /* SERVER_MODE */
  return old_heap_id;
}

/*
 * db_destroy_private_heap () - destroy a thread specific heap
 *   return:
 *   heap_id(in): memory heap identifier to destroy
 */
void
db_destroy_private_heap (THREAD_ENTRY * thread_p, HL_HEAPID heap_id)
{
  if (heap_id == 0)
    {
#if defined (SERVER_MODE)
      heap_id = db_private_get_heapid_from_thread (thread_p);
#else /* SERVER_MODE */
      heap_id = private_heap_id;
#endif /* SERVER_MODE */
    }

  if (heap_id)
    {
      hl_unregister_lea_heap (heap_id);
    }
}

/*
 * db_private_alloc () - call allocation function for current private heap
 *   return: allocated memory pointer
 *   thrd(in): thread context if it is available, otherwise NULL; if called
 *             on the server and this parameter is NULL, the function will
 *             determine the appropriate thread context
 *   size(in): size to allocate
 */

/* dummy definition for Windows */
#if defined(WINDOWS)
#if !defined(NDEBUG)
void *
db_private_alloc_release (THREAD_ENTRY * thrd, size_t size, bool rc_track)
{
  return NULL;
}
#else
void *
db_private_alloc_debug (THREAD_ENTRY * thrd, size_t size, bool rc_track, const char *caller_file, int caller_line)
{
  return NULL;
}
#endif
#endif

#if !defined(NDEBUG)
void *
db_private_alloc_debug (THREAD_ENTRY * thrd, size_t size, bool rc_track, const char *caller_file, int caller_line)
#else /* NDEBUG */
void *
db_private_alloc_release (THREAD_ENTRY * thrd, size_t size, bool rc_track)
#endif				/* NDEBUG */
{
#if !defined (CS_MODE)
  void *ptr = NULL;
#endif /* !CS_MODE */

#if defined (SERVER_MODE)
  HL_HEAPID heap_id;
#endif

  assert (size > 0);

#if defined (CS_MODE)
  return db_ws_alloc (size);
#elif defined (SERVER_MODE)
  if (size <= 0)
    {
      return NULL;
    }

  heap_id = db_private_get_heapid_from_thread (thrd);

  /* inside a request bracket (memctx_request_begin ()) the memory comes from the current context: the request
   * context, which the end of the request resets where the private heap was cleared, or a switched window's (a row
   * context while a scan's data filter evaluates, eval_data_filter ()) -- never while the global heap is current (heap
   * 0), whose memory outlives the request.  A debug build's resource tracker counts the request context's chunks as it
   * counted the private heap's (the request's leak check); a window's context returns its memory at its delete.  A
   * request the context refuses (above memctx_bypass_size or memctx_request_max_chunk, or no block left) falls
   * through to the private heap, and db_private_free () routes either by its address. */
  if (likely (thrd->memctx.current != NULL) && heap_id != 0)
    {
      ptr = memctx_alloc (thrd->memctx.current, size);
      if (ptr != NULL)
	{
#if !defined (NDEBUG)
	  if (rc_track && (thrd->memctx.current->flags & MEMCTX_FLAG_TRACKED))
	    {
	      thread_get_thread_entry_info ()->get_alloc_tracker ().increment (caller_file, caller_line, ptr);
	    }
#endif /* !NDEBUG */
	  return ptr;
	}
    }

  if (heap_id)
    {
      ptr = hl_lea_alloc (heap_id, size);
      /* the end of the request clears the private heap only if it served something since (db_clear_private_heap ()) */
      thrd->memctx.lea_dirty = true;
    }
  else
    {
      ptr = malloc (size);
      if (ptr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
    }

#if !defined (NDEBUG)
  if (rc_track && heap_id != 0)
    {
      if (ptr != NULL)
	{
	  thread_get_thread_entry_info ()->get_alloc_tracker ().increment (caller_file, caller_line, ptr);
	}
    }
#endif /* !NDEBUG */

  return ptr;
#else /* SA_MODE */

  if (db_is_utility_thread ())
    {
      ptr = malloc (size);
      if (ptr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return ptr;
    }

  if (!db_on_server)
    {
      return db_ws_alloc (size);
    }
  else
    {
      if (size <= 0)
	{
	  return NULL;
	}

      if (private_heap_id && memctx_Sa_thread.current != NULL)
	{
	  /* a switched window, as in SERVER_MODE: no PRIVATE_MALLOC_HEADER, db_private_free () knows it by its address */
	  ptr = memctx_alloc (memctx_Sa_thread.current, size);
	  if (ptr != NULL)
	    {
	      return ptr;
	    }
	}

      if (private_heap_id)
	{
	  PRIVATE_MALLOC_HEADER *h = NULL;
	  size_t req_sz;

	  req_sz = private_request_size (size);
	  h = (PRIVATE_MALLOC_HEADER *) hl_lea_alloc (private_heap_id, req_sz);
	  memctx_Sa_thread.lea_dirty = true;

	  if (h != NULL)
	    {
	      h->magic = PRIVATE_MALLOC_HEADER_MAGIC;
	      h->alloc_type = PRIVATE_ALLOC_TYPE_LEA;
	      return private_hl2user_ptr (h);
	    }
	  else
	    {
	      return NULL;
	    }
	}
      else
	{
	  ptr = malloc (size);
	  if (ptr == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	    }
	  return ptr;
	}
    }
#endif /* SA_MODE */
}


/*
 * db_private_realloc () - call re-allocation function for current private heap
 *   return: allocated memory pointer
 *   thrd(in): thread conext if it is server, otherwise NULL
 *   ptr(in): memory pointer to reallocate
 *   size(in): size to allocate
 */
#if !defined (CS_MODE)
/*
 * db_private_move_from_context () - db_private_realloc () of a context's value that the context does not keep: the
 *				     size is above memctx_bypass_size, or the context has no block left for it
 *   return: the value in the request context or on the private heap (NULL, error set, when neither has room: the old
 *	     value stays)
 *
 * The copy takes the thread's base whatever context is current: the caller resizes a value it owns, which must not
 * end up in another context (a row context's window would end its life at the next row).  The base -- the request
 * context in a bracket, the private heap outside one -- gives it the request's life, as the private heap did; what the
 * request context refuses (the size) takes the private heap.  The context's copy goes as a realloc lets it go
 * (memctx_free_moved ()).  The caller checked the pointer is live on the thread (memctx_ptr_is_live ()).
 */
static void *
db_private_move_from_context (THREAD_ENTRY * thrd, void *ptr, size_t size)
{
  MEMCTX_THREAD *ts = memctx_get_thread_state (thrd);
  MEMCTX *saved = memctx_thread_switch (ts, memctx_thread_base (ts));
  void *new_ptr = db_private_alloc (thrd, size);

  (void) memctx_thread_switch (ts, saved);
  if (new_ptr != NULL)
    {
      memcpy (new_ptr, ptr, MIN (memctx_usable_size (ptr), size));
      memctx_free_moved (ptr);
    }
  return new_ptr;
}
#endif /* !CS_MODE */

/* dummy definition for Windows */
#if defined(WINDOWS)
#if !defined(NDEBUG)
void *
db_private_realloc_release (THREAD_ENTRY * thrd, void *ptr, size_t size, bool rc_track)
{
  return NULL;
}
#else
void *
db_private_realloc_debug (THREAD_ENTRY * thrd, void *ptr, size_t size, bool rc_track, const char *caller_file,
			  int caller_line)
{
  return NULL;
}
#endif
#endif

#if !defined(NDEBUG)
void *
db_private_realloc_debug (THREAD_ENTRY * thrd, void *ptr, size_t size, bool rc_track, const char *caller_file,
			  int caller_line)
#else /* NDEBUG */
void *
db_private_realloc_release (THREAD_ENTRY * thrd, void *ptr, size_t size, bool rc_track)
#endif				/* NDEBUG */
{
#if !defined (CS_MODE)
  void *new_ptr = NULL;
#endif /* !CS_MODE */

#if defined (SERVER_MODE)
  HL_HEAPID heap_id;
#endif

#if defined (CS_MODE)
  return db_ws_realloc (ptr, size);
#elif defined (SERVER_MODE)
  if (size <= 0)
    {
      return NULL;
    }

  if (ptr != NULL && memctx_owns_ptr (ptr))
    {
      MEMCTX_THREAD *ts;
#if !defined (NDEBUG)
      bool tracked;
#endif /* !NDEBUG */

      if (thrd == NULL)
	{
	  thrd = thread_get_thread_entry_info ();
	}
      ts = &thrd->memctx;
      /* a context's memory is resized in its context, whatever heap is current, by the thread that owns it: a pointer
       * of another thread's context, or of an older epoch of its context (a request that ended), is left as it is --
       * the caller's out of memory path, as a context with no block left (memctx_ptr_is_live ()) */
      if (!memctx_ptr_is_live (ts, ptr))
	{
	  memctx_refused ("a realloc of a pointer its context released, or of another thread's", ptr);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
#if !defined (NDEBUG)
      tracked = rc_track && (memctx_block_of (ptr)->owner->flags & MEMCTX_FLAG_TRACKED);
#endif /* !NDEBUG */
      /* it moves to the base, as db_private_alloc () would put it, when it grows past memctx_bypass_size or its
       * context has no block left */
      if (!memctx_bypasses (size))
	{
	  new_ptr = memctx_realloc_live (ptr, size);
	  if (new_ptr != NULL)
	    {
#if !defined (NDEBUG)
	      if (tracked && new_ptr != ptr)
		{
		  /* moved in the request context: the tracker follows it */
		  thrd->get_alloc_tracker ().decrement (ptr);
		  thrd->get_alloc_tracker ().increment (caller_file, caller_line, new_ptr);
		}
#endif /* !NDEBUG */
	      return new_ptr;
	    }
	}
      new_ptr = db_private_move_from_context (thrd, ptr, size);
#if !defined (NDEBUG)
      if (tracked && new_ptr != NULL)
	{
	  /* the new copy was counted where it was allocated (db_private_alloc ()) */
	  thrd->get_alloc_tracker ().decrement (ptr);
	}
#endif /* !NDEBUG */
      return new_ptr;
    }

  heap_id = db_private_get_heapid_from_thread (thrd);

  if (heap_id)
    {
      new_ptr = hl_lea_realloc (heap_id, ptr, size);
      thrd->memctx.lea_dirty = true;
    }
  else
    {
      new_ptr = realloc (ptr, size);
      if (new_ptr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
    }

#if !defined (NDEBUG)
  if (rc_track && heap_id != 0 && new_ptr != ptr)
    {
      /* remove old pointer from track meter */
      if (ptr != NULL)
	{
	  thread_get_thread_entry_info ()->get_alloc_tracker ().decrement (ptr);
	}
      /* add new pointer to track meter */
      if (new_ptr != NULL)
	{
	  thread_get_thread_entry_info ()->get_alloc_tracker ().increment (caller_file, caller_line, new_ptr);
	}
    }
#endif /* !NDEBUG */

  return new_ptr;
#else /* SA_MODE */
  if (ptr == NULL)
    {
      return db_private_alloc (thrd, size);
    }

  if (memctx_owns_ptr (ptr))
    {
      /* before its PRIVATE_MALLOC_HEADER is looked at: a context's memory has none.  As in SERVER_MODE: resized in its
       * context if it is live, else moved to the base */
      if (!memctx_ptr_is_live (&memctx_Sa_thread, ptr))
	{
	  memctx_refused ("a realloc of a pointer its context released", ptr);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      if (!memctx_bypasses (size))
	{
	  new_ptr = memctx_realloc_live (ptr, size);
	  if (new_ptr != NULL)
	    {
	      return new_ptr;
	    }
	}
      return db_private_move_from_context (thrd, ptr, size);
    }

  if (db_is_utility_thread ())
    {
      new_ptr = realloc (ptr, size);
      if (new_ptr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	}
      return new_ptr;
    }

  if (!db_on_server)
    {
      return db_ws_realloc (ptr, size);
    }
  else
    {
      if (private_heap_id)
	{
	  PRIVATE_MALLOC_HEADER *h;

	  h = private_user2hl_ptr (ptr);
	  if (h->magic != PRIVATE_MALLOC_HEADER_MAGIC)
	    {
	      return NULL;
	    }

	  if (h->alloc_type == PRIVATE_ALLOC_TYPE_LEA)
	    {
	      PRIVATE_MALLOC_HEADER *new_h;
	      size_t req_sz;

	      req_sz = private_request_size (size);
	      new_h = (PRIVATE_MALLOC_HEADER *) hl_lea_realloc (private_heap_id, h, req_sz);
	      memctx_Sa_thread.lea_dirty = true;
	      if (new_h == NULL)
		{
		  return NULL;
		}
	      return private_hl2user_ptr (new_h);
	    }
	  else if (h->alloc_type == PRIVATE_ALLOC_TYPE_WS)
	    {
	      return db_ws_realloc (ptr, size);
	    }
	  else
	    {
	      return NULL;
	    }
	}
      else
	{
	  new_ptr = realloc (ptr, size);
	  if (new_ptr == NULL)
	    {
	      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	    }
	  return new_ptr;
	}
    }
#endif /* SA_MODE */
}

/*
 * db_private_private_strdup () - duplicate string. memory for the duplicated
 *   string is obtanined by db_private_alloc
 *   return: pointer to duplicated str
 *   thrd(in): thread conext if it is server, otherwise NULL
 *   size(s): source string
 */
char *
db_private_strdup (THREAD_ENTRY * thrd, const char *s)
{
  char *cp;
  int len;

  /* fast return */
  if (s == NULL)
    {
      return NULL;
    }

  len = (int) strlen (s);
  cp = (char *) db_private_alloc (thrd, len + 1);

  if (cp != NULL)
    {
      memcpy (cp, s, len);
      cp[len] = '\0';
    }

  return cp;
}


/*
 * db_private_strndup () - duplicate string with size. memory for the duplicated
 *   string is obtanined by db_private_alloc
 *   return: pointer to duplicated str
 *   thrd(in): thread conext if it is server, otherwise NULL
 *   s(in): source string
 *   size(in): source string size
 */
char *
db_private_strndup (THREAD_ENTRY * thrd, const char *s, size_t size)
{
  char *cp;

  /* fast return */
  if (s == NULL)
    {
      return NULL;
    }

  cp = (char *) db_private_alloc (thrd, size + 1);

  if (cp != NULL)
    {
      memcpy (cp, s, size);
      cp[size] = '\0';
    }

  return cp;
}

#if defined (SERVER_MODE) || defined (SA_MODE)
/*
 * db_private_free_from_context () - db_private_free () of a context's pointer
 *   thrd(in): the calling thread's entry, or NULL (looked up then, as the private heap's free does)
 *   rc_track(in): a debug build's resource tracker counted the pointer if its context is the request context
 *
 * A row context's value waits for its reset; a GENERAL chunk is checked against the calling thread and its
 * context's epoch (memctx_free_checked ()).  The thread is looked up only for a GENERAL chunk.
 */
static inline void
db_private_free_from_context (THREAD_ENTRY * thrd, void *ptr, bool rc_track)
{
  MEMCTX_THREAD *ts;

  if (memctx_block_of (ptr)->kind != MEMCTX_GENERAL)
    {
      return;
    }
#if defined (SERVER_MODE)
  if (thrd == NULL)
    {
      thrd = thread_get_thread_entry_info ();
    }
  ts = &thrd->memctx;
#else /* SA_MODE */
  (void) thrd;
  ts = &memctx_Sa_thread;
#endif /* SA_MODE */
#if !defined (NDEBUG) && defined (SERVER_MODE)
  {
    const MEMCTX *owner = memctx_block_of (ptr)->owner;
    const bool tracked = rc_track && owner != NULL && owner->ts == ts && (owner->flags & MEMCTX_FLAG_TRACKED);

    if (memctx_free_checked (ts, ptr) && tracked)
      {
	thrd->get_alloc_tracker ().decrement (ptr);
      }
  }
#else /* NDEBUG || SA_MODE */
  (void) rc_track;
  (void) memctx_free_checked (ts, ptr);
#endif /* NDEBUG || SA_MODE */
}
#endif /* SERVER_MODE || SA_MODE */

/*
 * db_private_free () - call free function for current private heap
 *   return:
 *   thrd(in): thread conext if it is server, otherwise NULL
 *   ptr(in): memory pointer to free
 */

/* dummy definition for Windows */
#if defined(WINDOWS)
#if !defined(NDEBUG)
void
db_private_free_release (THREAD_ENTRY * thrd, void *ptr, bool rc_track)
{
  return;
}
#else
void
db_private_free_debug (THREAD_ENTRY * thrd, void *ptr, bool rc_track, const char *caller_file, int caller_line)
{
  return;
}
#endif
#endif

#if !defined(NDEBUG)
void
db_private_free_debug (THREAD_ENTRY * thrd, void *ptr, bool rc_track, const char *caller_file, int caller_line)
#else /* NDEBUG */
void
db_private_free_release (THREAD_ENTRY * thrd, void *ptr, bool rc_track)
#endif				/* NDEBUG */
{
#if defined (SERVER_MODE)
  HL_HEAPID heap_id;
#endif

  if (ptr == NULL)
    {
      return;
    }

#if !defined (CS_MODE)
  if (memctx_owns_ptr (ptr))
    {
      /* a context's memory, found by its address whichever heap is current: a row context's waits for its reset, a
       * GENERAL chunk goes to its context's free list -- on the thread that owns the context, in the epoch it was
       * handed out in; any other free does nothing (memctx_free_checked ()) */
      db_private_free_from_context (thrd, ptr, rc_track);
      return;
    }
#endif /* !CS_MODE */

#if defined (CS_MODE)
  db_ws_free (ptr);
#elif defined (SERVER_MODE)
  heap_id = db_private_get_heapid_from_thread (thrd);

  if (heap_id)
    {
      hl_lea_free (heap_id, ptr);
    }
  else
    {
      free (ptr);
    }

#if !defined (NDEBUG)
  if (rc_track && heap_id != 0)
    {
      if (ptr != NULL)
	{
	  thrd->get_alloc_tracker ().decrement (ptr);
	}
    }
#endif /* !NDEBUG */

#else /* SA_MODE */

  if (db_is_utility_thread ())
    {
      free (ptr);
      return;
    }

  if (!db_on_server)
    {
      db_ws_free (ptr);
      return;
    }

  if (private_heap_id == 0)
    {
      free (ptr);
    }
  else
    {
      PRIVATE_MALLOC_HEADER *h;

      h = private_user2hl_ptr (ptr);
      if (h->magic != PRIVATE_MALLOC_HEADER_MAGIC)
	{
	  /* assertion point */
	  assert (false);
	  return;
	}

      if (h->alloc_type == PRIVATE_ALLOC_TYPE_LEA)
	{
	  hl_lea_free (private_heap_id, h);
	}
      else if (h->alloc_type == PRIVATE_ALLOC_TYPE_WS)
	{
	  db_ws_free (ptr);	/* not h */
	}
      else
	{
	  return;
	}
    }
#endif /* SA_MODE */
}


void *
db_private_alloc_external (THREAD_ENTRY * thrd, size_t size)
{
#if !defined(NDEBUG)
  return db_private_alloc_debug (thrd, size, true, __FILE__, __LINE__);
#else /* NDEBUG */
  return db_private_alloc_release (thrd, size, false);
#endif /* NDEBUG */
}


void
db_private_free_external (THREAD_ENTRY * thrd, void *ptr)
{
#if !defined(NDEBUG)
  db_private_free_debug (thrd, ptr, true, __FILE__, __LINE__);
#else /* NDEBUG */
  db_private_free_release (thrd, ptr, false);
#endif /* NDEBUG */
}


void *
db_private_realloc_external (THREAD_ENTRY * thrd, void *ptr, size_t size)
{
#if !defined(NDEBUG)
  return db_private_realloc_debug (thrd, ptr, size, true, __FILE__, __LINE__);
#else /* NDEBUG */
  return db_private_realloc_release (thrd, ptr, size, false);
#endif /* NDEBUG */
}

#if defined (SERVER_MODE)
/*
 * os_malloc () -
 *   return: allocated memory pointer
 *   size(in): size to allocate
 */
#if !defined(NDEBUG)
void *
os_malloc_debug (size_t size, bool rc_track, const char *caller_file, int caller_line)
#else /* NDEBUG */
void *
os_malloc_release (size_t size, bool rc_track)
#endif				/* NDEBUG */
{
  void *ptr = NULL;

  assert (size > 0);

  ptr = malloc (size);
  if (ptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
    }

#if !defined (NDEBUG)
  if (rc_track)
    {
      if (ptr != NULL)
	{
	  thread_get_thread_entry_info ()->get_alloc_tracker ().increment (caller_file, caller_line, ptr);
	}
    }
#endif /* !NDEBUG */

  return ptr;
}


/*
 * os_calloc () -
 *   return: allocated memory pointer
 *   size(in): size to allocate
 */
#if !defined(NDEBUG)
void *
os_calloc_debug (size_t n, size_t size, bool rc_track, const char *caller_file, int caller_line)
#else /* NDEBUG */
void *
os_calloc_release (size_t n, size_t size, bool rc_track)
#endif				/* NDEBUG */
{
  void *ptr = NULL;

  assert (size > 0);

  ptr = calloc (n, size);
  if (ptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
    }

#if !defined (NDEBUG)
  if (rc_track)
    {
      if (ptr != NULL)
	{
	  thread_get_thread_entry_info ()->get_alloc_tracker ().increment (caller_file, caller_line, ptr);
	}
    }
#endif /* !NDEBUG */

  return ptr;
}

/*
 * os_free () -
 *   return:
 *   ptr(in): memory pointer to free
 */
#if !defined(NDEBUG)
void
os_free_debug (void *ptr, bool rc_track, const char *caller_file, int caller_line)
#else /* NDEBUG */
void
os_free_release (void *ptr, bool rc_track)
#endif				/* NDEBUG */
{
  free (ptr);

#if !defined (NDEBUG)
  if (rc_track)
    {
      if (ptr != NULL)
	{
	  thread_get_thread_entry_info ()->get_alloc_tracker ().decrement (ptr);
	}
    }
#endif /* !NDEBUG */
}

#if defined (SERVER_MODE)
/*
 * db_private_get_heapid_from_thread () -
 *   return: heap id
 *   thread_p(in/out): thread local entry; output is never nil
 */
static HL_HEAPID
db_private_get_heapid_from_thread (REFPTR (THREAD_ENTRY, thread_p))
{
  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }
  assert (thread_p != NULL);

  return thread_p->private_heap_id;
}

/*
 * css_set_private_heap() -
 *   return:
 *   thread_p(in):
 *   heap_id(in):
 */
HL_HEAPID
db_private_set_heapid_to_thread (THREAD_ENTRY * thread_p, HL_HEAPID heap_id)
{
  HL_HEAPID old_heap_id = 0;

  if (thread_p == NULL)
    {
      thread_p = thread_get_thread_entry_info ();
    }

  assert (thread_p != NULL);

  old_heap_id = thread_p->private_heap_id;
  thread_p->private_heap_id = heap_id;

  return old_heap_id;
}
#endif // SERVER_MODE

#endif
