# src/base/ — Core Utilities & Infrastructure

Foundational layer used by every other CUBRID engine module. Provides memory management, error handling, lock-free data structures, platform abstraction, internationalization, serialization, performance monitoring, and general utilities.

For engine-wide coding style, memory/exception handling, and error-code conventions, see [src/AGENTS.md](../AGENTS.md) (and [the root AGENTS.md](../../AGENTS.md) for repo-wide rules and task guides).

## Subsystems

### 1. Memory Management

| File | Description |
|------|-------------|
| `memory_alloc.c/h` | Core allocation: `db_private_alloc`/`free`/`realloc`, `free_and_init` macro, obstack heap wrappers |
| `memory_segment.c/h` | Thread heaps, the workspace heap of a client, query contexts, arenas of cached plans, and the memory limit |
| `area_alloc.c/h` | Slab-like allocator for fixed-size objects (parse tree nodes, set elements); lock-free bitmap per block |
| `mem_block.hpp/cpp` | C++ RAII memory blocks (`cubmem` namespace): `extensible_block`, `stack_block`, pluggable `block_allocator` |
| `memory_private_allocator.hpp/cpp` | STL-compatible `cubmem::private_allocator<T>` backed by per-thread private heap |
| `memory_wrapper.hpp` | **MUST be last `#include`** (CI-enforced). SERVER_MODE: defines the macros that forbid raw `malloc`/`calloc`/`realloc`/`strdup`/`strndup`/`free`/`new` |
| `memory_cwrapper.h` | C-compatible memory wrapper, **safe in headers**. Defines no macro; exposes audited `cub_sys_*` inline helpers (and non-server `cub_aligned_alloc`) |
| `memory_hash.c/h` | General-purpose chaining hash table (`MHT_TABLE`) with LRU support; also `MHT_HLS_TABLE` for hash list scan |
| `memory_reference_store.hpp` | Template `cubmem::reference_store<T>` for owned vs. borrowed pointer tracking |
| `memory_monitor_*.cpp/hpp` | Memory monitoring subsystem: per-file:line allocation stats, 16-byte `MMON_METAINFO` metadata per block |

### 2. Lock-Free Data Structures

| File | Description |
|------|-------------|
| `lock_free.c/h` | **Legacy** lock-free hash table + freelist with epoch-based reclamation (`LF_HASH_TABLE`, `LF_FREELIST`) |
| `lockfree_hashmap.hpp/cpp` | **Modern** C++ lock-free hash map (`lockfree::hashmap<Key, T>`) with address-marker deletion |
| `lockfree_freelist.hpp` | Template lock-free freelist for node recycling |
| `lockfree_circular_queue.hpp` | Lock-free MPMC circular queue (fixed-capacity, power-of-2) |
| `lockfree_bitmap.hpp/cpp` | Lock-free bitmap for index allocation via CAS |
| `lockfree_transaction_*.hpp/cpp` | Transaction system for safe reclamation: `system` (index management), `table` (per-structure), `descriptor` (per-thread), `reclaimable_node` (base class) |
| `lockfree_address_marker.hpp` | Pointer low-bit marking for logical deletion |

### 3. Error Handling

| File | Description |
|------|-------------|
| `error_code.h` | All error codes as `#define` negative integers (see [Adding a New Error Code](#adding-a-new-error-code)) |
| `error_manager.c/h` | `er_set()`, error stack, error logging, severity levels, `ASSERT_ERROR()` macros |
| `error_context.hpp/cpp` | C++ per-thread error context (`cuberr::context`) with stackable error levels |

### 4. Platform Abstraction & Porting

| File | Description |
|------|-------------|
| `porting.c/h` | Master platform abstraction: timeval, atomic ops, POSIX↔Win32 function mapping |
| `process_util.c/h` | Cross-platform process creation/termination |
| `dynamic_load.c/h` | Dynamic shared library loading (`dlopen`/`dlsym` on Linux, `shl_load` on HP-UX) |
| `cubrid_getopt_long.c`, `cubrid_getopt.h` | CUBRID's own `getopt_long` implementation |

### 5. Internationalization, Locale & Character Set

| File | Description |
|------|-------------|
| `intl_support.c/h` | Core i18n: UTF-8/EUC-KR/ISO-8859-1 navigation, charset conversion, codepoint ops |
| `language_support.c/h` | Language and collation system: `LANG_LOCALE_DATA`, `LANG_COLLATION`, built-in locales |
| `locale_support.c/h` | LDML-based locale: `COLL_DATA`, `ALPHABET_DATA`, UCA weight encoding |
| `locale_helper.cpp/hpp` | C++ locale bridge (`cublocale` namespace): UTF-8↔wstring conversion |
| `unicode_support.c/h` | Unicode normalization (NFC/NFD), composition/decomposition |
| `uca_support.c/h` | Unicode Collation Algorithm implementation |
| `chartype.c/h` | Character classification with locale awareness |
| `ksc5601.h`, `jisx0212.h` | Korean (KSC 5601) and Japanese (JIS X 0212) character set mapping tables |

### 6. Timezone Support

| File | Description |
|------|-------------|
| `tz_support.c/h` | Runtime timezone ops: load/unload, UTC↔local conversion, DST rule evaluation |
| `tz_compile.c/h` | IANA timezone database → binary format compiler |
| `timezone_lib_common.h` | Shared timezone type definitions (`TZ_DATA`, `TZ_TIMEZONE`, `TZ_OFFSET_RULE`) |

### 7. Performance Monitoring

| File | Description |
|------|-------------|
| `perf_monitor.c/h` | Legacy C perf stats: hundreds of counters organized by `PERF_STAT_ID` |
| `perf.hpp/cpp` | Modern C++ perf framework (`cubperf` namespace): `COUNTER`, `TIMER`, `COUNTER_AND_TIMER` |
| `perf_def.hpp` | Core types for `cubperf` |
| `perf_monitor_trackers.hpp/cpp` | RAII wrappers for perf timing |
| `tsc_timer.c/h` | CPU Time Stamp Counter timer |
| `cycle.h` | Portable CPU cycle counter (from FFTW, MIT license) |

### 8. Serialization & Object Representation

| File | Description |
|------|-------------|
| `packer.hpp/cpp` | Binary serialization (`cubpacking` namespace): pack/unpack primitives, DB_VALUE, OID |
| `packable_object.hpp` | Abstract base for serializable C++ objects: `get_packed_size`/`pack`/`unpack` |
| `object_representation.h` | Disk representation macros (`OR_PUT_*`/`OR_GET_*`), `OR_BUF`, on-disk size constants |
| `object_representation_sr.c/h` | Server-side object representation: class property reading, domain/attribute disk format |

### 9. Data Structures

| File | Description |
|------|-------------|
| `binaryheap.c/h` | Array-based binary heap (min/max), used in top-N queries |
| `bit.c/h` | Bit manipulation for 8/16/32/64-bit integers |
| `dynamic_array.c/h` | Simple C dynamic array |
| `extensible_array.hpp` | C++ template extensible arrays (`cubmem` namespace) |
| `variable_string.c/h` | C variable-length string with gap-buffer design |
| `string_buffer.hpp/cpp` | C++ formatted text collection using `extensible_block` |
| `rb_tree.h` | Red-black tree via C macros (from FreeBSD) |
| `resource_shared_pool.hpp` | Thread-safe pool for pre-allocated resources |

### 10. System Configuration

| File | Description |
|------|-------------|
| `system_parameter.c/h` | **Largest file in base.** `PRM_ID_*` parameters, reads `cubrid.conf` |
| `databases_file.c/h` | `databases.txt` parser and database registry |
| `environment_variable.c/h` | `$CUBRID` path resolution and directory helpers |
| `release_string.c/h` | Version info, disk/network/log compatibility checks |
| `ini_parser.c/h` | INI file parser (MIT license), used for broker config |
| `message_catalog.c/h` | NLS message catalog: `msgcat_message(catalog, set, msg)` for localized strings |

### 11. Cryptography & Encoding

| File | Description |
|------|-------------|
| `encryption.c/h` | Password encryption (DES-based, SHA-1) for authentication |
| `sha1.c/h` | SHA-1 hash implementation (RFC 3174) |
| `base64.c/h` | Base64 encoding/decoding |
| `CRC.h` | CRC-32 computation (header-only) |

### 12. Logging & Diagnostics

| File | Description |
|------|-------------|
| `ddl_log.c/h` | DDL audit logging with metadata (user, IP, execution time) |
| `fault_injection.c/h` | Debug-only fault injection framework (`FI_TEST` macro) |
| `stack_dump.c/h` | Call stack dump via `backtrace()` on Linux |
| `resource_tracker.hpp/cpp` | Template resource leak detector for debug builds (page fixes, locks, memory) |

### 13. Utility & Miscellaneous

| File | Description |
|------|-------------|
| `scope_exit.hpp` | C++17 `scope_exit<F>` RAII guard |
| `base_flag.hpp` | Template `flag<T>` for bitfield manipulation |
| `compressor.hpp` | LZ4 compression wrapper (`cubcompress` namespace) |
| `xml_parser.c/h` | XML parser wrapper around expat (used for LDML locale, timezone data) |
| `util_func.c/h` | General utilities: hashing, filepath comparison, signal handling, string splitting |
| `hide_password.cpp`, `hide_password.h` | Password hiding in SQL strings for logging |
| `xserver_interface.h` | `x*` server function declarations (boot, locator, log, heap, btree, query) for `SERVER_MODE` and `SA_MODE` |
| `server_interface.h` | Server interface constants |

## Key Architecture Patterns

### Memory Allocation Hierarchy

- `memory_wrapper.hpp` → `memory_cwrapper.h` → allocators (`db_private_alloc`, `area_alloc`)
- `memory_wrapper.hpp`: SERVER_MODE only, forbids raw `malloc`/`calloc`/`realloc`/`strdup`/`strndup`/`free`/`new`, **MUST be last include**
- `memory_cwrapper.h`: defines no macro, exposes audited `cub_sys_*` inline helpers (and non-server `cub_aligned_alloc`), safe in headers
- `db_private_alloc`: per-thread heap (SERVER), `db_ws_alloc` workspace (CS), conditional (SA). Both heaps are of `memory_segment.c`; the client library compiles only that part of it
- `area_alloc`: slab allocator for parse nodes, set elements

### Lock-Free Structure Layers

- `lockfree::hashmap` → `lockfree::freelist` → `lockfree::tran::table` → `tran::descriptor` (per-thread) → `tran::system` → `lockfree::bitmap`
- Legacy equivalent: `LF_HASH_TABLE` → `LF_FREELIST` → `LF_TRAN_SYSTEM`

## Where to Look

| Task | Primary File(s) |
|------|-----------------|
| Add error code | `error_code.h` (see [Adding a New Error Code](#adding-a-new-error-code)) |
| Fix memory leak | `memory_alloc.c`, `resource_tracker.hpp` |
| Fix lock-free structure | `lockfree_hashmap.hpp` (modern), `lock_free.c` (legacy) |
| Add system parameter | `system_parameter.c/h` — add `PRM_ID_*`, update `prm_Def`, `PRM_LAST_ID` |
| Fix charset/collation | `intl_support.c`, `language_support.c`, `uca_support.c` |
| Fix timezone | `tz_support.c` |
| Add perf counter | `cubrid statdump` shows only `PSTAT_*` counters: add the ID to `PERF_STAT_ID` in `perf_monitor.h` and the entry at the same position in `pstat_Metadata[]` (`perf_monitor.c`); a non-complex entry goes before the first complex (`PSTAT_METADATA_INIT_COMPLEX`) entry. A `cubperf` (`perf.hpp`) statset reaches statdump only when `perfmon_server_calc_stats ()` copies it into a complex `PSTAT_*` entry, as `perfmon_peek_thread_daemon_stats ()` does for `PSTAT_THREAD_DAEMON_STATS`. For a new statset, add a `PSTAT_METADATA_INIT_COMPLEX` entry with its `f_dump_in_file`, `f_dump_in_buffer`, and `f_load` functions, and add the copy in the `SERVER_MODE` block of `perfmon_server_calc_stats ()`. |

## Adding a New Error Code

The procedure for adding an engine error code and its message.
Read this before you add an `ER_*` code.

`ER_LAST_ERROR` is a sentinel one below the newest code, and `er_set ()` rejects any code at or below it (`src/base/error_manager.c`).

1. In `src/base/error_code.h`, define the new code with the current `ER_LAST_ERROR` value, then set `ER_LAST_ERROR` one lower. Add codes only there: `src/compat/dbi_compat.h` includes `error_code.h` and defines no `ER_*` macros.
2. In both `msg/en_US.utf8/cubrid.msg` and `msg/ko_KR.utf8/cubrid.msg`, under `$set 5 MSGCAT_SET_ERROR`, the new message takes positive ID `-ER_CODE`, which is the ID of the current `Last Error` line (ko_KR: `마지막 에러`); move that line to ID `-ER_LAST_ERROR`.
3. Check the text at runtime: the build compiles the catalogs with `gencat`, and the engine reads them from `$CUBRID/msg`, so install an assert-enabled build into a scratch `$CUBRID` (see [docs/build.md](../../docs/build.md#scratch-install)), raise the error once, and confirm that the message is yours, not `No error message available.`.
4. If a client-facing error must also be exposed in CCI, open a separate PR in `CUBRID/cubrid-cci` for `src/cci/base_error_code.h`; do not modify files inside `cubrid-cci/` in an engine PR. The submodule bump PR normally comes from `.github/workflows/submodule-bump-receiver.yml`; check for an open bump PR before you bump the submodule by hand.

How engine interfaces report errors (`er_set`, negative codes, no escaping C++ exceptions) is in [src/AGENTS.md](../AGENTS.md#resource-memory-and-error-handling).

## Conventions (base/-specific)

### Error Handling
- `er_set()` always needs `ARG_FILE_LINE` as 2nd arg — macro expands to `__FILE__, __LINE__`
- Severity enum (`er_severity` in `error_manager.h`): a lower value is more severe, from `ER_FATAL_ERROR_SEVERITY` (0) through `ER_ERROR_SEVERITY`, `ER_SYNTAX_ERROR_SEVERITY`, `ER_WARNING_SEVERITY` to `ER_NOTIFICATION_SEVERITY`. Test "error or worse" with `severity <= ER_ERROR_SEVERITY`
- Check with `ASSERT_ERROR()` or `ASSERT_ERROR_AND_SET(error_code)` after operations that should set errors

### Lock-Free Rules
- Modern structures (`lockfree::hashmap`) use `lockfree::tran::system` for safe reclamation
- Legacy structures (`lock_free.c`) use `LF_TRAN_SYSTEM`/`LF_TRAN_ENTRY` — same concept, C API
- Always start transaction before accessing, end after done
- Retired nodes are reclaimed only when all concurrent readers have advanced past the retirement ID

### Resource Tracking (Debug)
- `resource_tracker.hpp` tracks page fixes, lock acquisitions — assert on unbalanced ops in debug builds
- `push_track()` before operation scope, `pop_track()` after — leaks detected at pop

### Memory-Specific
- `memory_cwrapper.h` CAN be included in headers; `memory_wrapper.hpp` CANNOT
- Never include `memory_wrapper.hpp` in a header file
