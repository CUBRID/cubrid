/*
 *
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
 * unload_object_file.c: 
 */

#ident "$Id$"

#if !defined(WINDOWS)
#define __STDC_FORMAT_MACROS
#include <inttypes.h>
#endif

#include "config.h"

#include <stdio.h>
#include <fcntl.h>
#include <assert.h>
#include <string.h>
#if defined(WINDOWS)
#include <io.h>
#else
#include <unistd.h>
#endif
#include <ctype.h>
#include <sys/stat.h>
#include <math.h>
#include <string>
#include <unordered_map>
#include <vector>

#include "utility.h"
#include "misc_string.h"
#include "memory_alloc.h"
#include "dbtype.h"
#include "object_representation.h"
#include "work_space.h"
#include "class_object.h"
#include "object_primitive.h"
#include "set_object.h"
#include "db.h"
#include "schema_manager.h"
#include "server_interface.h"
#include "load_object.h"
#include "unload_object_file.h"
#include "db_value_printer.hpp"
#include "network_interface_cl.h"
#include "printer.hpp"
#include "stream_session.hpp"

#include "message_catalog.h"
#include "string_opfunc.h"
#include "tz_support.h"
#include "porting.h"
#include "language_support.h"
#include "compressor.hpp"
#include "internal_lob_marker.h"
#include "load_common.hpp"
#include "unloaddb.h"
#include "util_func.h"
#if defined (SERVER_MODE)
#include "utility.h"
#define UTIL_SERVER_TOOL_CONSOLE
#include "utility.h"
// XXX: SHOULD BE THE LAST INCLUDE HEADER
#include "memory_wrapper.hpp"
#endif

UNLD_VAR (volatile bool error_occurred = false);
UNLD_VAR (int g_io_buffer_size = 4096);
UNLD_VAR (int g_fd_handle = INVALID_FILE_NO);
UNLD_VAR (char g_fd_name[PATH_MAX] =
	  {
	  0});

UNLD_VAR (bool g_multi_thread_mode = false);
UNLD_VAR (UNLD_THR_PARAM * g_thr_param = NULL);
UNLD_VAR (int g_sampling_records = -1);



static void print_set (print_output & output_ctx, DB_SET * set);
static int fprint_special_set (TEXT_OUTPUT * tout, DB_SET * set);
static int bfmt_print (int bfmt, const DB_VALUE * the_db_bit, char *string, int max_size);
static int print_quoted_str (TEXT_OUTPUT * tout, const char *str, int len, int max_token_len);
static int fprint_clob_value (TEXT_OUTPUT * tout, DB_VALUE * value);
static int fprint_blob_value (TEXT_OUTPUT * tout, DB_VALUE * value);
static int fprint_special_strings (TEXT_OUTPUT * tout, DB_VALUE * value);
static int binary_print_bit (TEXT_OUTPUT * tout, const u_char * bits, int bit_length, DB_TYPE type);
static int binary_print_tz (TEXT_OUTPUT * tout, DB_VALUE * value, DB_TYPE type);

static int write_object_file (TEXT_BUFFER_BLK * head);
static int binary_compress_output (TEXT_BUFFER_BLK * head, TEXT_BUFFER_BLK ** compressed);

UNLD_VAR (static FILE * internal_lob_unload_fp = NULL);
UNLD_VAR (static off_t internal_lob_unload_end = 0);	/* end of the last whole entry: a failed one is cut back to it */
UNLD_VAR (static pthread_mutex_t internal_lob_unload_lock = PTHREAD_MUTEX_INITIALIZER);

// *INDENT-OFF*
/* the small LOBs of the rows this thread prints next, by locator (internal_lob_unload_read_ahead ()) */
static thread_local std::unordered_map<std::string, std::string> internal_lob_unload_ahead;
// *INDENT-ON*

static int internal_lob_unload_sidecar_write_small (char lob_type, const char *key, int key_len, const char *data,
						    int data_len, DB_BIGINT bit_length);
static int internal_lob_unload_sidecar_write_stream (char lob_type, const char *key, int key_len,
						     DB_BIGINT data_len, DB_BIGINT bit_length);
static int fprint_internal_lob_ref_if_locator (TEXT_OUTPUT * tout, DB_VALUE * value, bool * printed);

#if !defined(WINDOWS) && !defined (SERVER_MODE)
extern S_WAITING_INFO wi_write_file;
#endif
class text_buffer_mgr
{
private:
  pthread_mutex_t m_cs_lock;
  TEXT_BUFFER_BLK *m_free_list;
  int m_max_cnt_free_list;
  int m_cnt_free_list;


  void quit_text_buffer_mgr ()
  {
    TEXT_BUFFER_BLK *tp;

      pthread_mutex_lock (&m_cs_lock);
    while (m_free_list)
      {
	tp = m_free_list;
	m_free_list = tp->next;

	if (tp->buffer)
	  {
	    free (tp->buffer);
	  }
	free (tp);
	m_cnt_free_list--;
      }
    pthread_mutex_unlock (&m_cs_lock);
  }

public:
  text_buffer_mgr ()
  {
    //m_cs_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_init (&m_cs_lock, NULL);
    m_free_list = NULL;
    m_max_cnt_free_list = m_cnt_free_list = 0;
  }
  ~text_buffer_mgr ()
  {
    quit_text_buffer_mgr ();
    (void) pthread_mutex_destroy (&m_cs_lock);
  }

  bool init_text_buffer_mgr (int count)
  {
    pthread_mutex_lock (&m_cs_lock);
    assert (m_free_list == NULL);
    m_max_cnt_free_list = count;
    pthread_mutex_unlock (&m_cs_lock);
    return true;
  }

  TEXT_BUFFER_BLK *get_text_buffer (int alloc_sz)
  {
    TEXT_BUFFER_BLK *tp = NULL;

    if (alloc_sz <= g_io_buffer_size)
      {
	alloc_sz = g_io_buffer_size;
	pthread_mutex_lock (&m_cs_lock);
	if (m_free_list)
	  {
	    tp = m_free_list;
	    m_free_list = tp->next;
	    m_cnt_free_list--;
	  }
	pthread_mutex_unlock (&m_cs_lock);
      }

    if (!tp)
      {
	tp = (TEXT_BUFFER_BLK *) calloc (1, sizeof (TEXT_BUFFER_BLK));
	if (tp == NULL)
	  {
	    assert (false);
	    return NULL;
	  }
      }

    tp->next = NULL;
    if (tp->buffer == NULL)
      {
	tp->buffer = (char *) malloc (alloc_sz + 1);
	if (tp->buffer == NULL)
	  {
	    assert (false);
	    free (tp);
	    return NULL;
	  }

	tp->ptr = tp->buffer;
	tp->iosize = alloc_sz;
	tp->count = 0;
      }

    return tp;
  }

  void release_text_buffer (TEXT_BUFFER_BLK * tp)
  {
    /* re-init */
    tp->ptr = tp->buffer;
    tp->count = 0;

    if (tp->iosize == g_io_buffer_size)
      {
	pthread_mutex_lock (&m_cs_lock);
	if (m_cnt_free_list < m_max_cnt_free_list)
	  {
	    tp->next = m_free_list;
	    m_free_list = tp;
	    m_cnt_free_list++;
	    pthread_mutex_unlock (&m_cs_lock);

	    return;
	  }
	pthread_mutex_unlock (&m_cs_lock);
      }

    if (tp->buffer)
      {
	free (tp->buffer);
      }
    free (tp);
  }
};

class write_block_queue
{
private:
  pthread_mutex_t m_cs_lock;
  pthread_cond_t m_not_full;	/* the extractors wait on it while the queue is full */
  pthread_cond_t m_not_empty;	/* the writer waits on it while the queue is empty */
  TEXT_BUFFER_BLK **m_q_blk;
  int m_q_size;
  int m_front;
  int m_rear;

public:
    write_block_queue ()
  {
    //m_cs_lock = PTHREAD_MUTEX_INITIALIZER;
    pthread_mutex_init (&m_cs_lock, NULL);
    pthread_cond_init (&m_not_full, NULL);
    pthread_cond_init (&m_not_empty, NULL);
    m_q_blk = NULL;
    m_q_size = 0;
    m_front = m_rear = 0;
  }
   ~write_block_queue ()
  {
    if (m_q_blk)
      {
	TEXT_BUFFER_BLK *head, *pt;
#if !defined (SERVER_MODE)
	assert (m_front == m_rear);	/* a run that ended with an error in the server leaves its blocks here */
#endif
	while (m_front != m_rear)
	  {
	    ++m_front %= m_q_size;
	    head = m_q_blk[m_front];
	    m_q_blk[m_front] = NULL;
	    while (head)
	      {
		pt = head;
		head = head->next;
		if (pt->buffer)
		  {
		    free (pt->buffer);
		  }
		free (pt);
	      }
	  }

	free (m_q_blk);
      }

    (void) pthread_cond_destroy (&m_not_full);
    (void) pthread_cond_destroy (&m_not_empty);
    (void) pthread_mutex_destroy (&m_cs_lock);
  }

  bool init_queue (int size)
  {
    assert (m_q_blk == NULL);
    m_front = m_rear = 0;
    m_q_blk = (TEXT_BUFFER_BLK **) calloc (size, sizeof (TEXT_BUFFER_BLK *));
    if (m_q_blk)
      {
	m_q_size = size;
	return true;
      }
    else
      {
	m_q_size = 0;
	return false;
      }
  }

  bool enqueue (TEXT_BUFFER_BLK * tout)
  {
    pthread_mutex_lock (&m_cs_lock);
    assert (m_q_blk != NULL);
    if ((m_rear + 1) % m_q_size == m_front)
      {				// full
	pthread_mutex_unlock (&m_cs_lock);
	return false;
      }

    ++m_rear %= m_q_size;
    assert (m_q_blk[m_rear] == NULL);
    m_q_blk[m_rear] = tout;
    pthread_cond_signal (&m_not_empty);
    pthread_mutex_unlock (&m_cs_lock);
    return true;
  }

  /* wait until the queue has room, or an error stopped the unload */
  void wait_not_full ()
  {
    pthread_mutex_lock (&m_cs_lock);
    while ((m_rear + 1) % m_q_size == m_front && !error_occurred)
      {
	pthread_cond_wait (&m_not_full, &m_cs_lock);
      }
    pthread_mutex_unlock (&m_cs_lock);
  }

  /* wait until the queue has a block, or *stop is set */
  void wait_not_empty (const volatile bool * stop)
  {
    pthread_mutex_lock (&m_cs_lock);
    while (m_front == m_rear && !*stop)
      {
	pthread_cond_wait (&m_not_empty, &m_cs_lock);
      }
    pthread_mutex_unlock (&m_cs_lock);
  }

  /* wake every waiter, after a flag a waiter checks (error_occurred or *stop) is set */
  void wake_up_all ()
  {
    pthread_mutex_lock (&m_cs_lock);
    pthread_cond_broadcast (&m_not_full);
    pthread_cond_broadcast (&m_not_empty);
    pthread_mutex_unlock (&m_cs_lock);
  }

  TEXT_BUFFER_BLK *dequeue ()
  {
    TEXT_BUFFER_BLK *pt = NULL;

    pthread_mutex_lock (&m_cs_lock);
    assert (m_q_blk != NULL);
    if (m_front == m_rear)
      {
	;			// empty
      }
    else
      {
	++m_front %= m_q_size;
	pt = m_q_blk[m_front];
	m_q_blk[m_front] = NULL;
	pthread_cond_signal (&m_not_full);
      }
    pthread_mutex_unlock (&m_cs_lock);
    return pt;
  }
};

// define 
#if defined (SERVER_MODE)
/* *INDENT-OFF* */
/* the run's queue and buffers, kept after its other variables of this file */
struct unld_file_run:unld_file_vars
{
  write_block_queue write_blk_queue;
  text_buffer_mgr text_buf_mgr;
};
#define c_write_blk_queue (static_cast <unld_file_run *> (unld_File)->write_blk_queue)
#define c_text_buf_mgr (static_cast <unld_file_run *> (unld_File)->text_buf_mgr)
UNLD_RUN_TLS unld_file_vars *unld_File = NULL;

void
unload_object_file_run_vars (bool begin)
{
  if (begin)
    {
      unld_File = new unld_file_run ();
    }
  else
    {
      delete static_cast <unld_file_run *> (unld_File);
      unld_File = NULL;
      internal_lob_unload_ahead.clear ();
    }
}
/* *INDENT-ON* */
#else
static class write_block_queue c_write_blk_queue;
static class text_buffer_mgr c_text_buf_mgr;
#endif

bool
init_queue_n_list_for_object_file (int q_size, int blk_size)
{
  if (c_write_blk_queue.init_queue (q_size))
    {
      return c_text_buf_mgr.init_text_buffer_mgr (blk_size);
    }

  return false;
}

static int
get_text_output_mem (TEXT_OUTPUT * tout, int alloc_sz)
{
  TEXT_BUFFER_BLK *pt = NULL;

  if (alloc_sz > g_io_buffer_size)
    {
      alloc_sz += g_io_buffer_size;
    }
  else
    {
      alloc_sz = g_io_buffer_size;
    }


  pt = c_text_buf_mgr.get_text_buffer (alloc_sz);
  if (pt == NULL)
    {
      return ER_FAILED;
    }

  if (tout->head_ptr == NULL)
    {
      tout->record_cnt = 0;
      tout->head_ptr = pt;
    }
  else
    {
      tout->tail_ptr->next = pt;
    }
  tout->tail_ptr = pt;

  return NO_ERROR;
}

/*
 * wait_write_blk_queue - wait until the write block queue has a block, or *stop is set
 *    stop(in): the flag; wake_up_write_blk_queue () after setting it
 */
void
wait_write_blk_queue (const volatile bool * stop)
{
  c_write_blk_queue.wait_not_empty (stop);
}

/*
 * wake_up_write_blk_queue - wake the threads waiting on the write block queue
 *
 * Note: call it after setting error_occurred, or the flag wait_write_blk_queue () was given.
 */
void
wake_up_write_blk_queue ()
{
  c_write_blk_queue.wake_up_all ();
}

/*
 * discard_write_blk_queue - give back the blocks a failed unload left in the write block queue
 *
 * Note: call it after the extractor threads and the writer thread are joined, as nothing else may use the queue then.
 */
void
discard_write_blk_queue ()
{
  TEXT_BUFFER_BLK *head, *tp;

  while ((head = c_write_blk_queue.dequeue ()) != NULL)
    {
      for (tp = head; tp != NULL; tp = head)
	{
	  head = tp->next;
	  c_text_buf_mgr.release_text_buffer (tp);
	}
    }
}

/*
 * flushing_write_blk_queue - write what the queue holds to the object file
 *    return: 1 if something was written, 0 if the queue was empty, -1 on a write error
 */
int
flushing_write_blk_queue ()
{
  TEXT_BUFFER_BLK *head;

  head = c_write_blk_queue.dequeue ();
  if (head == NULL)
    {
      return 0;
    }

  while (head)
    {
      if (write_object_file (head) != NO_ERROR)
	{
	  return -1;
	}

      head = c_write_blk_queue.dequeue ();
    }

  return 1;
}

/*
 * print_set - Print the contents of a real DB_SET (not a set descriptor).
 *    return: void
 *    output_ctx(in): output context
 *    set(in): set reference
 */
static void
print_set (print_output & output_ctx, DB_SET * set)
{
  DB_VALUE element_value;
  int len, i;
  len = set_size (set);
  output_ctx ("{");
  for (i = 0; i < len; i++)
    {
      if (set_get_element (set, i, &element_value) == NO_ERROR)
	{
	  desc_value_print (output_ctx, &element_value);
	  if (i < len - 1)
	    {
	      output_ctx (", ");
	    }
	}
    }
  output_ctx ("}");
}

/*
 * fprint_special_set - Print the contents of a real DB_SET (not a set
 * descriptor).
 *    return: NO_ERROR, if successful, error code otherwise
 *    tout(in/out): TEXT_OUTPUT structure
 *    set(in): set reference
 */
static int
fprint_special_set (TEXT_OUTPUT * tout, DB_SET * set)
{
  int error = NO_ERROR;
  DB_VALUE element_value;
  int len, i;
  len = set_size (set);
  CHECK_PRINT_ERROR (text_print (tout, "{", 1, NULL));
  for (i = 0; i < len; i++)
    {
      if (set_get_element (set, i, &element_value) == NO_ERROR)
	{
	  CHECK_PRINT_ERROR (desc_value_special_fprint (tout, &element_value));
	  if (i < len - 1)
	    {
	      CHECK_PRINT_ERROR (text_print (tout, ",\n ", 2, NULL));
	    }
	}
    }
  CHECK_PRINT_ERROR (text_print (tout, "}", 1, NULL));
exit_on_end:
  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  goto exit_on_end;
}

/*
 * bfmt_print - Change the given string to a representation of the given bit
 * string value in the given format.
 *    return: -1 if max_size too small, 0 if successful
 *    bfmt(in): format of bit string (binary or hex format)
 *    the_db_bit(in): input DB_VALUE
 *    string(out): output buffer
 *    max_size(in): size of string
 * Note:
 *   max_size specifies the maximum number of chars that can be stored in
 *   the string (including final '\0' char); if this is not long enough to
 *   contain the new string, then an error is returned.
 */
#define  MAX_DISPLAY_COLUMN    70
#define DBL_MAX_DIGITS    ((int)ceil(DBL_MAX_EXP * log10(FLT_RADIX)))

#define BITS_IN_BYTE            8
#define HEX_IN_BYTE             2
#define BITS_IN_HEX             4
#define BYTE_COUNT(bit_cnt)     (((bit_cnt)+BITS_IN_BYTE-1)/BITS_IN_BYTE)
#define BYTE_COUNT_HEX(bit_cnt) (((bit_cnt)+BITS_IN_HEX-1)/BITS_IN_HEX)

static int
bfmt_print (int bfmt, const DB_VALUE * the_db_bit, char *string, int max_size)
{
  /*
   * Description:
   */
  int length = 0;
  int string_index = 0;
  int byte_index;
  int bit_index;
  const char *bstring;
  int error = NO_ERROR;
  static char digits[16] = {
    '0', '1', '2', '3', '4', '5', '6', '7', '8', '9', 'a', 'b', 'c', 'd', 'e', 'f'
  };
  /* Get the buffer and the length from the_db_bit */
  bstring = db_get_bit (the_db_bit, &length);
  switch (bfmt)
    {
    case 0:			/* BIT_STRING_BINARY */
      if (length + 1 > max_size)
	{
	  error = -1;
	}
      else
	{
	  for (byte_index = 0; byte_index < BYTE_COUNT (length); byte_index++)
	    {
	      for (bit_index = 7; bit_index >= 0 && string_index < length; bit_index--)
		{
		  *string = digits[((bstring[byte_index] >> bit_index) & 0x1)];
		  string++;
		  string_index++;
		}
	    }
	  *string = '\0';
	}
      break;
    case 1:			/* BIT_STRING_HEX */
      if (BYTE_COUNT_HEX (length) + 1 > max_size)
	{
	  error = -1;
	}
      else
	{
	  for (byte_index = 0; byte_index < BYTE_COUNT (length); byte_index++)
	    {
	      *string = digits[((bstring[byte_index] >> BITS_IN_HEX) & 0x0f)];
	      string++;
	      string_index++;
	      if (string_index < BYTE_COUNT_HEX (length))
		{
		  *string = digits[((bstring[byte_index] & 0x0f))];
		  string++;
		  string_index++;
		}
	    }
	  *string = '\0';
	}
      break;
    default:
      break;
    }

  return error;
}


static int
flush_quoted_str (TEXT_OUTPUT * tout, const char *st, int tlen)
{
  int ret = NO_ERROR;
  int capacity = tout->tail_ptr->iosize - tout->tail_ptr->count;

  if (capacity <= tlen)
    {
      memcpy (tout->tail_ptr->ptr, st, capacity);
      tout->tail_ptr->ptr += capacity;
      tout->tail_ptr->count += capacity;
      tlen -= capacity;
      assert (tout->tail_ptr->count == tout->tail_ptr->iosize);

      ret = get_text_output_mem (tout, tlen);
      if ((ret == NO_ERROR) && (tlen > 0))
	{
	  memcpy (tout->tail_ptr->ptr, st + capacity, tlen);
	  tout->tail_ptr->ptr += tlen;
	  tout->tail_ptr->count += tlen;
	}
    }
  else
    {
      memcpy (tout->tail_ptr->ptr, st, tlen);
      tout->tail_ptr->ptr += tlen;
      tout->tail_ptr->count += tlen;
    }

  return ret;
}


/*
 * print_quoted_str - print quoted string sequences separated by new line to
 * TEXT_OUTPUT given
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): destination buffer
 *    str(in) : string input
 *    len(in): length of string
 *    max_token_len(in): width of string to format
 * Note:
 *  FIXME :: return error in fwrite...
 */
static int
print_quoted_str (TEXT_OUTPUT * tout, const char *str, int len, int max_token_len)
{
  int error = NO_ERROR;
  const char *end;
  int write_len = 0;
  const char *st;

  if (tout->tail_ptr == NULL)
    {
      assert (tout->head_ptr == NULL);
      CHECK_PRINT_ERROR (get_text_output_mem (tout, len));
    }
  else if (tout->tail_ptr->iosize <= tout->tail_ptr->count)
    {
      assert (tout->tail_ptr->iosize == tout->tail_ptr->count);
      CHECK_PRINT_ERROR (get_text_output_mem (tout, len));
    }

  /* opening quote */
  tout->tail_ptr->ptr[0] = '\'';
  tout->tail_ptr->ptr++;
  tout->tail_ptr->count++;

  end = str + len;
  for (st = str; str < end; str++)
    {
      if (*str == '\'')
	{
	  if ((error = flush_quoted_str (tout, st, (int) (str - st))) != NO_ERROR)
	    {
	      goto exit_on_error;
	    }
	  if ((error = flush_quoted_str (tout, "''", 2)) != NO_ERROR)
	    {
	      goto exit_on_error;
	    }

	  write_len += 2;
	  st = str + 1;		// reset start point
	}
      else if (++write_len >= max_token_len)
	{
	  if ((error = flush_quoted_str (tout, st, ((int) (str - st) + 1))) != NO_ERROR)
	    {
	      goto exit_on_error;
	    }

	  write_len = 0;	// reset the number of characters written per line.
	  st = str + 1;		// reset start point 

	  if ((str + 1) < end && str[1])
	    {
	      error = flush_quoted_str (tout, "'+\n '", 5);
	      if (error != NO_ERROR)
		{
		  goto exit_on_error;
		}
	    }
	}
    }

  if (st < str)
    {
      if ((error = flush_quoted_str (tout, st, ((int) (str - st)))) != NO_ERROR)
	{
	  goto exit_on_error;
	}
    }

  if (tout->tail_ptr->iosize <= tout->tail_ptr->count)
    {
      CHECK_PRINT_ERROR (get_text_output_mem (tout, 1));
    }

  /* closing quote */
  tout->tail_ptr->ptr[0] = '\'';
  tout->tail_ptr->ptr++;
  tout->tail_ptr->count++;

exit_on_end:
  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;
}

#define INTERNAL_BUFFER_SIZE (400)	/* bigger than DBL_MAX_DIGITS */

inline bool
need_append_dot (const char *val)
{
  while (*val)
    {
      if (*val == '.' || *val == 'e' || *val == 'E')
	{
	  return false;
	}
      val++;
    }
  return true;
}

int
internal_lob_unload_sidecar_open (const char *output_dirname, const char *output_prefix)
{
  char path[PATH_MAX];
  int written;

  if (output_dirname == NULL)
    {
      output_dirname = ".";
    }
  if (output_prefix == NULL)
    {
      output_prefix = "";
    }

  internal_lob_unload_sidecar_close ();

  written = snprintf (path, sizeof (path), "%s/%s%s", output_dirname, output_prefix, INTERNAL_LOB_SIDECAR_SUFFIX);
  if (written < 0 || written >= (int) sizeof (path))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      return ER_FAILED;
    }

  internal_lob_unload_fp = fopen (path, "wb");
  if (internal_lob_unload_fp == NULL)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      return ER_FAILED;
    }

  /* CLOB / BLOB carry no per-value charset or collation; the bytes are interpreted with the
   * database defaults at read time. Record those defaults so loaddb can tell whether the target
   * database would read the same bytes as different characters. */
  if (fprintf (internal_lob_unload_fp, "%s\n%s\t%s\n", INTERNAL_LOB_SIDECAR_MAGIC_V2,
	       lang_charset_name (LANG_SYS_CODESET), lang_get_collation_name (LANG_SYS_COLLATION)) < 0
      || (internal_lob_unload_end = ftello (internal_lob_unload_fp)) < 0)
    {
      internal_lob_unload_sidecar_close ();
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      return ER_FAILED;
    }

  return NO_ERROR;
}

void
internal_lob_unload_sidecar_close (void)
{
  if (internal_lob_unload_fp != NULL)
    {
      fclose (internal_lob_unload_fp);
      internal_lob_unload_fp = NULL;
    }
}

/* compress one block and make its header (INTERNAL_LOB_SIDECAR_BLOCK_HEADER_SIZE bytes) */
static int
internal_lob_unload_sidecar_compress (const char *data, int len, char *comp_buffer, int comp_capacity, char *header,
				      int *compressed_size)
{
  assert (len > 0 && len <= INTERNAL_LOB_SIDECAR_BLOCK_SIZE);

  *compressed_size = cubcompress::compress < cubcompress::LZ4 > (data, len, comp_buffer, comp_capacity,
								 cubcompress::lz4_options ());
  if (*compressed_size <= 0 || *compressed_size > comp_capacity)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      return ER_FAILED;
    }

  /* [uncompressed size][compressed size][compressed bytes] - the uncompressed size lets the
   * reader size its output buffer without assuming a full block (the tail block is shorter). */
  OR_PUT_INT (header, len);
  OR_PUT_INT (header + OR_INT_SIZE, *compressed_size);
  return NO_ERROR;
}

/* drop the partial last entry: left in place it breaks the reading of every entry */
static void
internal_lob_unload_sidecar_drop_entry (void)
{
  if (fflush (internal_lob_unload_fp) != 0
      || ftruncate (fileno (internal_lob_unload_fp), internal_lob_unload_end) != 0
      || fseeko (internal_lob_unload_fp, internal_lob_unload_end, SEEK_SET) != 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
    }
}

static int
internal_lob_unload_sidecar_write_block (FILE * fp, const char *data, int len, char *comp_buffer, int comp_capacity,
					 DB_BIGINT * stored_len)
{
  char header[INTERNAL_LOB_SIDECAR_BLOCK_HEADER_SIZE];
  int compressed_size;
  int error;

  error = internal_lob_unload_sidecar_compress (data, len, comp_buffer, comp_capacity, header, &compressed_size);
  if (error != NO_ERROR)
    {
      return error;
    }
  if (fwrite (header, 1, sizeof (header), fp) != sizeof (header)
      || fwrite (comp_buffer, 1, (size_t) compressed_size, fp) != (size_t) compressed_size)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      return ER_FAILED;
    }

  *stored_len += (DB_BIGINT) (INTERNAL_LOB_SIDECAR_BLOCK_HEADER_SIZE + compressed_size);
  return NO_ERROR;
}

/* An entry's size fields after its key; the stored size is fixed-width so it can be patched once the body is known. */
static int
internal_lob_unload_sidecar_print_sizes (DB_BIGINT data_len, DB_BIGINT bit_length, DB_BIGINT stored_len)
{
  return fprintf (internal_lob_unload_fp, "\t%lld\t%lld\t%c\t%020lld\t", (long long) data_len, (long long) bit_length,
		  INTERNAL_LOB_SIDECAR_COMPRESS_LZ4, (long long) stored_len);
}

/*
 * internal_lob_unload_small_locator () - Is value a stored LOB that internal_lob_unload_read_ahead () can read?
 *   return: the bytes of its content, or -1
 *   key(out), key_len(out): its locator
 */
int
internal_lob_unload_small_locator (DB_VALUE * value, const char **key, int *key_len)
{
  DB_TYPE lob_type = DB_VALUE_DOMAIN_TYPE (value);
  DB_BIGINT logical_length = 0;
  DB_BIGINT data_len = 0;
  int bit_length = 0;

  if (DB_IS_NULL (value) || (lob_type != DB_TYPE_CLOB && lob_type != DB_TYPE_BLOB))
    {
      return -1;
    }
  if (lob_type == DB_TYPE_CLOB)
    {
      *key = db_get_string (value);
      *key_len = db_get_string_size (value);
    }
  else
    {
      *key = (const char *) db_get_bit (value, &bit_length);
      *key_len = (bit_length + 7) / 8;
    }
  if (!internal_lob_marker_parse_locator (*key, *key_len, &logical_length)
      || !internal_lob_marker_split_length (lob_type == DB_TYPE_CLOB ? 'C' : 'B', logical_length, &data_len, NULL)
      || data_len > INTERNAL_LOB_NO_STREAM_MAX)
    {
      return -1;
    }
  return (int) data_len;
}

/*
 * internal_lob_unload_read_ahead () - Read the small LOBs of the rows printed next in one request.
 *   keys(in): their locators, at most INTERNAL_LOB_READ_MAX_COUNT
 *
 * A value not read here is read by its own request when its row is printed, and that one reports its error.
 */
// *INDENT-OFF*
void
internal_lob_unload_read_ahead (const std::vector<std::string> & keys)
{
  std::vector<const char *> locators;
  std::vector<int> locator_lens;
  std::vector<int> sizes (keys.size (), -1);
  char *contents = NULL;
  const char *content;

  internal_lob_unload_ahead.clear ();
  if (keys.empty ())
    {
      return;
    }
  for (const std::string & key : keys)
    {
      locators.push_back (key.data ());
      locator_lens.push_back ((int) key.size ());
    }
  if (internal_lob_read_values ((int) keys.size (), locators.data (), locator_lens.data (), &contents, sizes.data ())
      != NO_ERROR)
    {
      er_clear ();
      return;
    }
  content = contents;
  for (size_t i = 0; i < keys.size (); i++)
    {
      if (sizes[i] >= 0)
	{
	  internal_lob_unload_ahead.emplace (keys[i], std::string (content != NULL ? content : "", (size_t) sizes[i]));
	  content += sizes[i];
	}
    }
  if (contents != NULL)
    {
      free_and_init (contents);
    }
}
// *INDENT-ON*

/* The entry of a value that is in memory: its stored size is known first, so nothing is patched afterwards. */
static int
internal_lob_unload_sidecar_write_small (char lob_type, const char *key, int key_len, const char *data, int data_len,
					 DB_BIGINT bit_length)
{
  char *comp_buffer = NULL;
  int comp_capacity = 0;
  int compressed_size = 0;
  DB_BIGINT stored_len = 0;
  char block_header[INTERNAL_LOB_SIDECAR_BLOCK_HEADER_SIZE];
  int key_head_size;
  int sizes_size = 0;
  int error = NO_ERROR;

  if (data_len > 0)
    {
      comp_capacity = cubcompress::bound < cubcompress::LZ4 > (data_len);
      comp_buffer = (comp_capacity > 0) ? (char *) malloc ((size_t) comp_capacity) : NULL;
      if (comp_buffer == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) comp_capacity);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
      error = internal_lob_unload_sidecar_compress (data, data_len, comp_buffer, comp_capacity, block_header,
						    &compressed_size);
      if (error != NO_ERROR)
	{
	  free_and_init (comp_buffer);
	  return error;
	}
      stored_len = INTERNAL_LOB_SIDECAR_BLOCK_HEADER_SIZE + compressed_size;
    }

  pthread_mutex_lock (&internal_lob_unload_lock);
  key_head_size = fprintf (internal_lob_unload_fp, "%c\t%d\t", lob_type, key_len);
  if (key_head_size < 0 || fwrite (key, 1, (size_t) key_len, internal_lob_unload_fp) != (size_t) key_len
      || (sizes_size = internal_lob_unload_sidecar_print_sizes (data_len, bit_length, stored_len)) < 0
      || (data_len > 0
	  && (fwrite (block_header, 1, sizeof (block_header), internal_lob_unload_fp) != sizeof (block_header)
	      || fwrite (comp_buffer, 1, (size_t) compressed_size, internal_lob_unload_fp) != (size_t) compressed_size))
      || fputc ('\n', internal_lob_unload_fp) == EOF)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      error = ER_FAILED;
      internal_lob_unload_sidecar_drop_entry ();
    }
  else
    {
      internal_lob_unload_end += key_head_size + key_len + sizes_size + stored_len + 1;
    }
  pthread_mutex_unlock (&internal_lob_unload_lock);

  if (comp_buffer != NULL)
    {
      free_and_init (comp_buffer);
    }
  return error;
}

static int
internal_lob_unload_sidecar_write_stream (char lob_type, const char *key, int key_len, DB_BIGINT data_len,
					  DB_BIGINT bit_length)
{
  char *buffer = NULL;
  char *comp_buffer = NULL;
  DB_BIGINT offset = 0;
  DB_BIGINT stored_len = 0;
  off_t stored_len_pos = -1;
  int buffer_size = INTERNAL_LOB_SIDECAR_BLOCK_SIZE;
  int comp_capacity = 0;
  int error = NO_ERROR;
  INT64 stream_handle = 0;
  int reply_flags = 0;
  int request_size = 0;
  int nread = 0;

  if (internal_lob_unload_fp == NULL)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      return ER_FAILED;
    }
  if (key == NULL || key_len <= 0 || data_len < 0 || bit_length < 0)
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      return ER_FAILED;
    }

  if (!internal_lob_unload_ahead.empty ())
    {
      // *INDENT-OFF*
      auto ahead = internal_lob_unload_ahead.find (std::string (key, (size_t) key_len));
      // *INDENT-ON*

      if (ahead != internal_lob_unload_ahead.end () && (DB_BIGINT) ahead->second.size () == data_len)
	{
	  return internal_lob_unload_sidecar_write_small (lob_type, key, key_len, ahead->second.data (), (int) data_len,
							  bit_length);
	}
    }

  if (data_len > 0)
    {
      if (data_len < (DB_BIGINT) buffer_size)
	{
	  buffer_size = (int) data_len;
	}

      buffer = (char *) malloc ((size_t) buffer_size);
      if (buffer == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) buffer_size);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      comp_capacity = cubcompress::bound < cubcompress::LZ4 > (buffer_size);
      if (comp_capacity <= 0)
	{
	  free_and_init (buffer);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
	  return ER_FAILED;
	}
      comp_buffer = (char *) malloc ((size_t) comp_capacity);
      if (comp_buffer == NULL)
	{
	  free_and_init (buffer);
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) comp_capacity);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}

      /* One forward-only download for the whole value (the same path csql streams with).  Reading by
       * offset instead made the server re-walk the chain from its start on every block, i.e. O(size^2).
       * The open brings the first block, and the server releases the handle at eof. */
      request_size = buffer_size;
      error = internal_lob_read_from_open (key, key_len, 0, request_size, STREAM_FLAG_RELEASE_AT_EOF, &stream_handle,
					   buffer, &nread, &reply_flags);
      if (reply_flags & STREAM_FLAG_RELEASED)
	{
	  stream_handle = 0;
	}
      if (error != NO_ERROR)
	{
	  goto exit_before_lock;
	}
    }

  pthread_mutex_lock (&internal_lob_unload_lock);

  if (fprintf (internal_lob_unload_fp, "%c\t%d\t", lob_type, key_len) < 0
      || fwrite (key, 1, (size_t) key_len, internal_lob_unload_fp) != (size_t) key_len)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      error = ER_FAILED;
      goto exit;
    }
  /* The stored size is only known after compressing, so reserve a fixed-width field and
   * rewrite it once the body is complete. */
  stored_len_pos = ftello (internal_lob_unload_fp);
  if (stored_len_pos < 0 || internal_lob_unload_sidecar_print_sizes (data_len, bit_length, 0) < 0)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      error = ER_FAILED;
      goto exit;
    }

  while (offset < data_len)
    {
      if (offset > 0)
	{
	  DB_BIGINT remaining = data_len - offset;

	  request_size = (remaining > (DB_BIGINT) buffer_size) ? buffer_size : (int) remaining;
	  error = internal_lob_read_from_read (stream_handle, buffer, request_size, STREAM_FLAG_RELEASE_AT_EOF, &nread,
					       &reply_flags);
	  if (reply_flags & STREAM_FLAG_RELEASED)
	    {
	      stream_handle = 0;
	    }
	  if (error != NO_ERROR)
	    {
	      goto exit;
	    }
	}
      /* the core gives 0 bytes only with eof, so 0 or an eof short of data_len is a value shorter than its locator */
      if (nread <= 0 || nread > request_size || offset + nread > data_len
	  || ((reply_flags & STREAM_FLAG_EOF) && offset + nread < data_len))
	{
	  error = ER_FAILED;
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
	  goto exit;
	}

      error = internal_lob_unload_sidecar_write_block (internal_lob_unload_fp, buffer, nread, comp_buffer,
						       comp_capacity, &stored_len);
      if (error != NO_ERROR)
	{
	  goto exit;
	}
      offset += (DB_BIGINT) nread;
    }

  if (fputc ('\n', internal_lob_unload_fp) == EOF)
    {
      er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      error = ER_FAILED;
      goto exit;
    }

  /* Patch the reserved stored-size field now that the body length is known. */
  {
    off_t end_pos = ftello (internal_lob_unload_fp);

    if (end_pos < 0 || fseeko (internal_lob_unload_fp, stored_len_pos, SEEK_SET) != 0
	|| internal_lob_unload_sidecar_print_sizes (data_len, bit_length, stored_len) < 0
	|| fseeko (internal_lob_unload_fp, end_pos, SEEK_SET) != 0)
      {
	er_set_with_oserror (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
	error = ER_FAILED;
      }
    else
      {
	internal_lob_unload_end = end_pos;
      }
  }

exit:
  if (error != NO_ERROR)
    {
      internal_lob_unload_sidecar_drop_entry ();
    }
  pthread_mutex_unlock (&internal_lob_unload_lock);
exit_before_lock:
  if (stream_handle != 0)
    {
      (void) internal_lob_read_from_release (stream_handle);
    }
  if (buffer != NULL)
    {
      free_and_init (buffer);
    }
  if (comp_buffer != NULL)
    {
      free_and_init (comp_buffer);
    }
  return error;
}

static int
fprint_internal_lob_ref_if_locator (TEXT_OUTPUT * tout, DB_VALUE * value, bool * printed)
{
  int error = NO_ERROR;
  DB_TYPE lob_type;
  char lob_type_char;
  const char *key = NULL;
  int key_len = 0;
  int key_bit_length = 0;
  DB_BIGINT logical_length = 0;
  DB_BIGINT data_len = 0;
  DB_BIGINT bit_length = 0;

  *printed = false;

  lob_type = DB_VALUE_DOMAIN_TYPE (value);
  if (lob_type == DB_TYPE_CLOB)
    {
      key = db_get_string (value);
      key_len = db_get_string_size (value);
      lob_type_char = 'C';
    }
  else if (lob_type == DB_TYPE_BLOB)
    {
      key = (const char *) db_get_bit (value, &key_bit_length);
      key_len = (key_bit_length + 7) / 8;
      lob_type_char = 'B';
    }
  else
    {
      return NO_ERROR;
    }

  if (!internal_lob_marker_parse_locator (key, key_len, &logical_length))
    {
      return NO_ERROR;
    }

  if (!internal_lob_marker_split_length (lob_type_char, logical_length, &data_len, &bit_length))
    {
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_FAILED, 0);
      return ER_FAILED;
    }

  error = internal_lob_unload_sidecar_write_stream (lob_type_char, key, key_len, data_len, bit_length);
  if (error != NO_ERROR)
    {
      if (!ignore_err_flag)
	{
	  goto exit;
	}
      /* the row keeps its other columns; the value that could not be read becomes NULL and is logged */
      util_log_write_errstr ("LOB %.*s could not be unloaded, written as NULL: %s\n", key_len, key,
			     er_msg () != NULL ? er_msg () : "");
      CHECK_PRINT_ERROR (text_print (tout, "NULL", 4, NULL));
      *printed = true;
      return NO_ERROR;
    }

  CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "^L'%c|", lob_type_char));
  CHECK_PRINT_ERROR (text_print (tout, key, key_len, NULL));
  CHECK_PRINT_ERROR (text_print (tout, "'", 1, NULL));
  *printed = true;

exit_on_error:
exit:
  return error;
}

/*
 * fprint_clob_value - print a CLOB DB_VALUE to TEXT_OUTPUT
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): output
 *    value(in): DB_VALUE of type DB_TYPE_CLOB
 * Note:
 *    Internal CLOB is stored inline like a character string, so it is printed
 *    as a quoted string. Kept separate from the CHAR/VARCHAR case so that
 *    CLOB-specific formatting can diverge without touching that path.
 */
static int
fprint_clob_value (TEXT_OUTPUT * tout, DB_VALUE * value)
{
  int error = NO_ERROR;
  const char *str_ptr;
  int len;
  bool printed = false;

  CHECK_PRINT_ERROR (fprint_internal_lob_ref_if_locator (tout, value, &printed));
  if (printed)
    {
      return NO_ERROR;
    }

  str_ptr = db_get_string (value);
  len = db_get_string_size (value);
  if (len < 0)
    {
      len = (int) strlen (str_ptr);
    }

  CHECK_PRINT_ERROR (print_quoted_str (tout, str_ptr, len, MAX_DISPLAY_COLUMN));

exit_on_error:
  return error;
}

/*
 * fprint_blob_value - print an internal BLOB DB_VALUE to TEXT_OUTPUT
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): output
 *    value(in): DB_VALUE of type DB_TYPE_BLOB
 * Note:
 *    Internal BLOB is stored inline like a bit string, so it is printed as a
 *    hex string. Kept separate from the BIT/VARBIT case so that BLOB-specific
 *    formatting can diverge without touching that path.
 */
static int
fprint_blob_value (TEXT_OUTPUT * tout, DB_VALUE * value)
{
  int error = NO_ERROR;
  char buf[INTERNAL_BUFFER_SIZE];
  char *ptr = NULL;
  int max_size = ((db_get_string_length (value) + 3) / 4) + 1;
  bool printed = false;

  CHECK_PRINT_ERROR (fprint_internal_lob_ref_if_locator (tout, value, &printed));
  if (printed)
    {
      return NO_ERROR;
    }

  if (max_size > INTERNAL_BUFFER_SIZE)
    {
      ptr = (char *) malloc (max_size);
      if (ptr == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) max_size);
	  return ER_OUT_OF_VIRTUAL_MEMORY;
	}
    }
  else
    {
      ptr = buf;
    }

  if (bfmt_print (1 /* BIT_STRING_HEX */ , value, ptr, max_size) != NO_ERROR)
    {
      error = ER_GENERIC_ERROR;
      er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, error, 0);
      goto exit_on_error;
    }

  CHECK_PRINT_ERROR (text_print (tout, "X", 1, NULL));
  CHECK_PRINT_ERROR (print_quoted_str (tout, ptr, max_size - 1, MAX_DISPLAY_COLUMN));

exit_on_error:
  if (ptr != buf)
    {
      free_and_init (ptr);
    }
  return error;
}

/*
 * fprint_special_strings - print special DB_VALUE to TEXT_OUTPUT
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): output
 *    value(in): DB_VALUE
 */
static int
fprint_special_strings (TEXT_OUTPUT * tout, DB_VALUE * value)
{
  int error = NO_ERROR;
  char buf[INTERNAL_BUFFER_SIZE];
  char *ptr;
  const char *str_ptr = NULL;
  char *json_body = NULL;
  DB_TYPE type;
  int len;
  DB_DATETIMETZ *dt_tz;
  DB_TIMESTAMPTZ *ts_tz;
  type = DB_VALUE_TYPE (value);

  switch (type)
    {
    case DB_TYPE_NULL:
      CHECK_PRINT_ERROR (text_print (tout, "NULL", 4, NULL));
      break;
    case DB_TYPE_BIGINT:
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "%" PRId64, db_get_bigint (value)));
      break;
    case DB_TYPE_INTEGER:
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "%d", db_get_int (value)));
      break;
    case DB_TYPE_SMALLINT:
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "%d", (int) db_get_short (value)));
      break;
    case DB_TYPE_FLOAT:
    case DB_TYPE_DOUBLE:
      {
	char *pos = NULL;
	TEXT_BUFFER_BLK *tail_ptr_bk = NULL;

	if (tout->tail_ptr)
	  {
	    tail_ptr_bk = tout->tail_ptr;
	    pos = tout->tail_ptr->ptr;
	  }
	CHECK_PRINT_ERROR (text_print
			   (tout, NULL, 0, "%.*g", (type == DB_TYPE_FLOAT) ? 10 : 17,
			    (type == DB_TYPE_FLOAT) ? db_get_float (value) : db_get_double (value)));
	/* if tout flushed, then this float/double should be the first content */
	if (pos == NULL || tail_ptr_bk != tout->tail_ptr)
	  {
	    assert (tout->tail_ptr != NULL);
	    pos = tout->tail_ptr->buffer;
	  }

	if (need_append_dot (pos))
	  {
	    CHECK_PRINT_ERROR (text_print (tout, ".", 1, NULL));
	  }
      }
      break;
    case DB_TYPE_ENUMERATION:
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "%d", (int) db_get_enum_short (value)));
      break;
    case DB_TYPE_DATE:
      db_date_to_string (buf, INTERNAL_BUFFER_SIZE, db_get_date (value));
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "date '%s'", buf));
      break;
    case DB_TYPE_TIME:
      db_time_to_string (buf, INTERNAL_BUFFER_SIZE, db_get_time (value));
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "time '%s'", buf));
      break;
    case DB_TYPE_TIMESTAMP:
      db_timestamp_to_string (buf, INTERNAL_BUFFER_SIZE, db_get_timestamp (value));
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "timestamp '%s'", buf));
      break;
    case DB_TYPE_TIMESTAMPLTZ:
      db_timestampltz_to_string (buf, INTERNAL_BUFFER_SIZE, db_get_timestamp (value));
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "timestampltz '%s'", buf));
      break;
    case DB_TYPE_TIMESTAMPTZ:
      ts_tz = db_get_timestamptz (value);
      db_timestamptz_to_string (buf, INTERNAL_BUFFER_SIZE, &ts_tz->timestamp, &ts_tz->tz_id);
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "timestamptz '%s'", buf));
      break;
    case DB_TYPE_DATETIME:
      db_datetime_to_string (buf, INTERNAL_BUFFER_SIZE, db_get_datetime (value));
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "datetime '%s'", buf));
      break;
    case DB_TYPE_DATETIMELTZ:
      db_datetimeltz_to_string (buf, INTERNAL_BUFFER_SIZE, db_get_datetime (value));
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "datetimeltz '%s'", buf));
      break;
    case DB_TYPE_DATETIMETZ:
      dt_tz = db_get_datetimetz (value);
      db_datetimetz_to_string (buf, INTERNAL_BUFFER_SIZE, &dt_tz->datetime, &dt_tz->tz_id);
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "datetimetz '%s'", buf));
      break;
    case DB_TYPE_MONETARY:
      /* Always print symbol before value, even if for turkish lira the user format is after value :
       * intl_get_currency_symbol_position */
      CHECK_PRINT_ERROR (text_print
			 (tout, NULL, 0, "%s%.*f", intl_get_money_esc_ISO_symbol (db_get_monetary (value)->type), 2,
			  db_get_monetary (value)->amount));
      break;

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      str_ptr = db_get_string (value);
      len = db_get_string_size (value);
      if (len < 0)
	{
	  len = (int) strlen (str_ptr);
	}

      CHECK_PRINT_ERROR (print_quoted_str (tout, str_ptr, len, MAX_DISPLAY_COLUMN));
      break;
    case DB_TYPE_CLOB:
      CHECK_PRINT_ERROR (fprint_clob_value (tout, value));
      break;
    case DB_TYPE_NUMERIC:
      ptr = numeric_db_value_print (value, buf);
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, !strchr (ptr, '.') ? "%s." : "%s", ptr));
      break;
    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      {
	int max_size = ((db_get_string_length (value) + 3) / 4) + 1;
	if (max_size > INTERNAL_BUFFER_SIZE)
	  {
	    ptr = (char *) malloc (max_size);
	    if (ptr == NULL)
	      {
		er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) max_size);
		break;		/* FIXME */
	      }
	  }
	else
	  {
	    ptr = buf;
	  }

	if (bfmt_print (1 /* BIT_STRING_HEX */ , value, ptr, max_size) ==
	    NO_ERROR)
	  {
	    CHECK_PRINT_ERROR (text_print (tout, "X", 1, NULL));
	    CHECK_PRINT_ERROR (print_quoted_str (tout, ptr, max_size - 1, MAX_DISPLAY_COLUMN));
	  }

	if (ptr != buf)
	  {
	    free_and_init (ptr);
	  }
	break;
      }
    case DB_TYPE_BLOB:
      CHECK_PRINT_ERROR (fprint_blob_value (tout, value));
      break;

      /* other stubs */
    case DB_TYPE_ERROR:
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "%d", db_get_error (value)));
      break;
    case DB_TYPE_POINTER:
      CHECK_PRINT_ERROR (text_print (tout, NULL, 0, "%p", db_get_pointer (value)));
      break;
    case DB_TYPE_JSON:
      json_body = db_get_json_raw_body (value);
      if (json_body == NULL)
	{
	  /* the allocation has set the error, which exit_on_error picks up */
	  goto exit_on_error;
	}

      /* double each single quote in the body, and keep the body on one line */
      error = print_quoted_str (tout, json_body, (int) strlen (json_body), INT_MAX);
      db_private_free_and_init (NULL, json_body);
      if (error != NO_ERROR)
	{
	  goto exit_on_error;
	}
      break;
    default:
      /* the others are handled by callers or internal-use only types */
      break;
    }

exit_on_end:
  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  goto exit_on_end;
}

/*
 * desc_value_special_fprint - Print a description of the given value.
 *    return: NO_ERROR, if successful, error number, if not successful.
 *    tout(out):  TEXT_OUTPUT
 *    value(in): value container
 * Note:
 *    This is based on db_value_print() but has extensions for the
 *    handling of set descriptors, and ELO's used by the desc_ module.
 *    String printing is also hacked for "unprintable" characters.
 */
int
desc_value_special_fprint (TEXT_OUTPUT * tout, DB_VALUE * value)
{
  int error = NO_ERROR;

  switch (DB_VALUE_TYPE (value))
    {
    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      /* Duplicate definitions of collection types are not permitted, so execution should not reach here.
       * It should have been handled by calling process_set() directly in process_value().
       * So, let's add an assert() here and plan to remove fprint_special_set() in the future.
       */
      assert (false);
      CHECK_PRINT_ERROR (fprint_special_set (tout, db_get_set (value)));
      break;
    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MIGDB, MIGDB_MSG_CANT_PRINT_ELO));
      break;
    default:
      CHECK_PRINT_ERROR (fprint_special_strings (tout, value));
      break;
    }

exit_on_end:
  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  goto exit_on_end;
}

int
desc_value_special_fprint_binary (TEXT_OUTPUT * tout, DB_VALUE * value)
{
  int error = NO_ERROR;
  const char *str_ptr = NULL;
  char *json_body = NULL;
  DB_CONST_C_BIT bits = NULL;
  DB_TYPE type;
  int len = 0;
  type = DB_VALUE_TYPE (value);

  switch (type)
    {
    case DB_TYPE_NULL:
      CHECK_PRINT_ERROR (binary_print (tout, NULL, 0, type));
      break;

    case DB_TYPE_BIGINT:
      CHECK_PRINT_ERROR (binary_print
			 (tout, (u_char *) & (value->data.bigint), (int) sizeof (value->data.bigint), type));
      break;

    case DB_TYPE_INTEGER:
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) & (value->data.i), (int) sizeof (value->data.i), type));
      break;

    case DB_TYPE_SMALLINT:
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) & (value->data.sh), (int) sizeof (value->data.sh), type));
      break;

    case DB_TYPE_FLOAT:
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) & (value->data.f), (int) sizeof (value->data.f), type));
      break;

    case DB_TYPE_DOUBLE:
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) & (value->data.d), (int) sizeof (value->data.d), type));
      break;

    case DB_TYPE_ENUMERATION:
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) & (value->data.enumeration.short_val),
				       (int) sizeof (value->data.enumeration.short_val), type));
      break;

    case DB_TYPE_DATE:
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) & (value->data.date), (int) sizeof (value->data.date), type));
      break;

    case DB_TYPE_TIME:
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) & (value->data.time), (int) sizeof (value->data.time), type));
      break;

    case DB_TYPE_TIMESTAMP:
    case DB_TYPE_TIMESTAMPLTZ:
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) & (value->data.utime), (int) sizeof (value->data.utime), type));
      break;

    case DB_TYPE_TIMESTAMPTZ:
    case DB_TYPE_DATETIMETZ:
      CHECK_PRINT_ERROR (binary_print_tz (tout, value, type));
      break;

    case DB_TYPE_DATETIME:
    case DB_TYPE_DATETIMELTZ:
      CHECK_PRINT_ERROR (binary_print
			 (tout, (u_char *) & (value->data.datetime), (int) sizeof (value->data.datetime), type));
      break;
    case DB_TYPE_MONETARY:
      {
	/* see UNLOAD_RAW_MONETARY_SIZE for the layout */
	const DB_MONETARY *money = db_get_monetary (value);
	int currency = (int) money->type;
	u_char tmp[UNLOAD_RAW_MONETARY_SIZE];

	memcpy (tmp, &money->amount, sizeof (double));
	memcpy (tmp + sizeof (double), &currency, sizeof (int));

	CHECK_PRINT_ERROR (binary_print (tout, tmp, (int) UNLOAD_RAW_MONETARY_SIZE, type));
      }
      break;

    case DB_TYPE_CHAR:
    case DB_TYPE_VARCHAR:
      str_ptr = db_get_string (value);
      len = db_get_string_size (value);
      if (len < 0)
	{
	  len = (int) strlen (str_ptr);
	}
      CHECK_PRINT_ERROR (binary_print (tout, (u_char *) str_ptr, len, type));
      break;

    case DB_TYPE_BIT:
    case DB_TYPE_VARBIT:
      /* db_get_bit () answers the length in bits, not in bytes */
      bits = db_get_bit (value, &len);
      CHECK_PRINT_ERROR (binary_print_bit (tout, (const u_char *) bits, len, type));
      break;

    case DB_TYPE_NUMERIC:
      {
	/* see UNLOAD_RAW_NUMERIC_HEADER_SIZE for the layout */
	bool is_float_numeric;
	int precision, scale;
	const u_char *digits = (const u_char *) value->data.num.d.buf;
	int skip = 0;
	int length;
	u_char tmp[UNLOAD_RAW_NUMERIC_HEADER_SIZE + sizeof (value->data.num.d.buf)];
	u_char *flags = tmp + (sizeof (int) << 1);

	db_get_numeric_precision_and_scale (value, &precision, &scale, NULL, &is_float_numeric);
	memcpy (tmp, &precision, sizeof (int));
	memcpy (tmp + sizeof (int), &scale, sizeof (int));

	while (skip < (int) sizeof (value->data.num.d.buf) && digits[skip] == 0)
	  {
	    skip++;
	  }
	length = (int) sizeof (value->data.num.d.buf) - skip;

	*flags = 0x00;
	if (DB_VALUE_NUMERIC_IS_VALUE_NEGATIVE (value) && length > 0)
	  {
	    *flags |= UNLOAD_RAW_NUMERIC_NEGATIVE;
	  }
	if (is_float_numeric)
	  {
	    *flags |= UNLOAD_RAW_NUMERIC_FLOATING;
	  }
	flags[1] = (u_char) length;
	memcpy (tmp + UNLOAD_RAW_NUMERIC_HEADER_SIZE, digits + skip, length);

	CHECK_PRINT_ERROR (binary_print (tout, tmp, (int) UNLOAD_RAW_NUMERIC_HEADER_SIZE + length, type));
      }
      break;

    case DB_TYPE_JSON:
      json_body = db_get_json_raw_body (value);
      if (json_body == NULL)
	{
	  /* the allocation has set the error, which exit_on_error picks up */
	  goto exit_on_error;
	}

      /* the body is freed whether it is printed or not */
      error = binary_print (tout, (u_char *) json_body, strlen (json_body), type);
      db_private_free_and_init (NULL, json_body);
      if (error != NO_ERROR)
	{
	  goto exit_on_error;
	}
      break;

    default:
      /*
       * A collection, an object and a LOB are written by process_value (), and the rest are internal or
       * method argument types no column holds.
       * A type that gets here anyway has no binary form yet, and writing nothing for it would leave a row
       * loaddb rejects with no word from unloaddb, so it fails here.
       */
      assert (false);
      fprintf (stderr, "error: a value of %s type cannot be written in binary data format.\n", db_get_type_name (type));
      fflush (stderr);
      error = ER_FAILED;
      goto exit_on_error;
    }

exit_on_end:
  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  goto exit_on_end;
}

/*
 * desc_value_print - Print a description of the given value.
 *    return: void
 *    output_ctx(in): output context
 *    value(in): value container
 * Note:
 *    This is based on db_value_print() but has extensions for the
 *    handling of set descriptors, and ELO's used by the desc_ module.
 *    String printing is also hacked for "unprintable" characters.
 */
void
desc_value_print (print_output & output_ctx, DB_VALUE * value)
{
  /*
   * This function is called only when outputting schema-related information in unloaddb. 
   * It is not called during data object export.
   */
  switch (DB_VALUE_TYPE (value))
    {
    case DB_TYPE_SET:
    case DB_TYPE_MULTISET:
    case DB_TYPE_SEQUENCE:
      print_set (output_ctx, db_get_set (value));
      break;
    case DB_TYPE_BFILE:
    case DB_TYPE_CFILE:
      fprintf (stderr, "%s", msgcat_message (MSGCAT_CATALOG_UTILS, MSGCAT_UTIL_SET_MIGDB, MIGDB_MSG_CANT_PRINT_ELO));
      break;
    default:
      db_print_value (output_ctx, value);
      break;
    }
}

static int
text_print_buffer (TEXT_OUTPUT * tout, const char *buf, int buflen)
{
  int error = NO_ERROR;
  if (buflen > 0)
    {
      int tlen = 0;
      int size = tout->tail_ptr->iosize - tout->tail_ptr->count;	/* free space size */
      assert (buf != NULL);

      while (buflen >= size)
	{
	  memcpy (tout->tail_ptr->ptr, buf + tlen, size);
	  *(tout->tail_ptr->ptr + size) = '\0';	/* Null terminate */
	  tout->tail_ptr->ptr += size;
	  tout->tail_ptr->count += size;
	  buflen -= size;
	  tlen += size;
	  CHECK_PRINT_ERROR (get_text_output_mem (tout, buflen));
	  size = tout->tail_ptr->iosize;
	}

      if (buflen > 0)
	{
	  memcpy (tout->tail_ptr->ptr, buf + tlen, buflen);
	  *(tout->tail_ptr->ptr + buflen) = '\0';	/* Null terminate */

	  tout->tail_ptr->ptr += buflen;
	  tout->tail_ptr->count += buflen;
	}
    }

  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;

}


/*
 * text_print - print formatted text to TEXT_OUTPUT
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): TEXT_OUTPUT
 *    buf(in): source buffer
 *    buflen(in): length of buffer
 *    fmt(in): format string
 *    ...(in): arguments
 */
int
text_print (TEXT_OUTPUT * tout, const char *buf, int buflen, char const *fmt, ...)
{
  int error = NO_ERROR;
  va_list ap;
  assert (buflen >= 0);

  if (tout->tail_ptr == NULL)
    {
      assert (tout->head_ptr == NULL);
      CHECK_PRINT_ERROR (get_text_output_mem (tout, ((buflen > 0) ? buflen : -1)));
    }

  if (buflen > 0)
    {
      CHECK_PRINT_ERROR (text_print_buffer (tout, buf, buflen));
    }
  else
    {
      int nbytes, size;

      size = tout->tail_ptr->iosize - tout->tail_ptr->count;	/* free space size */

      va_start (ap, fmt);
      nbytes = vsnprintf (tout->tail_ptr->ptr, size, fmt, ap);
      va_end (ap);

      if (nbytes < 0)
	return ER_FAILED;

      if (nbytes >= size)
	{
	  CHECK_PRINT_ERROR (get_text_output_mem (tout, nbytes));
	  size = tout->tail_ptr->iosize;
	  va_start (ap, fmt);
	  nbytes = vsnprintf (tout->tail_ptr->ptr, size, fmt, ap);
	  va_end (ap);
	  if (nbytes < 0)
	    return ER_FAILED;
	}

      assert (nbytes < size);
      tout->tail_ptr->ptr += nbytes;
      tout->tail_ptr->count += nbytes;
    }

  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;
}

int
binary_reserve_row_size (TEXT_OUTPUT * tout, TEXT_BUFFER_BLK ** rec_blk, char **rec_size_ptr)
{
  int error = NO_ERROR;
  const BIN_REC_SIZE_TYPE rec_sz = BIN_END_OF_RECORDS;

  /* the size field is back patched later on, it must not be split over two blocks */
  if (tout->tail_ptr == NULL || (tout->tail_ptr->iosize - tout->tail_ptr->count) < (int) sizeof (rec_sz))
    {
      CHECK_PRINT_ERROR (get_text_output_mem (tout, (int) sizeof (rec_sz)));
    }

  *rec_blk = tout->tail_ptr;
  *rec_size_ptr = tout->tail_ptr->ptr;

  CHECK_PRINT_ERROR (text_print_buffer (tout, (char *) &rec_sz, (int) sizeof (rec_sz)));

  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;
}

/*
 * binary_discard_row - take a row of a binary section back out of TEXT_OUTPUT
 *    return: void
 *    tout(in/out): TEXT_OUTPUT the row was written to
 *    rec_blk(in): block holding the size field of the row, see binary_reserve_row_size ()
 *    rec_size_ptr(in): the size field
 *
 * Note: the bytes of the row are all still in tout, a row is handed to the writer only once it is complete
 *       (text_print_request_flush () in process_object ()). What follows the size field is dropped and the
 *       blocks the row went on to are released.
 */
static void
binary_discard_row (TEXT_OUTPUT * tout, TEXT_BUFFER_BLK * rec_blk, char *rec_size_ptr)
{
  TEXT_BUFFER_BLK *next = rec_blk->next;

  while (next != NULL)
    {
      TEXT_BUFFER_BLK *tp = next;

      next = tp->next;
      c_text_buf_mgr.release_text_buffer (tp);
    }

  rec_blk->next = NULL;
  rec_blk->ptr = rec_size_ptr;
  rec_blk->count = (int) (rec_size_ptr - rec_blk->buffer);
  tout->tail_ptr = rec_blk;
}

/*
 * binary_max_record_size - the largest row the binary section being written can hold
 *    return: BIN_MAX_RECORD_SIZE, or BIN_MAX_COMPRESSED_RECORD_SIZE for a compressed section, whose row has to fit in
 *            a block LZ4 can compress
 */
int64_t
binary_max_record_size (void)
{
  return (g_data_format == OBJECT_FORMAT_BINARY_COMPRESSED) ? BIN_MAX_COMPRESSED_RECORD_SIZE : BIN_MAX_RECORD_SIZE;
}

/*
 * binary_fill_row_size - write the size of a complete row of a binary section into its size field
 *    return: NO_ERROR, or ER_FAILED when the row is larger than the size field can describe
 *    tout(in/out): TEXT_OUTPUT the row was written to
 *    rec_blk(in): block holding the size field, see binary_reserve_row_size ()
 *    rec_size_ptr(in/out): the size field
 *    row_size(out): size of the row, the size field excluded
 *
 * Note: The size field is set to BIN_END_OF_RECORDS until it's filled, which ends the section early.
 *       If a row has an error, unloaddb drops it from the output instead of leaving it behind, 
 *       because leaving it would cut the section short.
 */
int
binary_fill_row_size (TEXT_OUTPUT * tout, TEXT_BUFFER_BLK * rec_blk, char *rec_size_ptr, int64_t * row_size)
{
  TEXT_BUFFER_BLK *ptr;
  int64_t length;
  BIN_REC_SIZE_TYPE size_field;

  assert (rec_size_ptr != NULL && rec_blk != NULL);

  /* counted in 64 bits, a row is made of values of up to 1GB each and can go past what the field holds */
  length = (int64_t) (rec_blk->ptr - rec_size_ptr) - (int64_t) sizeof (BIN_REC_SIZE_TYPE);
  for (ptr = rec_blk->next; ptr != NULL; ptr = ptr->next)
    {
      length += ptr->count;
    }

  *row_size = length;

  if (length > binary_max_record_size ())
    {
      binary_discard_row (tout, rec_blk, rec_size_ptr);
      return ER_FAILED;
    }

  /* a row has a column at least, so its size is never the end of records marker */
  assert (length > BIN_END_OF_RECORDS);

  size_field = (BIN_REC_SIZE_TYPE) length;
  memcpy (rec_size_ptr, &size_field, sizeof (BIN_REC_SIZE_TYPE));

  return NO_ERROR;
}

/*
 * binary_print_header - print the header of one column of a binary section row
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): TEXT_OUTPUT
 *    is_null(in): the column is NULL
 *    buf_size(in): number of data bytes which follow the header
 *    type(in): type of the value
 *
 * Note: a column is [varint64 (size + 1)][type, 1 byte][size bytes of data]. One is added to the
 *       size to tell an empty string from NULL, and a NULL column is a single 0x00 byte without a
 *       type byte. The reader is binary_row_reader in src/loaddb/load_common.cpp.
 */
static int
binary_print_header (TEXT_OUTPUT * tout, bool is_null, int buf_size, DB_TYPE type)
{
  int error = NO_ERROR;
  int header_bytes = 0;
  u_char column_header[13];	// varint64(10) + type(1) + safety(2)

  if (is_null)
    {
      assert (buf_size == 0);
      column_header[0] = 0;
      header_bytes = 1;
    }
  else
    {
      int64_t tlen = (int64_t) buf_size + 1;
      assert (buf_size >= 0);
      header_bytes = encode_varint64 (tlen, column_header);
      column_header[header_bytes++] = (u_char) type;
    }

  if (tout->tail_ptr == NULL)
    {
      assert (tout->head_ptr == NULL);
      CHECK_PRINT_ERROR (get_text_output_mem (tout, buf_size + header_bytes));
    }

  CHECK_PRINT_ERROR (text_print_buffer (tout, (char *) column_header, header_bytes));

  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;
}

/*
 * binary_print - print one column of a binary section row
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): TEXT_OUTPUT
 *    buf(in): data of the column, NULL for a NULL value
 *    buf_size(in): size of the data
 *    type(in): type of the value
 */
int
binary_print (TEXT_OUTPUT * tout, const u_char * buf, int buf_size, DB_TYPE type)
{
  int error = NO_ERROR;

  CHECK_PRINT_ERROR (binary_print_header (tout, (buf == NULL), buf_size, type));
  CHECK_PRINT_ERROR (text_print_buffer (tout, (char *) buf, buf_size));

  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;
}

/*
 * binary_print_bit - print a BIT or VARBIT column of a binary section row
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): TEXT_OUTPUT
 *    bits(in): the bytes holding the bits
 *    bit_length(in): length of the value in bits
 *    type(in): DB_TYPE_BIT or DB_TYPE_VARBIT
 *
 * Note: the length in bits cannot be told from the number of bytes, so it leads the data:
 *       [int bit length][(bit length + 7) / 8 bytes]
 */
static int
binary_print_bit (TEXT_OUTPUT * tout, const u_char * bits, int bit_length, DB_TYPE type)
{
  int error = NO_ERROR;
  int byte_size = (bit_length + 7) / 8;

  CHECK_PRINT_ERROR (binary_print_header (tout, false, (int) UNLOAD_RAW_BIT_LENGTH_SIZE + byte_size, type));
  CHECK_PRINT_ERROR (text_print_buffer (tout, (const char *) &bit_length, (int) UNLOAD_RAW_BIT_LENGTH_SIZE));
  CHECK_PRINT_ERROR (text_print_buffer (tout, (const char *) bits, byte_size));

  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;
}

/*
 * binary_print_tz - print a TIMESTAMPTZ or DATETIMETZ column of a binary section row
 *    return: NO_ERROR if successful, error code otherwise
 *    tout(out): TEXT_OUTPUT
 *    value(in): the value
 *    type(in): DB_TYPE_TIMESTAMPTZ or DB_TYPE_DATETIMETZ
 *
 * Note: a value of an offset TZ_ID is written as it is, one of a geographic TZ_ID as the text
 *       form writes it. See UNLOAD_RAW_TZ_RAW for why.
 */
static int
binary_print_tz (TEXT_OUTPUT * tout, DB_VALUE * value, DB_TYPE type)
{
  int error = NO_ERROR;
  u_char tmp[1 + UNLOAD_RAW_TZ_TEXT_MAX];
  int size = 1;
  DB_TIMESTAMPTZ *ts_tz = NULL;
  DB_DATETIMETZ *dt_tz = NULL;
  const TZ_ID *tz_id;
  TZ_REGION region;

  assert (type == DB_TYPE_TIMESTAMPTZ || type == DB_TYPE_DATETIMETZ);

  if (type == DB_TYPE_TIMESTAMPTZ)
    {
      ts_tz = db_get_timestamptz (value);
      tz_id = &ts_tz->tz_id;
    }
  else
    {
      dt_tz = db_get_datetimetz (value);
      tz_id = &dt_tz->tz_id;
    }

  /* decodes the bits of the TZ_ID only, without looking into the timezone library */
  tz_id_to_region (tz_id, &region);

  if (region.type == TZ_REGION_OFFSET)
    {
      tmp[0] = UNLOAD_RAW_TZ_RAW;
      if (ts_tz != NULL)
	{
	  memcpy (tmp + size, &ts_tz->timestamp, sizeof (DB_TIMESTAMP));
	  size += sizeof (DB_TIMESTAMP);
	}
      else
	{
	  memcpy (tmp + size, &dt_tz->datetime.date, sizeof (unsigned int));
	  size += sizeof (unsigned int);
	  memcpy (tmp + size, &dt_tz->datetime.time, sizeof (unsigned int));
	  size += sizeof (unsigned int);
	}
      memcpy (tmp + size, tz_id, sizeof (TZ_ID));
      size += sizeof (TZ_ID);
    }
  else
    {
      /* the text form of the value, without the quotes and the type name around it */
      tmp[0] = UNLOAD_RAW_TZ_TEXT;
      if (ts_tz != NULL)
	{
	  size += db_timestamptz_to_string ((char *) tmp + 1, UNLOAD_RAW_TZ_TEXT_MAX, &ts_tz->timestamp, tz_id);
	}
      else
	{
	  size += db_datetimetz_to_string ((char *) tmp + 1, UNLOAD_RAW_TZ_TEXT_MAX, &dt_tz->datetime, tz_id);
	}
    }

  CHECK_PRINT_ERROR (binary_print (tout, tmp, size, type));

  return error;
exit_on_error:
  CHECK_EXIT_ERROR (error);
  return error;
}

/*
 * binary_compress_output - turn the rows a TEXT_OUTPUT has gathered into the blocks of OBJECT_FORMAT_BINARY_COMPRESSED
 *    return: NO_ERROR, or an error code when no memory is left
 *    head(in): the blocks of the TEXT_OUTPUT, whole rows of OBJECT_FORMAT_BINARY ([uint32 row size][row]) only.
 *              They are released whatever the outcome.
 *    compressed(out): one block holding the compressed blocks, see BIN_BLOCK_HEADER_SIZE
 *
 * Note: a row can go on over several blocks of the TEXT_OUTPUT, so the rows are first gathered in one buffer when
 *       there is more than one block, LZ4 takes its input in one piece. Then the rows are cut into blocks of about
 *       BIN_BLOCK_RAW_SIZE on row boundaries and each one is compressed on its own.
 *
 *       It runs in the thread which made the rows, an extractor thread when there are several of them, so the
 *       compression is shared out between those threads as the conversion of the values is.
 */
static int
binary_compress_output (TEXT_BUFFER_BLK * head, TEXT_BUFFER_BLK ** compressed)
{
  int error = NO_ERROR;
  TEXT_BUFFER_BLK *tp, *out = NULL;
  char *raw = NULL, *gathered = NULL;
  int64_t raw_size = 0, out_size = 0, pos, block_start, block_rows;
  BIN_BLOCK_SIZE_TYPE header[4];

  *compressed = NULL;

  for (tp = head; tp != NULL; tp = tp->next)
    {
      raw_size += tp->count;
    }

  if (head->next == NULL)
    {
      raw = head->buffer;
    }
  else
    {
      gathered = (char *) malloc ((size_t) raw_size);
      if (gathered == NULL)
	{
	  er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_OUT_OF_VIRTUAL_MEMORY, 1, (size_t) raw_size);
	  error = ER_OUT_OF_VIRTUAL_MEMORY;
	  goto end;
	}

      pos = 0;
      for (tp = head; tp != NULL; tp = tp->next)
	{
	  memcpy (gathered + pos, tp->buffer, tp->count);
	  pos += tp->count;
	}
      raw = gathered;
    }

  /*
   * The largest the blocks can come to, LZ4_compressBound () (n + n / 255 + 16) of each block with its header. A block
   * is cut before BIN_BLOCK_RAW_SIZE only in front of a row that would take it past BIN_MAX_BLOCK_RAW_SIZE, which can
   * happen once in what a TEXT_OUTPUT gathers, so there are at most raw_size / BIN_BLOCK_RAW_SIZE + 2 blocks. Should
   * LZ4 still not fit what is left, it returns 0 and the block is stored as it is, which always fits.
   */
  out_size = raw_size + raw_size / 255 + (raw_size / BIN_BLOCK_RAW_SIZE + 2) * (BIN_BLOCK_HEADER_SIZE + 16);
  if (out_size > INT_MAX)
    {
      /* a row is at most BIN_MAX_COMPRESSED_RECORD_SIZE, the rows a TEXT_OUTPUT gathers do not get near this */
      assert (false);
      error = ER_FAILED;
      goto end;
    }

  out = c_text_buf_mgr.get_text_buffer ((int) out_size);
  if (out == NULL)
    {
      error = ER_FAILED;
      goto end;
    }

  pos = 0;
  while (pos < raw_size)
    {
      int stored_size;
      char *dest;

      /*
       * Gather whole rows until BIN_BLOCK_RAW_SIZE is reached, and one row at least. A row which would take the block
       * past what LZ4 takes in starts a block of its own.
       */
      block_start = pos;
      block_rows = 0;
      while (pos < raw_size && (block_rows == 0 || pos - block_start < BIN_BLOCK_RAW_SIZE))
	{
	  BIN_REC_SIZE_TYPE rec_size;
	  int64_t rec_end;

	  assert (pos + (int64_t) sizeof (rec_size) <= raw_size);
	  memcpy (&rec_size, raw + pos, sizeof (rec_size));
	  rec_end = pos + (int64_t) sizeof (rec_size) + rec_size;
	  assert (rec_end <= raw_size);

	  if (block_rows > 0 && rec_end - block_start > BIN_MAX_BLOCK_RAW_SIZE)
	    {
	      break;
	    }

	  pos = rec_end;
	  block_rows++;
	}

      assert (pos - block_start <= BIN_MAX_BLOCK_RAW_SIZE);

      dest = out->ptr + BIN_BLOCK_HEADER_SIZE;
      stored_size =
	cubcompress::compress < cubcompress::LZ4 > (raw + block_start, (int) (pos - block_start), dest,
						    out->iosize - out->count - (int) BIN_BLOCK_HEADER_SIZE);
      if (stored_size <= 0 || stored_size >= pos - block_start)
	{
	  /* LZ4 could not make the block smaller, it is stored as it is */
	  stored_size = (int) (pos - block_start);
	  memcpy (dest, raw + block_start, stored_size);
	}

      header[0] = (BIN_BLOCK_SIZE_TYPE) stored_size;
      header[1] = (BIN_BLOCK_SIZE_TYPE) (pos - block_start);
      header[2] = (BIN_BLOCK_SIZE_TYPE) block_rows;
      /* of the raw bytes, which the reader has once it decompressed the block; 0 in a build for Windows */
      header[3] = binary_block_checksum (raw + block_start, (size_t) (pos - block_start));
      memcpy (out->ptr, header, BIN_BLOCK_HEADER_SIZE);

      out->ptr += BIN_BLOCK_HEADER_SIZE + stored_size;
      out->count += (int) BIN_BLOCK_HEADER_SIZE + stored_size;
      assert (out->count <= out->iosize);
    }

  *compressed = out;
  out = NULL;

end:
  while (head != NULL)
    {
      tp = head;
      head = head->next;
      c_text_buf_mgr.release_text_buffer (tp);
    }

  if (out != NULL)
    {
      c_text_buf_mgr.release_text_buffer (out);
    }

  if (gathered != NULL)
    {
      free_and_init (gathered);
    }

  return error;
}

int
text_print_request_flush (TEXT_OUTPUT * tout, bool force)
{
  TEXT_BUFFER_BLK *tp, *head;

  if (tout == NULL || tout->head_ptr == NULL)
    {
      return NO_ERROR;
    }

  head = tout->head_ptr;
  if (head->count <= 0)
    {
      // empty block
      while (head)
	{
	  tp = head;
	  head = head->next;
	  c_text_buf_mgr.release_text_buffer (tp);
	}

      tout->head_ptr = NULL;
      tout->tail_ptr = NULL;
      tout->record_cnt = 0;
      return NO_ERROR;
    }

  /*
   * The rows of a compressed section are gathered until they are worth a write, as with several threads, and not
   * written one by one: they are compressed in blocks of BIN_BLOCK_RAW_SIZE, see binary_compress_output ().
   */
  bool compress = (g_data_format == OBJECT_FORMAT_BINARY_COMPRESSED);

  if (!g_multi_thread_mode && g_fd_handle != INVALID_FILE_NO && !compress)
    {
      tout->head_ptr = NULL;
      tout->tail_ptr = NULL;
      tout->record_cnt = 0;
      return write_object_file (head);
    }

  int flag = 0;

  tout->record_cnt++;
  if (force || head->next || ((head->iosize - head->count) < (((double) head->count / tout->record_cnt) * 1.5)))
    {
      if (compress)
	{
	  int error;

	  /* the blocks of tout are released either way */
	  tout->head_ptr = NULL;
	  tout->tail_ptr = NULL;
	  tout->record_cnt = 0;

	  error = binary_compress_output (head, &head);
	  if (error != NO_ERROR)
	    {
	      return error;
	    }

	  if (!g_multi_thread_mode && g_fd_handle != INVALID_FILE_NO)
	    {
	      return write_object_file (head);
	    }
	}

      do
	{
	  if (c_write_blk_queue.enqueue (head))
	    {
	      break;
	    }

	  if (flag == 0)
	    {
	      TIMER_BEGIN ((g_sampling_records >= 0), &(g_thr_param[tout->ref_thread_param_idx].wi_add_Q));
	      flag++;
	    }

	  c_write_blk_queue.wait_not_full ();
	  if (error_occurred)
	    {
	      if (compress)
		{
		  /* no longer held by tout */
		  c_text_buf_mgr.release_text_buffer (head);
		}
	      return ER_FAILED;
	    }
	}
      while (true);
      if (flag)
	{
	  TIMER_END ((g_sampling_records >= 0), &(g_thr_param[tout->ref_thread_param_idx].wi_add_Q));
	}

      tout->head_ptr = NULL;
      tout->tail_ptr = NULL;
      tout->record_cnt = 0;
    }

  return NO_ERROR;
}

/*
 * write_object_file - write a list of blocks to the object file and give the blocks back
 *    return: NO_ERROR, or ER_IO_WRITE
 *    head(in): the blocks
 */
static int
write_object_file (TEXT_BUFFER_BLK * head)
{
  TEXT_BUFFER_BLK *tp;
  int error = NO_ERROR;

  TIMER_BEGIN ((g_sampling_records >= 0), &wi_write_file);
  /* every block is given back, also after a failed write; nothing more is written then */
  for (tp = head; tp != NULL; tp = head)
    {
      head = tp->next;
      if (error == NO_ERROR && tp->count > 0)
	{
	  error = write_object_file_bytes (tp->buffer, tp->count);
	}

      c_text_buf_mgr.release_text_buffer (tp);
    }
  TIMER_END ((g_sampling_records >= 0), &wi_write_file);

  return error;
}

/*
 * write_object_file_bytes - write bytes to the object file
 *    return: NO_ERROR, or ER_IO_WRITE after telling which file and why
 *    buf(in): the bytes
 *    len(in): how many
 *
 * Note: a write can take part of the bytes, and one a signal breaks off is tried again. It runs in the writer thread
 *       as well as in the main thread.
 */
int
write_object_file_bytes (const char *buf, int len)
{
#if defined (SERVER_MODE)
  /* the tool's own host's file when the tool is another host's: util_server_write () writes it all or fails */
  if (util_server_write (g_fd_handle, buf, len) != len)
    {
      /* the newline ends a progress line of -v on the screen; the utility log takes the message alone */
      fprintf (stderr, "\n");
      PRINT_AND_LOG_ERR_MSG ("%s: %s.\n", g_fd_name, strerror (errno));
      fflush (stderr);
      return ER_IO_WRITE;
    }

  return NO_ERROR;
#else
  while (len > 0)
    {
      int nbytes = (int) write (g_fd_handle, buf, len);

      if (nbytes < 0)
	{
	  if (errno == EINTR)
	    {
	      continue;
	    }

	  const char *cause = strerror (errno);

	  /* the newline ends a progress line of -v on the screen; the utility log takes the message alone */
	  fprintf (stderr, "\n");
	  PRINT_AND_LOG_ERR_MSG ("%s: %s.\n", g_fd_name, cause);
	  fflush (stderr);
	  return ER_IO_WRITE;
	}

      buf += nbytes;
      len -= nbytes;
    }

  return NO_ERROR;
#endif
}

#if !defined(WINDOWS)
void
timespec_diff (struct timespec *start, struct timespec *end, struct timespec *diff)
{
  diff->tv_sec = end->tv_sec - start->tv_sec;
  diff->tv_nsec = end->tv_nsec - start->tv_nsec;
  if (diff->tv_nsec < 0)
    {
      diff->tv_sec--;
      diff->tv_nsec += NANO_PREC_VAL;
    }
}

void
timespec_accumulate (struct timespec *ts_sum, struct timespec *ts_start)
{
  struct timespec te, tdiff;

  clock_gettime (CLOCK_MONOTONIC /* CLOCK_REALTIME */ , &te);
  timespec_diff (ts_start, &te, &tdiff);

  ts_sum->tv_sec += tdiff.tv_sec;
  ts_sum->tv_nsec += tdiff.tv_nsec;
  while (ts_sum->tv_nsec >= NANO_PREC_VAL)
    {
      ts_sum->tv_sec++;
      ts_sum->tv_nsec -= NANO_PREC_VAL;
    }
}

void
timespec_addup (struct timespec *ts_sum, struct timespec *ts_add)
{
  ts_sum->tv_sec += ts_add->tv_sec;
  ts_sum->tv_nsec += ts_add->tv_nsec;
  while (ts_sum->tv_nsec >= NANO_PREC_VAL)
    {
      ts_sum->tv_sec++;
      ts_sum->tv_nsec -= NANO_PREC_VAL;
    }
}

void
print_message_with_time (FILE * fp, const char *msg)
{
  struct timespec specific_time;
  struct tm *now;

  if (fp == NULL)
    {
      return;
    }

  clock_gettime (CLOCK_REALTIME, &specific_time);
  now = localtime (&specific_time.tv_sec);

  fprintf (fp, "time: %04d/%02d/%02d %02d:%02d:%02d.%09ld, %s\n", 1900 + now->tm_year,
	   now->tm_mon + 1, now->tm_mday, now->tm_hour, now->tm_min, now->tm_sec, specific_time.tv_nsec,
	   (msg ? msg : ""));
}
#endif
