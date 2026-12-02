#!/usr/bin/env python3
"""Fetch the pinned wasmtime C API release used as the fuzzing oracle.

Unpacks it under $PENDULUM_DATA/wasmtime-c-api and prints the directory to
pass to CMake as -DPENDULUM_WASMTIME_C_API=<dir>. The archive is verified
against the SHA-256 in conformance/pins.json. Only the Windows (MinGW)
archive has a pinned checksum, because that is the only one this project has
ever downloaded; on Linux the script fetches the release without one and
says so.
"""
import hashlib
import json
import os
import pathlib
import shutil
import sys
import tarfile
import urllib.request
import zipfile

REPO = pathlib.Path(__file__).resolve().parent.parent


def main() -> None:
    pin = json.loads((REPO / "conformance" / "pins.json").read_text(encoding="utf-8"))["wasmtime_c_api"]
    entry = pin["windows_mingw"] if os.name == "nt" else pin["linux"]
    data = pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))
    dest = data / "wasmtime-c-api"
    root = dest / entry["root"]
    if (root / "include" / "wasmtime.h").exists():
        print(root.as_posix())
        return
    dest.mkdir(parents=True, exist_ok=True)
    archive = dest / entry["url"].rsplit("/", 1)[1]
    req = urllib.request.Request(entry["url"], headers={"User-Agent": "pendulum-fetch"})
    with urllib.request.urlopen(req) as r, open(archive, "wb") as f:
        shutil.copyfileobj(r, f)
    digest = hashlib.sha256(archive.read_bytes()).hexdigest()
    if entry["sha256"] is None:
        print(f"warning: no pinned checksum for this platform; got sha256 {digest}", file=sys.stderr)
    elif digest != entry["sha256"]:
        archive.unlink()
        sys.exit(f"SHA-256 mismatch: got {digest}, expected {entry['sha256']}")
    if archive.suffix == ".zip":
        with zipfile.ZipFile(archive) as z:
            z.extractall(dest)
    else:
        with tarfile.open(archive) as t:
            t.extractall(dest)
    archive.unlink()
    print(root.as_posix())


if __name__ == "__main__":
    main()
