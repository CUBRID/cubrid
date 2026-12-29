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
#include "runtime_memory.h"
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
#define OSTK_MIN_CHUNK_SIZE             4096
#define OSTK_ALIGNMENT                  MAX_ALIGNMENT	/* a hash list scan keeps an entry per row: no padding to 16 */

/* An obstack heap: requests are bumped out of chunks taken from one heap, and all chunks go back at destroy. */
typedef struct ostk_chunk OSTK_CHUNK;
struct ostk_chunk
{
  OSTK_CHUNK *prev;
  char *next_pos;
  char *end;
};

typedef struct ostk_heap OSTK_HEAP;
struct ostk_heap
{
  HL_HEAPID parent_heap_id;	/* where the chunks come from; 0 for malloc */
  size_t chunk_size;		/* of the next chunk; doubles up to max_chunk_size */
  size_t max_chunk_size;
  OSTK_CHUNK *top;
};

#if !defined (SERVER_MODE)
#if defined (SA_MODE)
extern unsigned int db_on_server;
#else /* SA_MODE */
/* a process that is no database engine never runs the server's side */
#define db_on_server 0
#endif /* !SA_MODE */
HL_HEAPID private_heap_id = 0;
#else /* !SERVER_MODE */
/* the folded client half: a thread inside a session's activation bracket and
 * off the server half allocates client-private memory from the session
 * workspace, as CS and SA do (their db_private_alloc is db_ws_alloc while
 * !db_on_server).  A server thread (db_on_server == 1) stops at the first test. */
extern thread_local unsigned int db_on_server;	/* network_interface_sr.cpp */
extern bool csc_bracket_is_active (void);	/* client_session_context.cpp */
#define DB_PRIVATE_IS_CLIENT_HALF() (!db_on_server && csc_bracket_is_active ())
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

#if defined (SERVER_MODE) && !defined (NDEBUG)
/* the functions themselves; other files call them through the macros that name their caller */
#undef db_create_ostk_heap
#undef db_create_child_ostk_heap
#undef db_ostk_alloc
#endif /* SERVER_MODE && !NDEBUG */

/*
 * db_heap_alloc () - allocate from a given heap
 *   return: allocated memory pointer, or NULL with the error set
 *   parent_heap_id(in): 0 for malloc
 *   size(in):
 */
void *
db_heap_alloc (HL_HEAPID parent_heap_id, size_t size)
{
#if defined (SERVER_MODE) && !defined (NDEBUG)
  void *ptr = rtmem_alloc (parent_heap_id, size);
  if (ptr != NULL && rtmem_ptr_is_thread_local (parent_heap_id, ptr))
    {
      thread_get_thread_entry_info ()->get_alloc_tracker ().increment (cubbase::restrack_caller::get (), size,
								       "thread heap", ptr);
    }
  return ptr;
#elif defined (SERVER_MODE) || defined (SA_MODE)
  return rtmem_alloc (parent_heap_id, size);
#else
  /* a process that is no database engine has malloc only */
  void *ptr = malloc (size);

  assert (parent_heap_id == 0);
  if (ptr == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
    }
  return ptr;
#endif
}

/*
 * db_heap_free () - free what db_heap_alloc () returned
 *   return:
 *   parent_heap_id(in):
 *   ptr(in):
 */
void
db_heap_free (HL_HEAPID parent_heap_id, void *ptr)
{
#if   defined (SERVER_MODE) && !defined (NDEBUG)
  if (rtmem_free (parent_heap_id, ptr))
    {
      thread_get_thread_entry_info ()->get_alloc_tracker ().decrement (ptr);
    }
#elif defined (SERVER_MODE) || defined (SA_MODE)
  (void) rtmem_free (parent_heap_id, ptr);
#else
  assert (parent_heap_id == 0);
  free (ptr);
#endif
}

/*
 * ostk_create () - create an obstack heap on a heap
 *   return: memory heap identifier, or 0 with the error set
 *   parent_heap_id(in): 0 for malloc
 *   chunk_size(in): of the first chunk
 *   max_chunk_size(in): the chunks grow up to it
 */
static HL_HEAPID
ostk_create (HL_HEAPID parent_heap_id, int chunk_size, int max_chunk_size)
{
  OSTK_HEAP *heap = (OSTK_HEAP *) db_heap_alloc (parent_heap_id, sizeof (OSTK_HEAP));
  if (heap == NULL)
    {
      return 0;
    }
  heap->parent_heap_id = parent_heap_id;
  heap->chunk_size = (chunk_size > 0) ? MAX (chunk_size, OSTK_MIN_CHUNK_SIZE) : DEFAULT_OBSTACK_CHUNK_SIZE;
  heap->max_chunk_size = MAX (heap->chunk_size, (size_t) max_chunk_size);
  heap->top = NULL;
  return (HL_HEAPID) heap;
}

/*
 * db_get_request_heap () - the private heap of the caller, for db_heap_alloc ()
 *   return: memory heap identifier; 0, which is malloc, when it has none and under a query context or an arena, whose
 *           lifetime the caller does not follow
 *
 * Note: Only the calling thread may use what it gives, and not after the heap is cleared at the end of the request.
 */
HL_HEAPID
db_get_request_heap (void)
{
  HL_HEAPID parent_heap_id = 0;

#if defined (SERVER_MODE)
  THREAD_ENTRY *thread_p = NULL;

  if (DB_PRIVATE_IS_CLIENT_HALF ())
    {
      /* what the client half makes lives across its server calls, each of which clears the thread's heap */
      return 0;
    }
  parent_heap_id = db_private_get_heapid_from_thread (thread_p);
  if (rtmem_is_qctx_heap_id (parent_heap_id) || rtmem_is_arena_heap_id (parent_heap_id))
    {
      parent_heap_id = 0;
    }
#elif defined (SA_MODE)
  parent_heap_id = db_on_server ? private_heap_id : 0;
#endif /* SA_MODE */
  return parent_heap_id;
}

/*
 * db_create_ostk_heap () - create an obstack heap on the heap db_get_request_heap () gives
 *   return: memory heap identifier
 *   chunk_size(in):
 */
HL_HEAPID
db_create_ostk_heap (int chunk_size)
{
  return ostk_create (db_get_request_heap (), chunk_size, 0);
}

/*
 * db_create_child_ostk_heap () - create an obstack heap on a given heap, with chunks that grow
 *   return: memory heap identifier
 *   parent_heap_id(in): 0 for malloc
 *   chunk_size(in): of the first chunk
 *   max_chunk_size(in):
 *
 * Note: The heap must be destroyed before its parent. It has no lock; any thread may destroy it when the parent allows
 *       a free by any thread, as a query context does.
 */
HL_HEAPID
db_create_child_ostk_heap (HL_HEAPID parent_heap_id, int chunk_size, int max_chunk_size)
{
  return ostk_create (parent_heap_id, chunk_size, max_chunk_size);
}

/*
 * db_destroy_ostk_heap () - destroy an obstack heap
 *   return:
 *   heap_id(in): memory heap identifier to destroy
 */
void
db_destroy_ostk_heap (HL_HEAPID heap_id)
{
  OSTK_HEAP *heap = (OSTK_HEAP *) heap_id;
  OSTK_CHUNK *chunk, *prev;

  if (heap == NULL)
    {
      return;
    }
  for (chunk = heap->top; chunk != NULL; chunk = prev)
    {
      prev = chunk->prev;
      db_heap_free (heap->parent_heap_id, chunk);
    }
  db_heap_free (heap->parent_heap_id, heap);
}

/*
 * db_ostk_alloc () - call allocation function for the obstack heap
 *   return: allocated memory pointer, or NULL with the error set
 *   heap_id(in): memory heap identifier
 *   size(in): size to allocate
 */
void *
db_ostk_alloc (HL_HEAPID heap_id, size_t size)
{
  const size_t header_size = DB_ALIGN (sizeof (OSTK_CHUNK), OSTK_ALIGNMENT);
  OSTK_HEAP *heap = (OSTK_HEAP *) heap_id;
  OSTK_CHUNK *chunk;
  size_t aligned_size, data_size;
  char *ptr;

  if (heap == NULL || size == 0)
    {
      return NULL;
    }

  aligned_size = DB_ALIGN (size, OSTK_ALIGNMENT);
  chunk = heap->top;
  if (chunk == NULL || (size_t) (chunk->end - chunk->next_pos) < aligned_size)
    {
      data_size = MAX (aligned_size, heap->chunk_size);
      if (aligned_size < size || data_size > SIZE_MAX - header_size)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
	  return NULL;
	}
      chunk = (OSTK_CHUNK *) db_heap_alloc (heap->parent_heap_id, header_size + data_size);
      if (chunk == NULL)
	{
	  return NULL;
	}
      chunk->prev = heap->top;
      chunk->next_pos = (char *) chunk + header_size;
      chunk->end = chunk->next_pos + data_size;
      heap->top = chunk;
      heap->chunk_size = MIN (heap->chunk_size * 2, heap->max_chunk_size);
    }

  ptr = chunk->next_pos;
  chunk->next_pos += aligned_size;
  return ptr;
}

/*
 * db_create_private_heap () - create a thread specific heap
 *   return: memory heap identifier
 */
HL_HEAPID
db_create_private_heap (void)
{
#if defined (SA_MODE)
  if (!db_on_server)
    {
      return 0;
    }
#endif /* SA_MODE */
#if defined (SERVER_MODE) || defined (SA_MODE)
  return rtmem_heap_create ();
#else
  return 0;
#endif
}

/*
 * db_clear_private_heap () - clear a thread specific heap
 *   return:
 *   heap_id(in): memory heap identifier to clear
 */
void
db_clear_private_heap (THREAD_ENTRY * thread_p, HL_HEAPID heap_id)
{
  if (heap_id == 0)
    {
#if defined (SERVER_MODE)
      heap_id = db_private_get_heapid_from_thread (thread_p);
#else /* SERVER_MODE */
      heap_id = private_heap_id;
#endif /* SERVER_MODE */
    }

#if defined (SERVER_MODE) || defined (SA_MODE)
  if (heap_id)
    {
      rtmem_heap_clear (heap_id);
    }
#endif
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

#if defined (SERVER_MODE) || defined (SA_MODE)
  if (heap_id)
    {
      rtmem_heap_destroy (heap_id);
    }
#endif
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
db_private_alloc_debug (THREAD_ENTRY * thrd, size_t size, bool rc_track, const char *caller_file, int caller_line,
			const char *caller_func, const char *purpose)
{
  return NULL;
}
#endif
#endif

#if !defined(NDEBUG)
void *
db_private_alloc_debug (THREAD_ENTRY * thrd, size_t size, bool rc_track, const char *caller_file, int caller_line,
			const char *caller_func, const char *purpose)
#else /* NDEBUG */
void *
db_private_alloc_release (THREAD_ENTRY * thrd, size_t size, bool rc_track)
#endif				/* NDEBUG */
{
#if defined (SERVER_MODE) || defined (SA_MODE)
  void *ptr = NULL;
#endif /* SERVER_MODE || SA_MODE */

#if defined (SERVER_MODE)
  HL_HEAPID heap_id;
#if !defined (NDEBUG)
  cubbase::restrack_caller caller (caller_file, caller_line, caller_func, purpose);
#endif /* !NDEBUG */
#endif

  assert (size > 0);

#if !defined (SERVER_MODE) && !defined (SA_MODE)
  /* a process that is no database engine has no workspace */
  return malloc (size);
#elif defined (SERVER_MODE)
  if (size <= 0)
    {
      return NULL;
    }

  if (DB_PRIVATE_IS_CLIENT_HALF ())
    {
      return db_ws_alloc (size);
    }

  heap_id = db_private_get_heapid_from_thread (thrd);

  if (heap_id)
    {
      ptr = rtmem_alloc (heap_id, size);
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
  if (rc_track && heap_id != 0 && !rtmem_is_qctx_heap_id (heap_id) && !rtmem_is_arena_heap_id (heap_id))
    {
      if (ptr != NULL)
	{
	  thread_get_thread_entry_info ()->get_alloc_tracker ().increment (cubbase::restrack_caller::get (), size,
									   "thread heap", ptr);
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

      if (private_heap_id)
	{
	  PRIVATE_MALLOC_HEADER *h = NULL;
	  size_t req_sz;

	  req_sz = private_request_size (size);
	  h = (PRIVATE_MALLOC_HEADER *) rtmem_alloc (private_heap_id, req_sz);

	  if (h != NULL)
	    {
	      h->magic = PRIVATE_MALLOC_HEADER_MAGIC;
	      h->alloc_type = PRIVATE_ALLOC_TYPE_HEAP;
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
			  int caller_line, const char *caller_func, const char *purpose)
{
  return NULL;
}
#endif
#endif

#if !defined(NDEBUG)
void *
db_private_realloc_debug (THREAD_ENTRY * thrd, void *ptr, size_t size, bool rc_track, const char *caller_file,
			  int caller_line, const char *caller_func, const char *purpose)
#else /* NDEBUG */
void *
db_private_realloc_release (THREAD_ENTRY * thrd, void *ptr, size_t size, bool rc_track)
#endif				/* NDEBUG */
{
#if defined (SERVER_MODE) || defined (SA_MODE)
  void *new_ptr = NULL;
#endif /* SERVER_MODE || SA_MODE */

#if defined (SERVER_MODE)
  HL_HEAPID heap_id;
#if !defined (NDEBUG)
  cubbase::restrack_caller caller (caller_file, caller_line, caller_func, purpose);
#endif /* !NDEBUG */
#endif

#if !defined (SERVER_MODE) && !defined (SA_MODE)
  return realloc (ptr, size);
#elif defined (SERVER_MODE)
  if (size <= 0)
    {
      return NULL;
    }

  if (DB_PRIVATE_IS_CLIENT_HALF ())
    {
      return db_ws_realloc (ptr, size);
    }

  heap_id = db_private_get_heapid_from_thread (thrd);

#if !defined (NDEBUG)
  bool tracked = false;
  if (rc_track && heap_id != 0)
    {
      tracked = (ptr != NULL) ? rtmem_ptr_is_thread_local (heap_id, ptr)
	: (!rtmem_is_qctx_heap_id (heap_id) && !rtmem_is_arena_heap_id (heap_id));
    }
#endif /* !NDEBUG */

  if (heap_id)
    {
      new_ptr = rtmem_realloc (heap_id, ptr, size);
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
  if (tracked && new_ptr != NULL)
    {
      cubbase::alloc_tracker & tracker = thread_get_thread_entry_info ()->get_alloc_tracker ();
      if (ptr != NULL)
	{
	  tracker.move (ptr, new_ptr, cubbase::restrack_caller::get (), size);
	}
      else
	{
	  tracker.increment (cubbase::restrack_caller::get (), size, "thread heap", new_ptr);
	}
    }
#endif /* !NDEBUG */

  return new_ptr;
#else /* SA_MODE */
  if (ptr == NULL)
    {
      return db_private_alloc (thrd, size);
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

	  if (h->alloc_type == PRIVATE_ALLOC_TYPE_HEAP)
	    {
	      PRIVATE_MALLOC_HEADER *new_h;
	      size_t req_sz;

	      req_sz = private_request_size (size);
	      new_h = (PRIVATE_MALLOC_HEADER *) rtmem_realloc (private_heap_id, h, req_sz);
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
#if !defined(NDEBUG)
char *
db_private_strdup_debug (THREAD_ENTRY * thrd, const char *s, const char *caller_file, int caller_line,
			 const char *caller_func, const char *purpose)
#else /* NDEBUG */
char *
db_private_strdup (THREAD_ENTRY * thrd, const char *s)
#endif				/* NDEBUG */
{
  char *cp;
  int len;

  /* fast return */
  if (s == NULL)
    {
      return NULL;
    }

  len = (int) strlen (s);
#if !defined(NDEBUG)
  cp = (char *) db_private_alloc_debug (thrd, len + 1, true, caller_file, caller_line, caller_func, purpose);
#else /* NDEBUG */
  cp = (char *) db_private_alloc (thrd, len + 1);
#endif /* NDEBUG */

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
#if !defined(NDEBUG)
char *
db_private_strndup_debug (THREAD_ENTRY * thrd, const char *s, size_t size, const char *caller_file, int caller_line,
			  const char *caller_func, const char *purpose)
#else /* NDEBUG */
char *
db_private_strndup (THREAD_ENTRY * thrd, const char *s, size_t size)
#endif				/* NDEBUG */
{
  char *cp;

  /* fast return */
  if (s == NULL)
    {
      return NULL;
    }

#if !defined(NDEBUG)
  cp = (char *) db_private_alloc_debug (thrd, size + 1, true, caller_file, caller_line, caller_func, purpose);
#else /* NDEBUG */
  cp = (char *) db_private_alloc (thrd, size + 1);
#endif /* NDEBUG */

  if (cp != NULL)
    {
      memcpy (cp, s, size);
      cp[size] = '\0';
    }

  return cp;
}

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

#if !defined (SERVER_MODE) && !defined (SA_MODE)
  free (ptr);
#elif defined (SERVER_MODE)
  if (DB_PRIVATE_IS_CLIENT_HALF ())
    {
      db_ws_free (ptr);
      return;
    }

  heap_id = db_private_get_heapid_from_thread (thrd);

  bool freed_thread_local = false;

  if (heap_id)
    {
      freed_thread_local = rtmem_free (heap_id, ptr);
    }
  else
    {
      free (ptr);
    }

#if !defined (NDEBUG)
  if (rc_track && freed_thread_local)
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

      if (h->alloc_type == PRIVATE_ALLOC_TYPE_HEAP)
	{
	  (void) rtmem_free (private_heap_id, h);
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
  return db_private_alloc_debug (thrd, size, true, __FILE__, __LINE__, __func__, "block of an external package");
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
  return db_private_realloc_debug (thrd, ptr, size, true, __FILE__, __LINE__, __func__, "block of an external package");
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
os_malloc_debug (size_t size, bool rc_track, const char *caller_file, int caller_line, const char *caller_func,
		 const char *purpose)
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
	  thread_get_thread_entry_info ()->get_alloc_tracker ().increment (cubbase::resource_origin
									   (caller_file, caller_line, caller_func,
									    purpose), size, "malloc", ptr);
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
os_calloc_debug (size_t n, size_t size, bool rc_track, const char *caller_file, int caller_line,
		 const char *caller_func, const char *purpose)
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
	  thread_get_thread_entry_info ()->get_alloc_tracker ().increment (cubbase::resource_origin
									   (caller_file, caller_line, caller_func,
									    purpose), size, "malloc", ptr);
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
