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

#ifndef _NETWORK_CALLBACK_SR_HPP_
#define _NETWORK_CALLBACK_SR_HPP_

#include <queue>
#include <functional>

#include "error_code.h"
#include "thread_compat.hpp"
#include "mem_block.hpp" /* cubmem::block */
#include "packer.hpp" /* packing_packer */

// connection_defs.h
struct css_conn_entry;

//////////////////////////////////////////////////////////////////////////
// Packing data
//////////////////////////////////////////////////////////////////////////
template <typename ... Args>
cubmem::extensible_block pack_data (Args &&... args)
{
  packing_packer packer;
  cubmem::extensible_block eb;
  packer.set_buffer_and_pack_all (eb, std::forward<Args> (args)...);
  return eb;
}

template <typename ... Args>
cubmem::block pack_data_block (Args &&... args)
{
  packing_packer packer;
  cubmem::extensible_block eb;
  packer.set_buffer_and_pack_all (eb, std::forward<Args> (args)...);
  cubmem::block b (packer.get_current_size(), eb.release_ptr());
  return b;
}

//////////////////////////////////////////////////////////////////////////
// Send/Receive
//////////////////////////////////////////////////////////////////////////
using xs_callback_func = std::function <int (cubmem::block &)>;

int xs_callback_receive (cubthread::entry *thread_p, const xs_callback_func &func);
int xs_callback_send (cubthread::entry *thread_p, const cubmem::extensible_block &mem);
#if defined (SERVER_MODE)
/* through a callback channel (cubpl::callback_channel) */
int xs_channel_send (css_conn_entry *conn, unsigned int rid, const cubmem::extensible_block &mem);
int xs_channel_send_and_receive (cubthread::entry *thread_p, css_conn_entry *conn, unsigned int rid,
				 const xs_callback_func &func, const cubmem::extensible_block &mem);
#endif
void xs_callback_begin_wait (cubthread::entry *thread_p);
void xs_callback_end_wait (cubthread::entry *thread_p);

template <typename ... Args>
int xs_callback_send_args (cubthread::entry *thread_p, Args &&... args)
{
  const cubmem::extensible_block b = pack_data (std::forward<Args> (args)...);
  return xs_callback_send (thread_p, b);
}

/* the client must not request the server while handling this: the request would wait until the one sending this
 * next waits for the client or ends. CHANGE_RIGHTS (CBRD-27782) and ARG_PREPARE (VOBJ fixup) still may; the client
 * checks METHOD_REQUEST_END only */
template <typename ... Args>
int xs_callback_send_no_receive (cubthread::entry *thread_p, Args &&... args)
{
  return xs_callback_send_args (thread_p, std::forward<Args> (args)...);
}

template <typename ... Args>
int xs_callback_send_and_receive (cubthread::entry *thread_p, const xs_callback_func &func, Args &&... args)
{
  const cubmem::extensible_block b = pack_data (std::forward<Args> (args)...);
  int error_code;

  xs_callback_begin_wait (thread_p);
  error_code = xs_callback_send (thread_p, b);
  if (error_code == NO_ERROR)
    {
      error_code = xs_callback_receive (thread_p, func);
    }
  xs_callback_end_wait (thread_p);

  return error_code;
}

#endif // _NETWORK_CALLBACK_SR_HPP_
