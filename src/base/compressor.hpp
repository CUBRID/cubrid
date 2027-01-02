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

/*
 * compressor.hpp
 */

#ifndef _COMPRESSOR_HPP_
#define _COMPRESSOR_HPP_

#if !defined (WINDOWS)
/* LZ4_compress_fast_extState_fastReset (), which the static library has and the DLL of Windows does not export */
#define LZ4_STATIC_LINKING_ONLY
#endif
#include "lz4.h"
#include "error_manager.h"

#include <memory>
#include <variant>
#if !defined (WINDOWS)
#include <pthread.h>
#endif

namespace cubcompress
{
  struct LZ4 {};
  /* add here */

  /* options */
  struct lz4_options
  {
    /* accel must be a value between 1 and LZ4_ACCELERATION_MAX (usually 65537).  */
    /* trade-off: accel ≈ 1 = best compression ratio.				  */
    /*		  larger accel = higher throughput.				  */
    int accel = 1;
  };
  /* add here */

  using options = std::variant<lz4_options /*, add here */>;

  /* ---------------------------------------------------------------------------- */
  /* LZ4									  */
  /* ---------------------------------------------------------------------------- */
  struct LZ4ContextDeleter
  {
    void operator () (LZ4_stream_t *ctx) const noexcept
    {
      if (ctx)
	{
	  (void) LZ4_freeStream (ctx);
	}
    }
  };

#if defined (WINDOWS)
  inline LZ4_stream_t *lz4_stream ()
  {
    thread_local std::unique_ptr<LZ4_stream_t, LZ4ContextDeleter> context { nullptr };

    if (!context)
      {
	context.reset (LZ4_createStream ());
	if (!context)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 1, "failed to create LZ4 stream context");
	  }
      }
    return context.get ();
  }
#else
  struct lz4_stream_tls
  {
    inline static pthread_once_t once = PTHREAD_ONCE_INIT;
    inline static pthread_key_t key;
    inline static bool key_ready = false;

    static void destroy (void *ptr) noexcept
    {
      if (ptr != nullptr)
	{
	  (void) LZ4_freeStream (static_cast<LZ4_stream_t *> (ptr));
	}
    }

    static void init_key () noexcept
    {
      if (pthread_key_create (&key, destroy) == 0)
	{
	  key_ready = true;
	}
    }
  };

  /* Use pthread_key_t instead of thread_local unique_ptr to avoid __cxa_thread_atexit () -> operator new () in
   * cpp_runtime on first use inside RV/undo paths (asserts in optdebug and can throw std::bad_alloc in release). */
  inline LZ4_stream_t *lz4_stream ()
  {
    pthread_once (&lz4_stream_tls::once, lz4_stream_tls::init_key);
    if (!lz4_stream_tls::key_ready)
      {
	return nullptr;
      }
    LZ4_stream_t *ctx = static_cast<LZ4_stream_t *> (pthread_getspecific (lz4_stream_tls::key));
    if (ctx == nullptr)
      {
	ctx = LZ4_createStream ();
	if (ctx == nullptr)
	  {
	    er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 1, "failed to create LZ4 stream context");
	    return nullptr;
	  }
	if (pthread_setspecific (lz4_stream_tls::key, ctx) != 0)
	  {
	    (void) LZ4_freeStream (ctx);
	    return nullptr;
	  }
      }
    return ctx;
  }
#endif

  inline int lz4_bound (int size)
  {
    return LZ4_compressBound (size);
  }

  inline int lz4_compress (const char *src, char *dst, int src_size, int dst_capacity, int accel)
  {
    LZ4_stream_t *ctx;
    int compressed_size;

    ctx = lz4_stream ();
    if (!ctx)
      {
	/* failed to get lz4 stream (context) */
	return 0;
      }

#if defined (WINDOWS)
    LZ4_resetStream_fast (ctx);

    compressed_size = LZ4_compress_fast_extState (ctx, src, dst, src_size, dst_capacity, accel);
#else
    /* LZ4_compress_fast_extState () clears the whole state (16 KB) on every call, which costs more than compressing
     * a small block such as a log record. This one keeps the hash table while the entries of the earlier blocks
     * cannot be taken for those of this block, and clears it otherwise. The compressed bytes are the same. */
    compressed_size = LZ4_compress_fast_extState_fastReset (ctx, src, dst, src_size, dst_capacity, accel);
#endif
    if (compressed_size <= 0)
      {
	/* failed to compress */
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 1, "failed to compress with LZ4_compress_fast_extState");
      }
    return compressed_size;
  }

  inline int lz4_decompress (const char *src, char *dst, int compressed_size, int dst_capacity)
  {
    int decompressed_size;

    decompressed_size = LZ4_decompress_safe (src, dst, compressed_size, dst_capacity);
    if (decompressed_size < 0)
      {
	/* failed to decompress */
	er_set (ER_ERROR_SEVERITY, ARG_FILE_LINE, ER_GENERIC_ERROR, 1, "failed to decompress with LZ4_decompress_safe");
      }
    return decompressed_size;
  }

  /* ---------------------------------------------------------------------------- */
  /* interface									  */
  /* ---------------------------------------------------------------------------- */
  template <typename T>
  inline int bound (int size)
  {
    static_assert (std::is_same_v<T, LZ4>, "T must be LZ4");

    if constexpr (std::is_same<T, LZ4>::value)
      {
	return lz4_bound (size);
      }
    return -1;
  }

  template <typename T>
  inline int compress (const void *src, int src_size, void *dst, int dst_capacity, const options &option)
  {
    static_assert (std::is_same_v<T, LZ4>, "T must be LZ4");

    if constexpr (std::is_same<T, LZ4>::value)
      {
	if (auto *lz4_option = std::get_if<lz4_options> (&option))
	  {
	    return lz4_compress (static_cast<const char *> (src), static_cast<char *> (dst), src_size, dst_capacity,
				 lz4_option->accel);
	  }
      }
    return -1;
  }

  template <typename T>
  inline int compress (const void *src, int src_size, void *dst, int dst_capacity)
  {
    static_assert (std::is_same_v<T, LZ4>, "T must be LZ4");

    if constexpr (std::is_same<T, LZ4>::value)
      {
	lz4_options option;
	return compress<T> (src, src_size, dst, dst_capacity, option);
      }
    return -1;
  }

  template <typename T>
  inline int decompress (const void *src, int src_size, void *dst, int dst_capacity)
  {
    static_assert (std::is_same_v<T, LZ4>, "T must be LZ4");

    if constexpr (std::is_same<T, LZ4>::value)
      {
	return lz4_decompress (static_cast<const char *> (src), static_cast<char *> (dst), src_size, dst_capacity);
      }
    return -1;
  }
}

#endif
