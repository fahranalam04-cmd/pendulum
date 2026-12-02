#!/usr/bin/env python3
"""Fetch (and where necessary build) the real programs used for the
real-program comparison against wasmtime.

Everything goes under $PENDULUM_DATA/realprog. Downloads are verified
against the SHA-256 in conformance/real_programs/programs.json. SQLite and
Lua have no trustworthy published WASI binaries, so they are built from the
official sources with wasi-sdk: set WASI_SDK_PATH to its root. Without it the
script fetches the sources and skips the two builds.

Layout produced:
  realprog/quickjs/qjs-wasi.wasm
  realprog/cpython/python.wasm, realprog/cpython/lib/python3.15/...
  realprog/cpython-tests/test/...        (CPython's own test modules)
  realprog/wabt/{wat2wasm,wasm-objdump,wasm2wat}.wasm
  realprog/sqlite/sqlite3.wasm           (built)
  realprog/lua/lua.wasm                  (built)
"""
import hashlib
import json
import os
import pathlib
import shutil
import subprocess
import sys
import tarfile
import urllib.request
import zipfile

REPO = pathlib.Path(__file__).resolve().parent.parent
SPEC = json.loads((REPO / "conformance" / "real_programs" / "programs.json").read_text(encoding="utf-8"))


def sha256(path: pathlib.Path) -> str:
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def download(name: str, cache: pathlib.Path) -> pathlib.Path:
    info = SPEC["downloads"][name]
    dest = cache / name
    if dest.exists() and sha256(dest) == info["sha256"]:
        return dest
    print(f"downloading {name} ...", flush=True)
    req = urllib.request.Request(info["url"], headers={"User-Agent": "pendulum-fetch"})
    with urllib.request.urlopen(req) as r, open(dest, "wb") as f:
        shutil.copyfileobj(r, f)
    got = sha256(dest)
    if got != info["sha256"]:
        dest.unlink()
        sys.exit(f"{name}: SHA-256 mismatch: got {got}, expected {info['sha256']}")
    return dest


def clang() -> str | None:
    root = os.environ.get("WASI_SDK_PATH")
    if not root:
        return None
    for exe in ("clang.exe", "clang"):
        p = pathlib.Path(root) / "bin" / exe
        if p.exists():
            return str(p)
    return None


def build(out: pathlib.Path, sources: list[pathlib.Path], flags: list[str], cc: str) -> None:
    cmd = [cc, "--target=wasm32-wasip1", *[str(s) for s in sources], *flags, "-o", str(out)]
    print(f"building {out.name} ...", flush=True)
    r = subprocess.run(cmd, capture_output=True, text=True)
    if r.returncode != 0:
        sys.exit(f"build of {out.name} failed:\n{r.stderr[-2000:]}")


def main() -> None:
    data = pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))
    root = data / "realprog"
    cache = data / "dl"
    cache.mkdir(parents=True, exist_ok=True)

    # QuickJS
    (root / "quickjs").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(download("qjs-wasi.wasm", cache), root / "quickjs" / "qjs-wasi.wasm")

    # wabt tools
    (root / "wabt").mkdir(parents=True, exist_ok=True)
    for tool in ("wat2wasm.wasm", "wasm-objdump.wasm", "wasm2wat.wasm"):
        shutil.copyfile(download(tool, cache), root / "wabt" / tool)

    # Benchmark programs (bench/benchmarks.json).
    (root / "bench" / "brotli").mkdir(parents=True, exist_ok=True)
    shutil.copyfile(download("coremark.wasm", cache), root / "bench" / "coremark.wasm")
    shutil.copyfile(download("brotli.wasm", cache), root / "bench" / "brotli" / "brotli.wasm")
    shutil.copyfile(download("alice29.txt", cache), root / "bench" / "brotli" / "alice29.txt")
    shutil.copyfile(download("c-ray.wasm", cache), root / "bench" / "c-ray.wasm")
    shutil.copyfile(download("c-ray-scene", cache), root / "bench" / "c-ray-scene")

    # CPython: unpack once. Compiled bytecode caches are removed so that
    # every run starts from the same tree.
    py_zip = download("python-3.15.2-wasi_sdk-33.zip", cache)
    py_dir = root / "cpython"
    if not (py_dir / "python.wasm").exists():
        print("unpacking CPython ...", flush=True)
        with zipfile.ZipFile(py_zip) as z:
            z.extractall(py_dir)
    for cache_dir in py_dir.rglob("__pycache__"):
        shutil.rmtree(cache_dir, ignore_errors=True)

    # CPython's own test modules, from the matching source tag: the top-level
    # test files and the test.support package, importable as `test`.
    py_src = download("cpython-3.15.2-src.tar.gz", cache)
    tests_dir = root / "cpython-tests"
    if not (tests_dir / "test" / "support" / "__init__.py").exists():
        print("unpacking CPython's test modules ...", flush=True)
        prefix = "cpython-3.15.2/Lib/test/"
        with tarfile.open(py_src) as t:
            for member in t:
                if not member.isfile() or not member.name.startswith(prefix):
                    continue
                rel = member.name[len(prefix):]
                if "/" in rel and not rel.startswith("support/"):
                    continue
                if not rel.endswith(".py"):
                    continue
                out = tests_dir / "test" / rel
                out.parent.mkdir(parents=True, exist_ok=True)
                with t.extractfile(member) as src_f, open(out, "wb") as dst_f:
                    shutil.copyfileobj(src_f, dst_f)

    # SQLite and Lua: sources always, binaries if a wasi-sdk is available.
    sqlite_zip = download("sqlite-amalgamation-3540100.zip", cache)
    lua_tar = download("lua-5.5.1.tar.gz", cache)
    cc = clang()
    if not cc:
        print("WASI_SDK_PATH is not set: skipping the SQLite and Lua builds")
    else:
        src = data / "realprog-src"
        if not (root / "sqlite" / "sqlite3.wasm").exists():
            with zipfile.ZipFile(sqlite_zip) as z:
                z.extractall(src)
            d = src / "sqlite-amalgamation-3540100"
            (root / "sqlite").mkdir(parents=True, exist_ok=True)
            build(root / "sqlite" / "sqlite3.wasm", [d / "shell.c", d / "sqlite3.c"],
                  SPEC["builds"]["sqlite3.wasm"]["flags"], cc)
        if not (root / "lua" / "lua.wasm").exists():
            with tarfile.open(lua_tar) as t:
                t.extractall(src)
            d = src / "lua-5.5.1" / "src"
            sources = sorted(p for p in d.glob("*.c") if p.name != "luac.c")
            sources.append(REPO / "conformance" / "real_programs" / "lua_wasi_stubs.c")
            (root / "lua").mkdir(parents=True, exist_ok=True)
            build(root / "lua" / "lua.wasm", sources, SPEC["builds"]["lua.wasm"]["flags"], cc)

    print("real programs ready:")
    for p in sorted(root.rglob("*.wasm")):
        print(f"  {p.relative_to(root).as_posix():32} {p.stat().st_size:>10}  sha256 {sha256(p)[:16]}")


if __name__ == "__main__":
    main()
