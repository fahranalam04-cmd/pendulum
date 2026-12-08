#!/usr/bin/env python3
"""Spec conformance harness.

For each pinned tier (see conformance/pins.json) this script
  1. converts every .wast file with `wasm-tools json-from-wast`,
  2. re-derives the command denominators and stops if they differ from the pins,
  3. runs every converted file through `pendulum-spectest` (one process per file),
  4. classifies every command as passed, failed or skipped, where "skipped"
     means "matched by a rule in the committed conformance/skips.json",
  5. writes reports/conformance.json and exits non-zero on any failure that is
     not covered by the skip list, on any stale skip rule, or on a count mismatch.

The pass rate is always over the whole pinned suite. Nothing is dropped from
the denominator: a command the runner cannot execute is a failure unless a skip
rule with a written reason covers it.

Usage:
  python scripts/conformance.py --runner build/pendulum-spectest[.exe]
  python scripts/conformance.py --count-only
  python scripts/conformance.py --runner ... --tier wg-2.0 --no-report
  python scripts/conformance.py --runner build-web/pendulum-spectest.js --engine fast --label wasm-node:fast
      (the WebAssembly build, under Node: a runner ending in .js is started
      with $NODE, else `node`; --label names its entry in the report)

Environment:
  PENDULUM_DATA  where the fetched suites and converted JSON live
                 (default: <repo>/.data); run scripts/fetch_spec.py first.
"""
from __future__ import annotations

import argparse
import datetime
import fnmatch
import json
import os
import pathlib
import platform
import subprocess
import sys
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # also under python -I
from public_paths import public_command  # noqa: E402

PINS = json.loads((REPO / "conformance" / "pins.json").read_text(encoding="utf-8"))

# Which language level the runner applies to each tier. Tier A is judged by
# WebAssembly 2.0 rules (where, for example, a second memory is invalid);
# Tier B by 3.0 rules.
TIER_FEATURES = {"wg-2.0": "wasm2", "wg-3.0": "wasm3"}

PER_FILE_TIMEOUT_S = 600


def data_dir() -> pathlib.Path:
    return pathlib.Path(os.environ.get("PENDULUM_DATA", REPO / ".data"))


def run(cmd, **kw) -> subprocess.CompletedProcess:
    return subprocess.run(cmd, capture_output=True, text=True, **kw)


def runner_command(runner: str) -> list[str]:
    """How to start the runner: directly, or under Node for the WebAssembly
    build of it (a .js file produced by Emscripten)."""
    if runner.endswith(".js"):
        return [os.environ.get("NODE", "node"), runner]
    return [runner]


def tool_version(cmd) -> str:
    try:
        r = run(cmd)
        return (r.stdout or r.stderr).strip().splitlines()[0]
    except (OSError, IndexError):
        return "unavailable"


# --------------------------------------------------------------------------
# Conversion
# --------------------------------------------------------------------------

def convert_tier(tier: dict, jobs: int) -> pathlib.Path:
    """Convert every .wast of a tier; returns the JSON root. Cached by pin."""
    src = data_dir() / "spec" / tier["tag"]
    if not (src / ".git").exists():
        sys.exit(f"{src} is missing: run scripts/fetch_spec.py first")
    head = run(["git", "rev-parse", "HEAD"], cwd=src).stdout.strip()
    if head != tier["commit"]:
        sys.exit(f"{src} is at {head}, the pin is {tier['commit']}")
    wast_root = src / tier["directory"]
    out_root = data_dir() / "spec-json" / tier["tag"]
    stamp = out_root / ".stamp"
    want = f"{tier['commit']} {tool_version(['wasm-tools', '--version'])}"
    if stamp.exists() and stamp.read_text(encoding="utf-8") == want:
        return out_root

    files = sorted(wast_root.rglob("*.wast"))

    def conv(p: pathlib.Path):
        rel = p.relative_to(wast_root)
        o = out_root / rel.with_suffix(".json")
        o.parent.mkdir(parents=True, exist_ok=True)
        r = run(["wasm-tools", "json-from-wast", str(p), "-o", str(o),
                 "--wasm-dir", str(o.parent)])
        return rel.as_posix(), r.returncode, (r.stderr or r.stdout).strip()

    print(f"{tier['tag']}: converting {len(files)} .wast files ...", flush=True)
    with ThreadPoolExecutor(jobs) as ex:
        results = list(ex.map(conv, files))
    bad = [(f, err) for f, rc, err in results if rc != 0]
    if bad:
        for f, err in bad:
            print(f"conversion failed: {f}: {err.splitlines()[:2]}", file=sys.stderr)
        sys.exit(f"{tier['tag']}: {len(bad)} files failed to convert")
    stamp.write_text(want, encoding="utf-8")
    return out_root


def load_commands(json_root: pathlib.Path) -> dict[str, list[dict]]:
    """Map 'dir/name.wast' -> list of commands, read straight from the JSON."""
    out = {}
    for j in sorted(json_root.rglob("*.json")):
        d = json.loads(j.read_text(encoding="utf-8"))
        if "commands" not in d:
            continue
        rel = j.relative_to(json_root).with_suffix(".wast").as_posix()
        out[rel] = d["commands"]
    return out


def check_denominator(tier: dict, commands: dict[str, list[dict]]) -> list[str]:
    """Compare the re-derived counts with the pins; returns mismatch messages."""
    problems = []
    by_type = Counter(c["type"] for cmds in commands.values() for c in cmds)
    total = sum(by_type.values())
    if len(commands) != tier["files"]:
        problems.append(f"files: derived {len(commands)}, pinned {tier['files']}")
    if total != tier["commands"]:
        problems.append(f"commands: derived {total}, pinned {tier['commands']}")
    if dict(by_type) != tier["by_type"]:
        for k in sorted(set(by_type) | set(tier["by_type"])):
            if by_type.get(k, 0) != tier["by_type"].get(k, 0):
                problems.append(f"type {k}: derived {by_type.get(k, 0)}, "
                                f"pinned {tier['by_type'].get(k, 0)}")
    return problems


# --------------------------------------------------------------------------
# Skip list
# --------------------------------------------------------------------------

class SkipRule:
    def __init__(self, raw: dict, index: int):
        self.raw = raw
        self.index = index
        self.tier = raw["tier"]
        self.category = raw["category"]
        self.reason = raw["reason"]
        m = raw["match"]
        unknown = set(m) - {"file", "type", "module_type", "lines"}
        if unknown:
            sys.exit(f"skip rule {index}: unknown match keys {sorted(unknown)}")
        if not self.reason.strip():
            sys.exit(f"skip rule {index}: empty reason")
        self.file = m.get("file")
        self.type = m.get("type")
        self.module_type = m.get("module_type")
        self.lines = set(m["lines"]) if "lines" in m else None
        self.matched = Counter()  # tier -> commands matched

    def matches(self, tier: str, file: str, cmd: dict) -> bool:
        if self.tier not in ("*", tier):
            return False
        if self.file is not None and not fnmatch.fnmatchcase(file, self.file):
            return False
        if self.type is not None and cmd["type"] != self.type:
            return False
        if self.module_type is not None and cmd.get("module_type") != self.module_type:
            return False
        if self.lines is not None and cmd["line"] not in self.lines:
            return False
        # A text-format rule must never hide a command that has a binary form.
        if self.category == "text-format" and "binary_filename" in cmd:
            return False
        return True


def load_skips() -> list[SkipRule]:
    raw = json.loads((REPO / "conformance" / "skips.json").read_text(encoding="utf-8"))
    return [SkipRule(r, i) for i, r in enumerate(raw["rules"])]


# --------------------------------------------------------------------------
# Running
# --------------------------------------------------------------------------

def run_file(runner: str, features: str, json_path: pathlib.Path, n_cmds: int,
             extra: list[str]):
    """Run one converted file. Returns (results, steps, note).

    results[i] is ("pass"|"fail", detail) for command i. A crash or timeout
    turns every command without a reported result into a failure.
    """
    results: list[tuple[str, str] | None] = [None] * n_cmds
    steps = None
    note = ""
    try:
        r = subprocess.run([*runner_command(runner), "--features", features, *extra, str(json_path)],
                           capture_output=True, text=True, encoding="utf-8",
                           errors="replace", timeout=PER_FILE_TIMEOUT_S)
        out, rc = r.stdout, r.returncode
        if rc != 0:
            note = f"runner exited with code {rc}: {r.stderr.strip()[-300:]}"
    except subprocess.TimeoutExpired as e:
        out = e.stdout.decode("utf-8", "replace") if isinstance(e.stdout, bytes) else (e.stdout or "")
        note = f"runner timed out after {PER_FILE_TIMEOUT_S}s"
    for line in out.splitlines():
        parts = line.split("\t")
        if parts[0] == "cmd" and len(parts) >= 5:
            idx = int(parts[1])
            status = parts[4]
            detail = parts[5] if len(parts) > 5 else ""
            if 0 <= idx < n_cmds and status in ("pass", "fail"):
                results[idx] = (status, detail)
        elif parts[0] == "steps" and len(parts) >= 2:
            steps = int(parts[1])
    # A runner that exits abnormally is a failure even if it printed a result
    # for every command first (a sanitizer report at exit, a crash in
    # teardown), and so is one that never printed its closing "steps" line.
    if not note and steps is None:
        note = "runner output is incomplete (no steps line)"
    final = [r if r is not None else ("fail", note or "no result reported by the runner")
             for r in results]
    return final, steps or 0, note


def run_tier(name: str, tier: dict, args, skips: list[SkipRule]) -> dict:
    json_root = convert_tier(tier, args.jobs)
    commands = load_commands(json_root)
    problems = check_denominator(tier, commands)
    derived_total = sum(len(c) for c in commands.values())
    print(f"{name}: {len(commands)} files, {derived_total} commands "
          f"(pinned {tier['files']} / {tier['commands']})", flush=True)
    if problems:
        for p in problems:
            print(f"  DENOMINATOR MISMATCH: {p}", file=sys.stderr)
        sys.exit(f"{name}: re-derived denominator differs from the pin; stopping")
    if args.count_only:
        return {}

    features = TIER_FEATURES[name]
    files = sorted(commands)
    if args.file:
        files = [f for f in files if any(fnmatch.fnmatchcase(f, pat) for pat in args.file)]

    def work(f):
        return f, run_file(args.runner, features, json_root / pathlib.Path(f).with_suffix(".json"),
                           len(commands[f]), args.runner_arg)

    t0 = time.time()
    with ThreadPoolExecutor(args.jobs) as ex:
        ran = dict(ex.map(work, files))
    elapsed = time.time() - t0

    totals = Counter()
    by_dir: dict[str, Counter] = {}
    by_type: dict[str, Counter] = {}
    by_category = Counter()
    per_file = {}
    failures = []
    runner_problems = []
    stale_known_failures = []
    skipped_would_pass = Counter()
    for f in files:
        results, steps, note = ran[f]
        d = f.rsplit("/", 1)[0] if "/" in f else "(top level)"
        fc = Counter()
        for i, cmd in enumerate(commands[f]):
            status, detail = results[i]
            rule = next((r for r in skips if r.matches(name, f, cmd)), None)
            if rule is not None:
                rule.matched[name] += 1
                by_category[rule.category] += 1
                if status == "pass":
                    skipped_would_pass[rule.category] += 1
                    if rule.category == "known-failure":
                        stale_known_failures.append(
                            {"file": f, "line": cmd["line"], "rule": rule.index})
                outcome = "skipped"
            elif status == "pass":
                outcome = "passed"
            else:
                outcome = "failed"
                failures.append({"file": f, "line": cmd["line"], "type": cmd["type"],
                                 "detail": detail})
            fc[outcome] += 1
            totals[outcome] += 1
            by_dir.setdefault(d, Counter())[outcome] += 1
            by_type.setdefault(cmd["type"], Counter())[outcome] += 1
        per_file[f] = {"passed": fc["passed"], "failed": fc["failed"],
                       "skipped": fc["skipped"], "total": len(commands[f]),
                       "steps": steps}
        if note:
            per_file[f]["runner_note"] = note
            runner_problems.append({"file": f, "note": note})

    def row(c: Counter) -> dict:
        return {"passed": c["passed"], "failed": c["failed"], "skipped": c["skipped"],
                "total": c["passed"] + c["failed"] + c["skipped"]}

    result = {
        "tag": tier["tag"],
        "commit": tier["commit"],
        "features": features,
        "denominator": {"files": len(commands), "commands": derived_total,
                        "matches_pin": True},
        "totals": row(totals),
        "skipped_by_category": dict(sorted(by_category.items())),
        "skipped_that_would_pass": dict(sorted(skipped_would_pass.items())),
        "by_directory": {k: row(v) for k, v in sorted(by_dir.items())},
        "by_type": {k: row(v) for k, v in sorted(by_type.items())},
        "total_steps": sum(p["steps"] for p in per_file.values()),
        "elapsed_seconds": round(elapsed, 1),
        "failures": failures,
        "runner_problems": runner_problems,
        "stale_known_failures": stale_known_failures,
        "per_file": per_file,
    }
    t = result["totals"]
    print(f"{name}: passed {t['passed']}  failed {t['failed']}  skipped {t['skipped']}"
          f"  total {t['total']}  ({elapsed:.0f}s)", flush=True)
    for cat, n in sorted(by_category.items()):
        print(f"  skipped [{cat}]: {n}")
    for rp in runner_problems:
        print(f"  RUNNER PROBLEM {rp['file']}: {rp['note'][:200]}")
    for fl in failures[:args.show_failures]:
        print(f"  FAIL {fl['file']}:{fl['line']} {fl['type']}: {fl['detail'][:160]}")
    if len(failures) > args.show_failures:
        print(f"  ... and {len(failures) - args.show_failures} more failures")
    return result


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--runner", help="path to the pendulum-spectest binary")
    ap.add_argument("--tier", action="append", choices=list(PINS["tiers"]),
                    help="run only this tier (repeatable); default: all")
    ap.add_argument("--file", action="append",
                    help="only run files matching this glob (disables the report)")
    ap.add_argument("--jobs", type=int, default=min(4, os.cpu_count() or 1))
    ap.add_argument("--count-only", action="store_true",
                    help="convert and check the denominators, run nothing")
    ap.add_argument("--no-report", action="store_true")
    ap.add_argument("--report", default=str(REPO / "reports" / "conformance.json"))
    ap.add_argument("--engine", default="reference",
                    help="engine to run (passed to the runner as --engine) and the name of its "
                         "entry in the report. For any engine but the reference engine, every "
                         "file's step count is compared with the reference entry of the report.")
    ap.add_argument("--label", help="name of this run's entry in the report (default: the engine's name)")
    ap.add_argument("--expect-step-mismatch", action="store_true",
                    help="negative control for the step comparison: succeed only if every "
                         "command passes and yet a step count differs from the reference engine's")
    ap.add_argument("--runner-arg", action="append", default=[],
                    help="extra argument passed to the runner (repeatable)")
    ap.add_argument("--show-failures", type=int, default=25)
    ap.add_argument("--expect-failures", action="store_true",
                    help="negative control: succeed only if failures are reported")
    args = ap.parse_args()
    if args.jobs > 4:
        args.jobs = 4
    if not args.count_only and not args.runner:
        ap.error("--runner is required unless --count-only is given")
    if args.runner:
        runner = pathlib.Path(args.runner)
        if not runner.exists() and runner.with_suffix(".exe").exists():
            runner = runner.with_suffix(".exe")
        if not runner.exists():
            ap.error(f"runner not found: {args.runner}")
        args.runner = str(runner.resolve())

    skips = load_skips()
    user_runner_args = list(args.runner_arg)
    if args.engine != "reference":
        args.runner_arg = ["--engine", args.engine] + args.runner_arg
    tiers = args.tier or list(PINS["tiers"])
    results = {}
    for name in tiers:
        results[name] = run_tier(name, PINS["tiers"][name], args, skips)
    if args.count_only:
        print("denominators match the pins")
        return 0

    partial = bool(args.file) or bool(user_runner_args)
    ok = True

    # The step oracle: an engine other than the reference engine must take
    # exactly the reference engine's number of steps on every file.
    step_mismatches = 0
    if args.engine != "reference" or args.label:
        report_path = pathlib.Path(args.report)
        reference = {}
        if report_path.exists():
            reference = json.loads(report_path.read_text(encoding="utf-8")).get(
                "engines", {}).get("reference", {})
        for name, res in results.items():
            ref_files = reference.get("tiers", {}).get(name, {}).get("per_file")
            if not ref_files:
                print(f"{name}: no reference-engine entry in {report_path} to compare steps with; "
                      f"run the reference engine first", file=sys.stderr)
                ok = False
                continue
            mismatches = [{"file": f, "steps": p["steps"], "reference_steps": ref_files[f]["steps"]}
                          for f, p in sorted(res["per_file"].items())
                          if f not in ref_files or p["steps"] != ref_files[f]["steps"]]
            res["step_comparison"] = {
                "against": "the reference engine's entry in this report",
                "reference_git_commit": reference.get("meta", {}).get("git_commit"),
                "files_compared": len(res["per_file"]),
                "files_with_a_different_step_count": len(mismatches),
                "mismatches": mismatches,
            }
            step_mismatches += len(mismatches)
            print(f"{name}: step counts equal to the reference engine's on "
                  f"{len(res['per_file']) - len(mismatches)} of {len(res['per_file'])} files")
            for mm in mismatches[:args.show_failures]:
                print(f"  STEPS DIFFER {mm['file']}: {mm['steps']} here, {mm['reference_steps']} on the reference engine")
        if step_mismatches:
            ok = False
    # A rule that matches nothing is stale and must be removed. Only checked
    # on a full run of the tiers the rule applies to.
    if not args.file:
        for r in skips:
            applicable = [t for t in tiers if r.tier in ("*", t)]
            if applicable and not any(r.matched[t] for t in applicable):
                print(f"STALE SKIP RULE {r.index}: {r.raw}", file=sys.stderr)
                ok = False
    for name, res in results.items():
        if res["totals"]["failed"] or res["runner_problems"]:
            ok = False
        if res["stale_known_failures"]:
            print(f"{name}: {len(res['stale_known_failures'])} commands listed as "
                  f"known failures now pass; remove them from the skip list",
                  file=sys.stderr)
            ok = False

    if args.expect_step_mismatch:
        failed = sum(r["totals"]["failed"] for r in results.values())
        caught = step_mismatches > 0 and failed == 0
        print(f"negative control for the step comparison: {failed} commands failed, "
              f"{step_mismatches} files differ in step count ({'caught' if caught else 'NOT caught'})")
        return 0 if caught else 1

    if args.expect_failures:
        failed = sum(r["totals"]["failed"] for r in results.values())
        print(f"negative control: {failed} failures reported "
              f"({'caught' if failed else 'NOT caught'})")
        return 0 if failed else 1

    if not args.no_report and not partial:
        commit = run(["git", "rev-parse", "HEAD"], cwd=REPO).stdout.strip()
        dirty = bool(run(["git", "status", "--porcelain", "--", ".", ":(exclude)reports"], cwd=REPO).stdout.strip())
        report_path = pathlib.Path(args.report)
        report = {}
        if report_path.exists():
            report = json.loads(report_path.read_text(encoding="utf-8"))
        report.setdefault("engines", {})
        entry = report["engines"].setdefault(args.label or args.engine, {})
        entry["meta"] = {
            "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
            "machine": platform.machine(),
            "processor": platform.processor(),
            "os": platform.platform(),
            "python": platform.python_version(),
            "wasm_tools": tool_version(["wasm-tools", "--version"]),
            "runner": tool_version([*runner_command(args.runner), "--version"]),
            "git_commit": commit,
            "git_dirty": dirty,
            "command": public_command(sys.argv),
        }
        entry.setdefault("tiers", {}).update(results)
        report_path.parent.mkdir(parents=True, exist_ok=True)
        report_path.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8",
                               newline="\n")
        print(f"wrote {report_path}")
    print("CONFORMANCE " + ("OK" if ok else "FAILED"))
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
