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
#include "allocator_affix.hpp"
#include "allocator_stack.hpp"
#include "mem_block.hpp"
#include "string_buffer.hpp"
#include <assert.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <chrono>
#include <cstring>

static int error_count = 0; // ERR () calls; main () fails the run when it is not zero
#define ERR(format, ...) (++error_count, printf ("ERR " format "\n", __VA_ARGS__))
#define WRN(format, ...) printf ("WRN " format "\n", __VA_ARGS__)

struct prefix
{
  char buf[66];
  prefix ()
  {
    memset (buf, 0xBB, sizeof (buf));
  }
};
struct suffix
{
  char buf[64];
  suffix ()
  {
    memset (buf, 0xEE, sizeof (buf));
  }
};

const size_t N = 8192;

char stack_buf[sizeof (prefix) + N + sizeof (suffix)]; // working buffer
allocator::stack stack_allocator (stack_buf, sizeof (stack_buf));
allocator::affix<allocator::stack, prefix, suffix> affix_allocator (stack_allocator);

// the block that m_sb holds; string_buffer does not expose its size, and affix check () needs it
size_t Sb_block_dim = 0;
char *Sb_block_ptr = NULL;

// size is the new total size, as for every cubmem::block_allocator (see extensible_block::extend_by)
void temp_extend (cubmem::block &block, size_t size)
{
  cubmem::block b = affix_allocator.allocate (size);
  if (b.ptr == NULL)
    {
      // string_buffer writes through the block whether or not it grew: stop here
      ERR ("[%s(%d)] temp_extend() out of stack memory size=%zu", __FILE__, __LINE__, size);
      abort ();
    }
  if (block.ptr != NULL)
    {
      // after operator () (size_t) resets the stack, the new block can start where the old one does
      memmove (b.ptr, block.ptr, block.dim);
    }
  affix_allocator.deallocate (std::move (block));
  block = std::move (b);
  Sb_block_dim = block.dim;
  Sb_block_ptr = block.ptr;
}

bool sb_block_corrupted (const char *sb_buffer)
{
  if (sb_buffer != Sb_block_ptr)
    {
      return true;
    }
  const cubmem::block block { Sb_block_dim, Sb_block_ptr };
  return affix_allocator.check (block) != 0;
}

void temp_dealloc (cubmem::block &block)
{
  affix_allocator.deallocate (std::move (block));
}

cubmem::block_allocator AFFIX_BLOCK_ALLOCATOR { temp_extend, temp_dealloc };

class test_string_buffer
{
  private:
    size_t m_dim;                                      //_ref[_dim]
    size_t m_len;                                      // strlen(_ref)
    char *m_ref;                                       // reference buffer
    string_buffer m_sb;

  public:
    test_string_buffer ()
      : m_dim (8192)
      , m_len (0)
      , m_ref ((char *) calloc (m_dim, 1))
      , m_sb {AFFIX_BLOCK_ALLOCATOR}
    {
    }

    ~test_string_buffer ()
    {
      if (m_ref != 0)
	{
	  free (m_ref);
	  m_ref = 0;
	}
    }

    void check_resize (size_t len) //check internal buffer and resize it to fit additional len bytes
    {
      if (m_dim < m_len + len) // calc next power of 2
	{
	  do
	    {
	      m_dim *= 2;
	    }
	  while (m_dim < m_len + len);
	  char *const realloc_m_ref = (char *) realloc (m_ref, m_dim);
	  if (realloc_m_ref != nullptr)
	    {
	      m_ref = realloc_m_ref;
	    }
	  else
	    {
	      ERR ("[%s(%d)] StrBuf() realloc() new_len=%zu", __FILE__, __LINE__, len);
	    }
	}
    }

    // Resets the stack but m_sb keeps its block, so a later extension would place its new block over the old one.
    // The text is the same each iteration, so the block grows only in the first one; temp_extend () uses
    // memmove and the suffix check would report a change of that.
    void operator () (size_t size) // prepare for a test with a buffer of <size> bytes
    {
      m_len = 0;
      stack_allocator.~stack ();
      m_sb.clear ();
    }

    template<typename... Args> void format (const char *file, int line, Args &&... args)
    {
      // The format is a literal at each SB_FORMAT () call but not in here; string_buffer::operator () does the same
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wformat-security"
      int len = snprintf (NULL, 0, args...);
      if (len < 0)
	{
	  ERR ("[%s(%d)] StrBuf() snprintf()=%d", file, line, len);
	  return;
	}
      else
	{
	  check_resize (len);
	  len = snprintf (m_ref + m_len, m_dim - m_len, args...);
	  m_len += len;
	}
#pragma GCC diagnostic pop
      m_sb (args...);
      if (m_sb.len () != m_len)//check length
	{
	  ERR ("[%s(%d)] StrBuf() len()=%zu expect %zu", file, line, m_sb.len (), m_len);
	  return;
	}
      if (strcmp (m_sb.get_buffer (), m_ref)) //check content
	{
	  ERR ("[%s(%d)] StrBuf() {\"%s\"} expect{\"%s\"}", file, line, m_sb.get_buffer (), m_ref);
	  return;
	}
      if (sb_block_corrupted (m_sb.get_buffer ()))//check overflow
	{
	  ERR ("[%s(%d)] StrBuf() memory corruption", file, line);
	  return;
	}
    }

    void character (const char *file, int line, const char ch)
    {
      check_resize (1);
      m_ref[m_len] = ch;
      m_ref[++m_len] = '\0';

      m_sb += ch;
      if (m_sb.len () != m_len)//check length
	{
	  ERR ("[%s(%d)] StrBuf() len()=%zu expect %zu", file, line, m_sb.len (), m_len);
	  return;
	}
      if (strcmp (m_sb.get_buffer (), m_ref) != 0) //check content
	{
	  ERR ("[%s(%d)] StrBuf() {\"%s\"} expect {\"%s\"}", file, line, m_sb.get_buffer (), m_ref);
	  return;
	}
      if (sb_block_corrupted (m_sb.get_buffer ()))
	{
	  ERR ("[%s(%d)] StrBuf() memory corruption", file, line);
	}
    }
};
test_string_buffer test;
#define SB_FORMAT(frmt, ...) test.format (__FILE__, __LINE__, frmt, ##__VA_ARGS__)
#define SB_CHAR(ch) test.character (__FILE__, __LINE__, ch)

int main (int argc, char **argv)
{
  enum flags
  {
    FL_HELP = (1 << 0),
    FL_DEBUG = (1 << 1),
    FL_TIME = (1 << 2),
  };
  unsigned flags = 0;
  for (int i = 1; i < argc; ++i)
    {
      if (std::strcmp (argv[i], "help") == 0)
	{
	  flags |= FL_HELP;
	}
      else if (std::strcmp (argv[i], "dbug") == 0)
	{
	  flags |= FL_DEBUG;
	}
      else if (std::strcmp (argv[i], "time") == 0)
	{
	  flags |= FL_TIME;
	}
    }
  if (flags & FL_HELP)
    {
      printf ("%s [dbug] [time]\n", argv[0]);
      return 0;
    }
  if (flags & FL_DEBUG)
    {
      printf ("%s\n", argv[0]);
      for (int i = 1; i < argc; ++i)
	{
	  printf ("    %s\n", argv[i]);
	}
    }

  auto t0 = std::chrono::high_resolution_clock::now ();
  for (size_t n = 1; n < N; ++n)
    {
      test (n);
      SB_FORMAT ("simple text.");
      SB_FORMAT ("another.");
      SB_CHAR ('x');
      SB_CHAR ('.');
      SB_FORMAT ("format with %d argument.", 1);
      SB_FORMAT ("%1$04d-%2$02d-%3$02d.", 1973, 11, 28);
      SB_FORMAT ("%3$02d.%2$02d.%1$04d.", 1973, 11, 28);
    }
  auto t1 = std::chrono::high_resolution_clock::now ();

#if !defined (_MSC_VER) || (_MSC_VER >= 1700)
  if (flags & FL_TIME)
    {
      printf ("%.9lf ms (iterations: %zu)\n", std::chrono::duration<double, std::milli> (t1 - t0).count (), N);
    }
#endif

  if (error_count != 0)
    {
      printf ("FAILED: %d error(s)\n", error_count);
      return 1;
    }
  return 0;
}
