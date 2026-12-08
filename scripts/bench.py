#!/usr/bin/env python3
"""Benchmark harness for gate G3.

Runs every (engine, workload) pair of bench/benchmarks.json the fixed number
of times, checks each run's output against wasmtime's, and writes
reports/benchmarks.json with the median, minimum and maximum of every pair,
the ratios between engines and the three fixed targets as met or missed.

The procedure is in bench/README.md and is not configurable here except for
which engines and workloads to run (partial runs do not write the report
unless --report is given). The script re-executes itself under
`with-bench-lock.sh` when that is on PATH, so that nothing else on the
machine is benchmarking at the same time.

Usage:
  python scripts/bench.py --pendulum build/pendulum [--only-engines a,b] [--only-workloads x,y]
  python scripts/bench.py --pendulum build/pendulum --ablation   # the engine configurations
  python scripts/bench.py --pendulum build/pendulum --web build-web [--web-tail build-web-tail]
      # the WebAssembly build under Node against the native build (CoreMark)

Baseline binaries are found through these options or environment variables:
  --wasm3 / WASM3, --iwasm-classic / IWASM_CLASSIC, --iwasm-fast / IWASM_FAST,
  --wasmi / WASMI, --wasmtime / WASMTIME (default: on PATH).
An engine whose binary is not found is recorded as not run.
"""
from __future__ import annotations

import argparse
import hashlib
import datetime
import json
import math
import os
import pathlib
import platform
import re
import shutil
import statistics
import subprocess
import sys
import tempfile
import time

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # also under python -I
from public_paths import public_command  # noqa: E402

SPEC = json.loads((REPO / "bench" / "benchmarks.json").read_text(encoding="utf-8"))
RUNS = SPEC["procedure"]["runs"]
TIMEOUT_S = SPEC["procedure"]["timeout_seconds"]

# Engine configurations of Pendulum for the ablation, slowest design first.
# Each is a set of `pendulum run` options; see docs/DESIGN.md section 6a.
ABLATION = {name: ["--engine", name]
            for name in ("reference", "fast-switch-plain", "fast-switch", "fast-goto", "fast-tail")}


# The cost of time travel (gate G4): the fast engine as it normally runs, and
# the same under a session that tracks writes, takes checkpoints and logs
# host calls.
# "recording" is a session as it is by default, checkpoint memory bounded;
# "recording-unbounded" keeps every checkpoint (the only behaviour there was
# when reports/timetravel_overhead.json was first measured).
TIMETRAVEL = {"plain": ["--engine", "fast"], "recording": ["--engine", "fast", "--session"],
              "recording-unbounded": ["--engine", "fast", "--session", "--checkpoint-budget", "0"]}
REVERSE_SAMPLES = 200
# Checkpoint intervals (steps) for the memory against latency trade-off; the
# middle one is the session's default.
INTERVALS = [1_000_000, 4_000_000, 16_000_000]


def data_dir() -> pathlib.Path:
    return pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))


def find_exe(given: str | None) -> str | None:
    if not given:
        return None
    p = pathlib.Path(given)
    for cand in (p, p.with_suffix(".exe")):
        if cand.exists():
            return os.path.abspath(cand)
    return shutil.which(given)


def version_line(cmd) -> str:
    try:
        r = subprocess.run(cmd, capture_output=True, text=True, timeout=30)
        return (r.stdout or r.stderr).strip().splitlines()[0]
    except Exception:  # noqa: BLE001 - any failure just means "unknown"
        return "unavailable"


class Engine:
    """How to start one engine. `style` says how it is given a directory:
    'map' engines mount it at / (guest paths are /name); 'cwd' engines are
    started inside it (guest paths are relative names)."""

    def __init__(self, name, exe, style, prefix=(), dir_flag=None, env_flag=None, can_env=True, extra=()):
        self.name, self.exe, self.style = name, exe, style
        self.prefix, self.dir_flag, self.env_flag = list(prefix), dir_flag, env_flag
        self.can_env, self.extra = can_env, list(extra)

    def command(self, workload: dict, realprog: pathlib.Path):
        """Returns (argv, cwd, stdin_path) or (None, reason, None)."""
        def host(ref: str) -> pathlib.Path:
            assert ref.startswith("@realprog/")
            return realprog / ref[len("@realprog/"):]

        program = host(workload["program"])
        argv = [self.exe] + self.prefix + self.extra
        cwd = None
        if "dir" in workload:
            d = host(workload["dir"])
            if self.style == "map":
                argv += self.dir_flag(str(d))
            else:
                cwd = str(d)
                if self.dir_flag:
                    argv += self.dir_flag(".")
        if workload.get("env"):
            if not self.can_env:
                return None, "this engine's command line cannot set guest environment variables", None
            for k, v in workload["env"].items():
                argv += self.env_flag(k, v)
        argv.append(str(program))
        for a in workload["args"]:
            if a.startswith("@file:"):
                argv.append((REPO / "bench" / a[len("@file:"):]).read_text(encoding="utf-8"))
            elif a.startswith("@guest:"):
                name = a[len("@guest:"):]
                argv.append("/" + name if self.style == "map" else name)
            else:
                argv.append(a)
        stdin = host(workload["stdin"]) if "stdin" in workload else None
        return argv, cwd, stdin


def node_tool(build_dir: str | None) -> str | None:
    """The WebAssembly build of the command-line tool in `build_dir`."""
    if not build_dir:
        return None
    js = pathlib.Path(build_dir) / "pendulum.js"
    return str(js.resolve()) if js.exists() else None


def engines(args) -> dict[str, Engine | None]:
    wt = find_exe(args.wasmtime)
    pend = find_exe(args.pendulum)
    out: dict[str, Engine | None] = {}

    def pendulum(name, flags):
        out[name] = Engine(name, pend, "map", prefix=["run"] + flags,
                           dir_flag=lambda d: ["--dir", d + "::/"], env_flag=lambda k, v: ["--env", f"{k}={v}"]) if pend else None

    if args.timetravel:
        for name, flags in TIMETRAVEL.items():
            pendulum("pendulum:" + name, flags)
    elif args.web:
        # The same engine compiled by GCC and by Emscripten, the latter run by
        # Node: what the browser build costs (docs/DESIGN.md section 11).
        pendulum("native:fast", ["--engine", "fast"])
        node = args.node
        for name, build_dir, flags in (("wasm-node:fast", args.web, ["--engine", "fast"]),
                                       ("wasm-node:fast-switch", args.web, ["--engine", "fast-switch"]),
                                       ("wasm-node:fast-tail", args.web_tail, ["--engine", "fast-tail"])):
            js = node_tool(build_dir)
            out[name] = Engine(name, node, "map", prefix=[js, "run"] + flags,
                               dir_flag=lambda d: ["--dir", d + "::/"],
                               env_flag=lambda k, v: ["--env", f"{k}={v}"]) if js and node else None
    elif args.ablation:
        for name, flags in ABLATION.items():
            pendulum("pendulum:" + name, flags)
    else:
        pendulum("pendulum-fast", ["--engine", "fast"])
        pendulum("pendulum-reference", ["--engine", "reference"])
        w3 = find_exe(args.wasm3)
        out["wasm3"] = Engine("wasm3", w3, "cwd", can_env=False) if w3 else None
        for name, exe in (("wamr-classic", find_exe(args.iwasm_classic)), ("wamr-fast", find_exe(args.iwasm_fast))):
            # Started inside the directory: on Windows, iwasm's --map-dir only
            # resolves guest paths when the mapped directory is also the
            # working directory.
            out[name] = Engine(name, exe, "cwd", extra=["--stack-size=4194304"],
                               dir_flag=lambda d: [f"--dir={d}"],
                               env_flag=lambda k, v: [f"--env={k}={v}"]) if exe else None
        wi = find_exe(args.wasmi)
        out["wasmi"] = Engine("wasmi", wi, "cwd", dir_flag=lambda d: ["--dir", d],
                              env_flag=lambda k, v: ["--env", f"{k}={v}"]) if wi else None
        for name, extra in (("wasmtime-pulley", ["--target", "pulley64"]), ("wasmtime-cranelift", [])):
            out[name] = Engine(name, wt, "map", prefix=["run"] + extra, dir_flag=lambda d: ["--dir", d + "::/"],
                               env_flag=lambda k, v: ["--env", f"{k}={v}"]) if wt else None
    return out


SCORE = re.compile(rb"CoreMark 1\.0 : ([0-9.]+)")


def unmet_expectation(workload: dict, stdout: bytes) -> str | None:
    """Why `stdout` is not the output this workload is known to produce, or
    None. Guards against timing a run that failed the same way on every
    engine, the oracle included."""
    e = workload.get("expect", {})
    if "stdout_contains" in e and e["stdout_contains"].encode() not in stdout:
        return f"output lacks {e['stdout_contains']!r}"
    if "stdout_sha256" in e and hashlib.sha256(stdout).hexdigest() != e["stdout_sha256"]:
        return "output has the wrong SHA-256"
    if "stdout_bytes" in e and len(stdout) != e["stdout_bytes"]:
        return f"output is {len(stdout)} bytes, expected {e['stdout_bytes']}"
    if "stdout_startswith" in e and not stdout.startswith(e["stdout_startswith"].encode()):
        return "output does not start as expected"
    return None


def run_once(engine: Engine, workload: dict, realprog: pathlib.Path):
    argv, cwd, stdin = engine.command(workload, realprog)
    if argv is None:
        return {"status": "cannot-run", "reason": cwd}
    t0 = time.perf_counter()
    try:
        with (open(stdin, "rb") if stdin else open(os.devnull, "rb")) as fin:
            r = subprocess.run(argv, cwd=cwd, stdin=fin, capture_output=True, timeout=TIMEOUT_S)
    except subprocess.TimeoutExpired:
        return {"status": "timeout", "seconds": TIMEOUT_S}
    seconds = time.perf_counter() - t0
    res = {"status": "ok", "seconds": seconds, "exit": r.returncode, "stdout": r.stdout, "stderr": r.stderr[-300:]}
    if workload["kind"] == "score":
        m = SCORE.search(r.stdout)
        if not m or b"Correct operation validated" not in r.stdout:
            res["status"] = "failed"
        else:
            res["score"] = float(m.group(1))
    return res


def summarise(values: list[float]) -> dict:
    return {"median": statistics.median(values), "min": min(values), "max": max(values), "runs": values}


def find_on_path(name: str) -> str | None:
    """Finds a script on PATH by its exact file name. shutil.which() is not
    used: on Windows it only finds names whose extension is in PATHEXT, so it
    never finds a `.sh` file, and the first version of this harness therefore
    ran without the lock while saying nothing."""
    for d in os.environ.get("PATH", "").split(os.pathsep):
        cand = pathlib.Path(d) / name
        if d and cand.is_file():
            return str(cand)
    return None


def cpu_load() -> float | None:
    """The machine's CPU load in percent, averaged over all logical CPUs, as
    the operating system reports it at this moment; None if unknown. Sampled
    between runs (never during one) so the report can say how busy the shared
    laptop was with other people's work."""
    try:
        if os.name == "nt":
            out = subprocess.run(["powershell", "-NoProfile", "-Command",
                                  "(Get-CimInstance Win32_Processor | Measure-Object LoadPercentage -Average).Average"],
                                 capture_output=True, text=True, timeout=30).stdout.strip()
            return float(out)
        return round(100.0 * os.getloadavg()[0] / (os.cpu_count() or 1), 1)
    except Exception:  # noqa: BLE001
        return None


def average_load(seconds: int = 30) -> float | None:
    """The machine's CPU load in percent averaged over `seconds`; None if it
    cannot be measured."""
    try:
        if os.name == "nt":
            n = max(1, seconds // 5)
            out = subprocess.run(
                ["powershell", "-NoProfile", "-Command",
                 r"((Get-Counter '\Processor(_Total)\% Processor Time' -SampleInterval 5 "
                 f"-MaxSamples {n}).CounterSamples | Measure-Object CookedValue -Average).Average"],
                capture_output=True, text=True, timeout=seconds + 60).stdout.strip()
            return round(float(out), 1)
        time.sleep(seconds)
        return round(100.0 * os.getloadavg()[0] / (os.cpu_count() or 1), 1)
    except Exception:  # noqa: BLE001
        return None


class Status:
    """A small JSON file saying what a long measurement is doing (waiting for
    a quiet machine, running, finished), so that whoever started it, or
    anyone else, can tell without attaching to the process."""

    def __init__(self, path: str | None, what: str):
        self.path, self.what = path, what

    def __call__(self, state: str, detail: str = "") -> None:
        print(f"[{state}] {detail}", flush=True)
        if not self.path:
            return
        doc = {"what": self.what, "state": state, "detail": detail, "pid": os.getpid(),
               "updated": datetime.datetime.now().astimezone().isoformat(timespec="seconds")}
        tmp = self.path + ".tmp"
        with open(tmp, "w", encoding="utf-8") as f:
            json.dump(doc, f)
        os.replace(tmp, self.path)


def wait_for_quiet(max_load: float, deadline: float, status: Status) -> dict:
    """Waits until the machine's CPU load, averaged over 30 seconds, is below
    `max_load` percent, sampling every three minutes. The benchmark lock
    keeps other benchmarks away but not other work on a shared laptop.
    Returns a summary; `gave_up` is set if `deadline` passed first."""
    started = time.time()
    samples = []
    while True:
        load = average_load(30)
        samples.append(load)
        known = [x for x in samples if x is not None]
        summary = {"threshold_percent": max_load, "waited_seconds": round(time.time() - started),
                   "samples": len(samples), "last_samples_percent": samples[-10:],
                   "highest_sample_percent": max(known, default=None), "gave_up": False}
        if load is None or load < max_load:
            return summary
        status("waiting", f"machine busy: {load}% CPU over 30 s, threshold {max_load}%; "
                          f"waiting since {time.strftime('%H:%M', time.localtime(started))}")
        if time.time() > deadline:
            summary["gave_up"] = True
            return summary
        time.sleep(150)


def machine() -> dict:
    info = {"machine": platform.machine(), "processor": platform.processor(), "os": platform.platform(),
            "logical_cpus": os.cpu_count(), "python": platform.python_version()}
    if os.name == "nt":
        try:
            out = subprocess.run(["powershell", "-NoProfile", "-Command",
                                  "(Get-CimInstance Win32_Processor).Name; "
                                  "[math]::Round((Get-CimInstance Win32_ComputerSystem).TotalPhysicalMemory/1GB)"],
                                 capture_output=True, text=True, timeout=30).stdout.strip().splitlines()
            info["cpu_name"], info["ram_gb"] = out[0].strip(), int(out[1])
        except Exception:  # noqa: BLE001
            pass
    return info


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--pendulum", required=True)
    ap.add_argument("--wasmtime", default=os.environ.get("WASMTIME", "wasmtime"))
    ap.add_argument("--wasm3", default=os.environ.get("WASM3"))
    ap.add_argument("--iwasm-classic", default=os.environ.get("IWASM_CLASSIC"))
    ap.add_argument("--iwasm-fast", default=os.environ.get("IWASM_FAST"))
    ap.add_argument("--wasmi", default=os.environ.get("WASMI"))
    ap.add_argument("--ablation", action="store_true", help="measure Pendulum's engine configurations instead")
    ap.add_argument("--timetravel", action="store_true",
                    help="measure what recording costs instead: plain runs against recorded ones, then "
                         "checkpoint memory and reverse-step latency per workload")
    ap.add_argument("--web", help="measure the WebAssembly build in this directory (pendulum.js) under Node instead")
    ap.add_argument("--web-tail", help="... and the tail-call build in this directory")
    ap.add_argument("--node", default=os.environ.get("NODE", "node"), help="the Node binary for --web")
    ap.add_argument("--only-engines")
    ap.add_argument("--only-workloads")
    ap.add_argument("--runs", type=int, default=RUNS, help="for trial runs only; the report requires the fixed number")
    ap.add_argument("--report")
    ap.add_argument("--allow-unlocked", action="store_true",
                    help="run without with-bench-lock.sh (for machines that have no such lock)")
    ap.add_argument("--max-load", type=float, default=SPEC["procedure"]["quiet_machine"]["max_cpu_load_percent"],
                    help="start only when the machine's CPU load over 30 s is below this percentage")
    ap.add_argument("--quiet-wait-hours", type=float, default=SPEC["procedure"]["quiet_machine"]["give_up_after_hours"],
                    help="how long to wait for a quiet machine")
    ap.add_argument("--if-never-quiet", choices=["measure", "abort"], default="measure",
                    help="after waiting that long: measure anyway (flagged in the report), or stop without measuring")
    ap.add_argument("--status-file", help="keep a small JSON file here saying what this run is doing")
    args = ap.parse_args()

    status = Status(args.status_file, "timetravel" if args.timetravel else "ablation" if args.ablation
                    else "web" if args.web else "benchmarks")
    try_again = 75
    lock = find_on_path("with-bench-lock.sh")
    if not lock and not args.allow_unlocked:
        sys.exit("with-bench-lock.sh is not on PATH. Every timed run must hold the machine's benchmark lock; "
                 "pass --allow-unlocked only where no such lock exists (the report will say so).")
    if not os.environ.get("PENDULUM_BENCH_QUIET"):
        # The outer process: wait for a quiet machine, then run this script
        # again under the lock, which serialises it with every other
        # benchmark on the machine. Waiting happens outside the lock so that
        # it holds nobody up. If the machine has become busy by the time the
        # lock is ours, the inner run says so and the wait starts again.
        deadline = time.time() + args.quiet_wait_hours * 3600
        while True:
            quiet = wait_for_quiet(args.max_load, deadline, status)
            quiet["measured_under_load"] = quiet["gave_up"]
            if quiet["gave_up"] and args.if_never_quiet == "abort":
                status("aborted", f"the machine was never quiet in {args.quiet_wait_hours} hours; nothing was measured")
                return 3
            os.environ["PENDULUM_BENCH_QUIET"] = json.dumps(quiet)
            if not lock:
                break
            env = dict(os.environ, PENDULUM_BENCH_LOCKED="1")
            bash = shutil.which("bash") or "bash"
            rc = subprocess.call([bash, lock, sys.executable, *sys.argv], env=env)
            if rc != try_again:
                return rc
            del os.environ["PENDULUM_BENCH_QUIET"]
    quiet = json.loads(os.environ["PENDULUM_BENCH_QUIET"])
    locked = bool(os.environ.get("PENDULUM_BENCH_LOCKED"))
    if locked and not quiet["measured_under_load"]:
        # The lock may have taken a while to get: look again before timing.
        load = average_load(30)
        if load is not None and load >= args.max_load:
            status("waiting", f"machine busy again ({load}%) once the lock was held; releasing it")
            return try_again
        quiet["load_percent_once_the_lock_was_held"] = load
    status("running", "the lock is held and the measurement has started")

    realprog = data_dir() / "realprog"
    if not (realprog / "bench" / "coremark.wasm").exists():
        sys.exit(f"{realprog}/bench is missing: run scripts/fetch_real_programs.py first")
    all_engines = engines(args)
    names = [n for n in all_engines if not args.only_engines or n in args.only_engines.split(",")]
    workloads = {k: v for k, v in SPEC["workloads"].items()
                 if not args.only_workloads or k in args.only_workloads.split(",")}
    if args.ablation and not args.only_workloads:
        workloads = {k: SPEC["workloads"][k] for k in ("coremark", "sqlite")}
    if args.web and not args.only_workloads:
        workloads = {k: SPEC["workloads"][k] for k in ("coremark",)}

    # The expected output of every workload comes from wasmtime's JIT.
    oracle_exe = find_exe(args.wasmtime)
    oracle = Engine("oracle", oracle_exe, "map", prefix=["run"], dir_flag=lambda d: ["--dir", d + "::/"],
                    env_flag=lambda k, v: ["--env", f"{k}={v}"]) if oracle_exe else None
    expected = {}
    for wname, w in workloads.items():
        if w["kind"] == "time" and oracle:
            expected[wname] = run_once(oracle, w, realprog).get("stdout")
            why = unmet_expectation(w, expected[wname] or b"")
            if why:
                sys.exit(f"{wname}: the oracle (wasmtime) did not produce the expected output: {why}")

    # Runs are interleaved: for each workload, run 1 of every engine, then
    # run 2 of every engine, and so on. The laptop is shared, and whatever
    # else it is doing changes over the hour a full measurement takes; this
    # way a slow or fast spell falls on every engine alike instead of on
    # whichever engine happened to be running.
    results: dict[str, dict] = {ename: {} for ename in names}
    load_samples = [cpu_load()]
    for wname, w in workloads.items():
        values = {ename: [] for ename in names}
        cells: dict[str, dict] = {}
        for ename in names:
            if all_engines[ename] is None:
                cells[ename] = {"status": "not-run", "reason": "binary not found"}
        for _ in range(args.runs):
            for ename in names:
                if ename in cells:
                    continue  # this pair has already failed, timed out or cannot run
                r = run_once(all_engines[ename], w, realprog)
                if r["status"] == "timeout":
                    # Recorded as a bound; the remaining runs are not attempted.
                    cells[ename] = {"status": "timeout", "at_least_seconds": TIMEOUT_S,
                                    "runs_completed_before_it": values[ename]}
                elif r["status"] != "ok":
                    reason = r.get("reason") or (r.get("stderr") or b"").decode("utf-8", "replace")[-200:]
                    cells[ename] = {"status": r["status"], "reason": reason}
                elif w["kind"] == "time" and wname in expected and r["stdout"] != expected[wname]:
                    cells[ename] = {"status": "wrong-output",
                                    "reason": f"exit {r['exit']}; output differs from wasmtime's: "
                                              + r["stderr"].decode("utf-8", "replace")[-200:]}
                else:
                    values[ename].append(r["score"] if w["kind"] == "score" else r["seconds"])
            load_samples.append(cpu_load())
        status("running", f"finished workload {wname} ({list(workloads).index(wname) + 1} of {len(workloads)})")
        for ename in names:
            cell = cells.get(ename) or {"status": "ok", "unit": "iterations/s" if w["kind"] == "score" else "seconds",
                                        **summarise(values[ename])}
            results[ename][wname] = cell
            if cell["status"] == "ok":
                shown = f"median {cell['median']:.3f} (min {cell['min']:.3f}, max {cell['max']:.3f}) {cell['unit']}"
            elif cell["status"] == "timeout":
                shown = f"timeout: stopped after {TIMEOUT_S} s"
            else:
                shown = f"{cell['status']}: {str(cell.get('reason'))[:120]}"
            print(f"{ename:24} {wname:9} {shown}", flush=True)

    def speedup(a: str, b: str, wname: str) -> float | None:
        """How many times faster engine a is than engine b on a workload. If b
        was stopped at the timeout, the timeout stands in for its time, so the
        result is a lower bound (see is_bound)."""
        ca, cb = results.get(a, {}).get(wname), results.get(b, {}).get(wname)
        if not ca or not cb or ca["status"] != "ok":
            return None
        if cb["status"] == "timeout":
            return TIMEOUT_S / ca["median"]
        if cb["status"] != "ok":
            return None
        if SPEC["workloads"][wname]["kind"] == "score":
            return ca["median"] / cb["median"]
        return cb["median"] / ca["median"]

    def is_bound(b: str, wname: str) -> bool:
        return results.get(b, {}).get(wname, {}).get("status") == "timeout"

    def gm(ratios: dict):
        return math.exp(sum(math.log(r) for r in ratios.values()) / len(ratios)) if ratios else None

    def geomean(a: str, b: str):
        ratios = {w: speedup(a, b, w) for w in workloads}
        used = {w: r for w, r in ratios.items() if r}
        if not used:
            return None
        bounds = sorted(w for w in used if is_bound(b, w))
        out = {"geometric_mean_speedup": gm(used), "workloads_used": sorted(used),
               "per_workload": {w: round(r, 4) for w, r in used.items()}}
        if bounds:
            # The other engine was stopped at the timeout on these, so their
            # ratios, and with them the mean, are lower bounds.
            out["is_lower_bound_because_of_timeouts_on"] = bounds
            out["geometric_mean_speedup_without_those"] = gm({w: r for w, r in used.items() if w not in bounds})
        return out

    summary = {}
    if args.timetravel:
        plain, rec = "pendulum:plain", "pendulum:recording"
        slow = {w: speedup(plain, rec, w) for w in workloads}  # how many times faster plain is than recording
        summary["recording_slowdown"] = {
            "what": "time of a recorded run divided by time of a plain run (for CoreMark, plain score divided by "
                    "recorded score); 1.10 means recording costs 10%",
            "per_workload": {w: round(v, 4) for w, v in slow.items() if v},
            "geometric_mean": gm({w: v for w, v in slow.items() if v}),
        }
        slow_u = {w: speedup(plain, "pendulum:recording-unbounded", w) for w in workloads}
        summary["recording_slowdown_without_the_memory_bound"] = {
            "per_workload": {w: round(v, 4) for w, v in slow_u.items() if v},
            "geometric_mean": gm({w: v for w, v in slow_u.items() if v}),
        }
        # One more recorded run of each workload, not timed as a whole, for
        # the sizes and for the latency of single reverse steps.
        details = {}
        bounded = {}
        scratch = pathlib.Path(tempfile.mkdtemp(prefix="pendulum-tt-"))
        for wname, w in workloads.items():
            details[wname] = {}
            # Every interval with no bound on checkpoint memory, then the
            # default interval once more with the default bound.
            for interval, budget in [(i, ["--checkpoint-budget", "0"]) for i in INTERVALS] + [(INTERVALS[1], [])]:
                stats = scratch / f"{wname}-{interval}.json"
                stats.unlink(missing_ok=True)
                eng = Engine("detail", find_exe(args.pendulum), "map",
                             prefix=["run", "--engine", "fast", "--session", "--checkpoint-interval", str(interval),
                                     *budget, "--stats", str(stats), "--reverse-samples", str(REVERSE_SAMPLES)],
                             dir_flag=lambda d: ["--dir", d + "::/"], env_flag=lambda k, v: ["--env", f"{k}={v}"])
                r = run_once(eng, w, realprog)
                into = details[wname] if budget else bounded
                key = str(interval) if budget else wname
                if r["status"] != "ok" or not stats.exists():
                    into[key] = {"status": r["status"]}
                    continue
                st = json.loads(stats.read_text(encoding="utf-8"))
                millions = st["steps"] / 1e6
                d = {
                    "steps": st["steps"], "checkpoints": st["checkpoints"], "checkpoint_bytes": st["checkpoint_bytes"],
                    "checkpoint_bytes_per_million_steps": round(st["checkpoint_bytes"] / millions) if millions else None,
                    "host_calls_logged": st["log_entries"], "log_bytes": st["log_bytes"],
                    "checkpoint_budget_bytes": st["checkpoint_budget_bytes"],
                    "checkpoints_thinned": st["checkpoints_thinned"],
                    "reverse_step_ms": st.get("reverse_step_ms"), "jump_ms": st.get("jump_ms"),
                }
                into[key] = d
                rs = st.get("reverse_step_ms") or {}
                js = st.get("jump_ms") or {}
                print(f"{wname:9} interval {interval:>10,}, budget {st['checkpoint_budget_bytes']:>11,}: "
                      f"{st['steps']:,} steps, {st['checkpoints']} checkpoints ({st['checkpoints_thinned']} thinned), "
                      f"{st['checkpoint_bytes']:,} bytes, reverse step median {rs.get('median')} ms, "
                      f"99th percentile {rs.get('p99')} ms; jump median {js.get('median')} ms, "
                      f"99th percentile {js.get('p99')} ms, slowest {js.get('max')} ms", flush=True)
            status("running", f"details for {wname}")
        shutil.rmtree(scratch, ignore_errors=True)
        summary["default_checkpoint_interval_steps"] = INTERVALS[1]
        summary["per_workload_by_checkpoint_interval"] = details
        summary["per_workload_by_checkpoint_interval_note"] = "no bound on checkpoint memory (--checkpoint-budget 0)"
        summary["per_workload_with_the_default_memory_bound"] = bounded
        summary["jump_note"] = (f"jump_ms: the {REVERSE_SAMPLES} moves from one random position to the next that "
                                "precede the timed reverse steps. Where checkpoints have been thinned out a jump "
                                "replays from an older checkpoint, and leaves a checkpoint near where it lands, "
                                "which is why the reverse step that follows is short either way")
        summary["reverse_step_note"] = (f"{REVERSE_SAMPLES} single reverse steps per workload, each from a random "
                                        "position of the finished run; the time is restoring the checkpoint before "
                                        "the position and replaying to one step short of it")
        print(f"recording slowdown, geometric mean: {summary['recording_slowdown']['geometric_mean']}")
    elif args.web:
        summary["wasm_node_relative_to_native"] = {
            "what": "CoreMark score of each WebAssembly build under Node divided by the native build's",
            **{n: speedup(n, "native:fast", "coremark") for n in names if n != "native:fast"}}
        for k, v in summary["wasm_node_relative_to_native"].items():
            if k != "what":
                print(f"{k}: {v} of native")
    elif not args.ablation:
        me = "pendulum-fast"
        summary["pendulum_fast_versus"] = {b: geomean(me, b) for b in names if b != me}
        cm_vs_classic = speedup(me, "wamr-classic", "coremark")
        gm_vs_classic = geomean(me, "wamr-classic")
        cm_vs_wasm3 = speedup(me, "wasm3", "coremark")
        summary["targets"] = {
            "beat WAMR classic on CoreMark": {"ratio": cm_vs_classic, "met": bool(cm_vs_classic and cm_vs_classic > 1)},
            # Judged on the workloads both engines completed. A workload on
            # which WAMR classic was stopped at the timeout would otherwise
            # dominate the mean with a ratio that is only a lower bound.
            "beat WAMR classic on the geometric mean": (lambda g: {
                "ratio": g and g.get("geometric_mean_speedup_without_those", g["geometric_mean_speedup"]),
                "judged_on": g and sorted(set(g["workloads_used"]) - set(g.get("is_lower_bound_because_of_timeouts_on", []))),
                "ratio_counting_timeouts_as_the_limit": g and g["geometric_mean_speedup"],
                "met": bool(g and (g.get("geometric_mean_speedup_without_those", g["geometric_mean_speedup"]) or 0) > 1),
            })(gm_vs_classic),
            "at least 70% of wasm3 on CoreMark": {"ratio": cm_vs_wasm3, "met": bool(cm_vs_wasm3 and cm_vs_wasm3 >= 0.7)},
        }
        for k, v in summary["targets"].items():
            print(f"target: {k}: {'MET' if v['met'] else 'MISSED'} (ratio {v['ratio']})")
    else:
        base = "pendulum:reference"
        summary["speedup_over_reference"] = {n: {w: speedup(n, base, w) for w in workloads} for n in names}

    full = not args.only_engines and not args.only_workloads and args.runs == RUNS
    if args.report or full:
        path = pathlib.Path(args.report or REPO / "reports" / (
            "timetravel_overhead.json" if args.timetravel else "ablation.json" if args.ablation
            else "web_bench.json" if args.web else "benchmarks.json"))
        commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True, text=True).stdout.strip()
        dirty = bool(subprocess.run(["git", "status", "--porcelain", "--", ".", ":(exclude)reports"], cwd=REPO,
                                    capture_output=True, text=True).stdout.strip())
        versions = {}
        for ename in names:
            eng = all_engines[ename]
            if eng is not None:
                versions[ename] = version_line([eng.exe, *eng.prefix[:1], "--version"] if ename.startswith("wasm-node")
                                               else [eng.exe, "--version"])
        report = {
            "meta": {
                "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
                **machine(),
                "git_commit": commit, "git_dirty": dirty,
                "command": public_command(sys.argv),
                "ran_under_bench_lock": locked,
                "runs_per_pair": args.runs,
                "engine_versions": versions,
                "engine_settings": "defaults, except WAMR --stack-size=4194304 (its default overflows on CPython)",
                "timeout_seconds": TIMEOUT_S,
                "run_order": "interleaved: for each workload, one run of every engine in turn, repeated",
                "quiet_machine_check_before_starting": quiet,
                "background_cpu_load_percent": {
                    "what": "CPU load of the whole machine sampled between rounds, while no benchmark process "
                            "was running: work that is not this benchmark's",
                    "samples": len([x for x in load_samples if x is not None]),
                    "min": min((x for x in load_samples if x is not None), default=None),
                    "median": (statistics.median([x for x in load_samples if x is not None])
                               if any(x is not None for x in load_samples) else None),
                    "max": max((x for x in load_samples if x is not None), default=None),
                },
                "note": "Relative comparison on one shared laptop, not a capacity claim. Times are whole-process "
                        "wall-clock seconds, lower is better; CoreMark is the program's own score, higher is better.",
            },
            "procedure": SPEC["procedure"],
            "results": results,
            "summary": summary,
        }
        if args.web:
            report["configurations"] = {n: (all_engines[n].prefix[1:] if all_engines[n] else None) for n in names}
            report["node"] = version_line([args.node, "--version"])
        if args.timetravel:
            report["configurations"] = TIMETRAVEL
        elif args.ablation:
            report["configurations"] = ABLATION
        path.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8", newline="\n")
        print(f"wrote {path}")
        status("finished", f"wrote {path}")
    else:
        status("finished", "a partial run: no report written")
    return 0


if __name__ == "__main__":
    sys.exit(main())
