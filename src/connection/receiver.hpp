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
 * receiver.hpp
 */

#ifndef _CONNECTION_RECEIVER_HPP_
#define _CONNECTION_RECEIVER_HPP_

#include "connection_statistics.hpp"
#include "span.hpp"
#include "buffer.hpp"
#include "DMRBMemoryPool.hpp"
#include "memory_segment.h"
#include "memory_private_allocator.hpp"

#include <cstring>
#include <mutex>
#include <sys/socket.h>
#include <sys/epoll.h>
#include <fcntl.h>

namespace cubconn
{
  class receiver
  {
    private:
      enum class state
      {
	Recv,
	RecvSizeInTmp,
	RecvInAllocated,

	ParseSize,
	ParseSizeInTmp
      };

    public:
      receiver (std::size_t capacity, statistics::metrics<statistics::context> *stats);
      receiver ();
      ~receiver ();

      bool prepare ();
      void reset ();

      /* has_transaction: the client has one, which it would lose if its request found no memory at the limit */
      result drain (int fd, bool has_transaction, size_t limit = 0);
      /* counts into stats, not the context's: the worker copies the context's without the receiver lock */
      result drain (int fd, bool has_transaction, size_t limit, statistics::metrics<statistics::context> *stats);
      bool try_release (std::byte *ptr);
      void release (std::byte *ptr);

      cubmem::vector<cubbase::span<std::byte>> *get_result ();

    private:
      statistics::metrics<statistics::context> *m_stats;

      std::mutex m_mutex;

      state m_state;
      cubbase::DMRBMemoryPool m_buf;

      std::size_t m_received;
      std::size_t m_size;
      std::byte *m_bufptr;
      std::size_t m_bufsize;

      int m_tmpsize;
      bool m_has_transaction { false };

      /* allocated from heap */
      cubmem::vector<std::byte *> m_allocated { shmem_heap_id_unlimited (SHMEM_ID_COMM_BUF) };

      /* output */
      cubmem::vector<cubbase::span<std::byte>> m_result { shmem_heap_id_unlimited (SHMEM_ID_COMM_BUF) };

      result to_result (ssize_t bytes, int errid);

      void parse_packet (bool is_buffer);
      std::byte *allocate_request (size_t size);

      result receive_in_allocated (int fd, size_t &consumption, size_t limit);

      result parse_size_in_tmpsize (size_t consumption, size_t limit);
      result receive_in_tmpsize (int fd, size_t &consumption);

      result parse_size (size_t consumption, size_t limit);
      result receive (int fd, size_t &consumption, size_t limit);

      void release_unlocked (std::byte *ptr);
  };
}

#endif
