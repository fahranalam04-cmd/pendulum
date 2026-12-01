#!/usr/bin/env python3
"""Fetch the pinned WebAssembly spec test suites.

Clones each pinned tag of WebAssembly/spec into $PENDULUM_DATA/spec/<tag>
(shallow, line endings untouched) and verifies the commit hash against
conformance/pins.json. Exits non-zero if a pin does not match.

Environment:
  PENDULUM_DATA      where corpora live (default: <repo>/.data)
  PENDULUM_SPEC_URL  alternative clone source, e.g. a local mirror
"""
import json
import os
import pathlib
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent


def data_dir() -> pathlib.Path:
    return pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))


def git(cwd, *args) -> str:
    r = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"git {' '.join(args)} failed in {cwd}:\n{r.stderr}")
    return r.stdout.strip()


def fetch(tag: str, commit: str, url: str) -> pathlib.Path:
    dest = data_dir() / "spec" / tag
    if (dest / ".git").exists() and git(dest, "rev-parse", "HEAD") == commit:
        print(f"{tag}: already at {commit}")
        return dest
    dest.mkdir(parents=True, exist_ok=True)
    if not (dest / ".git").exists():
        git(dest, "init", "-q")
        # The suites must be byte-exact: some tests are about CR and LF.
        git(dest, "config", "core.autocrlf", "false")
        git(dest, "remote", "add", "origin", url)
    else:
        git(dest, "remote", "set-url", "origin", url)
    git(dest, "fetch", "-q", "--depth", "1", "origin", "tag", tag)
    git(dest, "checkout", "-q", "--force", commit)
    head = git(dest, "rev-parse", "HEAD")
    if head != commit:
        sys.exit(f"{tag}: expected commit {commit}, got {head}")
    print(f"{tag}: fetched {commit}")
    return dest


def main() -> None:
    pins = json.loads((REPO / "conformance" / "pins.json").read_text(encoding="utf-8"))
    url = os.environ.get("PENDULUM_SPEC_URL", pins["spec_repository"])
    for tier in pins["tiers"].values():
        fetch(tier["tag"], tier["commit"], url)


if __name__ == "__main__":
    main()
