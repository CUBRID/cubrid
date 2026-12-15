# src/storage/vector/ — Vector Type, SIMD Kernel, HNSW Index & Graph Cache

Follow [root AGENTS.md](../../../AGENTS.md), [src/AGENTS.md](../../AGENTS.md),
[src/storage/AGENTS.md](../AGENTS.md), [src/transaction/AGENTS.md](../../transaction/AGENTS.md),
and [src/xasl/AGENTS.md](../../xasl/AGENTS.md). This file defines mandatory safety rules
for all `DB_TYPE_VECTOR` and Vector Index code.

## 1. 3-Mode Build & CMake Registration Matrix

CUBRID has NO per-directory `CMakeLists.txt` under `src/`. Register every new file in
the exact owning top-level targets:

| File Group | `cubrid/` (`SERVER_MODE`) | `sa/` (`SA_MODE`) | `cs/` (`CS_MODE`) | `memory_wrapper.hpp` Required? |
|------------|:---:|:---:|:---:|:---:|
| `src/base/vector_type.{hpp,cpp}` | YES | YES | YES | YES (in `.cpp`) |
| `src/base/vector_simd*.{hpp,cpp}` | YES | YES | YES | YES (in `.cpp`) |
| `src/storage/vector/*.{hpp,cpp}` | YES | YES | **NO** | YES (in `.cpp`) |
| `src/query/scan_vector.{hpp,cpp}` | YES | YES | **NO** | YES (in `.cpp`) |
| `src/parser/*`, `src/optimizer/*` changes | **NO** | YES | YES | NO |

- All server-only headers in `src/storage/vector/` MUST guard with:
  `#if !defined(SERVER_MODE) && !defined(SA_MODE)` -> `#error Belongs to server module`
- Every `.cpp` listed in `cubrid/CMakeLists.txt` MUST end its `#include` block with:
  ```cpp
  // XXX: SHOULD BE THE LAST INCLUDE HEADER
  #include "memory_wrapper.hpp"
  ```
- Every new file MUST carry the standard CUBRID Apache 2.0 license header.

## 2. Hard Invariants (10 Commandments)

1. **No C++ Exceptions Across C Boundaries**: Catch ALL STL/C++ exceptions at or before
   every C-style engine interface and convert to `er_set(ER_ERROR_SEVERITY, ARG_FILE_LINE, ...)`
   + negative error code return.
2. **Allocator Discipline**: NEVER allocate cross-thread data (`VectorGraphCache`, parallel
   HNSW build workers <-> requester) with `db_private_alloc(thread_p, ...)`. Use `malloc`/
   `free_and_init` or tracked C++ heap with exception guards. `db_private_alloc` MUST be
   freed on the exact same `thread_p`.
3. **Never Retain PEEK Pointers**: Always deep-copy peeked `RECDES`/`DB_VALUE` before
   storing in `VectorGraphCache`, `TxVectorDelta`, or Top-K result buffers.
4. **Lock Ordering (No Latch-Under-Cache-Mutex)**: Level 5 `VectorGraphCache` lock is a
   leaf lock. NEVER call `pgbuf_fix()`, heap/B-tree lookups, or `AuxTableVectorStore` I/O
   while holding ANY `VectorGraphCache` lock.
5. **No Uncommitted Writes in Shared Cache**: Write uncommitted changes ONLY to per-tx
   `TxVectorDelta`; publish on `COMMIT`, discard on `ROLLBACK`.
6. **Canonical Edge Lock Order**: Sort target `node_id`s strictly ascending before taking
   row locks on bidirectional HNSW edges.
7. **TDE Parity**: Auxiliary tables (`__cub_vec_*_meta`, `__cub_vec_*_graph`) MUST inherit
   the parent user table's TDE algorithm.
8. **Reuse CUBRID 11.5 Primitives**: Reuse `heap_oos`, `cubmem`, `cubpacking`, `lockfree`,
   `cubperf`, and `parallel_query::err_messages_with_lock`.
9. **XASL Clone Cleanliness**: Non-serialized runtime state for `S_VECTOR_SCAN` goes inside
   `#if defined(SERVER_MODE) || defined(SA_MODE)` and MUST be reset in `qexec_clear_xasl()`.
10. **Boot/Shutdown Order**: Initialize `VectorGraphCache` after buffer pool/lock/log/catalog
    in `boot_restart_server()` / `xboot_initialize_server()` and destroy in `boot_server_all_finalize()`.

## 3. Mandatory Verification Before Completing Each WP

- Build & verify BOTH `release` (`-Werror`, `-DNDEBUG`) AND `optdebug` (`assert` + `restrack`).
- Run unit tests with `ctest --no-tests=error`.
- Always use scratch `$CUBRID` and `$CUBRID_DATABASES`; never install into a live `$CUBRID`.
