#!/usr/bin/env python3
"""Run fast, no-build Clang syntax checks and clang-tidy-diff on changed CUBRID files."""

from __future__ import annotations

import argparse
from concurrent.futures import ThreadPoolExecutor, as_completed
import json
import os
from pathlib import Path
import re
import shlex
import shutil
import subprocess
import sys
import tempfile
import time
from typing import Iterable

SOURCE_EXTS = {".c", ".cpp", ".cc", ".cxx", ".C", ".CPP"}
HEADER_EXTS = {".h", ".hpp", ".hh", ".hxx", ".H", ".HPP"}
ALL_CXX_EXTS = SOURCE_EXTS | HEADER_EXTS

DEFAULT_TIDY_CHECKS = ",".join(
    [
        "-*",
        "clang-diagnostic-*",
        "bugprone-*",
        "-bugprone-easily-swappable-parameters",
        "-bugprone-narrowing-conversions",
        "-bugprone-branch-clone",
        "-bugprone-macro-parentheses",
        "-bugprone-signed-bitwise",
        "-bugprone-implicit-widening-of-multiplication-result",
    ]
)

# Third-party directories excluded from static analysis (mirrors check.yml cppcheck).
EXCLUDED_PREFIXES = ("src/heaplayers/",)


def is_excluded(rel_path: str) -> bool:
    return rel_path.startswith(EXCLUDED_PREFIXES)

# Flags emitted by CUBRID's GCC CMake config that are irrelevant or unsupported for Clang syntax/tidy checks.
STRIP_EXACT_FLAGS = {
    "-fno-inline",
    "-ggdb",
    "-ggdb3",
    "-g",
    "-fPIE",
    "-fPIC",
    "-fstack-protector-strong",
    "-finline-functions",
    "-Werror",
}
STRIP_PREFIX_FLAGS = (
    "-fdebug-prefix-map=",
    "-O",
)

DIAG_RE = re.compile(
    r"^(?P<file>[^:\n]+):(?P<line>\d+):(?P<col>\d+):\s+"
    r"(?P<level>warning|error|fatal error):\s+(?P<msg>.+)$"
)


def detect_repo_root(explicit: str | None) -> Path:
    if explicit:
        return Path(explicit).resolve()
    res = subprocess.run(
        ["git", "rev-parse", "--show-toplevel"],
        capture_output=True,
        text=True,
        check=False,
    )
    if res.returncode == 0 and res.stdout.strip():
        return Path(res.stdout.strip()).resolve()
    return Path.cwd().resolve()


def detect_clang_tidy_diff(explicit: str | None) -> str | None:
    if explicit:
        return explicit
    for name in ["clang-tidy-diff.py", *(f"clang-tidy-diff-{v}.py" for v in range(25, 13, -1))]:
        on_path = shutil.which(name)
        if on_path:
            return on_path
    candidates: list[Path] = []
    brew_root = Path("/home/linuxbrew/.linuxbrew/Cellar/llvm")
    if brew_root.is_dir():
        candidates.extend(sorted(brew_root.glob("*/share/clang/clang-tidy-diff*.py"), reverse=True))
    candidates.extend(sorted(Path("/usr").glob("lib/llvm-*/share/clang/clang-tidy-diff*.py"), reverse=True))
    candidates.extend(sorted(Path("/usr/share/clang").glob("clang-tidy-diff*.py"), reverse=True))
    candidates.append(Path("/usr/bin/clang-tidy-diff.py"))
    for cand in candidates:
        if cand.is_file():
            return str(cand)
    return None


def git_changed_files(repo_root: Path, base: str, head: str) -> list[str]:
    cmd = [
        "git",
        "-C",
        str(repo_root),
        "-c",
        "core.quotePath=false",
        "diff",
        "--name-only",
        "--diff-filter=ACMR",
        base,
        head,
    ]
    res = subprocess.run(cmd, capture_output=True, text=True, check=True)
    return [line.strip() for line in res.stdout.splitlines() if line.strip()]


def load_compile_db(build_dir: Path) -> list[dict]:
    db_path = build_dir / "compile_commands.json"
    if not db_path.is_file():
        raise FileNotFoundError(f"compile_commands.json not found in {build_dir}")
    with db_path.open("r", encoding="utf-8") as fp:
        return json.load(fp)


def mode_priority(entry: dict) -> int:
    cmd = entry.get("command") or " ".join(entry.get("arguments", []))
    if "-DSERVER_MODE" in cmd:
        return 0
    if "-DCS_MODE" in cmd:
        return 1
    if "-DSA_MODE" in cmd:
        return 2
    return 3


def index_compile_db(db: list[dict], repo_root: Path) -> dict[str, list[dict]]:
    by_rel: dict[str, list[dict]] = {}
    for entry in db:
        raw_file = entry.get("file", "")
        if not raw_file:
            continue
        p = Path(raw_file)
        if not p.is_absolute():
            p = (Path(entry["directory"]) / p).resolve()
        else:
            p = p.resolve()
        try:
            rel = p.relative_to(repo_root).as_posix()
        except ValueError:
            rel = p.as_posix()
        by_rel.setdefault(rel, []).append(entry)
    for rel in by_rel:
        by_rel[rel].sort(key=mode_priority)
    return by_rel


def translate_tokens(
    tokens: list[str],
    *,
    clang: str,
    clangxx: str,
    syntax_only: bool,
    extra_warn: list[str],
) -> list[str]:
    if not tokens:
        return tokens
    idx = 0
    if Path(tokens[0]).name == "ccache" and len(tokens) > 1:
        idx = 1
    compiler_name = Path(tokens[idx]).name
    is_cpp = any(k in compiler_name for k in ("++", "clang++", "g++", "cxx"))
    new_compiler = clangxx if is_cpp else clang

    out = [new_compiler]
    i = idx + 1
    n = len(tokens)
    while i < n:
        tok = tokens[i]
        if tok == "-o" and i + 1 < n:
            i += 2
            continue
        if syntax_only and tok == "-c":
            i += 1
            continue
        if tok in STRIP_EXACT_FLAGS or tok.startswith(STRIP_PREFIX_FLAGS):
            i += 1
            continue
        out.append(tok)
        i += 1

    # Ensure C/C++ mode and suppress known CUBRID GCC/C++ extension noise in Clang.
    added = [
        "-Qunused-arguments",
        "-Wno-vla-cxx-extension",
        "-Wno-unknown-warning-option",
    ]
    if syntax_only:
        added.extend(["-fsyntax-only", "-fdiagnostics-show-option"])
        added.extend(extra_warn)
    # Insert added flags before trailing source filename if present (safe anywhere for -fsyntax-only,
    # keeping source file last is cleanest).
    if len(out) > 1 and not out[-1].startswith("-"):
        return out[:-1] + added + [out[-1]]
    return out + added


def entry_tokens(entry: dict) -> list[str]:
    if "arguments" in entry and entry["arguments"]:
        return list(entry["arguments"])
    return shlex.split(entry["command"])


def find_header_includers(
    headers: Iterable[str],
    indexed_db: dict[str, list[dict]],
    repo_root: Path,
    limit_per_header: int = 2,
) -> list[str]:
    targets: list[str] = []
    seen: set[str] = set()
    search_dirs = [repo_root / "src", repo_root / "cubrid-cci" / "src"]
    existing_dirs = [str(d) for d in search_dirs if d.is_dir()]
    if not existing_dirs:
        return targets

    for hdr in headers:
        hdr_name = Path(hdr).name
        pattern = rf'#\s*include\s*[<"]([^">]*/)?{re.escape(hdr_name)}[>"]'
        res = subprocess.run(
            ["grep", "-rlE", "--include=*.c", "--include=*.cpp", pattern, *existing_dirs],
            capture_output=True,
            text=True,
            check=False,
        )
        added = 0
        for match in res.stdout.splitlines():
            rel = Path(match).resolve().relative_to(repo_root).as_posix()
            if rel in indexed_db and rel not in seen:
                seen.add(rel)
                targets.append(rel)
                added += 1
                if added >= limit_per_header:
                    break
    return targets


def run_syntax_checks(
    entries: list[tuple[str, dict]],
    *,
    clang: str,
    clangxx: str,
    extra_warn: list[str],
    jobs: int,
) -> tuple[float, list[tuple[str, int, str]]]:
    t0 = time.monotonic()
    results: list[tuple[str, int, str]] = []

    def _run_one(rel: str, entry: dict) -> tuple[str, int, str]:
        cmd = translate_tokens(
            entry_tokens(entry),
            clang=clang,
            clangxx=clangxx,
            syntax_only=True,
            extra_warn=extra_warn,
        )
        proc = subprocess.run(
            cmd,
            cwd=entry["directory"],
            capture_output=True,
            text=True,
            check=False,
        )
        output = (proc.stderr or "") + (proc.stdout or "")
        return rel, proc.returncode, output

    with ThreadPoolExecutor(max_workers=max(1, jobs)) as pool:
        futs = [pool.submit(_run_one, rel, entry) for rel, entry in entries]
        for fut in as_completed(futs):
            results.append(fut.result())

    results.sort(key=lambda item: item[0])
    return time.monotonic() - t0, results


def git_changed_lines(repo_root: Path, base: str, head: str) -> dict[str, set[int]]:
    """Return 1-based added/modified line numbers per repo-relative file path."""
    res = subprocess.run(
        ["git", "-C", str(repo_root), "-c", "core.quotePath=false", "diff", "-U0", base, head],
        capture_output=True,
        text=True,
        check=True,
    )
    changed: dict[str, set[int]] = {}
    cur_file: str | None = None
    for line in res.stdout.splitlines():
        if line.startswith("+++ b/"):
            cur_file = line[6:].strip()
        elif cur_file and line.startswith("@@ "):
            m = re.search(r"\+(\d+)(?:,(\d+))?", line)
            if not m:
                continue
            start = int(m.group(1))
            count = int(m.group(2)) if m.group(2) is not None else 1
            if count > 0:
                changed.setdefault(cur_file, set()).update(range(start, start + count))
    return changed


def filter_syntax_diagnostics(
    text: str, repo_root: Path, changed_lines: dict[str, set[int]] | None
) -> str:
    """Keep all errors; when changed_lines is given, keep only warnings on changed lines."""
    if changed_lines is None:
        return text
    repo_prefix = str(repo_root) + "/"
    kept: list[str] = []
    keep_context = False
    for line in text.splitlines():
        m = DIAG_RE.match(line)
        if m:
            fpath = m.group("file")
            if fpath.startswith(repo_prefix):
                fpath = fpath[len(repo_prefix) :]
            level = m.group("level")
            lineno = int(m.group("line"))
            if level != "warning" or lineno in changed_lines.get(fpath, ()):
                keep_context = True
                kept.append(line)
            else:
                keep_context = False
            continue
        if re.match(r"^\d+ warnings?( and \d+ errors?)? generated\.$", line):
            keep_context = False
            continue
        if keep_context:
            kept.append(line)
    return "\n".join(kept)


def filter_diff_to_files(diff_text: str, allowed_files: set[str]) -> str:
    """Keep only git diff hunks whose b/<path> exists in compile_commands.json and is not excluded."""
    chunks = re.split(r"(?=^diff --git )", diff_text, flags=re.MULTILINE)
    kept: list[str] = []
    for chunk in chunks:
        if not chunk.strip():
            continue
        m = re.search(r"^\+\+\+ b/(.+)$", chunk, flags=re.MULTILINE)
        if m:
            fpath = m.group(1).strip()
            if fpath in allowed_files and not is_excluded(fpath):
                kept.append(chunk)
    return "".join(kept)


def run_tidy_diff(
    indexed_db: dict[str, list[dict]],
    *,
    repo_root: Path,
    base: str,
    head: str,
    clang: str,
    clangxx: str,
    clang_tidy: str,
    clang_tidy_diff: str,
    checks: str,
    jobs: int,
    all_modes: bool,
) -> tuple[float, int, str]:
    t0 = time.monotonic()
    diff_res = subprocess.run(
        ["git", "-C", str(repo_root), "diff", "-U0", base, head],
        capture_output=True,
        text=True,
        check=True,
    )
    filtered_diff = filter_diff_to_files(diff_res.stdout, set(indexed_db.keys()))
    if not filtered_diff.strip():
        return time.monotonic() - t0, 0, ""

    sanitized_db = []
    for entries in indexed_db.values():
        selected = entries if all_modes else entries[:1]
        for entry in selected:
            new_entry = dict(entry)
            new_entry["command"] = " ".join(
                shlex.quote(t)
                for t in translate_tokens(
                    entry_tokens(entry),
                    clang=clang,
                    clangxx=clangxx,
                    syntax_only=False,
                    extra_warn=[],
                )
            )
            new_entry.pop("arguments", None)
            sanitized_db.append(new_entry)

    with tempfile.TemporaryDirectory(prefix="clang-tidy-db-") as tmpdir:
        tmp_db_path = Path(tmpdir) / "compile_commands.json"
        with tmp_db_path.open("w", encoding="utf-8") as fp:
            json.dump(sanitized_db, fp)

        cmd = [
            sys.executable,
            clang_tidy_diff,
            "-clang-tidy-binary",
            clang_tidy,
            "-p1",
            "-path",
            tmpdir,
            "-j",
            str(max(1, jobs)),
            "-quiet",
            f"-checks={checks}",
        ]
        proc = subprocess.run(
            cmd,
            cwd=repo_root,
            input=filtered_diff,
            capture_output=True,
            text=True,
            check=False,
        )
        output = (proc.stdout or "") + (proc.stderr or "")
        return time.monotonic() - t0, proc.returncode, output


def count_and_annotate(
    text: str, repo_root: Path, emit_annotations: bool
) -> tuple[int, int, list[str]]:
    warnings = 0
    errors = 0
    annotations: list[str] = []
    repo_prefix = str(repo_root) + "/"
    for line in text.splitlines():
        m = DIAG_RE.match(line)
        if not m:
            continue
        level = m.group("level")
        if level == "warning":
            warnings += 1
            gh_level = "warning"
        else:
            errors += 1
            gh_level = "error"
        if emit_annotations:
            fpath = m.group("file")
            if fpath.startswith(repo_prefix):
                fpath = fpath[len(repo_prefix) :]
            annotations.append(
                f"::{gh_level} file={fpath},line={m.group('line')},col={m.group('col')}::{m.group('msg')}"
            )
    return warnings, errors, annotations


def parse_args() -> argparse.Namespace:
    p = argparse.ArgumentParser(description=__doc__)
    p.add_argument("--build-dir", required=True, help="Directory containing compile_commands.json")
    p.add_argument("--repo-root", default=None, help="Git repository root (default: auto-detect)")
    p.add_argument("--base", default="HEAD~1", help="Base git ref (default: HEAD~1)")
    p.add_argument("--head", default="HEAD", help="Head git ref (default: HEAD)")
    p.add_argument("--files", nargs="*", default=None, help="Explicit file list instead of git diff")
    p.add_argument(
        "--mode",
        choices=("syntax", "tidy-diff", "both"),
        default="both",
        help="Check mode (default: both)",
    )
    p.add_argument("--clang", default="clang", help="clang C compiler path")
    p.add_argument("--clangxx", default="clang++", help="clang++ C++ compiler path")
    p.add_argument("--clang-tidy", default="clang-tidy", help="clang-tidy binary path")
    p.add_argument("--clang-tidy-diff", default=None, help="Path to clang-tidy-diff.py")
    p.add_argument("--jobs", type=int, default=os.cpu_count() or 4, help="Parallel worker count")
    p.add_argument(
        "--all-modes",
        action="store_true",
        help="Check every compile_commands entry per file (SERVER/SA/CS) instead of 1 representative entry",
    )
    p.add_argument("--checks", default=DEFAULT_TIDY_CHECKS, help="clang-tidy -checks filter")
    p.add_argument(
        "--extra-warn",
        default="",
        help="Space-separated extra -W flags for syntax mode",
    )
    p.add_argument(
        "--all-warnings",
        action="store_true",
        help="Show pre-existing warnings outside changed lines in syntax mode",
    )
    p.add_argument(
        "--fail-on-warning",
        action="store_true",
        help="Exit with non-zero status when any reported warning is found",
    )
    p.add_argument(
        "--github-annotations",
        action="store_true",
        help="Emit GitHub Actions ::warning/::error workflow commands",
    )
    return p.parse_args()


def main() -> int:
    args = parse_args()
    repo_root = detect_repo_root(args.repo_root)
    build_dir = Path(args.build_dir).resolve()

    if args.files is not None:
        raw_changed = args.files
    else:
        raw_changed = git_changed_files(repo_root, args.base, args.head)
    changed = [f for f in raw_changed if Path(f).suffix in ALL_CXX_EXTS and not is_excluded(f)]

    if not changed:
        print("No C/C++ source or header changes found; skipping Clang check.")
        return 0

    db = load_compile_db(build_dir)
    indexed_db = index_compile_db(db, repo_root)

    changed_sources = [f for f in changed if Path(f).suffix in SOURCE_EXTS]
    changed_headers = [f for f in changed if Path(f).suffix in HEADER_EXTS]

    target_sources = list(changed_sources)
    if changed_headers:
        includers = find_header_includers(changed_headers, indexed_db, repo_root)
        for inc in includers:
            if inc not in target_sources:
                target_sources.append(inc)

    syntax_entries: list[tuple[str, dict]] = []
    skipped_sources: list[str] = []
    for rel in target_sources:
        entries = indexed_db.get(rel)
        if not entries:
            skipped_sources.append(rel)
            continue
        if args.all_modes:
            for e in entries:
                syntax_entries.append((rel, e))
        else:
            syntax_entries.append((rel, entries[0]))

    print(
        f"Changed C/C++ files: {len(changed)} "
        f"(sources={len(changed_sources)}, headers={len(changed_headers)}), "
        f"compile tasks={len(syntax_entries)}, jobs={args.jobs}"
    )
    if skipped_sources:
        print(f"Not in compile_commands.json (skipped): {', '.join(skipped_sources)}")

    exit_code = 0
    all_annotations: list[str] = []
    extra_warn = shlex.split(args.extra_warn) if args.extra_warn else []

    changed_lines = (
        None
        if (args.files is not None or args.all_warnings)
        else git_changed_lines(repo_root, args.base, args.head)
    )

    if args.mode in ("syntax", "both") and syntax_entries:
        elapsed, results = run_syntax_checks(
            syntax_entries,
            clang=args.clang,
            clangxx=args.clangxx,
            extra_warn=extra_warn,
            jobs=args.jobs,
        )
        total_w = 0
        total_e = 0
        failed_files: list[str] = []
        print(f"\n=== clang -fsyntax-only ({len(syntax_entries)} TU(s) in {elapsed:.2f}s) ===")
        for rel, rc, out in results:
            filtered_out = filter_syntax_diagnostics(out, repo_root, changed_lines)
            if filtered_out.strip():
                print(filtered_out.rstrip())
            w, e, anns = count_and_annotate(filtered_out, repo_root, args.github_annotations)
            total_w += w
            total_e += e
            all_annotations.extend(anns)
            if rc != 0:
                failed_files.append(rel)
        print(f"syntax-only summary: {total_e} error(s), {total_w} warning(s), {elapsed:.2f}s")
        if failed_files or total_e > 0 or (args.fail_on_warning and total_w > 0):
            exit_code = 1

    if args.mode in ("tidy-diff", "both"):
        if args.files is not None:
            print("\nSkipping clang-tidy-diff (--files given without git diff range).")
        else:
            tidy_diff_bin = detect_clang_tidy_diff(args.clang_tidy_diff)
            if not tidy_diff_bin:
                print("ERROR: clang-tidy-diff.py not found", file=sys.stderr)
                return 2
            elapsed, rc, out = run_tidy_diff(
                indexed_db,
                repo_root=repo_root,
                base=args.base,
                head=args.head,
                clang=args.clang,
                clangxx=args.clangxx,
                clang_tidy=args.clang_tidy,
                clang_tidy_diff=tidy_diff_bin,
                checks=args.checks,
                jobs=args.jobs,
                all_modes=args.all_modes,
            )
            print(f"\n=== clang-tidy-diff ({elapsed:.2f}s) ===")
            if out.strip():
                print(out.rstrip())
            w, e, anns = count_and_annotate(out, repo_root, args.github_annotations)
            all_annotations.extend(anns)
            print(f"clang-tidy-diff summary: {e} error(s), {w} warning(s), {elapsed:.2f}s")
            if rc != 0 or e > 0 or (args.fail_on_warning and w > 0):
                exit_code = 1

    if args.github_annotations and all_annotations:
        print("\n=== GitHub Annotations ===")
        for ann in all_annotations:
            print(ann)

    return exit_code


if __name__ == "__main__":
    raise SystemExit(main())
