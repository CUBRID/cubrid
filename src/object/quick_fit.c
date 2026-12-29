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
 * quick_fit.c: Implementation of the workspace heap
 */

#ident "$Id$"

#include "config.h"

#include <assert.h>

#include "memory_alloc.h"
#include "quick_fit.h"
#include "runtime_memory.h"
#if defined(WINDOWS)
#include "porting.h"
#endif


#if defined (SERVER_MODE)
/* the workspace heap is the session's (work_space.h ws_context): allocation and
 * free both resolve through the activation bracket to the owning session's
 * heap, never to a heap chosen by the calling thread */
#include "work_space.h"
#define ws_Heap_id (csc_ws ()->heap_id)
#define DB_IS_UTILITY_THREAD() (false)
#else /* SERVER_MODE */
static HL_HEAPID ws_Heap_id = 0;

static pthread_t ws_Heap_Owner_id = (pthread_t) (-1);
static int use_utility_theads = 0;

#define DB_IS_UTILITY_THREAD() ((ws_Heap_id == 0 || use_utility_theads == 0) ? false : (pthread_self () != ws_Heap_Owner_id))
#endif /* !SERVER_MODE */
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

bool
db_is_utility_thread ()
{
#if defined(SERVER_MODE)
  assert (false);
  return false;
#else
  return DB_IS_UTILITY_THREAD ();
#endif
}

void
db_set_use_utility_thread (bool use)
{
#if defined (SERVER_MODE)
  /* a standalone-utility notion; the server resolves the heap through the bracket */
  assert (false);
#else
  use_utility_theads = use ? 1 : 0;
#endif
}


/*
 * db_create_workspace_heap () - create the workspace heap
 *   return: memory heap identifier
 *
 * Note: It lives until the client leaves the database. Only the thread that creates it uses it: the other threads of the
 *       process use malloc (db_set_use_utility_thread ()).
 */
HL_HEAPID
db_create_workspace_heap (void)
{
  if (ws_Heap_id == 0)
    {
      ws_Heap_id = rtmem_heap_create_long_lived ();
#if !defined (SERVER_MODE)
      ws_Heap_Owner_id = pthread_self ();
#endif
    }
  return ws_Heap_id;
}

/*
 * db_trim_workspace_heap () - give back what the statement that ended left free in the workspace heap
 *   return:
 */
void
db_trim_workspace_heap (void)
{
#if defined (SERVER_MODE)
  if (ws_Heap_id != 0)		/* the thread in the session's bracket is the only one that uses it */
#else
  if (ws_Heap_id != 0 && pthread_equal (pthread_self (), ws_Heap_Owner_id))
#endif
    {
      rtmem_heap_trim_long_lived (ws_Heap_id);
    }
}

/*
 * db_destroy_workspace_heap () - destroy the workspace heap, with what is still allocated from it
 *   return:
 */
void
db_destroy_workspace_heap (void)
{
  if (ws_Heap_id != 0)
    {
      rtmem_heap_destroy (ws_Heap_id);
      ws_Heap_id = 0;
#if !defined (SERVER_MODE)
      ws_Heap_Owner_id = (pthread_t) (-1);
#endif
    }
}

/*
 * db_workspace_heap_size () - the bytes the workspace heap holds
 */
size_t
db_workspace_heap_size (void)
{
  return ws_Heap_id != 0 ? rtmem_heap_get_held_bytes (ws_Heap_id) : 0;
}

/*
 * db_ws_alloc () - call allocation function for the workspace heap
 *   return: allocated memory pointer
 *   size(in): size to allocate
 */
void *
db_ws_alloc (size_t size)
{
  if (DB_IS_UTILITY_THREAD ())
    {
      return malloc (size);
    }

#if defined(SA_MODE)
  void *ptr = NULL;

  if (ws_Heap_id == 0)
    {
      /* not initialized yet */
      db_create_workspace_heap ();
    }

  if (ws_Heap_id && size > 0)
    {
      PRIVATE_MALLOC_HEADER *h;
      size_t req_sz;

      req_sz = private_request_size (size);
      h = (PRIVATE_MALLOC_HEADER *) rtmem_alloc (ws_Heap_id, req_sz);

      if (h != NULL)
	{
	  h->magic = PRIVATE_MALLOC_HEADER_MAGIC;
	  h->alloc_type = PRIVATE_ALLOC_TYPE_WS;
	  ptr = private_hl2user_ptr (h);
	}
    }
  return ptr;
#else
  void *ptr = NULL;

  if (ws_Heap_id == 0)
    {
      /* not initialized yet */
      db_create_workspace_heap ();
    }

  if (ws_Heap_id && (size > 0))
    {
      ptr = rtmem_alloc (ws_Heap_id, size);
    }
  return ptr;
#endif
}

/*
 * db_ws_realloc () - call re-allocation function for the workspace heap
 *   return: allocated memory pointer
 *   size(in): size to allocate
 */
void *
db_ws_realloc (void *ptr, size_t size)
{
  if (DB_IS_UTILITY_THREAD ())
    {
      return (ptr) ? realloc (ptr, size) : malloc (size);
    }

#if defined(SA_MODE)
  if (ptr == NULL)
    {
      return db_ws_alloc (size);
    }

  if (ws_Heap_id == 0)
    {
      /* not initialized yet */
      db_create_workspace_heap ();
    }

  if (ws_Heap_id && size > 0)
    {
      PRIVATE_MALLOC_HEADER *h;

      h = private_user2hl_ptr (ptr);
      if (h->magic != PRIVATE_MALLOC_HEADER_MAGIC)
	{
	  return NULL;
	}

      if (h->alloc_type == PRIVATE_ALLOC_TYPE_WS)
	{
	  PRIVATE_MALLOC_HEADER *new_h;
	  size_t req_sz;

	  req_sz = private_request_size (size);
	  new_h = (PRIVATE_MALLOC_HEADER *) rtmem_realloc (ws_Heap_id, h, req_sz);
	  if (new_h == NULL)
	    {
	      return NULL;
	    }
	  return private_hl2user_ptr (new_h);
	}
      else if (h->alloc_type == PRIVATE_ALLOC_TYPE_HEAP)
	{
	  return db_private_realloc (NULL, ptr, size);
	}
      else
	{
	  return NULL;
	}
    }
  else
    {
      return NULL;
    }
#else
  if (ws_Heap_id == 0)
    {
      /* not initialized yet */
      db_create_workspace_heap ();
    }

  if (ws_Heap_id && (size > 0))
    {
      ptr = rtmem_realloc (ws_Heap_id, ptr, size);
    }
  return ptr;
#endif
}

/*
 * db_ws_free () - call free function for the workspace heap
 *   return:
 *   ptr(in): memory pointer to free
 */
void
db_ws_free (void *ptr)
{
  if (DB_IS_UTILITY_THREAD ())
    {
      if (ptr)
	{
	  free (ptr);
	}

      return;
    }

#if defined(SA_MODE)
  assert (ws_Heap_id != 0);

  if (ws_Heap_id && ptr)
    {
      PRIVATE_MALLOC_HEADER *h;

      h = private_user2hl_ptr (ptr);
      if (h->magic != PRIVATE_MALLOC_HEADER_MAGIC)
	{
	  /* assertion point */
	  return;
	}

      if (h->alloc_type == PRIVATE_ALLOC_TYPE_WS)
	{
	  (void) rtmem_free (ws_Heap_id, h);
	}
      else if (h->alloc_type == PRIVATE_ALLOC_TYPE_HEAP)
	{
	  db_private_free (NULL, ptr);	/* not 'h' */
	}
      else
	{
	  return;
	}
    }
#else
  assert (ws_Heap_id != 0);

  if (ws_Heap_id && ptr)
    {
      (void) rtmem_free (ws_Heap_id, ptr);
    }
#endif
}
