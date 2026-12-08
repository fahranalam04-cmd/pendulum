#!/usr/bin/env python3
"""Measure whether fuzz-generated modules can observe each planted bug.

A planted bug only changes a result in a specific situation: `i32.load16_s`
must load a value whose top bit is set, `min` must see zeros of opposite
sign, `br_table` must get an out-of-range index. A build with planted bugs
compiled in counts how often each situation occurs (whether or not the bug is
switched on), and the Pendulum transcript program prints the counts. This
script sums them over a sample of generated modules, so that "the fuzzer did
not find it" can be explained by a number instead of a guess.

Usage:
  python scripts/fuzz_observability.py --pendulum-run build-test/pendulum-fuzz-run \
      [--modules 1500] [--seed-start 300000]

Needs a build with -DPENDULUM_PLANTED_BUGS=ON. Writes
reports/fuzz_observability.json.
"""
from __future__ import annotations

import argparse
import datetime
import json
import pathlib
import platform
import re
import subprocess
import sys
from collections import Counter

sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
import fuzz  # noqa: E402  (the generator settings must be the fuzzer's own)

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # also under python -I
from public_paths import public_command  # noqa: E402

LINE = re.compile(r"# observable load16_s (\d+)/(\d+) min (\d+)/(\d+) br_table (\d+)/(\d+)"
                  r"(?: catch_all (\d+) catch_all_ref (\d+) caught (\d+))?")


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--pendulum-run", required=True)
    ap.add_argument("--modules", type=int, default=1500)
    ap.add_argument("--seed-start", type=int, default=300000)
    ap.add_argument("--generator-revision", type=int, default=fuzz.GENERATOR_REVISION)
    ap.add_argument("--report", default=str(REPO / "reports" / "fuzz_observability.json"))
    args = ap.parse_args()

    exe = fuzz.resolve_exe(args.pendulum_run)
    work = fuzz.data_dir() / "fuzz" / "observability"
    work.mkdir(parents=True, exist_ok=True)
    wasm = work / "module.wasm"
    names = ("i32.load16_s", "min", "br_table", "catch_all", "catch_all_ref")
    executed, observable = Counter(), Counter()
    modules_executing, modules_observing = Counter(), Counter()
    counted = stopped_early = timeouts = 0
    for seed in range(args.seed_start, args.seed_start + args.modules):
        rc, _ = fuzz.generate(seed, args.generator_revision, wasm)
        if rc != 0:
            raise SystemExit(f"wasm-tools smith failed for seed {seed}")
        try:
            r = subprocess.run([exe, str(wasm)], capture_output=True, text=True, timeout=fuzz.CHILD_TIMEOUT_S,
                               **fuzz.low_priority_kwargs())
        except subprocess.TimeoutExpired:
            timeouts += 1
            continue
        m = LINE.search(r.stdout)
        if not m:
            # The transcript ended before its last line (an incomparable trap,
            # or instantiation failed); nothing was counted for this module.
            stopped_early += 1
            continue
        counted += 1
        g = [int(x) if x is not None else 0 for x in m.groups()]
        # For the two exception handlers, "executed" is every exception
        # caught (by any clause) and "observable" a landing of that kind for
        # a tag that carries values.
        v = g[:6] + [g[6], g[8], g[7], g[8]]
        for i, name in enumerate(names):
            hit, ran = v[2 * i], v[2 * i + 1]
            executed[name] += ran
            observable[name] += hit
            modules_executing[name] += ran > 0
            modules_observing[name] += hit > 0
    wasm.unlink(missing_ok=True)

    commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True, text=True).stdout.strip()
    dirty = bool(subprocess.run(["git", "status", "--porcelain", "--", ".", ":(exclude)reports"], cwd=REPO,
                                capture_output=True, text=True).stdout.strip())
    report = {
        "meta": {
            "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
            "machine": platform.machine(),
            "os": platform.platform(),
            "wasm_tools": fuzz.version_line(["wasm-tools", "--version"]),
            "git_commit": commit,
            "git_dirty": dirty,
            "command": public_command(sys.argv),
            "generator_revision": args.generator_revision,
        },
        "seed_start": args.seed_start,
        "modules_generated": args.modules,
        "modules_counted": counted,
        "modules_stopped_before_the_counter_line": stopped_early,
        "timeouts": timeouts,
        "what_observable_means": {
            "i32.load16_s": "the loaded 16-bit value had its top bit set",
            "min": "f32.min or f64.min was given zeros of opposite sign",
            "br_table": "the index was out of range (and the table had a label besides the default)",
            "catch_all": "an exception landed in a catch_all clause and its tag carries values (times_executed: "
                         "exceptions caught by any clause)",
            "catch_all_ref": "the same for a catch_all_ref clause, the case the fast engine reads back",
        },
        "per_instruction": {
            name: {"times_executed": executed[name], "times_observable": observable[name],
                   "modules_executing_it": modules_executing[name],
                   "modules_where_observable": modules_observing[name]}
            for name in names
        },
    }
    path = pathlib.Path(args.report)
    path.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8", newline="\n")
    for name in names:
        p = report["per_instruction"][name]
        print(f"{name:13} executed {p['times_executed']:>9,} times in {p['modules_executing_it']:>4} modules; "
              f"observable {p['times_observable']:>7,} times in {p['modules_where_observable']:>4} modules")
    print(f"wrote {path}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
