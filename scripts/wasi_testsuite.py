#!/usr/bin/env python3
"""Run the pinned wasi-testsuite with Pendulum and, for comparison on the
same machine, with wasmtime and WAMR. Writes reports/wasi_testsuite.json.

The denominator is the 72 preview-1 tests (AssemblyScript 12, C 14, Rust 46);
the 55 preview-3 tests need the component model and are counted as out of
scope. Nothing is excluded by name: a failing test is reported as failing,
whatever the reason, and the report lists it.

Usage:
  python scripts/wasi_testsuite.py --pendulum build/pendulum \
      [--wasmtime wasmtime] [--iwasm path/to/iwasm] [--max-failures N]

The suite's own runner needs the packages in its test-runner/requirements.txt
(colorama, requests). Pass --python to use an interpreter that has them.
Run scripts/fetch_wasi_testsuite.py first.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # also under python -I
from public_paths import public_command  # noqa: E402

PIN = json.loads((REPO / "conformance" / "pins.json").read_text(encoding="utf-8"))["wasi_testsuite"]

P1_SUITES = {
    "WASI AssemblyScript tests [wasm32-wasip1]": "assemblyscript",
    "WASI C tests [wasm32-wasip1]": "c",
    "WASI Rust tests [wasm32-wasip1]": "rust",
}


def data_dir() -> pathlib.Path:
    return pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))


def version_line(cmd) -> str:
    try:
        r = subprocess.run(cmd, capture_output=True, text=True)
        return (r.stdout or r.stderr).strip().splitlines()[0]
    except (OSError, IndexError):
        return "unavailable"


def resolve_exe(path: str) -> str | None:
    """An absolute path for a binary given as a path or a name on PATH."""
    p = pathlib.Path(path)
    for cand in (p, p.with_suffix(".exe")):
        if cand.exists():
            return str(cand.resolve())
    return shutil.which(path)


def run_runtime(name: str, adapter: pathlib.Path, env_var: str, exe: str, py: str,
                suite: pathlib.Path, extra_env: dict | None = None) -> dict:
    """Run the suite's runner for one runtime and summarise its JSON."""
    out = pathlib.Path(tempfile.mkdtemp(prefix="pendulum-wasi-", dir=str(data_dir()))) / "out.json"
    env = dict(os.environ)
    env[env_var] = exe
    env.update(extra_env or {})
    cmd = [py, str(suite / "run-tests"), "-r", str(adapter), "--json-output-location", str(out),
           "--disable-colors"]
    # The runner computes relative paths and cannot cross drives on Windows,
    # so it is started from the suite's own directory.
    r = subprocess.run(cmd, cwd=str(suite), env=env, capture_output=True, text=True,
                       encoding="utf-8", errors="replace")
    if not out.exists():
        shutil.rmtree(out.parent, ignore_errors=True)
        return {"ran": False, "error": (r.stderr or r.stdout).strip()[-600:]}
    raw = json.loads(out.read_text(encoding="utf-8"))
    shutil.rmtree(out.parent, ignore_errors=True)

    by_language = {}
    failing = []
    totals = {"passed": 0, "failed": 0, "skipped": 0, "total": 0}
    out_of_scope = 0
    for suite_result in raw["results"]:
        lang = P1_SUITES.get(suite_result["name"])
        tests = suite_result["tests"]
        if lang is None:
            out_of_scope += len(tests)
            continue
        passed = sum(1 for t in tests if t["executed"] and t["outcome"] == "pass")
        skipped = sum(1 for t in tests if not t["executed"])
        failed = len(tests) - passed - skipped
        by_language[lang] = {"passed": passed, "failed": failed, "skipped": skipped, "total": len(tests)}
        for t in tests:
            if t["executed"] and t["outcome"] != "pass":
                failing.append(f"{lang}/{t['name']}")
        for k, v in by_language[lang].items():
            totals[k] += v
    return {
        "ran": True,
        "version": raw["results"][0]["runtime"]["version"] if raw["results"] else "?",
        "preview1": totals,
        "preview1_by_language": by_language,
        "preview1_failing_tests": sorted(failing),
        "preview3_tests_not_in_denominator": out_of_scope,
    }


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--pendulum", required=True)
    ap.add_argument("--wasmtime", default="wasmtime")
    ap.add_argument("--iwasm", default=os.environ.get("IWASM", "iwasm"))
    ap.add_argument("--python", default=os.environ.get("PENDULUM_WASI_PYTHON", sys.executable))
    ap.add_argument("--report", default=str(REPO / "reports" / "wasi_testsuite.json"))
    ap.add_argument("--no-report", action="store_true")
    ap.add_argument("--max-failures", type=int, default=None,
                    help="exit non-zero if Pendulum fails more than this many preview-1 tests")
    args = ap.parse_args()

    # The suite's runner is started from the suite's own directory, so an
    # interpreter given as a relative path must be made absolute first.
    # abspath, not resolve(): a virtual environment's interpreter is a symbolic
    # link to the system one, and following the link loses the environment.
    if pathlib.Path(args.python).exists():
        args.python = os.path.abspath(args.python)

    suite = data_dir() / "wasi-testsuite"
    if not (suite / "run-tests").exists():
        sys.exit(f"{suite} is missing: run scripts/fetch_wasi_testsuite.py first")
    head = subprocess.run(["git", "rev-parse", "HEAD"], cwd=suite, capture_output=True, text=True).stdout.strip()
    if head != PIN["commit"]:
        sys.exit(f"{suite} is at {head}, the pin is {PIN['commit']}")

    # Pendulum runs twice: on the reference engine and on the fast engine.
    runtimes = [
        ("pendulum", REPO / "conformance" / "wasi" / "pendulum.py", "PENDULUM", args.pendulum,
         {"PENDULUM_ENGINE": "reference"}),
        ("pendulum-fast", REPO / "conformance" / "wasi" / "pendulum.py", "PENDULUM", args.pendulum,
         {"PENDULUM_ENGINE": "fast"}),
        ("wasmtime", suite / "adapters" / "wasmtime.py", "WASMTIME", args.wasmtime, {}),
        ("wamr", suite / "adapters" / "wasm-micro-runtime.py", "IWASM", args.iwasm, {}),
    ]
    results = {}
    for name, adapter, env_var, exe, extra_env in runtimes:
        resolved = resolve_exe(exe)
        if not resolved:
            results[name] = {"ran": False, "error": f"binary not found: {exe}"}
            print(f"{name}: not run ({exe} not found)")
            continue
        res = run_runtime(name, adapter, env_var, resolved, args.python, suite, extra_env)
        results[name] = res
        if not res["ran"]:
            print(f"{name}: runner failed: {res['error']}")
            continue
        t = res["preview1"]
        print(f"{name} {res['version']}: preview 1 passed {t['passed']}  failed {t['failed']}  "
              f"skipped {t['skipped']}  total {t['total']}")
        for lang, c in sorted(res["preview1_by_language"].items()):
            print(f"    {lang}: {c['passed']}/{c['total']}")
        for f in res["preview1_failing_tests"]:
            print(f"    FAIL {f}")

    # The denominator is fixed: stop if the suite does not have the pinned shape.
    pend = results["pendulum"]
    if not pend.get("ran"):
        print("pendulum did not run", file=sys.stderr)
        return 1
    got = {k: v["total"] for k, v in pend["preview1_by_language"].items()}
    if got != PIN["preview1_by_language"] or pend["preview1"]["total"] != PIN["preview1_tests"]:
        sys.exit(f"preview-1 test counts {got} differ from the pin {PIN['preview1_by_language']}")

    if not args.no_report:
        commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True, text=True).stdout.strip()
        dirty = bool(subprocess.run(["git", "status", "--porcelain", "--", ".", ":(exclude)reports"], cwd=REPO, capture_output=True,
                                    text=True).stdout.strip())
        report = {
            "meta": {
                "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
                "machine": platform.machine(),
                "processor": platform.processor(),
                "os": platform.platform(),
                "python": platform.python_version(),
                "suite_commit": PIN["commit"],
                "git_commit": commit,
                "git_dirty": dirty,
                "command": public_command(sys.argv),
                "note": "All runtimes were run in this one session on this machine. Failures are "
                        "reported as failures whatever their cause; on Windows without Developer "
                        "Mode, creating a symbolic link is refused by the system for every runtime.",
            },
            "denominator": {"preview1_tests": PIN["preview1_tests"],
                            "preview1_by_language": PIN["preview1_by_language"],
                            "preview3_tests_out_of_scope": PIN["preview3_tests_out_of_scope"]},
            "runtimes": results,
        }
        path = pathlib.Path(args.report)
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8", newline="\n")
        print(f"wrote {path}")

    # The fast engine must pass and fail exactly the tests the reference engine does.
    fast = results.get("pendulum-fast", {})
    if not fast.get("ran") or fast["preview1"] != pend["preview1"] or \
            fast["preview1_failing_tests"] != pend["preview1_failing_tests"]:
        print("the fast engine's results differ from the reference engine's", file=sys.stderr)
        return 1

    if args.max_failures is not None and pend["preview1"]["failed"] > args.max_failures:
        print(f"pendulum failed {pend['preview1']['failed']} preview-1 tests "
              f"(allowed: {args.max_failures})", file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
