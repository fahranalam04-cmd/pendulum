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
reported, and --strict makes that an error (the Pages workflow passes it).

Needs wasi-sdk 34: WASI_SDK_PATH set to its root. The two small guests are
committed (each a few kilobytes) so that the page works from a checkout; SQLite
(1.8 MB) is built from the official amalgamation pinned by SHA-256 in
conformance/real_programs/programs.json, with the same flags the real-program
comparison uses but from inside the source directory (build_sqlite says why).
Every guest then loses the custom sections that name the build host
(KEEP_CUSTOM below).
"""
import argparse
import filecmp
import json
import os
import pathlib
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

# Custom sections a guest keeps: function names (the debugger and the page show
# them) and target_features. The rest say where and with what the toolchain was
# built, not what the program does: wasi-sdk's libc carries DWARF whose strings
# name the directory it was compiled in (C:\... in the Windows release), and
# "producers" holds clang's version string, which the Windows and Linux
# releases of wasi-sdk 34 spell differently for the same LLVM commit. Left in,
# they made every guest built on the Pages runner differ from the one built on
# Windows. No instruction reads them, so step counts and state hashes are the
# same with or without them.
KEEP_CUSTOM = {"name", "target_features"}


def _leb(b: bytes, i: int) -> tuple[int, int]:
    r = s = 0
    while True:
        x = b[i]
        i += 1
        r |= (x & 0x7F) << s
        s += 7
        if x < 0x80:
            return r, i


def sections(b: bytes) -> list[tuple[int, str, bytes]]:
    """(id, custom-section name or "", whole section bytes) for each section."""
    if b[:8] != b"\0asm\1\0\0\0":
        sys.exit("not a WebAssembly module")
    out, i = [], 8
    while i < len(b):
        start = i
        sid = b[i]
        n, i = _leb(b, i + 1)
        name = ""
        if sid == 0:
            ln, j = _leb(b, i)
            name = b[j:j + ln].decode("utf-8", "replace")
        i += n
        out.append((sid, name, b[start:i]))
    return out


def strip_host_sections(path: pathlib.Path) -> None:
    b = path.read_bytes()
    kept = [raw for sid, name, raw in sections(b) if sid != 0 or name in KEEP_CUSTOM]
    path.write_bytes(b[:8] + b"".join(kept))


def describe(path: pathlib.Path) -> str:
    """Each section's size and SHA-256 prefix, to show where two builds differ."""
    import hashlib
    rows = []
    for sid, name, raw in sections(path.read_bytes()):
        rows.append(f"  section {sid:2} {name or '':16} {len(raw):9} bytes  {hashlib.sha256(raw).hexdigest()[:16]}")
    return "\n".join(rows)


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
    strip_host_sections(out)
    return out


def build_sqlite(cc: str) -> pathlib.Path:
    """Builds SQLite from the pinned amalgamation, always here, never copied:
    clang is run inside the source directory and given the file names alone.
    shell.c keeps its assert()s, and each one stores __FILE__, so a build
    given an absolute path carries the build machine's directory in its data
    segment. That made the Linux build differ from the Windows one in the
    code and data sections (the strings move every address after them); with
    relative names the two are byte for byte the same. The output's file name
    also lands in the name section, so it is always sqlite3.wasm."""
    out = HERE / "sqlite" / "sqlite3.wasm"
    out.parent.mkdir(parents=True, exist_ok=True)
    data = pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))
    cache = data / "dl"
    cache.mkdir(parents=True, exist_ok=True)
    zipped = realprog.download("sqlite-amalgamation-3540100.zip", cache)
    src = data / "realprog-src"
    with zipfile.ZipFile(zipped) as z:
        z.extractall(src)
    d = src / "sqlite-amalgamation-3540100"
    cmd = [cc, "--target=wasm32-wasip1", "shell.c", "sqlite3.c", *realprog.SPEC["builds"]["sqlite3.wasm"]["flags"],
           "-o", str(out.resolve())]
    print("building sqlite3.wasm ...", flush=True)
    r = subprocess.run(cmd, cwd=d, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit("build of sqlite3.wasm failed:\n" + r.stderr[-2000:])
    strip_host_sections(out)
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
                    print("fresh build:")
                    print(describe(fresh))
                    if committed.exists():
                        print("committed:")
                        print(describe(committed))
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
            print(describe(out))
            if a.strict:
                sys.exit(1)


if __name__ == "__main__":
    main()
