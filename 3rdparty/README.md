# Third-Party Libraries

This directory contains a CMake build script for third-party softwares that CUBRID uses.

## Dependencies

The following dependencies are required and integrated into the CUBRID build process.  
For more details on how they are built with CUBRID, please refer to the [3rdparty/CMakeLists.txt](CMakeLists.txt):

- libexpat v2.8.2
- Editline (libedit) for CUBRID version, https://github.com/CUBRID/libedit (Linux Only)
- OpenSSL v3.5.7
- unixODBC v2.3.14 (Linux only)
- LZ4 v1.10.0
- RapidJSON v1.1.0 (2025-02-05 master snapshot; includes the CVE-2024-38517 fix)
- RE2 2023-03-01 (last release before the Abseil dependency)
- Intel oneTBB v2021.11.0 (server-side only)
- Flex and Bison
  - flex 2.5.34+ and bison 3.0.0+ required (On Linux; provided by the system)
  - winflexbison 2.5.22 (On Windows)

The versions above are what the Linux build compiles from source. The Windows
build does not use them: it links prebuilt libraries committed under
`win/3rdparty`, which this upgrade does not touch.

| Library  | Windows prebuilt | Location                                     |
| -------- | ---------------- | -------------------------------------------- |
| libexpat | 2.2.5            | `win/3rdparty/include`, `win/3rdparty/lib64` |
| OpenSSL  | 1.1.1f           | `win/3rdparty/openssl`                       |
| LZ4      | 1.9.2            | `win/3rdparty/lz4`                           |
| RE2      | unversioned      | `win/3rdparty/RE2`                           |

Upgrading the Windows prebuilt libraries is tracked separately.

## How the Engine Waits for These Libraries

On Linux the bundled libraries build only with Ninja, and engine compilation does not wait for them to
finish. An engine target waits for the steps after which the headers exist (`EP_TARGETS`, and
`TBB_TARGETS` on the server side), and a link waits for the archive it uses. The comment "How CUBRID waits
for these libraries" in [CMakeLists.txt](CMakeLists.txt) explains the scheme.

If a target does not wait for a header that it includes, incremental builds pass and clean builds fail
only now and then. So keep these rules:

- A new target that includes a 3rdparty header calls `add_dependencies` with `${EP_TARGETS}`, or links a
  CUBRID library target that already does.
- Only the gateway targets in [broker/CMakeLists.txt](../broker/CMakeLists.txt) use the ODBC headers and
  wait for the whole unixODBC build. No other target waits for a whole library.
- A new library, or a new header directory of a library, also needs an entry in `LIBRARIES` in
  [cmake/check_3rdparty_order_deps.py](../cmake/check_3rdparty_order_deps.py).
- When you change the version of a library, make a clean build and run the check. The OpenSSL headers step
  uses the `build_generated` target of OpenSSL's Makefile, which was tried with 3.5.7 only.

Run the check after a complete build. It needs Python 3.7 or newer and reads only what was compiled, so run
it for each build mode and set of options that the change affects:

```sh
ninja -C <build dir> check_3rdparty_order_deps
```

It fails if an object does not wait for a header that it included, if an object waits for a whole library,
or if an object was not checked because it is not built. `ctest` runs it as `test_3rdparty_order_deps` when
`UNIT_TESTS` or `UNIT_TEST_3RDPARTY_ORDER_DEPS` is on.

The archives stay in the build tree of each library (`<build dir>/3rdparty/Build` or `Source`). If you delete
only `libexpat.a` or `libedit.a`, `ninja` does not make it again, because the `.la` file of libtool is still
there. Run `ninja -C <build dir> -t clean 3rdparty/libexpat` (or `3rdparty/libedit`) and build
again.
