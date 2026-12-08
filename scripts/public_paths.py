#!/usr/bin/env python3
"""Keeps machine-specific paths out of what the repository publishes.

Reports record the command that produced them. Before this script they did
so with the repository's own path replaced by "." and every other path as
typed, which put directories of the development machine (where tools and
data live, the user's home) into committed files. The harnesses now build
that field with `public_command()`, and this script checks and repairs the
tree:

  python scripts/public_paths.py --check   # exit 1 if a tracked file has such a path
  python scripts/public_paths.py --fix     # rewrite the reports' "command" fields

A path is rewritten as follows: inside the repository -> relative to it;
inside $PENDULUM_DATA -> "$PENDULUM_DATA/..."; any other absolute path ->
"<local>/" plus its last component, so that a reader still sees which tool
was given (iwasm.exe, python.exe) but not where it was.

The check looks at every tracked file for an absolute path under a user's
home (C:/Users/..., /home/..., /Users/... in any slash style, JSON-escaped
or not), a drive-letter path outside the repository in reports/, a Markdown
file, or code and configuration (.mjs, .js, .py, .sh, .yml, .html, .json,
CMake), this
machine's host name, and e-mail addresses other than the commit trailer's.
It is part of `ctest` (test "public-paths").
"""
from __future__ import annotations

import argparse
import json
import os
import pathlib
import re
import socket
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent

# Absolute paths, Windows (C:/..., C:\..., C:\\...) or POSIX-style drive
# mounts (/c/...), up to the next character that cannot be part of one.
ABS = re.compile(r"(?:(?<![A-Za-z0-9])[A-Za-z]:(?:/|\\\\|\\)|(?<![A-Za-z0-9.])/(?:[a-z]|home|Users)/)[^\s\"',;]*")
HOME = re.compile(r"(?i)(?:[A-Za-z]:(?:/|\\\\|\\)Users(?:/|\\\\|\\)|/home/|/Users/|/c/Users/)[^\s\"'/\\]{2,}")
EMAIL = re.compile(r"[A-Za-z0-9._%+-]+@[A-Za-z0-9.-]+\.[A-Za-z]{2,}")
ALLOWED_EMAILS = {"noreply@anthropic.com"}


def _norm(p: str) -> str:
    return p.replace("\\\\", "/").replace("\\", "/").rstrip("/")


def _roots() -> list[tuple[str, str]]:
    roots = [(_norm(str(REPO)), ".")]
    data = os.environ.get("PENDULUM_DATA")
    if data:
        roots.append((_norm(str(pathlib.Path(data).resolve())), "$PENDULUM_DATA"))
        roots.append((_norm(data), "$PENDULUM_DATA"))
    return roots


def public_path_text(text: str) -> str:
    """`text` with every absolute path made public (see the module doc)."""
    roots = _roots()

    def one(m: re.Match) -> str:
        p = _norm(m.group(0))
        for root, name in roots:
            if p.lower() == root.lower():
                return name
            if p.lower().startswith(root.lower() + "/"):
                rest = p[len(root) + 1:]
                return rest if name == "." else f"{name}/{rest}"
        return "<local>/" + p.rsplit("/", 1)[-1]

    return ABS.sub(one, text)


def public_command(argv: list[str]) -> str:
    """The command line a report records: `python script args...`, with paths
    made public."""
    return "python " + " ".join(public_path_text(a).replace("\\", "/") for a in argv)


def _fix_commands(node) -> int:
    changed = 0
    if isinstance(node, dict):
        for k, v in node.items():
            if k == "command" and isinstance(v, str):
                new = public_path_text(v)
                if new != v:
                    node[k] = new
                    changed += 1
            else:
                changed += _fix_commands(v)
    elif isinstance(node, list):
        for v in node:
            changed += _fix_commands(v)
    return changed


def fix() -> int:
    total = 0
    for path in sorted((REPO / "reports").glob("*.json")):
        doc = json.loads(path.read_text(encoding="utf-8"))
        n = _fix_commands(doc)
        if n:
            path.write_text(json.dumps(doc, indent=1) + "\n", encoding="utf-8", newline="\n")
            print(f"{path.relative_to(REPO).as_posix()}: {n} command field(s) rewritten")
            total += n
    print(f"{total} field(s) rewritten")
    return 0


# Files in which any drive-letter path outside the repository counts, besides
# reports/: documents, and code and configuration that might carry a default
# path of the development machine (web/test/pw.mjs once pointed at another
# project's directory under D:/tools, which only this wider check would see).
CHECKED_FOR_DRIVE_PATHS = (".md", ".mjs", ".js", ".py", ".sh", ".yml", ".yaml", ".html", ".json", ".cmake",
                           "CMakeLists.txt")

# "D:/...", "C:" followed by a backslash and "...", "/d/...": a placeholder in prose, not a path.
PLACEHOLDER = re.compile(r"^(?:[A-Za-z]:|/[a-z])[/\\]+\.\.\.")

# Negative control, run before every check: strings the check must flag
# (plain, backslashed, and backslashed as JSON escapes them).
PLANTED = ["C:/Users/someone/x", "C:\\Users\\someone\\x", "C:\\\\Users\\\\someone\\\\x", "/home/someone/x",
           "/c/Users/someone/x", "someone@example.com"]


# And for the drive-letter check: a default path in code must be flagged, a
# placeholder in prose must not.
PLANTED_DRIVE = ("web/test/x.mjs", "const dir = process.env.X ?? 'D:/tools/other-project-data/node';")
NOT_FLAGGED_DRIVE = ("scripts/x.sh", "# native CMake needs D:/... rather than /d/...")


def drive_hits(rel: str, line: str) -> list[str]:
    if not (rel.startswith("reports/") or rel.endswith(CHECKED_FOR_DRIVE_PATHS)):
        return []
    return [m.group(0) for m in ABS.finditer(line) if public_path_text(m.group(0)) != m.group(0)
            and not m.group(0).startswith(".") and not PLACEHOLDER.match(m.group(0))]


def check() -> int:
    for planted in PLANTED:
        if not (HOME.search(planted) or EMAIL.search(planted)):
            print(f"the check itself is broken: it does not flag {planted}")
            return 2
    if not drive_hits(*PLANTED_DRIVE) or drive_hits(*NOT_FLAGGED_DRIVE):
        print("the check itself is broken: its drive-letter rule misjudges a planted line")
        return 2
    files = subprocess.run(["git", "ls-files", "-z"], cwd=REPO, capture_output=True, text=True,
                           check=True).stdout.split("\0")
    host = socket.gethostname()
    problems = []
    for rel in files:
        if not rel or rel == "scripts/public_paths.py":
            continue
        try:
            text = (REPO / rel).read_text(encoding="utf-8")
        except (UnicodeDecodeError, OSError):
            continue  # binary files (the test program, fixtures)
        for i, line in enumerate(text.splitlines(), 1):
            hits = [m.group(0) for m in HOME.finditer(line)]
            hits += drive_hits(rel, line)
            if host and len(host) > 3 and host.lower() in line.lower():
                hits.append(host)
            hits += [e for e in EMAIL.findall(line) if e.lower() not in ALLOWED_EMAILS]
            for h in hits:
                problems.append(f"{rel}:{i}: {h[:80]}")
    for p in problems:
        print(p)
    print(f"{len(problems)} machine-specific path(s), host name(s) or address(es) in tracked files")
    return 1 if problems else 0


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--check", action="store_true")
    g.add_argument("--fix", action="store_true")
    args = ap.parse_args()
    return fix() if args.fix else check()


if __name__ == "__main__":
    sys.exit(main())
