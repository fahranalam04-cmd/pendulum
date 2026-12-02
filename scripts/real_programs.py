#!/usr/bin/env python3
"""Run real, unmodified WASI programs under wasmtime and under Pendulum and
require identical behaviour.

For every invocation in conformance/real_programs/invocations.json, each
runtime gets a fresh private copy of conformance/real_programs/fixtures
mounted at /work. A run is summarised as: stdout bytes, stderr bytes, exit
code, and the SHA-256 of every file left in /work. Pendulum matches when all
four are identical to wasmtime's.

wasmtime is run twice. If its two runs differ, the invocation itself is not
deterministic and cannot serve as an oracle; that is reported as an error of
the manifest, not charged to Pendulum.

Usage:
  python scripts/real_programs.py --pendulum build/pendulum [--wasmtime wasmtime]
      [--only GLOB] [--no-report]

Run scripts/fetch_real_programs.py first. Wall-clock times in the report are
incidental (shared laptop, one run, no benchmark lock) and are not benchmarks.
"""
from __future__ import annotations

import argparse
import datetime
import fnmatch
import hashlib
import json
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile
import time

REPO = pathlib.Path(__file__).resolve().parent.parent
MANIFEST = json.loads((REPO / "conformance" / "real_programs" / "invocations.json").read_text(encoding="utf-8"))
FIXTURES = REPO / "conformance" / "real_programs" / "fixtures"
TIMEOUT_S = 1800


def data_dir() -> pathlib.Path:
    return pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))


def resolve_exe(path: str) -> str:
    p = pathlib.Path(path)
    for cand in (p, p.with_suffix(".exe")):
        if cand.exists():
            return str(cand.resolve())
    found = shutil.which(path)
    if not found:
        sys.exit(f"binary not found: {path}")
    return found


def version_line(cmd) -> str:
    try:
        r = subprocess.run(cmd, capture_output=True, text=True)
        return (r.stdout or r.stderr).strip().splitlines()[0]
    except (OSError, IndexError):
        return "unavailable"


def sha(data: bytes) -> str:
    return hashlib.sha256(data).hexdigest()


def tree_digest(root: pathlib.Path) -> dict[str, str]:
    """Relative path -> SHA-256 for every file under root ('<dir>' for directories)."""
    out = {}
    for p in sorted(root.rglob("*")):
        rel = p.relative_to(root).as_posix()
        out[rel] = sha(p.read_bytes()) if p.is_file() else "<dir>"
    return out


def run_once(runtime: str, exe: str, inv: dict, realprog: pathlib.Path, scratch: pathlib.Path) -> dict:
    prog = MANIFEST["programs"][inv["program"]]
    work = pathlib.Path(tempfile.mkdtemp(prefix=f"{inv['id']}-{runtime}-", dir=str(scratch)))
    shutil.copytree(FIXTURES, work, dirs_exist_ok=True)
    dirs = [(str(realprog / host), guest) for host, guest in prog.get("dirs", [])]
    dirs.append((str(work), "/work"))
    env = dict(prog.get("env", {}))
    cmd = [exe, "run"]
    if runtime == "wasmtime":
        cmd += prog.get("wasmtime_flags", [])
    for host, guest in dirs:
        cmd += ["--dir", f"{host}::{guest}"]
    for k, v in env.items():
        cmd += ["--env", f"{k}={v}"]
    cmd += [str(realprog / prog["wasm"])] + inv["args"]
    t0 = time.time()
    try:
        r = subprocess.run(cmd, capture_output=True, stdin=subprocess.DEVNULL, timeout=TIMEOUT_S)
        result = {"exit": r.returncode, "stdout": r.stdout, "stderr": r.stderr, "timeout": False}
    except subprocess.TimeoutExpired as e:
        result = {"exit": None, "stdout": e.stdout or b"", "stderr": e.stderr or b"", "timeout": True}
    result["seconds"] = round(time.time() - t0, 2)
    result["tree"] = tree_digest(work)
    shutil.rmtree(work, ignore_errors=True)
    return result


def differences(a: dict, b: dict) -> list[str]:
    out = []
    for key in ("exit", "stdout", "stderr", "tree"):
        if a[key] != b[key]:
            out.append(key)
    return out


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--pendulum", required=True)
    ap.add_argument("--wasmtime", default="wasmtime")
    ap.add_argument("--only", action="append", help="only invocations whose id matches this glob")
    ap.add_argument("--report", default=str(REPO / "reports" / "real_programs.json"))
    ap.add_argument("--no-report", action="store_true")
    ap.add_argument("--keep-output", action="store_true",
                    help="write both runtimes' output for mismatches under $PENDULUM_DATA/real-out")
    args = ap.parse_args()

    pendulum = resolve_exe(args.pendulum)
    wasmtime = resolve_exe(args.wasmtime)
    realprog = data_dir() / "realprog"
    if not realprog.exists():
        sys.exit(f"{realprog} is missing: run scripts/fetch_real_programs.py first")
    scratch = data_dir() / "real-scratch"
    scratch.mkdir(parents=True, exist_ok=True)

    invocations = MANIFEST["invocations"]
    if args.only:
        invocations = [i for i in invocations if any(fnmatch.fnmatchcase(i["id"], g) for g in args.only)]

    rows = []
    matched = 0
    unusable = 0
    for inv in invocations:
        wasm = realprog / MANIFEST["programs"][inv["program"]]["wasm"]
        if not wasm.exists():
            rows.append({"id": inv["id"], "program": inv["program"], "status": "program-missing"})
            print(f"MISSING  {inv['id']}: {wasm} (not built or fetched)")
            continue
        ref = run_once("wasmtime", wasmtime, inv, realprog, scratch)
        again = run_once("wasmtime", wasmtime, inv, realprog, scratch)
        mine = run_once("pendulum", pendulum, inv, realprog, scratch)
        row = {
            "id": inv["id"],
            "program": inv["program"],
            "wasmtime": {"exit": ref["exit"], "stdout_bytes": len(ref["stdout"]), "stdout_sha256": sha(ref["stdout"]),
                         "stderr_bytes": len(ref["stderr"]), "stderr_sha256": sha(ref["stderr"]),
                         "files_in_work": len(ref["tree"]), "seconds_incidental": ref["seconds"]},
            "pendulum": {"exit": mine["exit"], "stdout_bytes": len(mine["stdout"]), "stdout_sha256": sha(mine["stdout"]),
                         "stderr_bytes": len(mine["stderr"]), "stderr_sha256": sha(mine["stderr"]),
                         "files_in_work": len(mine["tree"]), "seconds_incidental": mine["seconds"],
                         "timeout": mine["timeout"]},
        }
        oracle_diff = differences(ref, again)
        if oracle_diff or ref["timeout"]:
            row["status"] = "oracle-not-deterministic"
            row["differs_in"] = oracle_diff
            unusable += 1
            print(f"UNUSABLE {inv['id']}: wasmtime disagrees with itself in {oracle_diff}")
        else:
            diff = differences(ref, mine)
            row["status"] = "match" if not diff else "mismatch"
            row["differs_in"] = diff
            if not diff:
                matched += 1
                print(f"match    {inv['id']}  (exit {ref['exit']}, {len(ref['stdout'])} bytes of stdout, "
                      f"wasmtime {ref['seconds']}s, pendulum {mine['seconds']}s)", flush=True)
            else:
                print(f"MISMATCH {inv['id']}: differs in {diff}"
                      + (" (pendulum timed out)" if mine["timeout"] else ""), flush=True)
                if args.keep_output:
                    out = data_dir() / "real-out" / inv["id"]
                    out.mkdir(parents=True, exist_ok=True)
                    for name, res in (("wasmtime", ref), ("pendulum", mine)):
                        (out / f"{name}.stdout").write_bytes(res["stdout"])
                        (out / f"{name}.stderr").write_bytes(res["stderr"])
                        (out / f"{name}.meta.json").write_text(
                            json.dumps({"exit": res["exit"], "tree": res["tree"]}, indent=1), encoding="utf-8")
        rows.append(row)

    total = len(rows)
    print(f"real programs: {matched} of {total} invocations identical to wasmtime"
          + (f"; {unusable} unusable" if unusable else ""))

    full_run = not args.only
    if full_run and not args.no_report:
        commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True, text=True).stdout.strip()
        dirty = bool(subprocess.run(["git", "status", "--porcelain", "--", ".", ":(exclude)reports"], cwd=REPO, capture_output=True,
                                    text=True).stdout.strip())
        programs = {}
        for name, prog in MANIFEST["programs"].items():
            wasm = realprog / prog["wasm"]
            if wasm.exists():
                programs[name] = {"wasm": prog["wasm"], "bytes": wasm.stat().st_size, "sha256": sha(wasm.read_bytes())}
        by_program = {}
        for row in rows:
            c = by_program.setdefault(row["program"], {"match": 0, "total": 0})
            c["total"] += 1
            c["match"] += row["status"] == "match"
        report = {
            "meta": {
                "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
                "machine": platform.machine(),
                "processor": platform.processor(),
                "os": platform.platform(),
                "python": platform.python_version(),
                "pendulum": version_line([pendulum, "--version"]),
                "wasmtime": version_line([wasmtime, "--version"]),
                "git_commit": commit,
                "git_dirty": dirty,
                "command": "python " + " ".join(a.replace(str(REPO), ".").replace("\\", "/") for a in sys.argv),
                "note": "Times are incidental wall-clock seconds for one run on a shared laptop, "
                        "not benchmarks. Pendulum here is the reference interpreter.",
            },
            "summary": {"invocations": total, "identical_to_wasmtime": matched,
                        "mismatches": sum(r["status"] == "mismatch" for r in rows),
                        "unusable": unusable,
                        "programs_missing": sum(r["status"] == "program-missing" for r in rows),
                        "by_program": by_program},
            "programs": programs,
            "invocations": rows,
        }
        path = pathlib.Path(args.report)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8", newline="\n")
        print(f"wrote {path}")
    shutil.rmtree(scratch, ignore_errors=True)
    return 0 if matched == total else 1


if __name__ == "__main__":
    sys.exit(main())
