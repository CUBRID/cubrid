#!/usr/bin/env python3
"""Check that every object which included a bundled 3rdparty header is ordered after
the step that makes that header exist.

CUBRID's engine objects do not wait for the whole 3rdparty ExternalProjects. They wait
for per-library "header-ready" step targets (re2-download, libopenssl-headers, ...).
If a source file includes a 3rdparty header but its target does not (transitively)
depend on that library's step target, an incremental build passes (the header is
already there) and a clean build fails intermittently.

For a finished build this script proves the opposite, per object:

  1. `ninja -t deps` lists every header the compiler really read for each object.
  2. Each header under <build>/3rdparty/ is mapped to the library that provides it.
  3. build.ninja is parsed into a dependency graph, and the object must be reachable
     from that library's step target (or from the whole library target, which is
     stronger): the step is then an ancestor of the object, so ninja runs it first.

Usage:  check_3rdparty_order_deps.py <build_dir>     (or: ninja check_3rdparty_order_deps)
Exit:   0 every object is covered
        1 a violation, or a 3rdparty header that maps to no library, was found
        2 usage or parse error
"""

import fnmatch
import os
import re
import subprocess
import sys
from collections import defaultdict
from dataclasses import dataclass, field
from typing import Callable, Dict, Iterable, Iterator, List, Optional, Set, Tuple

THIRD_PARTY_SUBDIR = "3rdparty"  # relative to the build directory
OBJECT_ORDER_PREFIX = "cmake_object_order_depends_target_"


class CheckError(Exception):
    """The inputs cannot be read or understood (exit status 2)."""


# --------------------------------------------------------------------------------------
# Which header belongs to which library
# --------------------------------------------------------------------------------------


@dataclass(frozen=True)
class Library:
    name: str  # ExternalProject name; also the directory below 3rdparty/Source/
    step_target: str  # ninja target after which the library's headers exist
    # Headers copied or installed into <build>/3rdparty/include, as glob patterns
    # relative to that directory. Libraries read from Source/<name>/ have none.
    include_globs: Tuple[str, ...] = ()

    @property
    def whole_target(self) -> str:
        return f"{THIRD_PARTY_SUBDIR}/{self.name}"

    @property
    def accepted_targets(self) -> Tuple[str, ...]:
        """Targets that guarantee the headers: the step, or the library as a whole."""
        return (f"{THIRD_PARTY_SUBDIR}/{self.step_target}", self.whole_target)


# The step targets are the contract defined in 3rdparty/CMakeLists.txt.
LIBRARIES: Tuple[Library, ...] = (
    Library("re2", "re2-download"),
    Library("lz4", "lz4-download"),
    Library("rapidjson", "rapidjson"),
    Library("libtbb", "libtbb-download"),
    Library("libexpat", "libexpat-headers", ("expat.h", "expat_external.h")),
    Library("libedit", "libedit-headers", ("editline/*", "histedit.h")),
    Library("libopenssl", "libopenssl-headers", ("openssl/*",)),
    # unixODBC installs its headers with the whole library, and includes a
    # configure-generated unixodbc.h, so only the whole target is early enough.
    Library(
        "libodbc",
        "libodbc",
        ("sql*.h", "unixodbc*.h", "odbcinst*.h", "uodbc_*.h", "autotest.h"),
    ),
)


class UnmappedHeader(Exception):
    """A header lives in the 3rdparty tree but no Library claims it."""


def third_party_roots(build_dir: str) -> List[str]:
    """Spellings of <build>/3rdparty/ that a compiler may have reported."""
    roots = {
        os.path.join(os.path.abspath(build_dir), THIRD_PARTY_SUBDIR),
        os.path.join(os.path.realpath(build_dir), THIRD_PARTY_SUBDIR),
    }
    return sorted(roots)


def owning_library(header: str, build_dir: str, roots: List[str]) -> Optional[Library]:
    """Return the library providing `header`, or None if it is not a 3rdparty header.

    Raises UnmappedHeader for a header inside the 3rdparty tree that no library claims.
    """
    path = os.path.normpath(os.path.join(os.path.abspath(build_dir), header))
    for root in roots:
        if not path.startswith(root + os.sep):
            continue
        relative = path[len(root) + 1 :]
        area, _, rest = relative.partition(os.sep)
        if area == "Source":
            source_dir = rest.partition(os.sep)[0]
            for library in LIBRARIES:
                if library.name == source_dir:
                    return library
        elif area == "include":
            for library in LIBRARIES:
                if any(fnmatch.fnmatchcase(rest, glob) for glob in library.include_globs):
                    return library
        raise UnmappedHeader(relative)
    return None


# --------------------------------------------------------------------------------------
# `ninja -t deps`
# --------------------------------------------------------------------------------------

_DEPS_HEADER = re.compile(r"^(?P<target>.+): #deps \d+, deps mtime \d+ \((?P<state>\w+)\)$")


@dataclass
class DepsRecord:
    target: str
    headers: List[str] = field(default_factory=list)
    valid: bool = True


def parse_deps(text: str) -> List[DepsRecord]:
    """Parse the output of `ninja -t deps`.

    Each record is an unindented "<target>: #deps N, deps mtime M (VALID|STALE)" line
    followed by one indented path per line. Other unindented lines are ignored.
    """
    records: List[DepsRecord] = []
    current: Optional[DepsRecord] = None
    for line in text.splitlines():
        if line.startswith((" ", "\t")):
            if current is not None and line.strip():
                current.headers.append(line.strip())
            continue
        match = _DEPS_HEADER.match(line)
        if match:
            current = DepsRecord(match["target"], valid=match["state"] == "VALID")
            records.append(current)
        else:
            current = None
    return records


def load_deps(build_dir: str) -> List[DepsRecord]:
    try:
        result = subprocess.run(
            ["ninja", "-t", "deps"],
            cwd=build_dir,
            capture_output=True,
            text=True,
            check=True,
        )
    except (OSError, subprocess.CalledProcessError) as error:
        raise CheckError(f"cannot run `ninja -t deps` in {build_dir}: {error}")
    return parse_deps(result.stdout)


# --------------------------------------------------------------------------------------
# build.ninja
# --------------------------------------------------------------------------------------


@dataclass
class BuildEdge:
    outputs: List[str]
    rule: str
    inputs: List[str]  # explicit and implicit inputs
    order_only: List[str]

    @property
    def all_inputs(self) -> List[str]:
        return self.inputs + self.order_only

    @property
    def owning_target(self) -> str:
        """CMake target of an object edge, read from its order-only dependency."""
        for name in self.order_only:
            if name.startswith(OBJECT_ORDER_PREFIX):
                return name[len(OBJECT_ORDER_PREFIX) :]
        return "?"


# A path is a run of ordinary characters and "$x" escapes; ':' and blanks end it.
_PATH_TOKEN = re.compile(r"(?:\$.|[^\s:$])+|:")
# "${name}", "$name", or an escape "$$", "$ ", "$:".
_DOLLAR = re.compile(r"\$(?:\{(?P<braced>[\w.-]+)\}|(?P<escaped>[$ :])|(?P<plain>[\w-]+))")
_TOP_LEVEL_VARIABLE = re.compile(r"^([\w.-]+)\s*=\s*(.*)$")


def _logical_lines(text: str) -> Iterator[str]:
    """Yield manifest lines with "$" line continuations joined."""
    pending = ""
    for raw in text.splitlines():
        trailing = len(raw) - len(raw.rstrip("$"))
        if trailing % 2 == 1:  # an odd number of '$' escapes the newline
            pending += raw[:-1].lstrip() if pending else raw[:-1]
            continue
        yield pending + (raw.lstrip() if pending else raw)
        pending = ""
    if pending:
        yield pending


class ManifestParser:
    """Collect build edges from a Ninja manifest (and the files it includes)."""

    def __init__(self, build_dir: str, read_file: Callable[[str], str]):
        self.build_dir = os.path.abspath(build_dir)
        self.read_file = read_file
        self.variables: Dict[str, str] = {}
        self.edges: List[BuildEdge] = []

    def parse(self, text: str) -> None:
        for line in _logical_lines(text):
            if not line or line[0] in " \t#":
                continue  # blank, comment, or an indented binding of rule/build
            if line.startswith("build "):
                self.edges.append(self._parse_build(line[len("build ") :]))
            elif line.startswith(("include ", "subninja ")):
                self.parse(self.read_file(line.split(None, 1)[1].strip()))
            else:
                variable = _TOP_LEVEL_VARIABLE.match(line)
                if variable:
                    self.variables[variable[1]] = self._expand(variable[2])

    def _expand(self, token: str) -> str:
        def substitute(match: "re.Match[str]") -> str:
            if match["escaped"] is not None:
                return match["escaped"]
            name = match["braced"] or match["plain"]
            if name not in self.variables:
                raise CheckError(f"build.ninja uses an undefined variable: ${name}")
            return self.variables[name]

        if "$" in _DOLLAR.sub("", token):
            raise CheckError(f"unsupported '$' syntax in build.ninja: {token!r}")
        return _DOLLAR.sub(substitute, token)

    def _node(self, token: str) -> str:
        """A graph node name: expanded, normalised, relative to the build dir if inside."""
        path = os.path.normpath(self._expand(token))
        if os.path.isabs(path) and path.startswith(self.build_dir + os.sep):
            path = os.path.relpath(path, self.build_dir)
        return path

    def _parse_build(self, statement: str) -> BuildEdge:
        tokens = _PATH_TOKEN.findall(statement)
        if ":" not in tokens:
            raise CheckError(f"build statement without ':' : build {statement}")
        colon = tokens.index(":")
        # explicit and implicit outputs; "$workdir/x" and "x" normalise to one node
        outputs = list(dict.fromkeys(self._node(t) for t in tokens[:colon] if t != "|"))
        if colon + 1 >= len(tokens):
            raise CheckError(f"build statement without a rule: build {statement}")
        rule = tokens[colon + 1]
        sections: Dict[str, List[str]] = {"": [], "|": [], "||": [], "|@": []}
        section = ""
        for token in tokens[colon + 2 :]:
            if token in sections and token != "":
                section = token
            else:
                sections[section].append(self._node(token))
        return BuildEdge(
            outputs=outputs,
            rule=rule,
            inputs=sections[""] + sections["|"],
            order_only=sections["||"],
        )


def parse_manifest(text: str, build_dir: str, read_file: Callable[[str], str]) -> List[BuildEdge]:
    parser = ManifestParser(build_dir, read_file)
    parser.parse(text)
    return parser.edges


def load_manifest(build_dir: str) -> List[BuildEdge]:
    def read_file(name: str) -> str:
        path = os.path.join(build_dir, name)
        try:
            with open(path, encoding="utf-8") as handle:
                return handle.read()
        except OSError as error:
            raise CheckError(f"cannot read {path}: {error}")

    return parse_manifest(read_file("build.ninja"), build_dir, read_file)


# --------------------------------------------------------------------------------------
# The check
# --------------------------------------------------------------------------------------


class DependencyGraph:
    """Which nodes must be built before which, over all kinds of ninja inputs."""

    def __init__(self, edges: Iterable[BuildEdge]):
        self.edge_of: Dict[str, BuildEdge] = {}
        self._dependents: Dict[str, List[str]] = defaultdict(list)
        for edge in edges:
            for output in edge.outputs:
                self.edge_of[output] = edge
                for source in edge.all_inputs:
                    self._dependents[source].append(output)

    def built_after(self, starts: Iterable[str]) -> Set[str]:
        """Every node that ninja builds after at least one of `starts` (starts included)."""
        seen: Set[str] = set()
        stack = list(starts)
        while stack:
            node = stack.pop()
            if node in seen:
                continue
            seen.add(node)
            stack.extend(self._dependents.get(node, ()))
        return seen


@dataclass(frozen=True)
class Violation:
    obj: str
    target: str  # CMake target owning the object
    header: str  # one header of the library the object includes
    missing: str  # step target the object is not ordered after


@dataclass
class Report:
    objects_checked: int = 0
    objects_using_3rdparty: int = 0
    objects_per_library: Dict[str, int] = field(default_factory=lambda: defaultdict(int))
    violations: List[Violation] = field(default_factory=list)
    unmapped: List[Tuple[str, str]] = field(default_factory=list)  # (object, header)
    warnings: List[str] = field(default_factory=list)

    @property
    def exit_code(self) -> int:
        return 1 if self.violations or self.unmapped else 0


def check(edges: List[BuildEdge], deps: List[DepsRecord], build_dir: str) -> Report:
    graph = DependencyGraph(edges)
    roots = third_party_roots(build_dir)
    built_after_step: Dict[str, Set[str]] = {}  # library name -> nodes ordered after it
    report = Report()

    stale = [record.target for record in deps if not record.valid]
    if stale:
        report.warnings.append(f"{len(stale)} deps records are STALE (object rebuilt later?)")

    for record in sorted(deps, key=lambda r: r.target):
        if record.target not in graph.edge_of:
            report.warnings.append(f"{record.target} has deps but is not in build.ninja")
            continue
        report.objects_checked += 1
        first_header: Dict[str, str] = {}  # library name -> first header of it
        for header in record.headers:
            try:
                library = owning_library(header, build_dir, roots)
            except UnmappedHeader as error:
                report.unmapped.append((record.target, str(error)))
                continue
            if library is not None:
                first_header.setdefault(library.name, header)
        if not first_header:
            continue

        report.objects_using_3rdparty += 1
        for library in LIBRARIES:
            if library.name not in first_header:
                continue
            report.objects_per_library[library.name] += 1
            if library.name not in built_after_step:
                built_after_step[library.name] = graph.built_after(library.accepted_targets)
            if record.target not in built_after_step[library.name]:
                report.violations.append(
                    Violation(
                        obj=record.target,
                        target=graph.edge_of[record.target].owning_target,
                        header=first_header[library.name],
                        missing=library.accepted_targets[0],
                    )
                )

    deps_targets = {record.target for record in deps}
    unscanned = sorted(
        output
        for edge in edges
        if re.match(r"(C|CXX)_COMPILER__", edge.rule)
        for output in edge.outputs
        if output not in deps_targets
    )
    if unscanned:
        report.warnings.append(
            f"{len(unscanned)} compile edges have no deps record and were not checked "
            f"(not built yet?), e.g. {unscanned[0]}"
        )
    return report


# --------------------------------------------------------------------------------------
# Command line
# --------------------------------------------------------------------------------------


def print_report(report: Report) -> None:
    for warning in report.warnings:
        print(f"warning: {warning}", file=sys.stderr)
    for obj, header in report.unmapped:
        print(f"UNMAPPED  object={obj}  header=3rdparty/{header}  (no library owns it)")
    for v in sorted(report.violations, key=lambda v: (v.missing, v.obj)):
        print(f"VIOLATION object={v.obj}  target={v.target}  header={v.header}  missing={v.missing}")
    print(f"objects checked:                 {report.objects_checked}")
    print(f"objects including 3rdparty:      {report.objects_using_3rdparty}")
    for library in LIBRARIES:
        count = report.objects_per_library.get(library.name, 0)
        print(f"  {library.name:<12} objects {count:5d}   step {library.accepted_targets[0]}")
    print(f"violations:                      {len(report.violations)}")
    print(f"unmapped 3rdparty headers:       {len(report.unmapped)}")


def main(argv: List[str]) -> int:
    if len(argv) != 2 or argv[1] in ("-h", "--help"):
        print(__doc__, file=sys.stderr)
        return 2
    build_dir = argv[1]
    try:
        if not os.path.isfile(os.path.join(build_dir, "build.ninja")):
            raise CheckError(f"{build_dir} has no build.ninja")
        report = check(load_manifest(build_dir), load_deps(build_dir), build_dir)
    except CheckError as error:
        print(f"error: {error}", file=sys.stderr)
        return 2
    print_report(report)
    return report.exit_code


if __name__ == "__main__":
    sys.exit(main(sys.argv))
