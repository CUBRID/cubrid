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
#include "memory_segment.h"
#if defined(WINDOWS)
#include "porting.h"
#endif

#if defined(SERVER_MODE)
#error Does not belong to server module
#endif

static HL_HEAPID ws_Heap_id = 0;

static pthread_t ws_Heap_Owner_id = (pthread_t) (-1);
static int use_utility_theads = 0;

#define DB_IS_UTILITY_THREAD() ((ws_Heap_id == 0 || use_utility_theads == 0) ? false : (pthread_self () != ws_Heap_Owner_id))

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
  use_utility_theads = use ? 1 : 0;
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
      ws_Heap_id = workmem_heap_create_long_lived ();
      ws_Heap_Owner_id = pthread_self ();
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
  if (ws_Heap_id != 0 && pthread_equal (pthread_self (), ws_Heap_Owner_id))
    {
      workmem_heap_trim_long_lived (ws_Heap_id);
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
      workmem_heap_destroy (ws_Heap_id);
      ws_Heap_id = 0;
      ws_Heap_Owner_id = (pthread_t) (-1);
    }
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

  if (ws_Heap_id)
    {
      PRIVATE_MALLOC_HEADER *h;
      size_t req_sz;

      req_sz = private_request_size (size > 0 ? size : 1);
      h = (PRIVATE_MALLOC_HEADER *) memseg_alloc (ws_Heap_id, req_sz);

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

  if (ws_Heap_id)
    {
      ptr = memseg_alloc (ws_Heap_id, size);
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
  if (size == 0)
    {
      size = 1;
    }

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

  if (ws_Heap_id)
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
	  new_h = (PRIVATE_MALLOC_HEADER *) memseg_realloc (ws_Heap_id, h, req_sz);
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

  if (ws_Heap_id)
    {
      ptr = memseg_realloc (ws_Heap_id, ptr, size);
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
	  (void) memseg_free (ws_Heap_id, h);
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
      (void) memseg_free (ws_Heap_id, ptr);
    }
#endif
}
