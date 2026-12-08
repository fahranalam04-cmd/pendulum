#!/usr/bin/env python3
"""Build the guest programs the page runs (web/guests/README.md).

  python web/guests/build.py            build clapper.wasm and quicksort.wasm
  python web/guests/build.py --check    build them into a scratch directory and
                                        compare with the committed files
  python web/guests/build.py --sqlite   also put SQLite 3.54.1 at
                                        web/guests/sqlite/sqlite3.wasm (not committed)
  python web/guests/build.py --sqlite-only   only that

The SQLite binary's SHA-256 is pinned in web/guests/guests.json ("sha256", the
file the browser end-to-end check ran against); a build that differs is
reported, and --strict makes that an error.

Needs wasi-sdk 34: WASI_SDK_PATH set to its root. The two small guests are
committed (each a few kilobytes) so that the page works from a checkout; SQLite
(2 MB) is built from the official amalgamation pinned by SHA-256 in
conformance/real_programs/programs.json, with the same flags the real-program
comparison uses, or copied from $PENDULUM_DATA/realprog/sqlite if
scripts/fetch_real_programs.py already built it there.
"""
import argparse
import filecmp
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tempfile
import zipfile

HERE = pathlib.Path(__file__).resolve().parent
REPO = HERE.parent.parent
sys.path.insert(0, str(REPO / "scripts"))
import fetch_real_programs as realprog  # noqa: E402  (download(), build(), SPEC)

# name -> (source, extra flags). -Wl,--export=SYMBOL exports a data symbol as
# a global holding its address, which is how the page finds the framebuffer.
GUESTS = {
    "clapper": ("clapper/clapper.c", ["-Wl,--export=game", "-Wl,--export=screen"]),
    "quicksort": ("quicksort/quicksort.c", ["-Wl,--export=values", "-Wl,--export=swaps"]),
}
FLAGS = ["--target=wasm32-wasip1", "-O2", "-Wall", "-Wextra", "-Werror"]


def clang() -> str:
    cc = realprog.clang()
    if not cc:
        sys.exit("WASI_SDK_PATH is not set (wasi-sdk 34)")
    return cc


def build_guest(name: str, out_dir: pathlib.Path, cc: str) -> pathlib.Path:
    src, extra = GUESTS[name]
    out = out_dir / f"{name}.wasm"
    out.parent.mkdir(parents=True, exist_ok=True)
    cmd = [cc, *FLAGS, str(HERE / src), *extra, "-o", str(out)]
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"build of {name} failed:\n{r.stderr[-3000:]}")
    return out


def build_sqlite(cc: str) -> pathlib.Path:
    out = HERE / "sqlite" / "sqlite3.wasm"
    out.parent.mkdir(parents=True, exist_ok=True)
    data = pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))
    prebuilt = data / "realprog" / "sqlite" / "sqlite3.wasm"
    if prebuilt.exists():
        shutil.copyfile(prebuilt, out)
        print(f"sqlite3.wasm: copied from {prebuilt.name} built by scripts/fetch_real_programs.py")
        return out
    cache = data / "dl"
    cache.mkdir(parents=True, exist_ok=True)
    zipped = realprog.download("sqlite-amalgamation-3540100.zip", cache)
    src = data / "realprog-src"
    with zipfile.ZipFile(zipped) as z:
        z.extractall(src)
    d = src / "sqlite-amalgamation-3540100"
    realprog.build(out, [d / "shell.c", d / "sqlite3.c"], realprog.SPEC["builds"]["sqlite3.wasm"]["flags"], cc)
    return out


def main() -> None:
    ap = argparse.ArgumentParser(description=__doc__.splitlines()[0])
    ap.add_argument("--check", action="store_true", help="compare a fresh build with the committed files")
    ap.add_argument("--sqlite", action="store_true", help="also build or copy SQLite")
    ap.add_argument("--sqlite-only", action="store_true", help="build or copy SQLite only")
    ap.add_argument("--strict", action="store_true", help="fail if SQLite differs from the pinned SHA-256")
    a = ap.parse_args()
    cc = clang()
    if a.check:
        with tempfile.TemporaryDirectory() as tmp:
            bad = []
            for name in GUESTS:
                fresh = build_guest(name, pathlib.Path(tmp), cc)
                committed = HERE / name / f"{name}.wasm"
                same = committed.exists() and filecmp.cmp(fresh, committed, shallow=False)
                print(f"{name}.wasm: {'identical to the committed file' if same else 'DIFFERS from the committed file'}")
                if not same:
                    bad.append(name)
            sys.exit(1 if bad else 0)
    if not a.sqlite_only:
        for name in GUESTS:
            out = build_guest(name, HERE / name, cc)
            print(f"{out.relative_to(REPO).as_posix()}: {out.stat().st_size} bytes")
    if a.sqlite or a.sqlite_only:
        out = build_sqlite(cc)
        print(f"{out.relative_to(REPO).as_posix()}: {out.stat().st_size} bytes")
        pinned = next(g for g in json.loads((HERE / "guests.json").read_text())["guests"] if g["id"] == "sqlite").get("sha256")
        got = realprog.sha256(out)
        if got == pinned:
            print("sqlite3.wasm: SHA-256 matches the pinned binary")
        else:
            print(f"sqlite3.wasm: SHA-256 {got} DIFFERS from the pinned {pinned}: step counts, hashes and links on the page describe the pinned binary")
            if a.strict:
                sys.exit(1)


if __name__ == "__main__":
    main()
