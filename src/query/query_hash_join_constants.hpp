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
 * query_hash_join_constants.hpp - sizes and limits of the hash join split
 */

#ifndef _QUERY_HASH_JOIN_CONSTANTS_HPP_
#define _QUERY_HASH_JOIN_CONSTANTS_HPP_

#include "memory_alloc.h"	/* DB_ALIGN, MAX_ALIGNMENT */
#include "storage_common.h"	/* DB_PAGESIZE */

/* most partitions of a split, the partition of NULL join keys included; a larger partition is split again before
 * the join (hjoin_resplit_partitions) */
#define HASHJOIN_PART_MAX_CNT 1024

/* landing buffer of a split writer, shared by all partitions, so its size does not grow with the partition count */
#define HASHJOIN_SPLIT_LANDING_BUFFER_SIZE (64 * DB_PAGESIZE)
#define HASHJOIN_SPLIT_LANDING_ENTRY_HEADER_SIZE DB_ALIGN (sizeof (int), MAX_ALIGNMENT)

/* entry offset of no entry: the end of a chain of the landing buffer, or a partition with no entry in it */
#define HASHJOIN_SPLIT_LANDING_NONE (-1)

/* free pages a worker tfile keeps for new pages to reuse, when a partition is split again: the pages read while
 * the staged pages of all partitions fill, and while the landing buffer of its writer fills, twice for pages that are
 * not full; a page beyond them is not reused */
#define HASHJOIN_SPLIT_FREE_PAGE_MAX_CNT \
  (HASHJOIN_PART_MAX_CNT + 2 * HASHJOIN_SPLIT_LANDING_BUFFER_SIZE / DB_PAGESIZE)

#endif /* _QUERY_HASH_JOIN_CONSTANTS_HPP_ */
