#!/usr/bin/env python3
"""Checks of record, replay and reverse execution (gate G4).

Three sub-commands, each writing its own section of reports/timetravel.json:

  determinism   Record real programs (CPython, SQLite, QuickJS, Lua, wabt),
                writing a checksum of the whole state at a thousand or more
                step counts, then replay each recording and require the same
                checksum at every one of those steps. The replay is given
                neither the program's files nor its arguments: everything
                comes from the recording. Replays run on the fast engine and,
                for the shorter programs, on the reference engine too.

  property      The reverse-execution property on generated modules and on
                WASI programs: the state after "run to N, go back k" must
                equal the state of a fresh run forward to N - k. Runs
                tools/ttcheck over modules from the fuzzer's generator.
                With --plant BUG it is a negative control: it succeeds only
                if a mismatch is reported.

  debugger      Runs a scripted debugger session on SQLite, including "last
                write to this address", and stores the transcript.

Usage:
  python scripts/timetravel.py determinism --pendulum build/pendulum
  python scripts/timetravel.py property --ttcheck build/pendulum-ttcheck --trials 10000
  python scripts/timetravel.py property --ttcheck build-test/pendulum-ttcheck \\
      --plant dirty-page-not-tracked --label control:dirty-page-not-tracked
  python scripts/timetravel.py debugger --pendulum build/pendulum

(Overhead of recording, checkpoint memory and reverse-step latency are timed
runs and belong to scripts/bench.py --timetravel.)
"""
from __future__ import annotations

import argparse
import datetime
import fnmatch
import json
import os
import pathlib
import platform
import shutil
import subprocess
import sys
import tempfile
import time
from concurrent.futures import ThreadPoolExecutor

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # also under python -I
from public_paths import public_command  # noqa: E402

sys.path.insert(0, str(REPO / "scripts"))
import fuzz  # noqa: E402  (the generator, and the low-priority child helper)

MANIFEST = json.loads((REPO / "conformance" / "real_programs" / "invocations.json").read_text(encoding="utf-8"))
FIXTURES = REPO / "conformance" / "real_programs" / "fixtures"
REPORT = REPO / "reports" / "timetravel.json"

# The recorded runs: every invocation of the real-program list except
# CPython's own test modules, which take minutes each on the reference
# engine and add nothing the twelve other CPython runs do not cover.
RECORDED = [i for i in MANIFEST["invocations"] if i["program"] != "cpython-tests"]
SAMPLES_WANTED = 1100
REFERENCE_REPLAY_LIMIT = 700_000_000  # steps; longer runs are replayed on the fast engine only

# The property test keeps the generator revision its reported runs used
# (revision 5 of scripts/fuzz.py added exception handling after them).
PROPERTY_GENERATOR_REVISION = 4


def data_dir() -> pathlib.Path:
    return pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))


def meta(argv) -> dict:
    commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True, text=True).stdout.strip()
    dirty = bool(subprocess.run(["git", "status", "--porcelain", "--", ".", ":(exclude)reports"], cwd=REPO,
                                capture_output=True, text=True).stdout.strip())
    return {
        "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
        "machine": platform.machine(), "os": platform.platform(), "python": platform.python_version(),
        "git_commit": commit, "git_dirty": dirty,
        "command": public_command(argv),
    }


def save(section: str, value: dict) -> None:
    report = json.loads(REPORT.read_text(encoding="utf-8")) if REPORT.exists() else {}
    report[section] = value
    REPORT.parent.mkdir(parents=True, exist_ok=True)
    REPORT.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8", newline="\n")
    print(f"wrote {REPORT} [{section}]")


# ---------------------------------------------------------------- determinism

def program_command(exe: str, inv: dict, realprog: pathlib.Path, work: pathlib.Path, extra: list[str]) -> list[str]:
    prog = MANIFEST["programs"][inv["program"]]
    cmd = [exe, "run"] + extra
    for host, guest in prog.get("dirs", []):
        cmd += ["--dir", f"{realprog / host}::{guest}"]
    cmd += ["--dir", f"{work}::/work"]
    for k, v in prog.get("env", {}).items():
        cmd += ["--env", f"{k}={v}"]
    return cmd + [str(realprog / prog["wasm"])] + inv["args"]


def fresh_work(scratch: pathlib.Path, name: str) -> pathlib.Path:
    work = pathlib.Path(tempfile.mkdtemp(prefix=name + "-", dir=str(scratch)))
    shutil.copytree(FIXTURES, work, dirs_exist_ok=True)
    return work


def run(cmd, timeout=3600):
    return subprocess.run(cmd, capture_output=True, stdin=subprocess.DEVNULL, timeout=timeout)


def determinism(args) -> int:
    exe = fuzz.resolve_exe(args.pendulum)
    realprog = data_dir() / "realprog"
    scratch = data_dir() / "tt-scratch"
    scratch.mkdir(parents=True, exist_ok=True)
    rows = []
    chosen = [i for i in RECORDED if not args.only or any(fnmatch.fnmatchcase(i["id"], g) for g in args.only)]
    for inv in chosen:
        name = inv["id"]
        wasm = realprog / MANIFEST["programs"][inv["program"]]["wasm"]
        out = scratch / name
        out.mkdir(exist_ok=True)
        # 1. How long is it? (An ordinary run; the count only sets the sampling interval.)
        work = fresh_work(scratch, name)
        stats = out / "probe.json"
        run(program_command(exe, inv, realprog, work, ["--engine", "fast", "--stats", str(stats)]))
        shutil.rmtree(work, ignore_errors=True)
        steps = json.loads(stats.read_text())["steps"]
        every = max(1, steps // SAMPLES_WANTED)
        # 2. Record, on the fast engine, against the real host.
        work = fresh_work(scratch, name)
        log, rec_hashes, rec_stats = out / "run.plog", out / "recorded.txt", out / "record.json"
        # (A planted bug, for the negative control, is switched on in the
        # recording run only: the replay is the checker's honest half.)
        r = run(program_command(exe, inv, realprog, work, [
            "--engine", "fast", "--record", str(log), "--hashes", str(rec_hashes), "--hash-every", str(every),
            "--stats", str(rec_stats)] + (["--plant", args.plant] if args.plant else [])))
        shutil.rmtree(work, ignore_errors=True)
        recorded = rec_hashes.read_text().splitlines()
        rs = json.loads(rec_stats.read_text())
        row = {"id": name, "program": inv["program"], "steps": rs["steps"], "exit_code": r.returncode,
               "hash_every_steps": every, "steps_sampled": len(recorded),
               "host_calls_logged": rs["log_entries"], "log_bytes": rs["log_bytes"],
               "checkpoints": rs["checkpoints"], "checkpoint_bytes": rs["checkpoint_bytes"], "replays": {}}
        # 3. Replay with no files, no directories, no environment and no
        #    arguments: only the module and the recording.
        engines = ["fast"] + (["reference"] if rs["steps"] <= REFERENCE_REPLAY_LIMIT else [])
        ok = len(recorded) >= 1000
        for engine in engines:
            rep_hashes = out / f"replayed-{engine}.txt"
            t0 = time.time()
            p = run([exe, "run", "--engine", engine, "--replay", str(log), "--hashes", str(rep_hashes),
                     "--hash-every", str(every), str(wasm)])
            replayed = rep_hashes.read_text().splitlines() if rep_hashes.exists() else []
            same = sum(1 for a, b in zip(recorded, replayed) if a == b)
            identical = same == len(recorded) == len(replayed) and p.returncode == r.returncode
            row["replays"][engine] = {
                "identical": identical, "steps_with_equal_checksum": same, "steps_sampled": len(replayed),
                "exit_code": p.returncode, "stdout_bytes": len(p.stdout), "seconds_incidental": round(time.time() - t0, 1),
                "stderr_tail": p.stderr.decode("utf-8", "replace")[-200:] if not identical else ""}
            ok = ok and identical
        row["ok"] = ok
        rows.append(row)
        shown = ", ".join(f"{e}: {v['steps_with_equal_checksum']}/{len(recorded)}" for e, v in row["replays"].items())
        print(f"{'ok      ' if ok else 'MISMATCH'} {name}: {rs['steps']:,} steps, {rs['log_entries']} host calls; {shown}",
              flush=True)
        shutil.rmtree(out, ignore_errors=True)
    shutil.rmtree(scratch, ignore_errors=True)
    good = sum(r["ok"] for r in rows)
    summary = {
        "recorded_runs": len(rows), "replayed_identically": good,
        "fewest_steps_sampled_in_a_run": min(r["steps_sampled"] for r in rows),
        "programs": sorted({r["program"] for r in rows}),
        "runs_also_replayed_on_the_reference_engine": sum("reference" in r["replays"] for r in rows),
        "what_identical_means": "the checksum of the whole state (hash_state: memories, globals, tables, thread) at "
                                "every sampled step count, the number of sampled steps and the exit code are all "
                                "equal to the recording's; the replay had no access to files, arguments or environment",
    }
    print(f"determinism: {good} of {len(rows)} recorded runs replay identically "
          f"(at least {summary['fewest_steps_sampled_in_a_run']} sampled steps each)")
    if args.plant:
        # A negative control: with the bug in the recorder, the replays must
        # be reported as different.
        caught = len(rows) - good
        print(f"negative control: {caught} of {len(rows)} recorded runs reported as not replaying identically "
              f"({'caught' if caught else 'NOT caught'})")
        save("control:determinism:" + args.plant,
             {"meta": meta(sys.argv), "planted_bug": args.plant, "recorded_runs": len(rows),
              "reported_as_different": caught, "detected": caught > 0, "runs": rows})
        return 0 if caught else 1
    if not args.only:
        save("determinism", {"meta": meta(sys.argv), "summary": summary, "runs": rows})
    return 0 if good == len(rows) else 1


# ------------------------------------------------------------------- property

# WASI programs for the property test: ones that write no files, so that a
# fresh run needs nothing but the read-only program directory.
WASI_TARGETS = ["sqlite-inline", "sqlite-dump", "sqlite-error", "qjs-eval", "qjs-strings-sort", "lua-exit-code",
                "py-version"]


def property_test(args) -> int:
    exe = fuzz.resolve_exe(args.ttcheck)
    work = data_dir() / "fuzz" / ("ttcheck-" + args.label.replace(":", "-"))
    work.mkdir(parents=True, exist_ok=True)
    realprog = data_dir() / "realprog"
    plant = ["--plant", args.plant] if args.plant else []
    totals = {"trials": 0, "mismatches": 0, "modules": 0, "modules_with_trials": 0, "steps_forward": 0,
              "steps_gone_back": 0, "checkpoints": 0, "checkpoints_thinned": 0, "snapshots": 0,
              "host_calls_logged": 0}
    by_kind = {"generated": dict(trials=0, mismatches=0), "wasi": dict(trials=0, mismatches=0)}
    failures = []
    first_mismatch_at = None
    t0 = time.time()

    def account(kind, name, r, out):
        nonlocal first_mismatch_at
        try:
            j = json.loads(out.decode("utf-8", "replace").strip().splitlines()[-1])
        except (ValueError, IndexError):
            failures.append({"what": name, "problem": "no result line", "exit": r})
            return
        totals["modules"] += 1
        totals["modules_with_trials"] += j["trials"] > 0
        for k in ("trials", "mismatches", "steps_forward", "steps_gone_back", "checkpoints", "checkpoints_thinned",
                  "snapshots", "host_calls_logged"):
            totals[k] += j[k]
        by_kind[kind]["trials"] += j["trials"]
        by_kind[kind]["mismatches"] += j["mismatches"]
        if j["mismatches"]:
            if first_mismatch_at is None:
                first_mismatch_at = totals["modules"]
            failures.append({"what": name, "mismatches": j["mismatches"], "trials": j["trials"]})
            print(f"MISMATCH {name}: {j['mismatches']} of {j['trials']} trials", flush=True)

    # WASI programs first: they are the ones with host calls in the log.
    for i, name in enumerate(WASI_TARGETS if not args.no_wasi else []):
        inv = next(v for v in MANIFEST["invocations"] if v["id"] == name)
        prog = MANIFEST["programs"][inv["program"]]
        cmd = [exe, "--engine", "fast" if i % 2 == 0 else "reference", "--trials", str(args.wasi_trials),
               "--seed", str(1000 + i), "--max-steps", "400000000"] + plant + ["--wasi"]
        for host, guest in prog.get("dirs", []):
            cmd += ["--dir", f"{realprog / host}::{guest}"]
        for k, v in prog.get("env", {}).items():
            cmd += ["--env", f"{k}={v}"]
        cmd += [str(realprog / prog["wasm"])] + inv["args"]
        r = subprocess.run(cmd, capture_output=True, stdin=subprocess.DEVNULL, timeout=7200, **fuzz.low_priority_kwargs())
        account("wasi", name, r.returncode, r.stdout)
        print(f"  {name}: {r.stdout.decode('utf-8', 'replace').strip()[-160:]}", flush=True)
        if args.plant and totals["mismatches"] and args.stop_at_first:
            break

    def one(seed):
        path = work / f"seed-{seed}.wasm"
        rc, _ = fuzz.generate(seed, PROPERTY_GENERATOR_REVISION, path)
        if rc != 0 or not path.exists():
            return seed, None, b""
        engine = "fast" if seed % 2 == 0 else "reference"
        r, out, _ = fuzz.child([exe, "--engine", engine, "--trials", str(args.trials_per_module), "--seed", str(seed)]
                               + plant + [str(path)])
        path.unlink(missing_ok=True)
        return seed, r, out

    seed = args.seed_start
    stop = False
    with ThreadPoolExecutor(max(1, min(args.jobs, 4))) as ex:
        while totals["trials"] < args.trials and not stop:
            batch = list(range(seed, seed + 32))
            seed += 32
            for s, r, out in ex.map(one, batch):
                if r is None:
                    failures.append({"what": f"seed {s}", "problem": "timeout or generator failure"})
                    continue
                account("generated", f"seed {s}", r, out)
            if args.plant and totals["mismatches"] and args.stop_at_first:
                stop = True
            if totals["modules"] % 320 < 32:
                print(f"  {totals['modules']} modules, {totals['trials']} trials, {totals['mismatches']} mismatches",
                      flush=True)
    shutil.rmtree(work, ignore_errors=True)
    result = {
        "meta": meta(sys.argv), **totals, "by_kind": by_kind,
        "generator_revision": PROPERTY_GENERATOR_REVISION, "seed_start": args.seed_start,
        "trials_per_generated_module": args.trials_per_module, "planted_bug": args.plant,
        "wall_seconds": round(time.time() - t0, 1), "problems": failures[:50],
        "what_a_trial_is": "one long-lived session is run to a random step N and then back by a random k; a fresh "
                           "instance, with no write tracking, checkpoints or log, is run forward to N - k; the two "
                           "states are compared field by field and by checksum. Checkpoint intervals from 1 step to "
                           "'never' and a bound on checkpoint memory from none to 'thin everything' are chosen "
                           "at random per module, and one position in six is pinned with a snapshot; engines "
                           "alternate by seed.",
    }
    if args.plant:
        result["detected"] = totals["mismatches"] > 0
        result["modules_until_detected"] = first_mismatch_at
    print(json.dumps({k: v for k, v in result.items() if k not in ("meta", "problems", "what_a_trial_is")}, indent=1))
    save(args.label, result)
    if args.plant:
        return 0 if result["detected"] else 1
    return 0 if totals["mismatches"] == 0 and totals["trials"] >= args.trials else 1


# ------------------------------------------------------------------- debugger

SQLITE_SESSION = """\
# A scripted session on SQLite 3.54.1 running three statements. At the second
# call of sqlite3_step its argument, the prepared statement, is at 0x47fb8
# (the run is deterministic, so the address is the same every time): who
# wrote the first field of that object, and how did control get there?
break sqlite3_step
continue
continue
x 0x47fb8 16
last-write 0x47fb8 4
backtrace
x 0x47fb8 16
reverse-finish
continue
finish
reverse-continue
info
"""


def debugger(args) -> int:
    exe = fuzz.resolve_exe(args.pendulum)
    realprog = data_dir() / "realprog"
    scratch = pathlib.Path(tempfile.mkdtemp(prefix="pendulum-dbg-", dir=str(data_dir())))
    script = scratch / "session.txt"
    script.write_text(args.script and pathlib.Path(args.script).read_text(encoding="utf-8") or SQLITE_SESSION,
                      encoding="utf-8", newline="\n")
    cmd = [exe, "debug", "--engine", "fast", "--deterministic", "--script", str(script),
           str(realprog / "sqlite" / "sqlite3.wasm"), ":memory:",
           "create table t(a,b); insert into t values(1,'one'),(2,'two'); select sum(a), group_concat(b) from t;"]
    r = subprocess.run(cmd, capture_output=True, stdin=subprocess.DEVNULL, timeout=1800)
    shutil.rmtree(scratch, ignore_errors=True)
    transcript = r.stdout.decode("utf-8", "replace").replace("\r\n", "\n")
    print(transcript)
    found = "was last written at step" in transcript and "sqlite3VdbeCreate" in transcript
    save("debugger_on_sqlite", {"meta": meta(sys.argv), "exit_code": r.returncode,
                                "last_write_answered": found, "transcript": transcript.splitlines()})
    return 0 if r.returncode == 0 and found else 1


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    sub = ap.add_subparsers(dest="what", required=True)
    d = sub.add_parser("determinism")
    d.add_argument("--pendulum", required=True)
    d.add_argument("--only", action="append", help="only invocations matching this glob (no report is written)")
    d.add_argument("--plant", help="negative control: record with this planted bug (needs a build with planted "
                                   "bugs) and succeed only if a replay is reported as different")
    p = sub.add_parser("property")
    p.add_argument("--ttcheck", required=True)
    p.add_argument("--trials", type=int, default=10000)
    p.add_argument("--trials-per-module", type=int, default=12)
    p.add_argument("--wasi-trials", type=int, default=6)
    p.add_argument("--no-wasi", action="store_true")
    p.add_argument("--seed-start", type=int, default=700000)
    p.add_argument("--jobs", type=int, default=4)
    p.add_argument("--plant", default=None)
    p.add_argument("--stop-at-first", action="store_true", default=True)
    p.add_argument("--label", default="property")
    g = sub.add_parser("debugger")
    g.add_argument("--pendulum", required=True)
    g.add_argument("--script")
    args = ap.parse_args()
    return {"determinism": determinism, "property": property_test, "debugger": debugger}[args.what](args)


if __name__ == "__main__":
    sys.exit(main())
