#!/usr/bin/env python3
"""Self-test for check_3rdparty_order_deps.py: synthetic build.ninja and deps text.

Run:  python3 cmake/test_check_3rdparty_order_deps.py
No ninja, no build directory needed.
"""

import os
import sys
import unittest

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import check_3rdparty_order_deps as checker  # noqa: E402

BUILD_DIR = "/b"

# Targets: "app" waits for re2 directly; "engine" waits for "app" (so transitively);
# "broken" waits only for lz4 although its object reads a re2 header.
BUILD_NINJA = """\
ninja_required_version = 1.8
cmake_ninja_workdir = /b/

rule CXX_COMPILER__x
  command = c++ -c $in -o $out

build 3rdparty/re2-download: phony 3rdparty/Stamp/re2/re2-download
build 3rdparty/lz4-download: phony 3rdparty/Stamp/lz4/lz4-download
build 3rdparty/libodbc: phony 3rdparty/Stamp/libodbc/libodbc-done

build cmake_object_order_depends_target_app: phony || 3rdparty/re2-download
build cmake_object_order_depends_target_engine: phony || cmake_object_order_depends_target_app
build cmake_object_order_depends_target_broken: phony || 3rdparty/lz4-download
build cmake_object_order_depends_target_gw: phony || 3rdparty/libodbc

build app/a.cc.o: CXX_COMPILER__x /src/a.cc || cmake_object_order_depends_target_app
build engine/e.cc.o | ${cmake_ninja_workdir}engine/e.cc.o: CXX_COMPILER__x /src/e.cc || cmake_object_order_depends_target_engine
build broken/b.cc.o: CXX_COMPILER__x /src/b.cc || cmake_object_order_depends_target_broken
build gw/g.cc.o: CXX_COMPILER__x /src/g.cc $
    /src/g.h || cmake_object_order_depends_target_gw
build plain/p.cc.o: CXX_COMPILER__x /src/p.cc
"""

RE2_HEADER = "/b/3rdparty/Source/re2/re2/re2.h"
LZ4_HEADER = "/b/3rdparty/Source/lz4/lib/lz4.h"
ODBC_HEADER = "/b/3rdparty/include/sql.h"


def deps_text(**objects):
    """Build `ninja -t deps` text from {object: [headers]}; '__' stands for '/'."""
    chunks = []
    for name, headers in objects.items():
        chunks.append(f"{name.replace('__', '/')}: #deps {len(headers)}, deps mtime 1 (VALID)")
        chunks.extend(f"    {header}" for header in headers)
        chunks.append("")
    return "\n".join(chunks)


def run_check(deps_by_object, build_ninja=BUILD_NINJA):
    edges = checker.parse_manifest(build_ninja, BUILD_DIR, read_file=lambda name: "")
    deps = checker.parse_deps(deps_text(**deps_by_object))
    return checker.check(edges, deps, BUILD_DIR)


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
        self.assertEqual(gateway.order_only, ["cmake_object_order_depends_target_gw"])
        self.assertEqual(gateway.owning_target, "gw")
        # the implicit output spelled with ${cmake_ninja_workdir} is the same node
        self.assertEqual(by_output["engine/e.cc.o"].outputs, ["engine/e.cc.o"])

    def test_header_ownership(self):
        roots = checker.third_party_roots(BUILD_DIR)

        def owner(path):
            library = checker.owning_library(path, BUILD_DIR, roots)
            return library.name if library else None

        self.assertEqual(owner("/b/3rdparty/include/openssl/ssl.h"), "libopenssl")
        self.assertEqual(owner("/b/3rdparty/include/expat.h"), "libexpat")
        self.assertEqual(owner("/b/3rdparty/include/editline/readline.h"), "libedit")
        self.assertEqual(owner("/b/3rdparty/include/uodbc_stats.h"), "libodbc")
        self.assertEqual(owner("3rdparty/Source/libtbb/include/oneapi/tbb.h"), "libtbb")
        self.assertIsNone(owner("/usr/include/openssl/ssl.h"))
        with self.assertRaises(checker.UnmappedHeader):
            owner("/b/3rdparty/include/mystery.h")


class CheckTest(unittest.TestCase):
    def test_covered_object_passes(self):
        report = run_check({"app__a.cc.o": ["/usr/include/stdio.h", RE2_HEADER]})
        self.assertEqual(report.exit_code, 0)
        self.assertEqual(report.objects_checked, 1)
        self.assertEqual(report.objects_using_3rdparty, 1)
        self.assertEqual(report.violations, [])

    def test_transitively_covered_object_passes(self):
        report = run_check({"engine__e.cc.o": [RE2_HEADER]})
        self.assertEqual(report.violations, [])

    def test_uncovered_object_fails(self):
        report = run_check({"broken__b.cc.o": [RE2_HEADER, LZ4_HEADER]})
        self.assertEqual(report.exit_code, 1)
        self.assertEqual(len(report.violations), 1)  # lz4 is fine, re2 is missing
        violation = report.violations[0]
        self.assertEqual(violation.obj, "broken/b.cc.o")
        self.assertEqual(violation.target, "broken")
        self.assertEqual(violation.header, RE2_HEADER)
        self.assertEqual(violation.missing, "3rdparty/re2-download")

    def test_object_without_any_order_dependency_fails(self):
        report = run_check({"plain__p.cc.o": [LZ4_HEADER]})
        self.assertEqual([v.missing for v in report.violations], ["3rdparty/lz4-download"])

    def test_odbc_needs_the_whole_library_target(self):
        covered = run_check({"gw__g.cc.o": [ODBC_HEADER]})
        self.assertEqual(covered.violations, [])
        uncovered = run_check({"app__a.cc.o": [ODBC_HEADER]})
        self.assertEqual([v.missing for v in uncovered.violations], ["3rdparty/libodbc"])

    def test_unmapped_header_fails(self):
        report = run_check({"app__a.cc.o": ["/b/3rdparty/include/mystery.h"]})
        self.assertEqual(report.exit_code, 1)
        self.assertEqual(report.unmapped, [("app/a.cc.o", "include/mystery.h")])

    def test_object_without_3rdparty_headers_is_not_counted(self):
        report = run_check({"plain__p.cc.o": ["/src/p.h", "/usr/include/stdio.h"]})
        self.assertEqual((report.objects_checked, report.objects_using_3rdparty), (1, 0))
        self.assertEqual(report.exit_code, 0)


if __name__ == "__main__":
    unittest.main(verbosity=2)
