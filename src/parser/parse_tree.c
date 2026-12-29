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
 * parse_tree.c -
 */

#ident "$Id$"

#include "config.h"

#include <stddef.h>
#include <assert.h>
#include <setjmp.h>
#include <time.h>
#if !defined(WINDOWS)
#include <sys/time.h>
#endif

#include "porting.h"
#include "dbi.h"
#include "parser.h"
#include "json_builder.h"
#include "memory_alloc.h"
#include "hide_password.h"

#if defined(SERVER_MODE)
#include "connection_error.h"
#endif /* SERVER_MODE */

#include "dbtype.h"
#if defined (SERVER_MODE)
#include "client_session_context.hpp"
#endif
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"

#if defined (SUPPRESS_STRLEN_WARNING)
#define strlen(s1)  ((int) strlen(s1))
#endif /* defined (SUPPRESS_STRLEN_WARNING) */

/*
 * Byte size of the header fields in front of a block's string area, alignment padding included.
 * The field list mirrors struct parser_string_block below; the static_assert under the struct catches drift.
 */
#define STRING_BLOCK_OVERHEAD \
  DB_ALIGN (sizeof (PARSER_STRING_BLOCK *)	/* the next pointer */ \
	    + 3 * sizeof (int),	/* last_string_start, last_string_end, block_end */ \
	    sizeof (double))	/* padded up to where the double-aligned union starts */

/*
 * Byte size of a default block's string area.
 * Sized so the whole block struct is exactly 8KB.
 * This should be big enough for "largish" select statements to print.
 */
#define STRING_BLOCK_DEFAULT_SIZE (8192-STRING_BLOCK_OVERHEAD)

/*
 * How many of the newest blocks an allocation checks before taking a new one.
 * A full scan grows with the statement and rarely finds room: a block that refused one request
 * keeps refusing the similar ones that follow. The newest few still catch a smaller request
 * fitting a recent block's tail.
 */
#define STRING_BLOCK_SCAN_LIMIT 8

/*
 * Bytes an oversized block reserves past its one large string.
 * It lets later appends extend that string in place instead of relocating it.
 */
#define LARGE_STRING_APPEND_RESERVE 1001

/*
 * Nodes in a parser's first node block, and the most nodes any block holds.
 * Each new block holds twice the nodes of the one before, so a statement of a few nodes keeps one small block.
 */
#define NODE_BLOCK_FIRST_COUNT 16
#define NODE_BLOCK_MAX_COUNT 256

typedef struct parser_node_block PARSER_NODE_BLOCK;
struct parser_node_block
{
  PARSER_NODE_BLOCK *next;
  int node_count;		/* nodes the block holds */
  int used_count;		/* nodes handed out so far, from the front */
  PT_NODE nodes[1];		/* node_count nodes */
};

/* a parser's node memory */
struct parser_node_pool
{
  PARSER_NODE_BLOCK *blocks;	/* newest first; only the newest can have unused nodes */
  PT_NODE *free_nodes;		/* nodes the parser freed, handed out again before any unused node */
};

struct parser_string_block
{
  PARSER_STRING_BLOCK *next;
  int last_string_start;
  int last_string_end;
  int block_end;
  union aligned
  {
    double dummy;
    char chars[STRING_BLOCK_DEFAULT_SIZE];
  } u;
};

/* the exact 8KB holds only while STRING_BLOCK_OVERHEAD's field list matches the struct */
static_assert (sizeof (PARSER_STRING_BLOCK) == 8192, "a default string block must be exactly 8KB");

/* the last string placed in the block */
#define PT_STRBLK_LAST_STRING(b) (&(b)->u.chars[(b)->last_string_start])

/* bytes still available after the block's last string, for extending it in place */
#define PT_STRBLK_AVAILABLE_SIZE(b) ((b)->block_end - (b)->last_string_end)

/* Global reserved name table including info for each reserved name */
PT_RESERVED_NAME pt_Reserved_name_table[] = {

  /* record info attributes */
  {"t_pageid", RESERVED_T_PAGEID, DB_TYPE_INTEGER}
  ,
  {"t_slotid", RESERVED_T_SLOTID, DB_TYPE_INTEGER}
  ,
  {"t_volumeid", RESERVED_T_VOLUMEID, DB_TYPE_INTEGER}
  ,
  {"t_offset", RESERVED_T_OFFSET, DB_TYPE_INTEGER}
  ,
  {"t_length", RESERVED_T_LENGTH, DB_TYPE_INTEGER}
  ,
  {"t_rectype", RESERVED_T_REC_TYPE, DB_TYPE_INTEGER}
  ,
  {"t_reprid", RESERVED_T_REPRID, DB_TYPE_INTEGER}
  ,
  {"t_chn", RESERVED_T_CHN, DB_TYPE_INTEGER}
  ,
  {"t_insid", RESERVED_T_MVCC_INSID, DB_TYPE_BIGINT}
  ,
  {"t_delid", RESERVED_T_MVCC_DELID, DB_TYPE_BIGINT}
  ,
  {"t_flags", RESERVED_T_MVCC_FLAGS, DB_TYPE_INTEGER}
  ,
  {"t_prev_version", RESERVED_T_MVCC_PREV_VERSION_LSA, DB_TYPE_INTEGER}

  /* page header info attributes */
  ,
  {"p_class_oid", RESERVED_P_CLASS_OID, DB_TYPE_OBJECT}
  ,
  {"p_cur_volumeid", RESERVED_P_CUR_VOLUMEID, DB_TYPE_INTEGER}
  ,
  {"p_cur_pageid", RESERVED_P_CUR_PAGEID, DB_TYPE_INTEGER}
  ,
  {"p_prev_pageid", RESERVED_P_PREV_PAGEID, DB_TYPE_INTEGER}
  ,
  {"p_next_pageid", RESERVED_P_NEXT_PAGEID, DB_TYPE_INTEGER}
  ,
  {"p_num_slots", RESERVED_P_NUM_SLOTS, DB_TYPE_INTEGER}
  ,
  {"p_num_records", RESERVED_P_NUM_RECORDS, DB_TYPE_INTEGER}
  ,
  {"p_anchor_type", RESERVED_P_ANCHOR_TYPE, DB_TYPE_INTEGER}
  ,
  {"p_alignment", RESERVED_P_ALIGNMENT, DB_TYPE_INTEGER}
  ,
  {"p_total_free", RESERVED_P_TOTAL_FREE, DB_TYPE_INTEGER}
  ,
  {"p_cont_free", RESERVED_P_CONT_FREE, DB_TYPE_INTEGER}
  ,
  {"p_offset_to_free_area", RESERVED_P_OFFSET_TO_FREE_AREA, DB_TYPE_INTEGER}
  ,
  {"p_is_saving", RESERVED_P_IS_SAVING, DB_TYPE_INTEGER}

  /* key info attributes */
  ,
  {"key_volumeid", RESERVED_KEY_VOLUMEID, DB_TYPE_INTEGER}
  ,
  {"key_pageid", RESERVED_KEY_PAGEID, DB_TYPE_INTEGER}
  ,
  {"key_slotid", RESERVED_KEY_SLOTID, DB_TYPE_INTEGER}
  ,
  {"key_key", RESERVED_KEY_KEY, DB_TYPE_NULL}	/* Types should be determined at compilation */
  ,
  {"key_oid_count", RESERVED_KEY_OID_COUNT, DB_TYPE_INTEGER}
  ,
  {"key_first_oid", RESERVED_KEY_FIRST_OID, DB_TYPE_OBJECT}
  ,
  {"key_overflow_key", RESERVED_KEY_OVERFLOW_KEY, DB_TYPE_STRING}
  ,
  {"key_overflow_oids", RESERVED_KEY_OVERFLOW_OIDS, DB_TYPE_STRING}

  /* B-tree node info */
  ,
  {"bt_node_volumeid", RESERVED_BT_NODE_VOLUMEID, DB_TYPE_INTEGER}
  ,
  {"bt_node_pageid", RESERVED_BT_NODE_PAGEID, DB_TYPE_INTEGER}
  ,
  {"bt_node_type", RESERVED_BT_NODE_TYPE, DB_TYPE_STRING}
  ,
  {"bt_node_key_count", RESERVED_BT_NODE_KEY_COUNT, DB_TYPE_INTEGER}
  ,
  {"bt_node_first_key", RESERVED_BT_NODE_FIRST_KEY, DB_TYPE_NULL}
  ,
  {"bt_node_last_key", RESERVED_BT_NODE_LAST_KEY, DB_TYPE_NULL}
};

#if defined(SERVER_MODE)
static pthread_mutex_t parser_id_lock = PTHREAD_MUTEX_INITIALIZER;
#endif /* SERVER_MODE */

static int parser_id = 1;

static PARSER_NODE_BLOCK *parser_create_node_block (const PARSER_CONTEXT * parser);
static void pt_free_node_pool (PARSER_CONTEXT * parser);
static void pt_free_node (const PARSER_CONTEXT * parser, PT_NODE * node, bool free_spec);
static PARSER_STRING_BLOCK *parser_create_string_block (PARSER_CONTEXT * parser, const int length);
static void pt_free_one_string_block (PARSER_CONTEXT * parser, PARSER_STRING_BLOCK * block);
static PARSER_STRING_BLOCK *pt_find_block_by_last_string (const PARSER_CONTEXT * parser, const char *old_string);
static PARSER_STRING_BLOCK *pt_find_available_string_block (const PARSER_CONTEXT * parser, const int length,
							    const int align);
static char *pt_append_string_for (PARSER_CONTEXT * parser, const char *old_string, const char *new_tail,
				   const int wrap_with_single_quote);
static PARSER_VARCHAR *pt_append_bytes_for (PARSER_CONTEXT * parser, PARSER_VARCHAR * old_string, const char *new_tail,
					    const int new_tail_length);
static void pt_free_string_blocks (PARSER_CONTEXT * parser);

/* a block's bytes in the session memory of the context the parser was made in */
static void
pt_count_block_bytes (const PARSER_CONTEXT * parser, size_t bytes, bool add)
{
  if (parser->block_bytes != NULL)
    {
      assert (add || *parser->block_bytes >= bytes);
      *parser->block_bytes = add ? *parser->block_bytes + bytes : *parser->block_bytes - bytes;
    }
}

static size_t
pt_node_block_bytes (const PARSER_NODE_BLOCK * block)
{
  return offsetof (PARSER_NODE_BLOCK, nodes) + block->node_count * sizeof (PT_NODE);
}

static size_t
pt_string_block_bytes (const PARSER_STRING_BLOCK * block)
{
  /* a large block is the only one whose string area is not the default */
  return block->block_end == STRING_BLOCK_DEFAULT_SIZE - 1 ? sizeof (PARSER_STRING_BLOCK)
    : STRING_BLOCK_OVERHEAD + block->block_end + 1;
}

/*
 * parser_create_node_block () - creates a new block of nodes and links it on the parser's own list
 *   return: the new block, none of whose nodes is handed out yet
 *   parser(in):
 */
static PARSER_NODE_BLOCK *
parser_create_node_block (const PARSER_CONTEXT * parser)
{
  PARSER_NODE_POOL *pool = parser->node_pool;
  PARSER_NODE_BLOCK *block;
  int node_count;
  size_t alloc_size;

  if (pool->blocks == NULL)
    {
      node_count = NODE_BLOCK_FIRST_COUNT;
    }
  else if (pool->blocks->node_count * 2 < NODE_BLOCK_MAX_COUNT)
    {
      node_count = pool->blocks->node_count * 2;
    }
  else
    {
      node_count = NODE_BLOCK_MAX_COUNT;
    }
  alloc_size = offsetof (PARSER_NODE_BLOCK, nodes) + node_count * sizeof (PT_NODE);

  block = (PARSER_NODE_BLOCK *) malloc (alloc_size);
  if (!block)
    {
      if (parser->jmp_env_active)
	{
	  /* long jump back to routine that set up the jump env for clean up and run down. */
	  longjmp (((PARSER_CONTEXT *) parser)->jmp_env, 1);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, alloc_size);
	  return NULL;
	}
    }

  /* nodes are handed out from the front as they are asked for, so no node is written before it is used */
  block->node_count = node_count;
  block->used_count = 0;
  pt_count_block_bytes (parser, alloc_size, true);
  block->next = pool->blocks;
  pool->blocks = block;

  return block;
}

/*
 * parser_create_node () - creates a new node for a given parser.
 * It takes a node the parser freed first. Otherwise it takes the next unused node of the newest block,
 * adding a block when that one is used up.
 *   return:
 *   parser(in):
 */
PT_NODE *
parser_create_node (const PARSER_CONTEXT * parser)
{
  PARSER_NODE_POOL *pool = parser->node_pool;
  PARSER_NODE_BLOCK *block;
  PT_NODE *node;

  if (pool->free_nodes != NULL)
    {
      node = pool->free_nodes;
      pool->free_nodes = node->next;
    }
  else
    {
      block = pool->blocks;
      if (block == NULL || block->used_count == block->node_count)
	{
	  block = parser_create_node_block (parser);
	  if (block == NULL)
	    {
	      return NULL;
	    }
	}
      node = &block->nodes[block->used_count++];
    }

  node->parser_id = parser->id;	/* consistency check */

  return node;
}


/*
 * pt_free_node_pool () - frees all node blocks of this parser and its node pool
 *   return: none
 *   parser(in):
 */
static void
pt_free_node_pool (PARSER_CONTEXT * parser)
{
  PARSER_NODE_BLOCK *block;

  block = parser->node_pool->blocks;
  while (block != NULL)
    {
      PARSER_NODE_BLOCK *next = block->next;
      pt_count_block_bytes (parser, pt_node_block_bytes (block), false);
      free_and_init (block);
      block = next;
    }
  free_and_init (parser->node_pool);
}

/*
 * parser_create_string_block () - creates a new block of strings, links the block
 * on the parser's own list, and returns the block
 *   return:
 *   parser(in):
 *   length(in):
 */
static PARSER_STRING_BLOCK *
parser_create_string_block (PARSER_CONTEXT * parser, const int length)
{
  PARSER_STRING_BLOCK *block;
  size_t alloc_size;
  int block_end;

  if (length < (int) STRING_BLOCK_DEFAULT_SIZE)
    {
      alloc_size = sizeof (PARSER_STRING_BLOCK);
      block_end = STRING_BLOCK_DEFAULT_SIZE - 1;
    }
  else
    {
      /* This is an unusually large string.
       * Allocate a special block for it, with space for one string, plus some space for appending to. */
      /* the header alone plus the string area this block wants */
      alloc_size = STRING_BLOCK_OVERHEAD + (length + LARGE_STRING_APPEND_RESERVE);
      block_end = CAST_BUFLEN (length + LARGE_STRING_APPEND_RESERVE - 1);
    }

  block = (PARSER_STRING_BLOCK *) malloc (alloc_size);
  if (!block)
    {
      if (parser->jmp_env_active)
	{
	  /* long jump back to routine that set up the jump env for clean up and run down. */
	  longjmp (parser->jmp_env, 1);
	}
      else
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, alloc_size);
	  return NULL;
	}
    }

  block->block_end = block_end;
  pt_count_block_bytes (parser, alloc_size, true);
  block->last_string_start = -1;
  block->last_string_end = -1;
  block->u.chars[0] = 0;

  /* link on the parser's own list, newest first.
   * The newest block is the one with room, so the allocation scan usually stops at the first node. */
  block->next = parser->string_blocks;
  parser->string_blocks = block;

  return block;
}


/*
 * parser_allocate_string_buffer () - creates memory for a given parser
 *   return: allocated memory pointer
 *   parser(in):
 *   length(in):
 *   align(in):
 *
 * Note :
 * First it tries to find length + 1 bytes in the parser's free strings list.
 * If there is no room, it adds a new block of strings to the free
 * strings list, at least large enough to hold new length plus
 * 1 (for a null character). Thus, one can call it by
 * 	copy_of_foo = pt_create_string(parser, strlen(foo));
 */
void *
parser_allocate_string_buffer (PARSER_CONTEXT * parser, const int length, const int align)
{
  PARSER_STRING_BLOCK *block;

  block = pt_find_available_string_block (parser, length, align);
  if (block == NULL)
    {
      block = parser_create_string_block (parser, length);
      if (block == NULL)
	{
	  return NULL;
	}
    }

  /* set start to the aligned length */
  block->last_string_start = CAST_BUFLEN (DB_ALIGN (block->last_string_end + 1, align));
  block->last_string_end = CAST_BUFLEN (block->last_string_start + length);
  *PT_STRBLK_LAST_STRING (block) = 0;

  return PT_STRBLK_LAST_STRING (block);
}


/*
 * pt_free_one_string_block() - finds a string block, removes it from
 * 			    the parser's own list and frees the memory
 *   return:
 *   parser(in):
 *   block(in):
 */
static void
pt_free_one_string_block (PARSER_CONTEXT * parser, PARSER_STRING_BLOCK * block)
{
  PARSER_STRING_BLOCK **prev;
  PARSER_STRING_BLOCK *curr;

  /* unlink from the parser's own list */
  prev = &parser->string_blocks;
  curr = *prev;
  while (curr != NULL && curr != block)
    {
      prev = &curr->next;
      curr = *prev;
    }

  if (curr)
    {
      *prev = curr->next;
      pt_count_block_bytes (parser, pt_string_block_bytes (curr), false);
      free_and_init (curr);
    }
}

/*
 * pt_find_block_by_last_string () - finds the block on the parser's own list
 * 			    whose last string is old_string
 *   return:
 *   parser(in):
 *   old_string(in):
 */
static PARSER_STRING_BLOCK *
pt_find_block_by_last_string (const PARSER_CONTEXT * parser, const char *old_string)
{
  PARSER_STRING_BLOCK *block;

  /* the parser's own list; the block being appended to is almost always the
   * newest, so this usually stops at the first node */
  block = parser->string_blocks;
  while (block != NULL && PT_STRBLK_LAST_STRING (block) != old_string)
    {
      block = block->next;
    }

  return block;
}

/*
 * pt_find_available_string_block () - scans the newest few blocks of the parser's own
 * list for one whose aligned placement of a new string stays within the block
 *   return: a block with enough available bytes, or NULL if none of the scanned blocks fits
 *   parser(in):
 *   length(in): length of the string to place
 *   align(in): alignment the placement will round up to
 */
static PARSER_STRING_BLOCK *
pt_find_available_string_block (const PARSER_CONTEXT * parser, const int length, const int align)
{
  PARSER_STRING_BLOCK *candidate;
  int scanned;

  /* the list holds only this parser's blocks, newest first */
  for (candidate = parser->string_blocks, scanned = 0;
       candidate != NULL && scanned < STRING_BLOCK_SCAN_LIMIT; candidate = candidate->next, scanned++)
    {
      if (DB_ALIGN (candidate->last_string_end + 1, align) + length <= candidate->block_end)
	{
	  return candidate;
	}
    }

  return NULL;
}

/*
 * pt_append_string_for () - appends a tail to a string for a given parser
 *   return:
 *   parser(in):
 *   old_string(in/out):
 *   new_tail(in):
 *   wrap_with_single_quote(in):
 *
 * Note :
 * The space allocated is at least their combined lengths plus one
 * (for a null character). The two strings are logically concatenated
 * and copied into the result string. The physical operation is typically
 * more efficient, and conservative of memory.
 * The given old_string is OVERWRITTEN.
 */
static char *
pt_append_string_for (PARSER_CONTEXT * parser, const char *old_string, const char *new_tail,
		      const int wrap_with_single_quote)
{
  PARSER_STRING_BLOCK *string;
  char *s;
  int new_tail_length;

  /* here, you know you have two non-NULL pointers */
  string = pt_find_block_by_last_string (parser, old_string);
  new_tail_length = strlen (new_tail);
  if (wrap_with_single_quote)
    {
      new_tail_length += 2;	/* for opening/closing "'" */
    }

  /* if we did not find old_string at the end of a string buffer, or if there is not room to concatenate the tail, copy
   * both to new string */
  if ((string == NULL) || (PT_STRBLK_AVAILABLE_SIZE (string) < new_tail_length))
    {
      s = (char *) parser_allocate_string_buffer (parser, strlen (old_string) + new_tail_length, sizeof (char));
      if (s == NULL)
	{
	  return NULL;
	}
      strcpy (s, old_string);
      if (wrap_with_single_quote)
	{
	  strcat (s, "'");
	}
      strcat (s, new_tail);
      if (wrap_with_single_quote)
	{
	  strcat (s, "'");
	}

      /* We might be appending to ever-growing buffers. Detect if there was a string found, but it was out of space,
       * and it was the ONLY string in the buffer. If this happened, free it. */
      if (string != NULL
	  /* && (already know there was not room, see above) */
	  && string->last_string_start == 0)
	{
	  /* old_string is the only contents of string, free it. */
	  pt_free_one_string_block (parser, string);
	}
    }
  else
    {
      /* found old_string at end of buffer with enough room concatenate new_tail in place when repeatedly adding to a
       * buffer, eg. print buffer, this will grow the allocation efficiently to the needed size. */
      s = &string->u.chars[string->last_string_end];
      if (wrap_with_single_quote)
	{
	  strcpy (s, "'");
	  strcpy (s + 1, new_tail);
	  strcpy (s + new_tail_length - 1, "'");
	}
      else
	{
	  strcpy (s, new_tail);
	}
      string->last_string_end += new_tail_length;
      s = PT_STRBLK_LAST_STRING (string);
    }

  return s;
}

/*
 * pt_append_bytes_for () - appends a tail to a old_string for a given parser
 *   return:
 *   parser(in):
 *   old_string(in/out):
 *   new_tail(in):
 *   new_tail_length(in):
 *
 * Note :
 * The space allocated is at least their combined lengths plus one
 * (for a null character) plus the size of a long. The two strings are
 * logically concatenated and copied into the result string. The physical
 * operation is typically more efficient, and conservative of memory.
 * The given VARCHAR old_string is OVERWRITTEN.
 *
 * All VARCHAR strings for a parser will be freed by either parser_free_parser
 * or parser_free_strings.
 */
static PARSER_VARCHAR *
pt_append_bytes_for (PARSER_CONTEXT * parser, PARSER_VARCHAR * old_string, const char *new_tail,
		     const int new_tail_length)
{
  PARSER_STRING_BLOCK *string;
  char *s;

  if (0 < parser->max_print_len && parser->max_print_len < old_string->length)
    {
      return old_string;
    }

  if (new_tail_length < 0 || old_string->length > DB_MAX_STRING_LENGTH - new_tail_length)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_QPROC_STRING_SIZE_TOO_BIG, 2, DB_MAX_STRING_LENGTH,
	      DB_MAX_STRING_LENGTH);
      return NULL;
    }

  /* here, you know you have two non-NULL pointers */
  string = pt_find_block_by_last_string (parser, (char *) old_string);

  /* if we did not find old_string at the end of a string buffer, or if there is not room to concatenate the tail, copy
   * both to new string */
  if ((string == NULL) || (PT_STRBLK_AVAILABLE_SIZE (string) < new_tail_length))
    {
      s = (char *) parser_allocate_string_buffer (parser,
						  offsetof (PARSER_VARCHAR,
							    bytes) + old_string->length + new_tail_length,
						  sizeof (long));
      if (s == NULL)
	{
	  return NULL;
	}

      memcpy (s, old_string, old_string->length + offsetof (PARSER_VARCHAR, bytes));
      old_string = (PARSER_VARCHAR *) s;
      memcpy (&old_string->bytes[old_string->length], new_tail, new_tail_length);
      old_string->length += (int) new_tail_length;
      old_string->bytes[old_string->length] = 0;	/* nul terminate */

      /* We might be appending to ever-growing buffers. Detect if there was a string found, but it was out of space,
       * and it was the ONLY string in the buffer. If this happened, free it. */
      if (string != NULL
	  /* && (already know there was not room, see above) */
	  && string->last_string_start == 0)
	{
	  /* old_string is the only contents of string, free it. */
	  pt_free_one_string_block (parser, string);
	}
    }
  else
    {
      /* found old_string at end of buffer with enough room concatenate new_tail in place when repeatedly adding to a
       * buffer, eg. print buffer, this will grow the allocation efficiently to the needed size. */

      memcpy (&old_string->bytes[old_string->length], new_tail, new_tail_length);
      old_string->length += (int) new_tail_length;
      old_string->bytes[old_string->length] = 0;	/* nul terminate */

      string->last_string_end += (int) new_tail_length;
      s = PT_STRBLK_LAST_STRING (string);
    }

  return old_string;
}


void
parser_free_node_resources (PT_NODE * node)
{
  /* before we free this node, see if we need to clear a db_value */
  if (node->node_type == PT_VALUE && node->info.value.db_value_is_in_workspace)
    {
      db_value_clear (&node->info.value.db_value);
    }
  if (node->node_type == PT_INSERT_VALUE && node->info.insert_value.is_evaluated)
    {
      db_value_clear (&node->info.insert_value.value);
    }
  if (node->node_type == PT_JSON_TABLE_COLUMN)
    {
      PT_JSON_TABLE_COLUMN_INFO *col = &node->info.json_table_column_info;
      db_value_clear (col->on_empty.m_default_value);
      col->on_empty.m_default_value = NULL;
      db_value_clear (col->on_error.m_default_value);
      col->on_error.m_default_value = NULL;
      // db_values on_empty.m_default_value & on_error.m_default_value are allocated using area_alloc
    }
  if (node->xasl_id != NULL)
    {
      /* covers cached-subquery nodes anywhere in the tree,
       * unreached by statements[]-only walkers like db_close_session_local (). */
      free_and_init (node->xasl_id);
    }
}

/*
 * parser_free_node () - Return this node to this parser's node memory pool
 *   return:
 *   parser(in):
 *   node(in):
 *
 * Note :
 * This only makes this memory eligible for re-use
 * by the current parser. To return memory to virtual memory pool,
 * pt_free_nodes or parser_free_parser should be called.
 * A PT_SPEC is kept (see parser_free_node_or_spec ()).
 */
void
parser_free_node (const PARSER_CONTEXT * parser, PT_NODE * node)
{
  pt_free_node (parser, node, false);
}

/*
 * parser_free_node_or_spec () - parser_free_node () that returns a PT_SPEC to the pool too
 *   return:
 *   parser(in):
 *   node(in): a node no name refers to by the id of a spec any more
 *
 * Note :
 * parser_free_node () keeps a PT_SPEC: a spec takes its own address as its id, and a name that still holds the id of
 * a freed spec would find another spec that took the same memory. Free a PT_SPEC here only when no name outside what
 * is freed holds its id, as in a copy of a statement made for one execution (CBRD-27976).
 */
void
parser_free_node_or_spec (const PARSER_CONTEXT * parser, PT_NODE * node)
{
  pt_free_node (parser, node, true);
}

/*
 * pt_free_node () - Return this node to this parser's node memory pool
 *   return:
 *   parser(in):
 *   node(in):
 *   free_spec(in): a PT_SPEC is returned too; otherwise it is kept
 */
static void
pt_free_node (const PARSER_CONTEXT * parser, PT_NODE * node, bool free_spec)
{
  PARSER_NODE_POOL *pool = parser->node_pool;

  if (node == NULL)
    {
      assert_release (false);
      return;
    }

  assert_release (node->node_type != PT_LAST_NODE_NUMBER);

  if (node->node_type == PT_SPEC && !free_spec)
    {
      /* prevent same spec_id on a parser tree */
      return;
    }

  if (node->parser_id != parser->id)
    {
      /* this is an programming error ! The node is not from this parser. */
      return;
    }

  parser_free_node_resources (node);
  /*
   * Always set the node type to maximum.  This may
   * keep us from doing bad things to the free list if we try to free
   * this structure more than once.  We shouldn't be doing that (i.e.,
   * we should always be building trees, not graphs) but sometimes it
   * does by accident, and if we don't watch for it we wind up with
   * fatal errors.  A common symptom is stack exhaustion during parser_free_tree
   * as we try to recursively walk a cyclic free list.
   */
  node->node_type = PT_LAST_NODE_NUMBER;

  node->next = pool->free_nodes;
  pool->free_nodes = node;
}


/*
 * parser_alloc () - allocate memory for a given parser
 *   return:
 *   parser(in):
 *   length(in):
 *
 * Note :
 * The space allocated is at least length plus 8.
 * The space allocated is double word aligned ( a multiple of 8 ).
 * Thus, one can call it by
 * 	foo_buffer = parser_alloc (parser, strlen(foo));
 * ALL BUFFERS for a parser will be FREED by either parser_free_parser
 * or parser_free_strings.
 */
void *
parser_alloc (const PARSER_CONTEXT * parser, const int length)
{

  void *pointer;

  /* the public API stays const for its callers; the block list this fills is the parser's own */
  pointer = parser_allocate_string_buffer ((PARSER_CONTEXT *) parser, length + sizeof (long), sizeof (double));
  if (pointer)
    memset (pointer, 0, length);

  return pointer;
}

/*
 * pt_append_string () - appends a tail to a string for a given parser
 *   return:
 *   parser(in):
 *   old_string(in/out):
 *   new_tail(in):
 *
 * Note :
 * The space allocated is at least their combined lengths plus one
 * (for a null character). The two strings are logically concatenated
 * and copied into the result string. The physical operation is typically
 * more efficient, and conservative of memory
 *
 * Note :
 * pt_append_string won't modify old_string but it will return it to caller if new_tail is NULL.
 */
char *
pt_append_string (const PARSER_CONTEXT * parser, const char *old_string, const char *new_tail)
{
  char *s;

  if (new_tail == NULL)
    {
      s = CONST_CAST (char *, old_string);	// it is up to caller
    }
  else if (old_string == NULL)
    {
      /* the public API stays const for its callers; the block list this fills is the parser's own */
      s = (char *) parser_allocate_string_buffer ((PARSER_CONTEXT *) parser, strlen (new_tail), sizeof (char));
      if (s == NULL)
	{
	  return NULL;
	}
      strcpy (s, new_tail);
    }
  else
    {
      s = pt_append_string_for ((PARSER_CONTEXT *) parser, old_string, new_tail, false);
    }

  return s;
}

/*
 * pt_append_bytes () - appends a byte tail to a string for a given parser
 *   return:
 *   parser(in):
 *   old_string(in/out):
 *   new_tail(in):
 *   new_tail_length(in):
 */
PARSER_VARCHAR *
pt_append_bytes (const PARSER_CONTEXT * parser, PARSER_VARCHAR * old_string, const char *new_tail,
		 const int new_tail_length)
{
  PARSER_VARCHAR *s;

  if (old_string == NULL)
    {
      /* the public API stays const for its callers; the block list this fills is the parser's own */
      old_string =
	(PARSER_VARCHAR *) parser_allocate_string_buffer ((PARSER_CONTEXT *) parser, offsetof (PARSER_VARCHAR, bytes),
							  sizeof (long));
      if (old_string == NULL)
	{
	  return NULL;
	}
      old_string->length = 0;
      old_string->bytes[0] = 0;
    }

  if (new_tail == NULL)
    {
      s = old_string;
    }
  else
    {
      s = pt_append_bytes_for ((PARSER_CONTEXT *) parser, old_string, new_tail, new_tail_length);
    }

  return s;
}

/*
 * pt_append_varchar () -
 *   return:
 *   parser(in):
 *   old_string(in/out):
 *   new_tail(in):
 */
PARSER_VARCHAR *
pt_append_varchar (const PARSER_CONTEXT * parser, PARSER_VARCHAR * old_string, const PARSER_VARCHAR * new_tail)
{
  if (new_tail == NULL)
    {
      return old_string;
    }

  return pt_append_bytes (parser, old_string, (char *) new_tail->bytes, new_tail->length);
}


/*
 * pt_append_nulstring () - Append a nul terminated string to
 *                         a PARSER_VARCHAR binary string
 *   return:
 *   parser(in):
 *   bstring(in):
 *   nulstring(in):
 */
PARSER_VARCHAR *
pt_append_nulstring (const PARSER_CONTEXT * parser, PARSER_VARCHAR * bstring, const char *nulstring)
{
  if (nulstring == NULL)
    {
      return bstring;
    }

  return pt_append_bytes (parser, bstring, nulstring, strlen (nulstring));
}


/*
 * pt_get_varchar_bytes () - return a PARSER_VARCHAR byte pointer
 *   return:
 *   string(in):
 */
const unsigned char *
pt_get_varchar_bytes (const PARSER_VARCHAR * string)
{
  if (string != NULL)
    {
      return string->bytes;
    }

  return NULL;
}


/*
 * pt_get_varchar_length () - return a PARSER_VARCHAR length
 *   return:
 *   string(in):
 */
int
pt_get_varchar_length (const PARSER_VARCHAR * string)
{
  if (string != NULL)
    {
      return string->length;
    }

  return 0;
}


/*
 * pt_free_string_blocks () - Return parser's string memory pool to virtual memory
 *   return: none
 *   parser(in):
 */
static void
pt_free_string_blocks (PARSER_CONTEXT * parser)
{
  PARSER_STRING_BLOCK *block;

  /* the whole list is this parser's; free it outright */
  block = parser->string_blocks;
  while (block != NULL)
    {
      PARSER_STRING_BLOCK *next = block->next;
      pt_count_block_bytes (parser, pt_string_block_bytes (block), false);
      free_and_init (block);
      block = next;
    }
  parser->string_blocks = NULL;
}


/*
 * parser_create_parser () - creates a parser context
 *      The pointer can be passed to top level
 *      parse functions and then freed by parser_free_parser.
 *   return:
 */
PARSER_CONTEXT *
parser_create_parser (void)
{
  PARSER_CONTEXT *parser;
  struct timeval t;
#if defined(SERVER_MODE)
  int rv;
#endif /* SERVER_MODE */
  struct drand48_data rand_buf;

  parser = (PARSER_CONTEXT *) calloc (1, sizeof (PARSER_CONTEXT));
  if (parser == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PARSER_CONTEXT));
      return NULL;
    }

  INIT_HIDE_PASSWORD_INFO (&parser->hide_pwd_info);
#if defined (SERVER_MODE)
  parser->block_bytes = csc_bracket_is_active ()? &csc_current ()->parser_block_bytes : NULL;
#endif

  /* the in-process client creates PARSER_CONTEXTs in the
   * SERVER_MODE binary too, and pt_init_f/pt_apply_f stay NULL without this
   * one-time table setup.  The assignment is an idempotent
   * constant-table fill */
  parser_init_func_vectors ();

#if !defined (SERVER_MODE) && !defined (NDEBUG)
  {
    /* a debug build checks once that no operator or function is classified inconsistently */
    static bool eval_prop_checked = false;

    if (!eval_prop_checked)
      {
	eval_prop_checked = true;
	assert (pt_eval_prop_self_check_ops () == 0);
	assert (pt_eval_prop_self_check_funcs () == 0);
      }
  }
#endif /* !SERVER_MODE && !NDEBUG */

#if defined(SERVER_MODE)
  rv = pthread_mutex_lock (&parser_id_lock);
#endif /* SERVER_MODE */

  parser->id = parser_id++;

#if defined(SERVER_MODE)
  pthread_mutex_unlock (&parser_id_lock);
#endif /* SERVER_MODE */

  parser->node_pool = (PARSER_NODE_POOL *) calloc (1, sizeof (PARSER_NODE_POOL));
  if (parser->node_pool == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, sizeof (PARSER_NODE_POOL));
      free_and_init (parser);
      return NULL;
    }

  parser->execution_values.row_count = -1;

  /* Generate random values for rand() and drand() */
  gettimeofday (&t, NULL);
  srand48_r (t.tv_usec, &rand_buf);
  lrand48_r (&rand_buf, &parser->lrand);
  drand48_r (&rand_buf, &parser->drand);
  parser->rand_execution = parser->rand_executions = PT_RAND_OUTSIDE_EXECUTION;
  parser->uuidv7_last_ms = 0;
  parser->uuidv7_seq = 0;
  db_make_null (&parser->sys_datetime);
  db_make_null (&parser->sys_epochtime);

  /* initialization */
  parser->query_id = NULL_QUERY_ID;
  parser->flag.is_in_and_list = 0;
  parser->flag.is_holdable = 0;
  parser->flag.is_xasl_pinned_reference = 0;
  parser->flag.recompile_xasl_pinned = 0;
  parser->auto_param_count = 0;
  parser->flag.return_generated_keys = 0;
  parser->flag.is_system_generated_stmt = 0;
  parser->flag.has_internal_error = 0;
  parser->max_print_len = 0;
  parser->flag.is_auto_commit = 0;
  parser->flag.is_parsing_static_sql = 0;
  parser->flag.is_unloading_plcsql_def = 0;
  parser->flag.is_parsing_trigger = 0;

  parser->external_into_label = NULL;
  parser->external_into_label_cnt = 0;

  return parser;
}


/*
 * parser_free_parser() - clean up all parse structures after they are through
 *      being used. Values which need to be persistent, should have been
 *      copied by now
 *   return:
 *   parser(in):
 */
void
parser_free_parser (PARSER_CONTEXT * parser)
{
  DB_VALUE *hv;
  int i;

  assert (parser != NULL);

  QUIT_HIDE_PASSWORD_INFO (&parser->hide_pwd_info);

  /* free remote dblink cols */
  pt_free_dblink_remote_cols (parser);

  /* give back the DB_VALUEs held by the rehydrated CDTs; the registry itself is parser memory */
  pt_cdt_registry_free (parser);

  /* free the queries pt_to_false_subquery () folded and kept for printing, and the values of their nodes */
  if (parser->false_queries != NULL)
    {
      parser_free_tree (parser, parser->false_queries);
      parser->false_queries = NULL;
    }

  /* free string blocks */
  pt_free_string_blocks (parser);
  /* free node blocks */
  pt_free_node_pool (parser);

  if (parser->error_buffer)
    {
      free ((char *) parser->error_buffer);
    }

  if (parser->host_variables)
    {
      for (i = 0, hv = parser->host_variables; i < parser->host_var_count + parser->auto_param_count; i++, hv++)
	{
	  db_value_clear (hv);
	}
      free_and_init (parser->host_variables);
    }

  if (parser->host_var_expected_domains)
    {
      free_and_init (parser->host_var_expected_domains);
    }
  if (parser->host_var_compiled_domains)
    {
      free_and_init (parser->host_var_compiled_domains);
    }
  if (parser->host_var_format_classes)
    {
      free_and_init (parser->host_var_format_classes);
    }
  if (parser->host_var_elt_indexes)
    {
      free_and_init (parser->host_var_elt_indexes);
    }
  if (parser->host_var_derived_from)
    {
      free_and_init (parser->host_var_derived_from);
    }
  if (parser->host_var_derived_pads)
    {
      free_and_init (parser->host_var_derived_pads);
    }
  if (parser->host_var_bind_domains)
    {
      free_and_init (parser->host_var_bind_domains);
    }

  if (parser->static_sql_host_vars)
    {
      free_and_init (parser->static_sql_host_vars);
    }
  parser->static_sql_host_var_count = 0;

  /* INTO labels of a static SQL which have not been taken by the caller (e.g. on a compile error) */
  if (parser->external_into_label)
    {
      for (i = 0; i < parser->external_into_label_cnt; i++)
	{
	  free_and_init (parser->external_into_label[i]);
	}
      free_and_init (parser->external_into_label);
      parser->external_into_label_cnt = 0;
    }

  parser_free_lcks_classes (parser);

  /* free remaining plan trace string */
  if (parser->query_trace == true && parser->num_plan_trace > 0)
    {
      for (i = 0; i < parser->num_plan_trace; i++)
	{
	  if (parser->plan_trace[i].format == QUERY_TRACE_TEXT)
	    {
	      if (parser->plan_trace[i].trace.text_plan != NULL)
		{
		  free_and_init (parser->plan_trace[i].trace.text_plan);
		}
	    }
	  else if (parser->plan_trace[i].format == QUERY_TRACE_JSON)
	    {
	      if (parser->plan_trace[i].trace.json_plan != NULL)
		{
		  trace_json_decref (parser->plan_trace[i].trace.json_plan);
		  parser->plan_trace[i].trace.json_plan = NULL;
		}
	    }
	}

      parser->num_plan_trace = 0;
    }

  free_and_init (parser);
}

/*
 * parser_free_lcks_classes() - free allocated memory in pt_class_pre_fetch()
 *                              and pt_find_lck_classes ()
 *   return: void
 *   parser(in):
 */
void
parser_free_lcks_classes (PARSER_CONTEXT * parser)
{
  int i;

  if (parser->lcks_classes)
    {
      for (i = 0; i < parser->num_lcks_classes; i++)
	{
	  free_and_init (parser->lcks_classes[i]);
	}

      free_and_init (parser->lcks_classes);
      free_and_init (parser->lcks_need_subclasses);
      parser->num_lcks_classes = 0;
    }

  return;
}

/*
 * pt_init_assignments_helper() - initialize enumeration of assignments
 *   return: void
 *   parser(in):
 *   helper(in): address of assignments enumeration structure
 *   assignment(in): assignments list to enumerate
 */
void
pt_init_assignments_helper (PARSER_CONTEXT * parser, PT_ASSIGNMENTS_HELPER * helper, PT_NODE * assignment)
{
  helper->parser = parser;
  helper->assignment = assignment;
  helper->lhs = NULL;
  helper->rhs = NULL;
  helper->is_rhs_const = false;
  helper->is_n_column = false;
}

/*
 * pt_get_next_assignment() - get next assignment
 *   return: returns left side of an assignment
 *   ea(in/out): structure used in assignments enumeration.
 *
 * Note :
 * The function fills the ENUM_ASSIGNMENT structure with details related to
 * next assignment. In case there is a multiple assignment of form
 * (i1, i2, i3)=(select * from t) then the left side of assignment is split
 * and each element of it is returned as if there is a separate assignment and
 * the right side is always returned the same. In this case the is_n_columns
 * is set to true.
 */
PT_NODE *
pt_get_next_assignment (PT_ASSIGNMENTS_HELPER * ea)
{
  PT_NODE *lhs = ea->lhs, *rhs = NULL;

  ea->is_rhs_const = false;
  if (lhs != NULL)
    {
      if (lhs->next != NULL)
	{
	  ea->is_n_column = true;
	  ea->lhs = lhs->next;
	  return ea->lhs;
	}
      ea->assignment = ea->assignment->next;
    }

  if (ea->assignment != NULL)
    {
      lhs = ea->assignment->info.expr.arg1;
      ea->rhs = rhs = ea->assignment->info.expr.arg2;
      ea->is_rhs_const = PT_IS_CONST_NOT_HOSTVAR (rhs);
      if (lhs->node_type == PT_NAME)
	{
	  ea->is_n_column = false;
	  ea->lhs = lhs;
	  return ea->lhs;
	}
      else
	{			/* PT_IS_N_COLUMN_UPDATE_EXPR(lhs) == true */
	  ea->is_n_column = true;
	  ea->lhs = lhs->info.expr.arg1;
	  return ea->lhs;
	}
    }
  else
    {
      ea->lhs = NULL;
      ea->rhs = NULL;
      ea->is_n_column = false;
      return NULL;
    }
}

/*
 * pt_count_assignments() - count assignments
 *   return: the number of assignments in the assignments list
 *   parser(in):
 *   assignments(in): assignments to count.
 *
 * Note :
 * Multiple assignments are split and each component is counted.
 */
int
pt_count_assignments (PARSER_CONTEXT * parser, PT_NODE * assignments)
{
  PT_ASSIGNMENTS_HELPER ea;
  int cnt = 0;

  pt_init_assignments_helper (parser, &ea, assignments);

  while (pt_get_next_assignment (&ea))
    {
      cnt++;
    }

  return cnt;
}

bool
pt_is_json_value_type (PT_TYPE_ENUM type)
{
  if (type == PT_TYPE_MAYBE || type == PT_TYPE_NULL)
    {
      return true;
    }

  DB_TYPE converted_type = pt_type_enum_to_db (type);

  return db_is_json_value_type (converted_type);
}

bool
pt_is_json_doc_type (PT_TYPE_ENUM type)
{
  if (type == PT_TYPE_MAYBE || type == PT_TYPE_NULL)
    {
      return true;
    }

  DB_TYPE converted_type = pt_type_enum_to_db (type);

  return db_is_json_doc_type (converted_type);
}
