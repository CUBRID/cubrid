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
 * test_block_allocator.cpp - what a failed allocation leaves behind
 *
 * No block has a size without memory. When a block allocator cannot allocate or extend a block:
 * - the standard and C style ones throw cubmem::bad_block_alloc and leave the block as it was: memory, content and size
 * - the private one does not throw. It frees the block, whose size 0 is the only sign of the failure
 *
 * private_allocator: throws, so that a container never writes to a NULL buffer.
 *
 * record_descriptor: with any block allocator, the try_ functions return ER_OUT_OF_VIRTUAL_MEMORY with the error set, and
 * the record can be set again. Its content is kept only if the block is.
 */

#include "catch2/catch.hpp"

#include "error_code.h"
#include "error_manager.h"
#include "fault_injection.h"
#include "mem_block.hpp"
#include "memory_private_allocator.hpp"
#include "packer.hpp"
#include "record_descriptor.hpp"
#include "slotted_page.h"

#include <cstdlib>
#include <cstring>
#include <string>
#include <vector>

/* no allocator gets this much */
static const size_t TOO_LARGE = (size_t) 1 << 62;

static size_t private_limit = (size_t) 1 << 30;	/* a larger private allocation fails */
static int er_set_count = 0;
static int er_set_id = NO_ERROR;

/* what the tested files call */
extern "C" void
er_set (int severity, const char *file_name, const int line_no, int err_id, int num_args, ...)
{
  er_set_count++;
  er_set_id = err_id;
}

#if !defined (NDEBUG)
void *
db_private_alloc_debug (THREAD_ENTRY *, size_t size, bool, const char *, int, const char *, const char *)
{
  return size > private_limit ? NULL : malloc (size);
}

void *
db_private_realloc_debug (THREAD_ENTRY *, void *ptr, size_t size, bool, const char *, int, const char *, const char *)
{
  return size > private_limit ? NULL : realloc (ptr, size);
}

void
db_private_free_debug (THREAD_ENTRY *, void *ptr, bool, const char *, int)
{
  free (ptr);
}

int
fi_test (THREAD_ENTRY *, FI_TEST_CODE, void *, int, const char *, const int)
{
  return NO_ERROR;
}
#else
void *
db_private_alloc_release (THREAD_ENTRY *, size_t size, bool)
{
  return size > private_limit ? NULL : malloc (size);
}

void *
db_private_realloc_release (THREAD_ENTRY *, void *ptr, size_t size, bool)
{
  return size > private_limit ? NULL : realloc (ptr, size);
}

void
db_private_free_release (THREAD_ENTRY *, void *ptr, bool)
{
  free (ptr);
}
#endif

/* the record a page holds */
static std::string page_record;

SCAN_CODE
spage_get_record (THREAD_ENTRY *, PAGE_PTR, PGSLOTID, RECDES *recdes, int)
{
  if (recdes->area_size < (int) page_record.size ())
    {
      recdes->length = - (int) page_record.size ();
      return S_DOESNT_FIT;
    }
  std::memcpy (recdes->data, page_record.data (), page_record.size ());
  recdes->length = (int) page_record.size ();
  recdes->type = REC_HOME;
  return S_SUCCESS;
}

/* the packing of a record is not tested here */
namespace cubpacking
{
  size_t packer::get_packed_short_size (size_t)
  {
    return 0;
  }
  void packer::pack_short (const short) {}
  std::size_t packer::get_packed_buffer_size (const char *, const std::size_t, const std::size_t) const
  {
    return 0;
  }
  void packer::pack_buffer_with_length (const char *, const std::size_t) {}
  void unpacker::unpack_short (short &) {}
  void unpacker::peek_unpack_buffer_length (int &) {}
  void unpacker::unpack_buffer_with_length (char *, const std::size_t) {}
}

static const cubmem::block_allocator *const THROWING_ALLOCATORS[] =
{
  &cubmem::CSTYLE_BLOCK_ALLOCATOR, &cubmem::STANDARD_BLOCK_ALLOCATOR, &cubmem::EXPONENTIAL_STANDARD_BLOCK_ALLOCATOR
};

static recdes
make_recdes (const std::string &data)
{
  recdes rec;
  rec.type = REC_NEWHOME;
  rec.data = const_cast<char *> (data.data ());
  rec.length = rec.area_size = (int) data.size ();
  return rec;
}

static std::string
content (const record_descriptor &rec)
{
  return std::string (rec.get_data (), rec.get_size ());
}

TEST_CASE ("a failed first allocation leaves the block empty")
{
  const cubmem::block_allocator *allocator = THROWING_ALLOCATORS[GENERATE (0, 1, 2)];
  cubmem::extensible_block block (*allocator);

  REQUIRE_THROWS_AS (block.extend_to (TOO_LARGE), cubmem::bad_block_alloc);
  REQUIRE (block.get_read_ptr () == NULL);
  REQUIRE (block.get_size () == 0);

  block.extend_to (8);
  REQUIRE (block.get_ptr () != NULL);
  REQUIRE (block.get_size () >= 8);
}

TEST_CASE ("a failed extension keeps the block")
{
  const cubmem::block_allocator *allocator = THROWING_ALLOCATORS[GENERATE (0, 1, 2)];
  cubmem::extensible_block block (*allocator);

  block.extend_to (8);
  std::memcpy (block.get_ptr (), "content", 8);
  const char *ptr = block.get_ptr ();
  const size_t size = block.get_size ();

  REQUIRE_THROWS_AS (block.extend_to (TOO_LARGE), cubmem::bad_block_alloc);
  REQUIRE (block.get_ptr () == ptr);
  REQUIRE (block.get_size () == size);

  block.extend_to (4096);
  REQUIRE (block.get_size () >= 4096);
  REQUIRE (std::strcmp (block.get_ptr (), "content") == 0);
}

TEST_CASE ("a private block has no memory and no size after a failure")
{
  cubmem::extensible_block block (cubmem::PRIVATE_BLOCK_ALLOCATOR);

  REQUIRE_NOTHROW (block.extend_to (TOO_LARGE));
  REQUIRE (block.get_read_ptr () == NULL);
  REQUIRE (block.get_size () == 0);

  block.extend_to (8);
  REQUIRE (block.get_ptr () != NULL);
  REQUIRE (block.get_size () >= 8);

  REQUIRE_NOTHROW (block.extend_to (TOO_LARGE));
  REQUIRE (block.get_read_ptr () == NULL);
  REQUIRE (block.get_size () == 0);

  block.extend_to (4096);
  REQUIRE (block.get_ptr () != NULL);
  REQUIRE (block.get_size () >= 4096);
}

TEST_CASE ("a stack block stays on the stack when its extension fails")
{
  cubmem::extensible_stack_block<16> block (cubmem::STANDARD_BLOCK_ALLOCATOR);

  std::memcpy (block.get_ptr (), "content", 8);
  const char *ptr = block.get_ptr ();
  REQUIRE_THROWS_AS (block.extend_to (TOO_LARGE), cubmem::bad_block_alloc);
  REQUIRE (block.get_ptr () == ptr);

  block.extend_to (4096);
  REQUIRE (std::strcmp (block.get_ptr (), "content") == 0);
}

TEST_CASE ("a container with a private allocator keeps its elements when it cannot grow")
{
  std::vector<int, cubmem::private_allocator<int>> numbers;

  numbers.reserve (2);
  numbers.push_back (1);
  numbers.push_back (2);
  private_limit = 0;
  REQUIRE_THROWS_AS (numbers.push_back (3), std::bad_alloc);
  private_limit = (size_t) 1 << 30;
  REQUIRE (numbers.size () == 2);
  REQUIRE (numbers[0] == 1);
  REQUIRE (numbers[1] == 2);
}

TEST_CASE ("record_descriptor::try_resize_buffer")
{
  const bool is_private = GENERATE (true, false);
  record_descriptor rec (is_private ? cubmem::PRIVATE_BLOCK_ALLOCATOR : cubmem::CSTYLE_BLOCK_ALLOCATOR);

  er_set_count = 0;
  REQUIRE (rec.try_resize_buffer (TOO_LARGE) == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (er_set_count == 1);
  REQUIRE (er_set_id == ER_OUT_OF_VIRTUAL_MEMORY);

  REQUIRE (rec.try_resize_buffer (8) == NO_ERROR);
  std::memcpy (rec.get_data_for_modify (), "content", 7);
  rec.set_record_length (7);
  REQUIRE (rec.try_resize_buffer (TOO_LARGE) == ER_OUT_OF_VIRTUAL_MEMORY);
  REQUIRE (er_set_count == 2);
  if (is_private)
    {
      /* the content is lost, but the descriptor is as good as new */
      REQUIRE (rec.try_set_recdes (make_recdes ("content")) == NO_ERROR);
    }
  else
    {
      REQUIRE (content (rec) == "content");
      REQUIRE (rec.get_recdes ().area_size == 8);
    }
  REQUIRE (rec.try_resize_buffer (4096) == NO_ERROR);
  REQUIRE (content (rec) == "content");
}

TEST_CASE ("record_descriptor::try_set_recdes")
{
  const std::string data (100, 'a');
  record_descriptor rec;

  private_limit = 50;
  REQUIRE (rec.try_set_recdes (make_recdes (data)) == ER_OUT_OF_VIRTUAL_MEMORY);
  private_limit = (size_t) 1 << 30;

  /* the descriptor is still empty, so it can be set */
  REQUIRE (rec.try_set_recdes (make_recdes (data)) == NO_ERROR);
  REQUIRE (content (rec) == data);
  REQUIRE (rec.get_recdes ().type == REC_NEWHOME);
}

TEST_CASE ("record_descriptor::try_modify_data")
{
  const std::string longer (100, 'b');
  record_descriptor rec;

  REQUIRE (rec.try_set_recdes (make_recdes ("0123456789")) == NO_ERROR);
  private_limit = 50;
  REQUIRE (rec.try_modify_data (2, 3, longer.size (), longer.data ()) == ER_OUT_OF_VIRTUAL_MEMORY);
  private_limit = (size_t) 1 << 30;

  REQUIRE (rec.try_set_recdes (make_recdes ("0123456789")) == NO_ERROR);
  REQUIRE (rec.try_modify_data (2, 3, longer.size (), longer.data ()) == NO_ERROR);
  REQUIRE (content (rec) == "01" + longer + "56789");
  REQUIRE (rec.try_modify_data (2, longer.size (), 1, "x") == NO_ERROR);
  REQUIRE (content (rec) == "01x56789");
}

TEST_CASE ("record_descriptor::copy of a record from a page")
{
  record_descriptor rec;

  page_record = std::string (100, 'c');
  private_limit = 50;
  REQUIRE (rec.copy (NULL, NULL, 0) == ER_OUT_OF_VIRTUAL_MEMORY);
  private_limit = (size_t) 1 << 30;
  REQUIRE (rec.copy (NULL, NULL, 0) == NO_ERROR);
  REQUIRE (content (rec) == page_record);
}
