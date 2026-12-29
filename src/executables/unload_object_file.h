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
 * unload_object_file.h:
 */
#ifndef _LOAD_OBJECT_THREADING_H_
#define _LOAD_OBJECT_THREADING_H_


class print_output;

#define INVALID_FILE_NO  (-1)


#include <string>
#include <thread>
#include <vector>
#define YIELD_THREAD()   std::this_thread::yield ()
//#define YIELD_THREAD()   usleep (10)

#define CHECK_PRINT_ERROR(print_fnc)            \
  do {                                          \
    if ((error = print_fnc) != NO_ERROR)        \
      goto exit_on_error;                       \
  } while (0)

#define CHECK_EXIT_ERROR(e)                     \
  do {                                          \
    if ((e) == NO_ERROR) {                      \
      if (((e) = er_errid()) == NO_ERROR)       \
        (e) = ER_GENERIC_ERROR;                 \
    }                                           \
  } while (0)


#if defined(WINDOWS)
/* no timers: only so that a timer can be passed around */
typedef struct _waiting_info
{
  int unused;
} S_WAITING_INFO;

#define TIMER_CLEAR(pwi)
#define TIMER_BEGIN(flag, pwi)
#define TIMER_END(flag, pwi)
#define PRINT_MESSAGE_WITH_TIME(fp, msg)
#else
typedef struct _waiting_info
{
  struct timespec ts_beging;
  struct timespec ts_wait_sum;
  int64_t cnt;
} S_WAITING_INFO;

#define TIMER_CLEAR(pwi)       memset((pwi), 0x00, sizeof(S_WAITING_INFO))
#define TIMER_BEGIN(flag, pwi) if((flag)) clock_gettime (CLOCK_MONOTONIC /* CLOCK_REALTIME */, &((pwi)->ts_beging))
#define TIMER_END(flag, pwi)   do {                                             \
    if((flag))  {                                                               \
         timespec_accumulate (&((pwi)->ts_wait_sum), &((pwi)->ts_beging));      \
         (pwi)->cnt++;                                                          \
      }                                                                         \
  } while(0);
#define NANO_PREC_VAL  (1000000000L)

extern void timespec_diff (struct timespec *start, struct timespec *end, struct timespec *diff);
extern void timespec_accumulate (struct timespec *ts_sum, struct timespec *ts_start);
extern void timespec_addup (struct timespec *ts_sum, struct timespec *ts_add);
extern void print_message_with_time (FILE * fp, const char *msg);

#define PRINT_MESSAGE_WITH_TIME(fp, msg)  print_message_with_time((fp), (msg))
#endif

typedef struct text_buffer_block TEXT_BUFFER_BLK;
struct text_buffer_block
{
  char *buffer;			/* pointer to the buffer */
  char *ptr;			/* pointer to the next byte to buffer when writing */
  int iosize;			/* optimal I/O pagesize for device */
  int count;			/* number of current buffered bytes */
  TEXT_BUFFER_BLK *next;
};

typedef struct text_output
{
  int ref_thread_param_idx;
  int record_cnt;
  TEXT_BUFFER_BLK *head_ptr;
  TEXT_BUFFER_BLK *tail_ptr;
} TEXT_OUTPUT;

typedef struct _unloaddb_thread_param
{
  int thread_idx;
  pthread_t tid;

#if !defined(WINDOWS)
  S_WAITING_INFO wi_get_list;
  S_WAITING_INFO wi_add_Q;

  S_WAITING_INFO wi_to_obj_str[2];
#endif
  TEXT_OUTPUT text_output;
} UNLD_THR_PARAM;

extern bool init_queue_n_list_for_object_file (int q_size, int blk_size);

extern int flushing_write_blk_queue ();
extern void wait_write_blk_queue (const volatile bool * stop);
extern void wake_up_write_blk_queue ();
extern void discard_write_blk_queue ();
extern int write_object_file_bytes (const char *buf, int len);

extern int desc_value_special_fprint (TEXT_OUTPUT * tout, DB_VALUE * value);
extern int desc_value_special_fprint_binary (TEXT_OUTPUT * tout, DB_VALUE * value);
extern void desc_value_print (print_output & output_ctx, DB_VALUE * value);
extern int text_print (TEXT_OUTPUT * tout, const char *buf, int buflen, char const *fmt, ...);
extern int binary_print (TEXT_OUTPUT * tout, const u_char * buf, int buflen, DB_TYPE type);
extern int binary_reserve_row_size (TEXT_OUTPUT * tout, TEXT_BUFFER_BLK ** rec_blk, char **rec_size_ptr);
extern int64_t binary_max_record_size (void);
extern int binary_fill_row_size (TEXT_OUTPUT * tout, TEXT_BUFFER_BLK * rec_blk, char *rec_size_ptr, int64_t * row_size);
extern int text_print_request_flush (TEXT_OUTPUT * tout, bool force);
extern int internal_lob_unload_sidecar_open (const char *output_dirname, const char *output_prefix);
extern void internal_lob_unload_sidecar_close (void);
extern int internal_lob_unload_small_locator (DB_VALUE * value, const char **key, int *key_len);
/* *INDENT-OFF* */
extern void internal_lob_unload_read_ahead (const std::vector<std::string> & keys);
/* *INDENT-ON* */

/* as unloaddb.h: in the server what an unload keeps of this file is its run's structure */
#if defined (SERVER_MODE)
#if !defined (UNLD_VAR)
#define UNLD_VAR(decl)
#endif
#if !defined (UNLD_RUN_TLS)
#define UNLD_RUN_TLS thread_local __attribute__ ((tls_model ("initial-exec")))
#endif
// *INDENT-OFF*
struct unld_file_vars
{
  volatile bool error_occurred = false;
  int g_io_buffer_size = 4096;
  int g_fd_handle = -1;
  char g_fd_name[PATH_MAX] = { 0 };
  bool g_multi_thread_mode = false;
  UNLD_THR_PARAM *g_thr_param = NULL;
  int g_sampling_records = -1;
  S_WAITING_INFO wi_write_file;
  FILE *internal_lob_unload_fp = NULL;	/* the run's LOB sidecar, written by its threads under the lock */
  off_t internal_lob_unload_end = 0;	/* end of the last whole entry: a failed one is cut back to it */
  pthread_mutex_t internal_lob_unload_lock = PTHREAD_MUTEX_INITIALIZER;
};
// *INDENT-ON*
extern UNLD_RUN_TLS unld_file_vars *unld_File;
#define error_occurred (unld_File->error_occurred)
#define g_io_buffer_size (unld_File->g_io_buffer_size)
#define g_fd_handle (unld_File->g_fd_handle)
#define g_fd_name (unld_File->g_fd_name)
#define g_multi_thread_mode (unld_File->g_multi_thread_mode)
#define g_thr_param (unld_File->g_thr_param)
#define g_sampling_records (unld_File->g_sampling_records)
#define wi_write_file (unld_File->wi_write_file)
#define internal_lob_unload_fp (unld_File->internal_lob_unload_fp)
#define internal_lob_unload_end (unld_File->internal_lob_unload_end)
#define internal_lob_unload_lock (unld_File->internal_lob_unload_lock)
#elif !defined (UNLD_VAR)
#define UNLD_VAR(decl) decl
#endif

UNLD_VAR (extern volatile bool error_occurred);
UNLD_VAR (extern int g_sampling_records);
UNLD_VAR (extern int g_io_buffer_size);
UNLD_VAR (extern int g_fd_handle);
UNLD_VAR (extern char g_fd_name[PATH_MAX]);
UNLD_VAR (extern bool g_multi_thread_mode);
UNLD_VAR (extern UNLD_THR_PARAM * g_thr_param);

#endif // _LOAD_OBJECT_THREADING_H_
