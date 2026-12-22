#!/usr/bin/env python3
"""Self-test for check_3rdparty_order_deps.py: synthetic build.ninja and deps text.

Run:  python3 cmake/test_check_3rdparty_order_deps.py
No ninja, no build directory needed.
"""

import contextlib
import io
import os
import stat
import sys
import tempfile
import unittest

sys.dont_write_bytecode = True  # keep the source tree clean
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import check_3rdparty_order_deps as checker  # noqa: E402

BUILD_DIR = "/b"

# Targets: "app" waits for re2 directly; "engine" waits for "app" (so transitively);
# "broken" waits only for lz4 although its object reads a re2 header. The gateway target
# "cas_cgw_lib" is one of the two that may wait for the whole libodbc.
BUILD_NINJA = """\
ninja_required_version = 1.8
cmake_ninja_workdir = /b/

rule CXX_COMPILER__x
  command = c++ -c $in -o $out

build 3rdparty/Stamp/re2/re2-build 3rdparty/Source/re2/obj/libre2.a: CUSTOM_COMMAND 3rdparty/Stamp/re2/re2-download
build 3rdparty/Stamp/libodbc/libodbc-build: CUSTOM_COMMAND
build 3rdparty/Stamp/libodbc/libodbc-done: CUSTOM_COMMAND 3rdparty/Stamp/libodbc/libodbc-build
build 3rdparty/re2: phony 3rdparty/Stamp/re2/re2-build
build 3rdparty/re2-download: phony 3rdparty/Stamp/re2/re2-download
build 3rdparty/lz4-download: phony 3rdparty/Stamp/lz4/lz4-download
build 3rdparty/libodbc: phony 3rdparty/Stamp/libodbc/libodbc-done

build cmake_object_order_depends_target_app: phony || 3rdparty/re2-download
build cmake_object_order_depends_target_engine: phony || cmake_object_order_depends_target_app
build cmake_object_order_depends_target_broken: phony || 3rdparty/lz4-download
build cmake_object_order_depends_target_cas_cgw_lib: phony || 3rdparty/libodbc

build app/a.cc.o: CXX_COMPILER__x /src/a.cc || cmake_object_order_depends_target_app
build engine/e.cc.o | ${cmake_ninja_workdir}engine/e.cc.o: CXX_COMPILER__x /src/e.cc || cmake_object_order_depends_target_engine
build broken/b.cc.o: CXX_COMPILER__x /src/b.cc || cmake_object_order_depends_target_broken
build gw/g.cc.o: CXX_COMPILER__x /src/g.cc $
    /src/g.h || cmake_object_order_depends_target_cas_cgw_lib
build plain/p.cc.o: CXX_COMPILER__x /src/p.cc
"""
OBJECTS = ("app/a.cc.o", "engine/e.cc.o", "broken/b.cc.o", "gw/g.cc.o", "plain/p.cc.o")

RE2_HEADER = "/b/3rdparty/Source/re2/re2/re2.h"
LZ4_HEADER = "/b/3rdparty/Source/lz4/lib/lz4.h"
ODBC_HEADER = "/b/3rdparty/include/sql.h"


def deps_text(objects, state="VALID"):
    """Build `ninja -t deps` text from {object: [headers]}."""
    chunks = []
    for name, headers in objects.items():
        chunks.append(f"{name}: #deps {len(headers)}, deps mtime 1 ({state})")
        chunks.extend(f"    {header}" for header in headers)
        chunks.append("")
    return "\n".join(chunks)


def run_check_on_text(deps, build_ninja=BUILD_NINJA):
    edges = checker.parse_manifest(build_ninja, BUILD_DIR, read_file=lambda name: "")
    return checker.check(edges, checker.parse_deps(deps), BUILD_DIR)


def run_check(headers_by_object, build_ninja=BUILD_NINJA):
    """Check a finished build whose other objects include no 3rdparty header."""
    built = {obj: ["/usr/include/stdio.h"] for obj in OBJECTS}
    return run_check_on_text(deps_text({**built, **headers_by_object}), build_ninja)


class ParsingTest(unittest.TestCase):
    def test_deps_records(self):
        records = checker.parse_deps(
            "ninja: Entering directory `/b'\n"
            "x/y.o: #deps 2, deps mtime 5 (STALE)\n    /usr/include/stdio.h\n    /src/y.h\n\n"
        )
        self.assertEqual(len(records), 1)
        self.assertEqual(records[0].target, "x/y.o")
        self.assertEqual(records[0].headers, ["/usr/include/stdio.h", "/src/y.h"])
        self.assertFalse(records[0].valid)

    def test_build_edge_sections_and_escapes(self):
        edges = checker.parse_manifest(BUILD_NINJA, BUILD_DIR, read_file=lambda name: "")
        by_output = {output: e for e in edges for output in e.outputs}
        gateway = by_output["gw/g.cc.o"]  # continuation line joined
        self.assertEqual(gateway.inputs, ["/src/g.cc", "/src/g.h"])
        self.assertEqual(gateway.order_only, ["cmake_object_order_depends_target_cas_cgw_lib"])
        self.assertEqual(gateway.owning_target, "cas_cgw_lib")
        # the implicit output spelled with ${cmake_ninja_workdir} is the same node
        self.assertEqual(by_output["engine/e.cc.o"].outputs, ["engine/e.cc.o"])

    def test_header_ownership(self):
        roots = checker.third_party_roots(BUILD_DIR)

        def owner(path):
            library = checker.owning_library(path, BUILD_DIR, roots)
            return library.name if library else None

        self.assertEqual(owner("/b/3rdparty/headers/openssl/ssl.h"), "libopenssl")
        self.assertEqual(owner("/b/3rdparty/headers/expat.h"), "libexpat")
        self.assertEqual(owner("/b/3rdparty/headers/editline/readline.h"), "libedit")
        self.assertEqual(owner("/b/3rdparty/include/uodbc_stats.h"), "libodbc")
        self.assertEqual(owner("3rdparty/Source/libtbb/include/oneapi/tbb.h"), "libtbb")
        self.assertIsNone(owner("/usr/include/openssl/ssl.h"))
        with self.assertRaises(checker.UnmappedHeader):
            owner("/b/3rdparty/headers/mystery.h")
        # left in an old build directory by an install step that no longer exists
        with self.assertRaises(checker.UnmappedHeader):
            owner("/b/3rdparty/include/oneapi/tbb.h")


class CheckTest(unittest.TestCase):
    def test_covered_object_passes(self):
        report = run_check({"app/a.cc.o": ["/usr/include/stdio.h", RE2_HEADER]})
        self.assertEqual(report.exit_code, 0)
        self.assertEqual(report.objects_checked, len(OBJECTS))
        self.assertEqual(report.objects_using_3rdparty, 1)
        self.assertEqual(report.violations, [])

    def test_transitively_covered_object_passes(self):
        report = run_check({"engine/e.cc.o": [RE2_HEADER]})
        self.assertEqual(report.violations, [])

    def test_uncovered_object_fails(self):
        report = run_check({"broken/b.cc.o": [RE2_HEADER, LZ4_HEADER]})
        self.assertEqual(report.exit_code, 1)
        self.assertEqual(len(report.violations), 1)  # lz4 is fine, re2 is missing
        violation = report.violations[0]
        self.assertEqual(violation.obj, "broken/b.cc.o")
        self.assertEqual(violation.target, "broken")
        self.assertEqual(violation.header, RE2_HEADER)
        self.assertEqual(violation.missing, "3rdparty/re2-download")

    def test_object_without_any_order_dependency_fails(self):
        report = run_check({"plain/p.cc.o": [LZ4_HEADER]})
        self.assertEqual([v.missing for v in report.violations], ["3rdparty/lz4-download"])

    def test_odbc_needs_the_whole_library_target(self):
        covered = run_check({"gw/g.cc.o": [ODBC_HEADER]})
        self.assertEqual(covered.violations, [])
        uncovered = run_check({"app/a.cc.o": [ODBC_HEADER]})
        self.assertEqual([v.missing for v in uncovered.violations], ["3rdparty/libodbc"])

    def test_unmapped_header_fails(self):
        report = run_check({"app/a.cc.o": ["/b/3rdparty/include/mystery.h"]})
        self.assertEqual(report.exit_code, 1)
        self.assertEqual(report.unmapped, [("app/a.cc.o", "include/mystery.h")])

    def test_object_without_3rdparty_headers_is_not_counted(self):
        report = run_check({"plain/p.cc.o": ["/src/p.h", "/usr/include/stdio.h"]})
        self.assertEqual(report.objects_using_3rdparty, 0)
        self.assertEqual(report.exit_code, 0)

    def test_object_waiting_for_a_whole_library_fails(self):
        def waiting_for(name):
            # "app" waits for the library, and "engine" waits for "app"
            return run_check({}, BUILD_NINJA.replace("|| 3rdparty/re2-download", f"|| {name}"))

        for whole in ("3rdparty/re2", "3rdparty/Stamp/re2/re2-build", "3rdparty/Source/re2/obj/libre2.a"):
            report = waiting_for(whole)
            self.assertEqual(report.exit_code, 1)
            self.assertEqual([(b.target, b.library) for b in report.barriers], [("app", "re2"), ("engine", "re2")])
        # the gateway target may wait for libodbc, the others may not
        report = waiting_for("3rdparty/libodbc")
        self.assertEqual([(b.target, b.library) for b in report.barriers], [("app", "libodbc"), ("engine", "libodbc")])
        self.assertEqual(waiting_for("3rdparty/re2-download").barriers, [])

    def test_waiters_may_wait_for_their_library_only(self):
        def barriers(target, library):
            whole = f"3rdparty/{library}"
            return run_check(
                {},
                f"""\
build 3rdparty/Stamp/{library}/{library}-build: CUSTOM_COMMAND
build {whole}: phony 3rdparty/Stamp/{library}/{library}-build
build cmake_object_order_depends_target_{target}: phony || {whole}
build app/a.cc.o: CXX_COMPILER__x /src/a.cc || cmake_object_order_depends_target_{target}
""",
            ).barriers

        for target in ("cm_admin", "cub_manager", "cubrid_timezones"):
            self.assertEqual(barriers(target, "libopenssl"), [])
        self.assertEqual(barriers("cubrid_timezones", "re2"), [])
        self.assertEqual(len(barriers("cub_manager", "re2")), 1)
        self.assertEqual(len(barriers("cubrid_timezones", "libodbc")), 1)
        self.assertEqual(len(barriers("cubrid", "libopenssl")), 1)

    def test_library_without_a_build_step_is_an_error(self):
        renamed = BUILD_NINJA.replace("re2-build", "re2-compile")
        with self.assertRaises(checker.CheckError):
            run_check({}, renamed)

    def test_object_not_built_fails(self):
        report = run_check_on_text(deps_text({"app/a.cc.o": [RE2_HEADER]}))
        self.assertEqual(report.exit_code, 1)
        self.assertEqual(report.objects_checked, 1)
        self.assertEqual(report.unchecked, sorted(set(OBJECTS) - {"app/a.cc.o"}))

    def test_stale_record_is_not_a_check(self):
        report = run_check_on_text(deps_text({obj: [] for obj in OBJECTS}, state="STALE"))
        self.assertEqual(report.exit_code, 1)
        self.assertEqual(report.objects_checked, 0)
        self.assertEqual(report.unchecked, sorted(OBJECTS))

    def test_empty_build_fails(self):
        self.assertEqual(run_check_on_text("").exit_code, 1)
        self.assertEqual(run_check_on_text("", build_ninja="").exit_code, 1)


class CommandLineTest(unittest.TestCase):
    def test_reads_the_deps_with_the_given_ninja(self):
        with tempfile.TemporaryDirectory() as build_dir:
            with open(os.path.join(build_dir, "build.ninja"), "w", encoding="utf-8") as handle:
                handle.write("build a.o: CXX_COMPILER__x a.cc\n")
            ninja = os.path.join(build_dir, "fake-ninja")
            with open(ninja, "w", encoding="utf-8") as handle:
                handle.write("#!/bin/sh\necho 'a.o: #deps 1, deps mtime 1 (VALID)'\necho '    a.h'\n")
            os.chmod(ninja, stat.S_IRWXU)

            def run(*args):
                with contextlib.redirect_stdout(io.StringIO()), contextlib.redirect_stderr(io.StringIO()):
                    return checker.main(["check", *args])

            self.assertEqual(run("--ninja", ninja, build_dir), 0)
            self.assertEqual(run("--ninja", os.path.join(build_dir, "missing"), build_dir), 2)
            self.assertEqual(run("--ninja", ninja, os.path.join(build_dir, "missing")), 2)


if __name__ == "__main__":
    unittest.main(verbosity=2)
