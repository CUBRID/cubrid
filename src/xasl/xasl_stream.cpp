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

//
//  XASL stream - common interface for xasl_to_stream and stream_to_xasl
//

#include "xasl_stream.hpp"

#include "expr_compile.h"

#include "dbtype.h"
#include "error_manager.h"
#include "memory_alloc.h"
#include "object_domain_convert.h"
#include "object_primitive.h"
#include "object_representation.h"
#include "system_parameter.h"
#include "xasl.h"
#include "xasl_unpack_info.hpp"

#if !defined (WINDOWS)
#include <pthread.h>
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if !defined(SERVER_MODE)
static CUB_THREAD_LOCAL int stx_Xasl_errcode = NO_ERROR;
#endif /* !SERVER_MODE */

/*
 * stx_get_xasl_errcode () -
 *   return:
 */
int
stx_get_xasl_errcode (THREAD_ENTRY *thread_p)
{
#if defined(SERVER_MODE)
  return thread_p->xasl_errcode;
#else /* SERVER_MODE */
  return stx_Xasl_errcode;
#endif /* SERVER_MODE */
}

/*
 * stx_set_xasl_errcode () -
 *   return:
 *   errcode(in)        :
 */
void
stx_set_xasl_errcode (THREAD_ENTRY *thread_p, int errcode)
{
  /* CBRD-29142: keep the first error; callers that see a restore fail often set ER_OUT_OF_VIRTUAL_MEMORY over it.
   * So the entry point of an unpacking must clear the error with NO_ERROR before it starts, as the three stream maps
   * of stream_to_xasl.c do; an error left from an earlier unpacking would otherwise stay. */
  if (errcode != NO_ERROR && stx_get_xasl_errcode (thread_p) != NO_ERROR)
    {
      return;
    }

#if defined(SERVER_MODE)
  thread_p->xasl_errcode = errcode;
#else /* SERVER_MODE */
  stx_Xasl_errcode = errcode;
#endif /* SERVER_MODE */
}

#if defined (SERVER_MODE)
/* The arena the tree is unpacked into, a clone of the plan cache; NULL when the tree goes to another heap. */
static rtmem_arena_t *
stx_get_arena (THREAD_ENTRY *thread_p)
{
  return rtmem_heap_id_to_arena (thread_p->private_heap_id);
}
#endif /* SERVER_MODE */

/*
 * stx_set_invalid_stream () - fail the unpacking of a stream that does not hold what the server reads from it
 *   return:
 */
void
stx_set_invalid_stream (THREAD_ENTRY *thread_p)
{
  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_INVALID_XASLNODE, 0);
  stx_set_xasl_errcode (thread_p, ER_QPROC_INVALID_XASLNODE);
}

/*
 * stx_check_stream_range () - check that a position found from an offset in the stream lies inside the stream
 *   return: true if size bytes from ptr are inside the stream at an aligned offset; else false, with
 *           ER_QPROC_INVALID_XASLNODE set
 *   ptr(in): position in the stream being unpacked
 *   size(in): bytes read from ptr
 *
 * Note: CBRD-29142: the stream comes from the client. A wrong offset in it made the server read outside the stream
 *       and stop, so the offsets that lead to a restore are checked here and turn into an error for the query.
 *       The restore of a structure checks its first OR_INT_SIZE bytes only, as the packed size of a structure is
 *       not known here: an offset near the end of the stream still passes, and the stx_build_* function that
 *       follows can read past the stream. Arrays, strings and program images are checked for all their bytes.
 */
bool
stx_check_stream_range (THREAD_ENTRY *thread_p, const char *ptr, INT64 size)
{
  XASL_UNPACK_INFO *unpack_info = get_xasl_unpack_info_ptr (thread_p);
  UINT64 offset;

  if (unpack_info == NULL || unpack_info->packed_xasl == NULL)
    {
      return true;
    }

  /* compare as integers: a wrong offset can put ptr outside the stream */
  offset = (UINT64) ((uintptr_t) ptr - (uintptr_t) unpack_info->packed_xasl);
  if ((uintptr_t) ptr < (uintptr_t) unpack_info->packed_xasl || size < 0 || (offset & XASL_STREAM_ALIGN_MASK) != 0
      || offset + (UINT64) size > (UINT64) unpack_info->packed_size)
    {
      stx_set_invalid_stream (thread_p);
      return false;
    }

  return true;
}

/*
 * stx_init_xasl_unpack_info () -
 *   return:
 *   xasl_stream(in)    : pointer to xasl stream
 *   xasl_stream_size(in)       :
 *
 * Note: initialize the xasl pack information.
 */
int
stx_init_xasl_unpack_info (THREAD_ENTRY *thread_p, char *xasl_stream, int xasl_stream_size)
{
  size_t n;
  XASL_UNPACK_INFO *unpack_info;
  int head_offset, body_offset;

  head_offset = sizeof (XASL_UNPACK_INFO);
  head_offset = xasl_stream_make_align (head_offset);
  int body_size = (int) MIN ((size_t) xasl_stream_size * UNPACK_SCALE, UNPACK_BUFFER_MAX);
#if defined (SERVER_MODE)
  if (stx_get_arena (thread_p) != NULL)
    {
      body_size = 0;		/* an arena gives the structs one by one: no buffer */
    }
#endif /* SERVER_MODE */
  body_offset = xasl_stream_make_align (body_size);
  unpack_info = (XASL_UNPACK_INFO *) db_private_alloc (thread_p, (size_t) head_offset + body_offset);
  set_xasl_unpack_info_ptr (thread_p, unpack_info);
  if (unpack_info == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return ER_FAILED;
    }
  unpack_info->packed_xasl = xasl_stream;
  unpack_info->packed_size = xasl_stream_size;

  memset (unpack_info->ptr_blocks, 0x00, sizeof (unpack_info->ptr_blocks));
  memset (unpack_info->ptr_lwm, 0x00, sizeof (unpack_info->ptr_lwm));
  memset (unpack_info->ptr_max, 0x00, sizeof (unpack_info->ptr_max));

  unpack_info->alloc_size = body_size;
  unpack_info->alloc_buf = (char *) unpack_info + head_offset;
  unpack_info->owned_parts = NULL;
  unpack_info->owned_count = 0;
  unpack_info->owned_max = 0;
  unpack_info->additional_buffers = NULL;
  unpack_info->clone_arena = NULL;
  unpack_info->charged_account = NULL;
  unpack_info->charged_bytes = 0;
  unpack_info->track_allocated_bufers = 0;
  unpack_info->index_stream = false;
  unpack_info->n_undecided = 0;
  unpack_info->undecided_type = 0;
#if defined (SERVER_MODE)
  unpack_info->thrd = thread_p;
#endif /* SERVER_MODE */

  return NO_ERROR;
}

/*
 * stx_grow_array () - a larger array of visited pointers or owned parts, with what the old one holds; free with a size
 *                     of 0
 *   return: the array, or NULL (the old one then stays as it is)
 *
 * Note: the arrays live as long as the unpacking of one stream does. They are not on the current private heap, which
 *       is the arena of a cached plan here: it would keep them for the life of the plan.
 */
static void *
stx_grow_array (THREAD_ENTRY *thread_p, void *old_array, size_t size)
{
#if defined (SERVER_MODE)
  if (size == 0)
    {
      (void) rtmem_free (thread_p->own_heap_id, old_array);
      return NULL;
    }
  return rtmem_realloc (thread_p->own_heap_id, old_array, size);
#else /* SERVER_MODE */
  if (size == 0)
    {
      free (old_array);
      return NULL;
    }
  void *new_array = realloc (old_array, size);
  if (new_array == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, size);
    }
  return new_array;
#endif /* SERVER_MODE */
}

/*
 * stx_mark_struct_visited () -
 *   return: if successful, return NO_ERROR, otherwise
 *           ER_FAILED and error code is set to xasl_errcode
 *   ptr(in)    : pointer constant to be marked visited
 *   str(in)    : where the struct pointed by 'ptr' is stored
 *
 * Note: mark the given pointer constant as visited to avoid
 * duplicated storage of a struct which is pointed by more than one node
 */
int
stx_mark_struct_visited (THREAD_ENTRY *thread_p, const void *ptr, void *str)
{
  int new_lwm;
  int block_no;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  block_no = xasl_stream_get_ptr_block (ptr);
  new_lwm = xasl_unpack_info->ptr_lwm[block_no];

  if (xasl_unpack_info->ptr_max[block_no] <= new_lwm)
    {
      const int new_max = MAX ((int) START_PTR_PER_BLOCK, xasl_unpack_info->ptr_max[block_no] * 2);
      STX_VISITED_PTR *new_ptrs = (STX_VISITED_PTR *) stx_grow_array (thread_p, xasl_unpack_info->ptr_blocks[block_no],
				  sizeof (STX_VISITED_PTR) * new_max);

      if (new_ptrs == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return ER_FAILED;
	}
      xasl_unpack_info->ptr_blocks[block_no] = new_ptrs;
      xasl_unpack_info->ptr_max[block_no] = new_max;
    }

  xasl_unpack_info->ptr_blocks[block_no][new_lwm].ptr = ptr;
  xasl_unpack_info->ptr_blocks[block_no][new_lwm].str = str;

  xasl_unpack_info->ptr_lwm[block_no]++;

  return NO_ERROR;
}

/*
 * stx_get_struct_visited_ptr () -
 *   return: if the ptr is already visited, the offset of
 *           position where the node pointed by 'ptr' is stored,
 *           otherwise, ER_FAILED (xasl_errcode is NOT set)
 *   ptr(in)    : pointer constant to be checked if visited or not
 *
 * Note: check if the node pointed by `ptr` is already stored or
 * not to avoid multiple store of the same node
 */
void *
stx_get_struct_visited_ptr (THREAD_ENTRY *thread_p, const void *ptr)
{
  int block_no;
  int element_no;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  block_no = xasl_stream_get_ptr_block (ptr);

  if (xasl_unpack_info->ptr_lwm[block_no] <= 0)
    {
      return NULL;
    }

  for (element_no = 0; element_no < xasl_unpack_info->ptr_lwm[block_no]; element_no++)
    {
      if (ptr == xasl_unpack_info->ptr_blocks[block_no][element_no].ptr)
	{
	  return (xasl_unpack_info->ptr_blocks[block_no][element_no].str);
	}
    }

  return NULL;
}

/*
 * stx_own_part () - note a part of the tree that has memory of its own, for a tree that fails later in its read
 *   return: NO_ERROR, or ER_FAILED with xasl_errcode set: the part is freed then
 *   ptr(in): the part
 *   free_func(in): what frees it
 */
int
stx_own_part (THREAD_ENTRY *thread_p, void *ptr, void (*free_func) (void *ptr))
{
  XASL_UNPACK_INFO *info = get_xasl_unpack_info_ptr (thread_p);

  if (info->owned_count >= info->owned_max)
    {
      const int new_max = MAX ((int) START_PTR_PER_BLOCK, info->owned_max * 2);
      STX_OWNED_PART *new_parts = (STX_OWNED_PART *) stx_grow_array (thread_p, info->owned_parts,
				  sizeof (STX_OWNED_PART) * new_max);

      if (new_parts == NULL)
	{
	  free_func (ptr);
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return ER_FAILED;
	}
      info->owned_parts = new_parts;
      info->owned_max = new_max;
    }
  info->owned_parts[info->owned_count++] = { ptr, free_func };
  return NO_ERROR;
}

static void
stx_free_db_value (void *value)
{
  pr_clear_value ((DB_VALUE *) value);
}

/* stx_own_part () for a value of the tree; one without memory of its own needs no note */
int
stx_own_db_value (THREAD_ENTRY *thread_p, DB_VALUE *value)
{
  const DB_TYPE type = DB_VALUE_DOMAIN_TYPE (value);
  const bool is_collection = TP_IS_SET_TYPE (type) || type == DB_TYPE_VOBJ;

  if (!DB_NEED_CLEAR (value) && (DB_IS_NULL (value) || !is_collection))
    {
      return NO_ERROR;
    }
  return stx_own_part (thread_p, value, stx_free_db_value);
}

/*
 * stx_free_visited_ptrs () -
 *   return:
 *   is_tree_built(in): false for a read that failed: what its parts own is freed as well
 *
 * Note: free memory allocated to manage visited ptr constants and owned parts
 */
void
stx_free_visited_ptrs (THREAD_ENTRY *thread_p, bool is_tree_built)
{
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  if (xasl_unpack_info->owned_parts != NULL)
    {
      for (int i = 0; !is_tree_built && i < xasl_unpack_info->owned_count; i++)
	{
	  xasl_unpack_info->owned_parts[i].free_func (xasl_unpack_info->owned_parts[i].ptr);
	}
      xasl_unpack_info->owned_parts = (STX_OWNED_PART *) stx_grow_array (thread_p, xasl_unpack_info->owned_parts, 0);
      xasl_unpack_info->owned_count = 0;
      xasl_unpack_info->owned_max = 0;
    }

  for (size_t i = 0; i < MAX_PTR_BLOCKS; i++)
    {
      if (xasl_unpack_info->ptr_blocks[i])
	{
	  xasl_unpack_info->ptr_blocks[i] =
		  (STX_VISITED_PTR *) stx_grow_array (thread_p, xasl_unpack_info->ptr_blocks[i], 0);
	}
    }
  memset (xasl_unpack_info->ptr_lwm, 0x00, sizeof (xasl_unpack_info->ptr_lwm));
  memset (xasl_unpack_info->ptr_max, 0x00, sizeof (xasl_unpack_info->ptr_max));
}

/*
 * xasl_stream_check_stack () - whether the stack of the thread has room for one more level of a plan
 *   return: false with ER_MAX_RECURSION_SQL_DEPTH set, when it has not
 *
 * Note: a plan is packed and unpacked level by level, before the executor counts its levels.
 */
bool
xasl_stream_check_stack (void)
{
#if !defined (WINDOWS)
  const size_t reserve = 512 * ONE_K;
  static thread_local char *limit = NULL;
  char here;

  if (limit == NULL)
    {
      pthread_attr_t attr;
      void *addr = NULL;
      size_t size = 0, guard = 0;

      if (pthread_getattr_np (pthread_self (), &attr) != 0)
	{
	  return true;
	}
      (void) pthread_attr_getstack (&attr, &addr, &size);
      (void) pthread_attr_getguardsize (&attr, &guard);
      (void) pthread_attr_destroy (&attr);
      if (addr == NULL || size < 2 * reserve)
	{
	  return true;
	}
      limit = (char *) addr + guard + reserve;
    }
  if (&here < limit)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_MAX_RECURSION_SQL_DEPTH, 1,
	      prm_get_integer_value (PRM_ID_MAX_RECURSION_SQL_DEPTH));
      return false;
    }
#endif /* !WINDOWS */
  return true;
}

/*
 * stx_alloc_struct () -
 *   return:
 *   size(in)   : # of bytes of the node
 *
 * Note: allocate storage for structures pointed to from the xasl tree.
 */
char *
stx_alloc_struct (THREAD_ENTRY *thread_p, int size)
{
  char *ptr;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  if (!size)
    {
      return NULL;
    }

  size = xasl_stream_make_align (size);	/* alignment */
#if defined (SERVER_MODE)
  rtmem_arena_t *arena = stx_get_arena (thread_p);
  if (arena != NULL)
    {
      return (char *) rtmem_arena_alloc (arena, size, MAX_ALIGNMENT);
    }
#endif /* SERVER_MODE */
  if (size > xasl_unpack_info->alloc_size)
    {
      /* need to alloc */
      int p_size;

      p_size = MAX (size, MIN (xasl_unpack_info->packed_size, (int) UNPACK_BUFFER_MAX));
      p_size = xasl_stream_make_align (p_size);	/* alignment */
      ptr = (char *) db_private_alloc (thread_p, p_size);
      if (ptr == NULL)
	{
	  return NULL;		/* error */
	}
      xasl_unpack_info->alloc_size = p_size;
      xasl_unpack_info->alloc_buf = ptr;
      if (xasl_unpack_info->track_allocated_bufers)
	{
	  UNPACK_EXTRA_BUF *add_buff = NULL;
	  add_buff = (UNPACK_EXTRA_BUF *) db_private_alloc (thread_p, sizeof (UNPACK_EXTRA_BUF));
	  if (add_buff == NULL)
	    {
	      db_private_free_and_init (thread_p, ptr);
	      return NULL;
	    }
	  add_buff->buff = ptr;
	  add_buff->next = NULL;

	  if (xasl_unpack_info->additional_buffers == NULL)
	    {
	      xasl_unpack_info->additional_buffers = add_buff;
	    }
	  else
	    {
	      add_buff->next = xasl_unpack_info->additional_buffers;
	      xasl_unpack_info->additional_buffers = add_buff;
	    }
	}
    }

  /* consume alloced buffer */
  ptr = xasl_unpack_info->alloc_buf;
  xasl_unpack_info->alloc_size -= size;
  xasl_unpack_info->alloc_buf += size;

  return ptr;
}

/*
 * stx_copy_prog_image () - a compiled expression's image, with the memory for the program read from it in front
 */
char *
stx_copy_prog_image (THREAD_ENTRY *thread_p, const char *image, int size)
{
  EXPR_IMAGE_HEAD *head = (EXPR_IMAGE_HEAD *) stx_alloc_struct (thread_p, (int) sizeof (EXPR_IMAGE_HEAD) + size);

  if (head == NULL)
    {
      return NULL;
    }
  head->arena = NULL;
#if defined (SERVER_MODE)
  head->arena = stx_get_arena (thread_p);
#endif /* SERVER_MODE */
  memcpy (head + 1, image, size);
  return (char *) (head + 1);
}

/* a domain that could not be read, as that of a JSON schema without memory: the callers read on with any domain, and the
 * plan is not used */
void
stx_check_domain (THREAD_ENTRY *thread_p, TP_DOMAIN *&domain)
{
  if (domain == NULL)
    {
      stx_set_xasl_errcode (thread_p, er_errid () != NO_ERROR ? er_errid () : ER_FAILED);
      domain = &tp_Json_domain;
    }
}

char *
stx_build_db_value (THREAD_ENTRY *thread_p, char *ptr, DB_VALUE *value)
{
  ptr = or_unpack_db_value (ptr, value);
  if (ptr == NULL)
    {
      stx_set_xasl_errcode (thread_p, er_errid ());
      return NULL;
    }

  return stx_own_db_value (thread_p, value) == NO_ERROR ? ptr : NULL;
}

char *
stx_build_string (THREAD_ENTRY *thread_p, char *ptr, char *string)
{
  int offset;

  ptr = or_unpack_int (ptr, &offset);
  assert_release (offset > 0);

  (void) memcpy (string, ptr, offset);
  ptr += offset;

  return ptr;
}

char *
stx_restore_string (THREAD_ENTRY *thread_p, char *&ptr)
{
  char *string;
  int length;
  int offset = 0;

  ptr = or_unpack_int (ptr, &offset);
  if (offset == 0)
    {
      return NULL;
    }

  char *bufptr = &get_xasl_unpack_info_ptr (thread_p)->packed_xasl[offset];
  if (ptr == NULL || !stx_check_stream_range (thread_p, bufptr, OR_INT_SIZE))
    {
      return NULL;
    }

  string = (char *) stx_get_struct_visited_ptr (thread_p, bufptr);
  if (string != NULL)
    {
      return string;
    }

  length = OR_GET_INT (bufptr);
  if (length != -1)
    {
      /* CBRD-29142 */
      if (length <= 0)
	{
	  stx_set_invalid_stream (thread_p);
	  return NULL;
	}
      if (!stx_check_stream_range (thread_p, bufptr, OR_INT_SIZE + (INT64) length))
	{
	  /* the error is set by the check */
	  return NULL;
	}
    }

  if (length == -1)
    {
      /* unpack null-string */
      assert (string == NULL);
    }
  else
    {
      assert_release (length > 0);

      string = (char *) stx_alloc_struct (thread_p, length);
      if (string == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}

      if (stx_mark_struct_visited (thread_p, bufptr, string) == ER_FAILED
	  || stx_build_string (thread_p, bufptr, string) == NULL)
	{
	  return NULL;
	}
    }

  return string;
}

char *
stx_build (THREAD_ENTRY *thread_p, char *ptr, cubxasl::json_table::column &jtc)
{
  int temp_int;
  XASL_UNPACK_INFO *xasl_unpack_info = get_xasl_unpack_info_ptr (thread_p);

  ptr = or_unpack_int (ptr, &temp_int);
  jtc.m_function = (json_table_column_function) temp_int;

  stx_restore (thread_p, ptr, jtc.m_output_value_pointer);
  if (jtc.m_output_value_pointer == NULL && stx_get_xasl_errcode (thread_p) != NO_ERROR)
    {
      return NULL;
    }

  if (jtc.m_function == JSON_TABLE_ORDINALITY)
    {
      jtc.m_domain = &tp_Integer_domain;
      return ptr;
    }

  ptr = or_unpack_domain (ptr, &jtc.m_domain, NULL);
  stx_check_domain (thread_p, jtc.m_domain);
  /* CBRD-27583: the column's conversion, chosen once for every row */
  jtc.m_converter = tp_value_find_converter (jtc.m_function == JSON_TABLE_EXISTS ? DB_TYPE_SHORT : DB_TYPE_JSON,
		    jtc.m_domain, DOMAIN_CONVERT_ASSIGN);

  jtc.m_path = stx_restore_string (thread_p, ptr);
  jtc.m_column_name = stx_restore_string (thread_p, ptr);

  if (jtc.m_function == JSON_TABLE_EXISTS)
    {
      return ptr;
    }

  ptr = stx_unpack (thread_p, ptr, jtc.m_on_error);
  if (ptr == NULL)
    {
      return NULL;
    }
  ptr = stx_unpack (thread_p, ptr, jtc.m_on_empty);

  return ptr;
}

char *
stx_build (THREAD_ENTRY *thread_p, char *ptr, cubxasl::json_table::node &jtn)
{
  int temp_int = 0;

  jtn.m_iterator = nullptr;

  jtn.m_path = stx_restore_string (thread_p, ptr);

  ptr = or_unpack_int (ptr, &temp_int);
  jtn.m_output_columns_size = (size_t) temp_int;
  if (jtn.m_output_columns_size > 0)
    {
      jtn.m_output_columns =
	      (json_table_column *) stx_alloc_struct (thread_p, (int) (sizeof (json_table_column) * jtn.m_output_columns_size));
      if (jtn.m_output_columns == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      for (size_t i = 0; i < jtn.m_output_columns_size; ++i)
	{
	  jtn.m_output_columns[i].init ();
	  ptr = stx_build (thread_p, ptr, jtn.m_output_columns[i]);
	  if (ptr == NULL)
	    {
	      return NULL;
	    }
	}
    }

  ptr = or_unpack_int (ptr, &temp_int);
  jtn.m_nested_nodes_size = (size_t) temp_int;
  if (jtn.m_nested_nodes_size > 0)
    {
      jtn.m_nested_nodes =
	      (json_table_node *) stx_alloc_struct (thread_p, (int) (sizeof (json_table_node) * jtn.m_nested_nodes_size));
      if (jtn.m_nested_nodes == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      for (size_t i = 0; i < jtn.m_nested_nodes_size; ++i)
	{
	  jtn.m_nested_nodes[i].init ();
	  ptr = stx_build (thread_p, ptr, jtn.m_nested_nodes[i]);
	  if (ptr == NULL)
	    {
	      return NULL;
	    }
	}
    }

  ptr = or_unpack_int (ptr, &temp_int);
  jtn.m_id = (size_t) temp_int;

  ptr = or_unpack_int (ptr, &temp_int);
  jtn.m_is_iterable_node = (bool) temp_int;

  return ptr;
}

char *
stx_build (THREAD_ENTRY *thread_p, char *ptr, cubxasl::json_table::spec_node &json_table_spec)
{
  json_table_spec.init ();

  int node_count;
  ptr = or_unpack_int (ptr, &node_count);
  json_table_spec.m_node_count = (size_t) (node_count);

  stx_restore (thread_p, ptr, json_table_spec.m_json_reguvar);
  if (json_table_spec.m_json_reguvar == NULL && stx_get_xasl_errcode (thread_p) != NO_ERROR)
    {
      return NULL;
    }

  stx_alloc (thread_p, json_table_spec.m_root_node);
  if (json_table_spec.m_root_node == NULL)
    {
      stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
      return NULL;
    }

  json_table_spec.m_root_node->init ();
  ptr = stx_build (thread_p, ptr, *json_table_spec.m_root_node);

  return ptr;
}

char *
stx_build (THREAD_ENTRY *thread_p, char *ptr, db_value &val)
{
  return stx_build_db_value (thread_p, ptr, &val);
}

char *
stx_unpack (THREAD_ENTRY *thread_p, char *ptr, json_table_column_behavior &behavior)
{
  int temp;

  ptr = or_unpack_int (ptr, &temp);
  behavior.m_behavior = (json_table_column_behavior_type) temp;

  if (behavior.m_behavior == JSON_TABLE_DEFAULT_VALUE)
    {
      behavior.m_default_value = (DB_VALUE *) stx_alloc_struct (thread_p, sizeof (DB_VALUE));
      if (behavior.m_default_value == NULL)
	{
	  stx_set_xasl_errcode (thread_p, ER_OUT_OF_VIRTUAL_MEMORY);
	  return NULL;
	}
      ptr = stx_build (thread_p, ptr, *behavior.m_default_value);
    }

  return ptr;
}

bool
xasl_stream_compare (const cubxasl::json_table::column &first, const cubxasl::json_table::column &second)
{
  if (first.m_function != second.m_function)
    {
      return false;
    }

  return true;
}

bool
xasl_stream_compare (const cubxasl::json_table::node &first, const cubxasl::json_table::node &second)
{
  if (first.m_output_columns_size != second.m_output_columns_size)
    {
      return false;
    }

  if (first.m_nested_nodes_size != second.m_nested_nodes_size)
    {
      return false;
    }

  if (first.m_id != second.m_id)
    {
      return false;
    }

  if (first.m_is_iterable_node != second.m_is_iterable_node)
    {
      return false;
    }

  return true;
}

bool
xasl_stream_compare (const cubxasl::json_table::spec_node &first, const cubxasl::json_table::spec_node &second)
{
  if (first.m_node_count != second.m_node_count)
    {
      return false;
    }
  return true;
}

static char *
xasl_stream_unpack_class_oid_count (char *xasl_stream, int &n_oid_list)
{
  char *ptr;
  int value;
  OID creator_oid;

  ptr = or_unpack_int (xasl_stream, &value);	/* header size */
  ptr = or_unpack_int (ptr, &value);	/* dbval_cnt */
  ptr = or_unpack_oid (ptr, &creator_oid);
  return or_unpack_int (ptr, &n_oid_list);
}

/*
 * xasl_stream_get_stmt_flags () - the stmt_flags of an XASL stream header (xts_map_xasl_to_stream ())
 *   return: XASL_STMT_* flags
 *   xasl_stream(in): the XASL stream
 */
int
xasl_stream_get_stmt_flags (char *xasl_stream)
{
  char *ptr;
  int n_oid_list, stmt_flags;

  ptr = xasl_stream_unpack_class_oid_count (xasl_stream, n_oid_list);
  ptr += n_oid_list * (OR_OID_SIZE + OR_INT_SIZE + OR_INT_SIZE);
  (void) or_unpack_int (ptr, &stmt_flags);

  return stmt_flags;
}

/*
 * xasl_stream_get_stmt_info () - the classes an XASL stream header (xts_map_xasl_to_stream ()) says the statement
 *                                reads and writes, and its stmt_flags
 *   xasl_stream(in): the XASL stream
 *   stmt_info(out): the statement information
 */
void
xasl_stream_get_stmt_info (char *xasl_stream, xasl_stmt_info &stmt_info)
{
  char *ptr;
  int n_oid_list, n_write_oid_list, n_read_oid_list, lock, i;
  OID oid;

  stmt_info.class_oids.clear ();
  stmt_info.write_class_oids.clear ();

  ptr = xasl_stream_unpack_class_oid_count (xasl_stream, n_oid_list);
  for (i = 0; i < n_oid_list; i++)
    {
      ptr = or_unpack_oid (ptr, &oid);
      stmt_info.class_oids.push_back (oid);
    }
  for (i = 0; i < n_oid_list; i++)
    {
      ptr = or_unpack_int (ptr, &lock);
      if (lock == IX_LOCK)
	{
	  stmt_info.write_class_oids.push_back (stmt_info.class_oids[i]);
	}
    }
  ptr += n_oid_list * OR_INT_SIZE;	/* tcard_list */

  ptr = or_unpack_int (ptr, &stmt_info.stmt_flags);
  ptr = or_unpack_int (ptr, &n_write_oid_list);
  for (i = 0; i < n_write_oid_list; i++)
    {
      ptr = or_unpack_oid (ptr, &oid);
      stmt_info.write_class_oids.push_back (oid);
    }
  ptr = or_unpack_int (ptr, &n_read_oid_list);
  for (i = 0; i < n_read_oid_list; i++)
    {
      ptr = or_unpack_oid (ptr, &oid);
      stmt_info.class_oids.push_back (oid);
    }
}

/*
 * xasl_stmt_info_get_packed_size () - the size xasl_stmt_info_pack () writes
 *   return: the size
 *   stmt_info(in): the statement information
 */
int
xasl_stmt_info_get_packed_size (const xasl_stmt_info &stmt_info)
{
  return OR_INT_SIZE + OR_INT_SIZE + OR_OID_SIZE * (int) stmt_info.write_class_oids.size ();
}

/*
 * xasl_stmt_info_pack () - pack the stmt_flags and the classes the statement writes, sent from the server to the client
 *   return: the pointer after the packed data
 *   ptr(in): where to pack
 *   stmt_info(in): the statement information
 */
char *
xasl_stmt_info_pack (char *ptr, const xasl_stmt_info &stmt_info)
{
  ptr = or_pack_int (ptr, stmt_info.stmt_flags);
  ptr = or_pack_int (ptr, (int) stmt_info.write_class_oids.size ());
  for (const OID &oid : stmt_info.write_class_oids)
    {
      ptr = or_pack_oid (ptr, &oid);
    }

  return ptr;
}

/*
 * xasl_stmt_info_unpack () - unpack what xasl_stmt_info_pack () packed
 *   return: the pointer after the packed data
 *   ptr(in): where to unpack from
 *   stmt_info(out): the statement information
 */
char *
xasl_stmt_info_unpack (char *ptr, xasl_stmt_info &stmt_info)
{
  int n_write_class_oids, i;
  OID oid;

  stmt_info.class_oids.clear ();
  stmt_info.write_class_oids.clear ();

  ptr = or_unpack_int (ptr, &stmt_info.stmt_flags);
  ptr = or_unpack_int (ptr, &n_write_class_oids);
  for (i = 0; i < n_write_class_oids; i++)
    {
      ptr = or_unpack_oid (ptr, &oid);
      stmt_info.write_class_oids.push_back (oid);
    }

  return ptr;
}
