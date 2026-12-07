#!/usr/bin/env python3
"""Repository static checks: ruff plus C++ and line-ending invariants."""

from __future__ import annotations

import pathlib
import re
import subprocess
import sys

ROOT = pathlib.Path(__file__).resolve().parents[1]

PYTHON_TARGETS = ["scripts", "tests/integration", "hooks/pre-commit"]

CPP_RULES: list[tuple[str, re.Pattern[str], str, object]] = [
    (
        "no-raw-with-timeout",
        re.compile(r"\blighter::with_timeout\b"),
        "use cancel-safe lilia::with_timeout from <lilia/async.h>",
        lambda p: (
            not p.as_posix().startswith("lilia/tests/")
            and p.as_posix() != "lilia/async.h"
        ),
    ),
    (
        "no-capturing-spawn-coroutine",
        re.compile(r"\bspawn\s*\(\s*\[[^\]]+\]"),
        "do not pass a capturing coroutine lambda to spawn() (CP.51 UAF); pass arguments explicitly",
        lambda _p: True,
    ),
    (
        "no-class-keyword",
        re.compile(r"^\s*class\s+[A-Za-z_]\w*(?:\s*[:{;]|\s+final\b)"),
        "use `struct` instead of `class` (docs/dev/code-style-guide.md)",
        lambda _p: True,
    ),
    (
        "no-std-function",
        re.compile(r"\bstd::function\s*<"),
        "use std::function_ref, std::move_only_function, or std::copyable_function",
        lambda _p: True,
    ),
    (
        "no-cassert",
        re.compile(r"#\s*include\s*<c?assert(?:\.h)?>|\bassert\s*\("),
        "do not use <cassert>/assert(); use contracts or lighter::check",
        lambda _p: True,
    ),
    (
        "no-raw-int-types",
        re.compile(r"\b(?:std::)?(?:u?int(?:8|16|32|64)_t|size_t|ptrdiff_t)\b"),
        "use lighter::types aliases (i64, u64, usize, isize, u8, ...)",
        lambda _p: True,
    ),
    (
        "platform-neutral-headers",
        re.compile(
            r"#\s*include\s*<(?:windows|winsock2|unistd|fcntl|pthread|sys/[^>]*)"
        ),
        "keep headers platform-neutral; include OS headers only in .cpp files",
        lambda p: p.suffix == ".h",
    ),
    (
        "no-raw-sqlite3",
        re.compile(r"\bsqlite3_|<sqlite3\.h>"),
        "keep sqlite3 C API inside lilia/store/sqlite.{h,cpp}",
        lambda p: (
            not p.as_posix().startswith("lilia/tests/")
            and p.as_posix() not in {"lilia/store/sqlite.h", "lilia/store/sqlite.cpp"}
        ),
    ),
]


def strip_line_comment(line: str) -> str:
    """Strip `//` comments outside string literals."""
    in_string = False
    escaped = False
    for idx, ch in enumerate(line):
        if escaped:
            escaped = False
            continue
        if in_string:
            if ch == "\\":
                escaped = True
            elif ch == '"':
                in_string = False
            continue
        if ch == '"':
            in_string = True
        elif ch == "/" and idx + 1 < len(line) and line[idx + 1] == "/":
            return line[:idx]
    return line


def check_cpp() -> list[str]:
    errors: list[str] = []
    lilia_dir = ROOT / "lilia"
    for path in sorted(lilia_dir.rglob("*")):
        if path.suffix not in {".h", ".cpp"} or not path.is_file():
            continue
        rel = path.relative_to(ROOT)
        try:
            text = path.read_text(encoding="utf-8")
        except UnicodeDecodeError:
            errors.append(f"utf8: {rel.as_posix()}: not valid UTF-8")
            continue
        for lineno, line in enumerate(text.splitlines(), 1):
            code = strip_line_comment(line)
            for rule, pattern, message, predicate in CPP_RULES:
                if predicate(rel) and pattern.search(code):
                    errors.append(f"{rule}: {rel.as_posix()}:{lineno}: {message}")
    return errors


def check_crlf() -> list[str]:
    errors: list[str] = []
    tracked = subprocess.check_output(["git", "ls-files", "-z"], cwd=ROOT).split(b"\0")
    for raw in tracked:
        if not raw:
            continue
        rel = pathlib.Path(raw.decode("utf-8"))
        if rel.parts[:2] == ("lilia", "data") or rel.name == "pixi.lock":
            continue
        full = ROOT / rel
        if not full.is_file():
            continue
        data = full.read_bytes()
        if b"\x00" in data:
            continue
        if b"\r\n" in data:
            errors.append(f"no-crlf: {rel.as_posix()}: contains CRLF line endings")
    return errors


def check_ruff() -> int:
    result = subprocess.run(["ruff", "check", *PYTHON_TARGETS], cwd=ROOT, check=False)
    return result.returncode


def main() -> int:
    ruff_rc = check_ruff()
    errors = check_cpp() + check_crlf()
    for error in errors:
        print(error, file=sys.stderr)
    if ruff_rc != 0 or errors:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
