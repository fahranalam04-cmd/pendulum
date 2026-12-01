#!/usr/bin/env python3
"""Fetch the pinned WebAssembly/wasi-testsuite into $PENDULUM_DATA/wasi-testsuite.

The commit is taken from conformance/pins.json and verified after checkout.
Set PENDULUM_WASI_TESTSUITE_URL to clone from somewhere else (a local mirror).
"""
import json
import os
import pathlib
import subprocess
import sys

REPO = pathlib.Path(__file__).resolve().parent.parent


def git(cwd, *args) -> str:
    r = subprocess.run(["git", *args], cwd=cwd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"git {' '.join(args)} failed in {cwd}:\n{r.stderr}")
    return r.stdout.strip()


def main() -> None:
    pin = json.loads((REPO / "conformance" / "pins.json").read_text(encoding="utf-8"))["wasi_testsuite"]
    data = pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))
    dest = data / "wasi-testsuite"
    url = os.environ.get("PENDULUM_WASI_TESTSUITE_URL", pin["repository"])
    if (dest / ".git").exists() and git(dest, "rev-parse", "HEAD") == pin["commit"]:
        print(f"wasi-testsuite: already at {pin['commit']}")
        return
    dest.mkdir(parents=True, exist_ok=True)
    if not (dest / ".git").exists():
        git(dest, "init", "-q")
        git(dest, "config", "core.autocrlf", "false")
        git(dest, "remote", "add", "origin", url)
    else:
        git(dest, "remote", "set-url", "origin", url)
    git(dest, "fetch", "-q", "--depth", "1", "origin", pin["commit"])
    git(dest, "checkout", "-q", "--force", pin["commit"])
    head = git(dest, "rev-parse", "HEAD")
    if head != pin["commit"]:
        sys.exit(f"wasi-testsuite: expected {pin['commit']}, got {head}")
    print(f"wasi-testsuite: fetched {head}")


if __name__ == "__main__":
    main()
