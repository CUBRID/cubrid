# unit_tests/ — C/C++ Unit Tests

Follow [docs/build.md](../docs/build.md) for presets, build modes, and scratch installs. For OOS tests (`oos/`, GoogleTest), read [oos/AGENTS.md](oos/AGENTS.md); the Catch2 and module steps below do not apply there.

## Modules

`unit_tests/CMakeLists.txt` is the source of truth. Each module builds only under `if (UNIT_TESTS OR UNIT_TEST_<MODULE>)`, where `<MODULE>` is the directory name in upper case (for example `UNIT_TEST_STRING_BUFFER`). Binaries go to `<build dir>/bin/`; most modules build one `test_<module>`, and the table lists the exceptions. Every enabled module registers its tests with `ctest`.

| Directory | Framework | `ctest` tests |
|-----------|-----------|---------------|
| `alloc_error/`, `bestspace_map/`, `btree_sort_merge/`, `connection/`, `double_write_buffer/`, `eval_prop/`, `histogram/`, `json_builder/`, `memory_wrapper/`, `page_buffer/`, `radix_sort/`, `scope_exit/`, `stream_session/`, `system_parameter/`, `worker_pool_elastic/` | Catch2 | `test_<module>` |
| `log_commit_batch/`, `log_prior_inflight/`, `memory_alloc/`, `monitor/`, `object_factory/`, `packing/`, `resource_tracker/`, `string_buffer/` | own `main` | `test_<module>` |
| `thread/` | own `main` | `test_thread`, `test_thread_wakeup` |
| `lockfree/` | own `main` | `test_lockfree_cqueue`, `test_lockfree_freelist`, `test_lockfree_hashmap` (`hashmap short`); run `test_lockfree hashmap functional` (the long form), `hashmap performance`, `adv_func` and `adv_perf` by hand |
| `utility_map/` | own `main` | `test_utility_map_sa`, `test_utility_map_cs`, `test_utility_map_cs_mc` |
| `oos/` | GoogleTest | per case, see [oos/AGENTS.md](oos/AGENTS.md) |
| `system_catalog/` | GoogleTest | `test_catalog_record_gaps` with DB fixtures |
| none (`UNIT_TEST_3RDPARTY_ORDER_DEPS`) | Python 3.7+ scripts in `cmake/` | `test_3rdparty_order_deps`, `test_3rdparty_order_deps_checker` |

- Follow the framework the module already uses. A Catch2 `TEST_CASE` added to an own-`main` module is never compiled into a runner.
- An own-`main` module must return non-zero, or abort, on a failed check. Do not check with `assert`: release builds define `NDEBUG`, and the test then passes whatever happens. Count failures and return non-zero (for example 1) when the count is not 0, since a count returned as is wraps to 0 at 256; or use `test_common::custom_assert` (`common/test_debug.hpp`), which aborts in every build.
- `loaddb/` and `memory_monitor/` do not compile and are disabled inside `#[[ ... ]]` blocks.

## Build and Run

```bash
# Use a build directory of its own (see "Engine side effect" below)
# -DUNIT_TESTS=ON also builds oos/, which reads $CUBRID at configure time:
# set CUBRID and CUBRID_DATABASES to scratch paths first (docs/build.md, "Scratch Install")
cmake --preset debug -B build_unit_debug -DUNIT_TEST_STRING_BUFFER=ON -DUNIT_TEST_SCOPE_EXIT=ON   # or -DUNIT_TESTS=ON
cmake --build build_unit_debug --target test_string_buffer test_scope_exit

ctest --test-dir build_unit_debug --no-tests=error -R 'test_(scope_exit|string_buffer)'
```

- `ctest` runs only tests that a `CMakeLists.txt` registers with `add_test`. With no matching test, plain `ctest` prints "No tests were found!!!" and exits 0, which looks like a pass. Use `--no-tests=error`.
- `-DUNIT_TESTS=ON` also enables `oos/`, whose fixtures need a scratch install (see [oos/AGENTS.md](oos/AGENTS.md)).
- `test_3rdparty_order_deps` checks the build directory itself ([3rdparty/README.md](../3rdparty/README.md#how-the-engine-waits-for-these-libraries)) and fails if any object is not built, so build every target before you run it. Without Python 3.7 or newer, configure prints a warning and does not register it.
- `test_resource_tracker` is skipped in release builds: the tracker checks only in debug builds.
- `test_memory_alloc` checks for leaked private allocators only in debug builds: the counter it reads exists only there.
- `test_packing` and `test_resource_tracker` read `$CUBRID` at startup (`lang_init`, `er_init`). They fail at once with "The root directory environment variable $CUBRID is not set." when it is unset, or "The directory in $CUBRID is invalid." when it does not name a directory, and the error manager also needs the message catalogs under `$CUBRID/msg`. Run `cmake --install` into the scratch `$CUBRID` before `ctest`.

## Engine Side Effect

Any `UNIT_TESTS` or `UNIT_TEST_*` set to `ON` makes root `CMakeLists.txt` call `add_compile_definitions(CUBRID_UNIT_TEST_ENABLED)` for every target. Engine sources (for example `src/storage/heap_file.c` and `src/storage/oos_file.cpp`) then compile test hooks into `libcubrid`, `libcubridsa`, and `libcubridcs`. The option stays in `CMakeCache.txt` for later configures. Configure unit tests in a separate build directory. Do not use that build for performance numbers or release verification.

## Adding a Catch2 Module

1. Create `unit_tests/<module>/` with `CMakeLists.txt`, a `test_main.cpp` that holds only `#define CATCH_CONFIG_NO_POSIX_SIGNALS`, `#define CATCH_CONFIG_MAIN` and the include (Catch2 v2.11.3 does not compile with glibc 2.34 or later without the first one), and `test_<feature>.cpp` files. Use Catch2 v2.11.3: `#include "catch2/catch.hpp"`, not v3's `catch2/catch_all.hpp`. Copy `scope_exit/` as the template.
2. In that `CMakeLists.txt`: `add_executable(test_<module> ...)`, `add_dependencies(test_<module> ${CATCH2_TARGET})` (Catch2 is header-only; do not link it), engine libraries only if the code under test needs them, and `add_test(NAME test_<module> COMMAND test_<module>)`.
3. In `unit_tests/CMakeLists.txt`: add `option (UNIT_TEST_<MODULE> "...")` and a guarded block `if (UNIT_TESTS OR UNIT_TEST_<MODULE>)` → `add_subdirectory(<module>)`.
4. Add the module to the table above.

A new own-`main` module, or a new mode of one, also needs `add_test` and a `TIMEOUT` (`set_tests_properties`).

## Gotchas

- Network on first use: Catch2 is cloned by `ExternalProject_Add` during the build. OOS GoogleTest is downloaded by `FetchContent` during configure.
- Shared test helpers are in `common/` (static library `test_common`).
