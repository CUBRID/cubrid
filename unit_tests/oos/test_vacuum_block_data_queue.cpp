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
 * test_vacuum_block_data_queue.cpp - pure unit tests for vacuum_block_data_queue (CBRD-28863).
 *
 * The queue takes log blocks from the log appender to the vacuum master. Every block must come out once and in order,
 * also when the master is late and the ring is full, and after the first refused block no later one may get in.
 */

#include "gtest/gtest.h"

#include "vacuum_block_data_queue.hpp"

#include <atomic>
#include <cstdint>
#include <memory>
#include <new>
#include <thread>

namespace
{
  const std::size_t RING_CAPACITY = 8;

  std::atomic<bool> overflow_allocation_fails { false };

  /* The allocator of the overflow list, as in a server that runs out of memory. */
  template <typename T>
  struct failing_allocator
  {
    using value_type = T;

    failing_allocator () = default;
    template <typename U>
    failing_allocator (const failing_allocator<U> &)
    {
    }

    T *
    allocate (std::size_t n)
    {
      if (overflow_allocation_fails)
	{
	  throw std::bad_alloc ();
	}
      return std::allocator<T> ().allocate (n);
    }

    void
    deallocate (T *ptr, std::size_t n)
    {
      std::allocator<T> ().deallocate (ptr, n);
    }

    template <typename U>
    bool
    operator== (const failing_allocator<U> &) const
    {
      return true;
    }

    template <typename U>
    bool
    operator!= (const failing_allocator<U> &) const
    {
      return false;
    }
  };

  using test_queue = vacuum_block_data_queue<std::int64_t, failing_allocator<std::int64_t>>;

  /* Consumes everything and checks that it is first, first + 1, ..., last. */
  void
  expect_consumes (test_queue &queue, std::int64_t first, std::int64_t last)
  {
    std::int64_t element = -1;
    for (std::int64_t expected = first; expected <= last; expected++)
      {
	ASSERT_FALSE (queue.is_empty ());
	ASSERT_TRUE (queue.consume (element));
	ASSERT_EQ (element, expected);
      }
    EXPECT_TRUE (queue.is_empty ());
    EXPECT_FALSE (queue.consume (element));
  }
}

TEST (VacuumBlockDataQueue, KeepsEveryElementInOrderPastTheRingCapacity)
{
  test_queue queue (RING_CAPACITY);
  const std::int64_t count = 100 * RING_CAPACITY;

  EXPECT_TRUE (queue.is_empty ());
  for (std::int64_t i = 0; i < count; i++)
    {
      ASSERT_TRUE (queue.produce (i));
    }
  expect_consumes (queue, 0, count - 1);
}

TEST (VacuumBlockDataQueue, KeepsOrderWhenElementsArriveWhileTheOverflowDrains)
{
  test_queue queue (RING_CAPACITY);
  std::int64_t produced = 0;
  std::int64_t consumed = 0;
  std::int64_t element = -1;

  for (; produced < (std::int64_t) (2 * RING_CAPACITY); produced++)
    {
      ASSERT_TRUE (queue.produce (produced));
    }
  /* The ring has room after the first consume, but older elements still wait in the list. */
  while (!queue.is_empty ())
    {
      ASSERT_TRUE (queue.consume (element));
      ASSERT_EQ (element, consumed++);
      if (produced < (std::int64_t) (6 * RING_CAPACITY) && consumed % 2 == 0)
	{
	  ASSERT_TRUE (queue.produce (produced++));
	}
    }
  EXPECT_EQ (consumed, produced);
  EXPECT_GT (produced, (std::int64_t) (3 * RING_CAPACITY));
}

TEST (VacuumBlockDataQueue, IsHalfFullWhileTheOverflowHoldsElements)
{
  test_queue queue (RING_CAPACITY);
  std::int64_t element = -1;

  EXPECT_FALSE (queue.is_half_full ());
  for (std::int64_t i = 0; i < (std::int64_t) RING_CAPACITY + 1; i++)
    {
      ASSERT_TRUE (queue.produce (i));
    }
  /* Leave only the element of the list. */
  for (std::size_t i = 0; i < RING_CAPACITY; i++)
    {
      ASSERT_TRUE (queue.consume (element));
    }
  EXPECT_FALSE (queue.is_empty ());
  EXPECT_TRUE (queue.is_half_full ());

  ASSERT_TRUE (queue.consume (element));
  EXPECT_TRUE (queue.is_empty ());
  EXPECT_FALSE (queue.is_half_full ());
}

TEST (VacuumBlockDataQueue, ReturnsToTheRingAndCountsEachOverflowOnce)
{
  test_queue queue (RING_CAPACITY);
  const std::int64_t count = 3 * RING_CAPACITY;

  for (std::uint64_t round = 1; round <= 3; round++)
    {
      for (std::int64_t i = 0; i < count; i++)
	{
	  ASSERT_TRUE (queue.produce (i));
	}
      EXPECT_EQ (queue.get_overflow_start_count (), round);
      expect_consumes (queue, 0, count - 1);
    }
  /* The list is empty again, so what fits in the ring does not overflow. */
  for (std::int64_t i = 0; i < (std::int64_t) RING_CAPACITY; i++)
    {
      ASSERT_TRUE (queue.produce_to_ring (i));
    }
  EXPECT_EQ (queue.get_overflow_start_count (), 3u);
}

TEST (VacuumBlockDataQueue, ProduceToRingRefusesInsteadOfOverflowing)
{
  test_queue queue (RING_CAPACITY);
  std::int64_t element = -1;

  for (std::int64_t i = 0; i < (std::int64_t) RING_CAPACITY; i++)
    {
      ASSERT_TRUE (queue.produce_to_ring (i));
    }
  EXPECT_FALSE (queue.produce_to_ring (RING_CAPACITY));
  EXPECT_EQ (queue.get_overflow_start_count (), 0u);

  /* Room in the ring is not enough while older elements wait in the list. */
  ASSERT_TRUE (queue.produce (RING_CAPACITY));
  ASSERT_TRUE (queue.consume (element));
  EXPECT_FALSE (queue.produce_to_ring (RING_CAPACITY + 1));

  /* A refusal of the ring does not stop the queue. */
  ASSERT_TRUE (queue.produce (RING_CAPACITY + 1));
  expect_consumes (queue, 1, RING_CAPACITY + 1);
}

TEST (VacuumBlockDataQueue, RefusesEveryLaterElementAfterAFailedAllocation)
{
  test_queue queue (RING_CAPACITY);
  std::int64_t stored = 0;

  overflow_allocation_fails = true;
  while (stored < 100000 && queue.produce (stored))
    {
      stored++;
    }
  overflow_allocation_fails = false;
  ASSERT_GE (stored, (std::int64_t) RING_CAPACITY);
  ASSERT_LT (stored, 100000);

  /* Memory is back, and the queue is drained: the refused element is still missing, so nothing may follow it. */
  EXPECT_FALSE (queue.produce (stored + 1));
  expect_consumes (queue, 0, stored - 1);
  EXPECT_FALSE (queue.produce (stored + 2));
  EXPECT_TRUE (queue.is_empty ());
}

TEST (VacuumBlockDataQueue, KeepsOrderWithAConcurrentConsumer)
{
  test_queue queue (RING_CAPACITY);
  const std::int64_t rounds = 200;
  const std::int64_t round_size = 5000;
  std::int64_t wrong_order = 0;
  std::int64_t next = 0;
  std::atomic<bool> all_produced { false };
  std::atomic<bool> is_consumer_held { false };

  std::thread consumer ([&] ()
  {
    std::int64_t element = -1;
    while (true)
      {
	while (is_consumer_held)
	  {
	    std::this_thread::yield ();
	  }
	const bool is_last_look = all_produced;
	if (!queue.consume (element))
	  {
	    if (is_last_look)
	      {
		break;
	      }
	    std::this_thread::yield ();
	    continue;
	  }
	if (element != next)
	  {
	    wrong_order++;
	  }
	next++;
      }
  });
  std::int64_t refused = 0;
  std::int64_t produced = 0;
  for (std::int64_t round = 0; round < rounds; round++)
    {
      /* Each round starts on the ring and overflows: the held consumer takes at most one element. Then both run. */
      is_consumer_held = true;
      for (std::int64_t i = 0; i < round_size; i++)
	{
	  if (i == (std::int64_t) (2 * RING_CAPACITY))
	    {
	      is_consumer_held = false;
	    }
	  refused += queue.produce (produced++) ? 0 : 1;
	}
      while (!queue.is_empty ())
	{
	  std::this_thread::yield ();
	}
    }
  all_produced = true;
  consumer.join ();

  EXPECT_EQ (next, produced);
  EXPECT_EQ (refused, 0);
  EXPECT_EQ (wrong_order, 0);
  EXPECT_TRUE (queue.is_empty ());
  EXPECT_GE (queue.get_overflow_start_count (), (std::uint64_t) rounds);
}

int
main (int argc, char **argv)
{
  ::testing::InitGoogleTest (&argc, argv);
  return RUN_ALL_TESTS ();
}
