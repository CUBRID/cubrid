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
 * test_error_context.cpp - the error levels of cuberr::context when a push finds no memory
 *
 * - a push does not throw, and gives a level of its own while a reserved one is free
 * - the pop that matches it restores the error of the caller, or keeps the new one, as after any other push
 * - with more failed pushes than reserved levels, each push still has its pop, and the errors below are not touched
 * - the levels keep their order when memory is available again
 */

#include "catch2/catch.hpp"

#include "error_context.hpp"
#include "error_code.h"
#include "error_manager.h"

#include <cstdlib>
#include <cstring>
#include <new>
#include <string>

namespace
{
  bool no_memory = false;
}

void *
operator new (std::size_t size)
{
  void *ptr = no_memory ? NULL : std::malloc (size == 0 ? 1 : size);

  if (ptr == NULL)
    {
      throw std::bad_alloc ();
    }
  return ptr;
}

void
operator delete (void *ptr) noexcept
{
  std::free (ptr);
}

void
operator delete (void *ptr, std::size_t) noexcept
{
  std::free (ptr);
}

/* the context logs only when it is asked to */
extern "C" void
_er_log_debug (const char *, const int, const char *, ...)
{
}

namespace
{
  /* longer than the buffer in the message, so that the level owns memory */
  const std::string LONG_TEXT (cuberr::ER_EMERGENCY_BUF_SIZE * 3, 'x');

  void
  set_error (cuberr::context &ctx, int err_id, const std::string &text)
  {
    cuberr::er_message &level = ctx.get_current_error_level ();

    level.set_error (err_id, ER_ERROR_SEVERITY, __FILE__, __LINE__);
    level.reserve_message_area (text.size () + 1);
    std::strcpy (level.msg_area, text.c_str ());
  }

  bool
  has_error (cuberr::context &ctx, int err_id, const std::string &text)
  {
    cuberr::er_message &level = ctx.get_current_error_level ();

    return level.err_id == err_id && text == level.msg_area;
  }

  bool
  push_without_memory (cuberr::context &ctx)
  {
    bool thrown = false;

    no_memory = true;
    try
      {
	ctx.push_error_stack ();
      }
    catch (...)
      {
	thrown = true;
      }
    no_memory = false;
    return !thrown;
  }

  /* what er_stack_pop_and_keep_error () does */
  void
  pop_and_keep_error (cuberr::context &ctx)
  {
    cuberr::er_message top (ctx.get_logging ());

    ctx.pop_error_stack (top);
    if (top.err_id != NO_ERROR)
      {
	top.swap (ctx.get_current_error_level ());
      }
  }
}

TEST_CASE ("the error context is created without memory", "[error_context]")
{
  bool thrown = false;

  no_memory = true;
  try
    {
      cuberr::context ctx;
    }
  catch (...)
    {
      thrown = true;
    }
  no_memory = false;

  REQUIRE_FALSE (thrown);
}

TEST_CASE ("a push without memory keeps the error of the caller", "[error_context]")
{
  cuberr::context ctx;
  const std::string text = GENERATE (std::string ("short"), LONG_TEXT);

  set_error (ctx, ER_INTERRUPTED, text);

  REQUIRE (push_without_memory (ctx));
  REQUIRE (ctx.has_error_stack ());
  REQUIRE (has_error (ctx, NO_ERROR, ""));

  SECTION ("the pop drops the new error")
  {
    set_error (ctx, ER_GENERIC_ERROR, LONG_TEXT + "y");
    ctx.pop_error_stack_and_destroy ();
    REQUIRE (has_error (ctx, ER_INTERRUPTED, text));
  }
  SECTION ("the pop keeps the new error")
  {
    set_error (ctx, ER_GENERIC_ERROR, LONG_TEXT + "y");
    pop_and_keep_error (ctx);
    REQUIRE (has_error (ctx, ER_GENERIC_ERROR, LONG_TEXT + "y"));
  }
  SECTION ("there is no new error to keep")
  {
    pop_and_keep_error (ctx);
    REQUIRE (has_error (ctx, ER_INTERRUPTED, text));
  }

  REQUIRE_FALSE (ctx.has_error_stack ());

  /* the reserved level is clean when it is used again */
  REQUIRE (push_without_memory (ctx));
  REQUIRE (has_error (ctx, NO_ERROR, ""));
  ctx.pop_error_stack_and_destroy ();
  REQUIRE_FALSE (ctx.has_error_stack ());
}

TEST_CASE ("nested pushes without memory keep the error of each level", "[error_context]")
{
  cuberr::context ctx;
  const int depth = (int) cuberr::ER_RESERVED_LEVELS;

  set_error (ctx, ER_INTERRUPTED, "level 0");
  for (int i = 1; i <= depth; i++)
    {
      REQUIRE (push_without_memory (ctx));
      REQUIRE (has_error (ctx, NO_ERROR, ""));
      set_error (ctx, ER_GENERIC_ERROR, "level " + std::to_string (i));
    }
  for (int i = depth; i >= 1; i--)
    {
      REQUIRE (has_error (ctx, ER_GENERIC_ERROR, "level " + std::to_string (i)));
      ctx.pop_error_stack_and_destroy ();
    }
  REQUIRE_FALSE (ctx.has_error_stack ());
  REQUIRE (has_error (ctx, ER_INTERRUPTED, "level 0"));
}

TEST_CASE ("pushes beyond the reserved levels still pair with their pops", "[error_context]")
{
  cuberr::context ctx;
  const int depth = (int) cuberr::ER_RESERVED_LEVELS + 3;

  set_error (ctx, ER_INTERRUPTED, "level 0");
  for (int i = 1; i <= depth; i++)
    {
      REQUIRE (push_without_memory (ctx));
      set_error (ctx, ER_GENERIC_ERROR, "level " + std::to_string (i));
    }
  for (int i = depth; i >= 1; i--)
    {
      REQUIRE (ctx.has_error_stack ());
      if (i < (int) cuberr::ER_RESERVED_LEVELS)
	{
	  REQUIRE (has_error (ctx, ER_GENERIC_ERROR, "level " + std::to_string (i)));
	}
      ctx.pop_error_stack_and_destroy ();
    }
  REQUIRE_FALSE (ctx.has_error_stack ());
  REQUIRE (has_error (ctx, ER_INTERRUPTED, "level 0"));
}

TEST_CASE ("the levels keep their order when memory is available again", "[error_context]")
{
  cuberr::context ctx;

  set_error (ctx, ER_INTERRUPTED, "base");
  ctx.push_error_stack ();
  set_error (ctx, ER_GENERIC_ERROR, "with memory");
  REQUIRE (push_without_memory (ctx));
  set_error (ctx, ER_GENERIC_ERROR, "without memory");
  ctx.push_error_stack ();
  REQUIRE (has_error (ctx, NO_ERROR, ""));
  set_error (ctx, ER_GENERIC_ERROR, "with memory again");

  ctx.pop_error_stack_and_destroy ();
  REQUIRE (has_error (ctx, ER_GENERIC_ERROR, "without memory"));
  ctx.pop_error_stack_and_destroy ();
  REQUIRE (has_error (ctx, ER_GENERIC_ERROR, "with memory"));
  ctx.pop_error_stack_and_destroy ();
  REQUIRE (has_error (ctx, ER_INTERRUPTED, "base"));
  REQUIRE_FALSE (ctx.has_error_stack ());
}

TEST_CASE ("the end of a registered context clears the levels of failed pushes", "[error_context]")
{
  {
    cuberr::context ctx (true);

    REQUIRE (&cuberr::context::get_thread_local_context () == &ctx);
    REQUIRE (push_without_memory (ctx));
    set_error (ctx, ER_GENERIC_ERROR, LONG_TEXT);
    /* the destructor releases what the levels own */
  }

  cuberr::context ctx (true);
  REQUIRE_FALSE (ctx.has_error_stack ());
}
