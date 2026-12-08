#!/usr/bin/env python3
"""Differential fuzzing of Pendulum against wasmtime.

For each seed: derive random bytes from the seed, turn them into a valid
module with `wasm-tools smith`, run the module on both engines through the two
transcript programs (tools/fuzz), and compare the transcripts line by line:
load and instantiation outcome, the result or trap class of every call, and a
hash of all exported memories, globals and tables after every call.

Outcomes per module:
  agree         identical transcripts
  DIVERGENCE    the engines disagree on something comparable; the module and
                both transcripts are saved for investigation
  incomparable  the first difference is an implementation-defined limit
                (stack depth, a step or resource limit); counted, not a bug
  unsupported   Pendulum refuses the module as using an unimplemented proposal
  crash/timeout either program died or hung; a Pendulum crash is a finding

Every seed is reproducible: `--seed-start N --max-modules 1` regenerates
exactly the module of seed N.

Usage:
  python scripts/fuzz.py --pendulum-run build/pendulum-fuzz-run \
      --wasmtime-run build/wasmtime-fuzz-run --label campaign --cpu-hours 2
  python scripts/fuzz.py ... --label planted:br-table-default \
      --plant br-table-default --stop-at-first-divergence --max-modules 5000

"CPU-hours" is the sum of the child processes' run times: each child is
single-threaded and CPU-bound, so that sum approximates CPU time used.
Children run at below-normal priority, at most 4 at a time.
"""
from __future__ import annotations

import argparse
import datetime
import json
import os
import pathlib
import platform
import random
import shutil
import subprocess
import sys
import threading
import time
from collections import Counter
from concurrent.futures import ThreadPoolExecutor

REPO = pathlib.Path(__file__).resolve().parent.parent
sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))  # also under python -I
from public_paths import public_command  # noqa: E402


# Restrict generation to what Pendulum implements, forbid imports (there is
# nothing to link against), bound memory so both engines can always grow, make
# the module canonicalise NaNs itself, and make it terminate by construction.
SMITH_FLAGS = [
    "--ensure-termination",
    "--canonicalize-nans", "true",
    "--max-imports", "0",
    "--export-everything", "true",
    "--min-types", "4",   # without function types the generator emits no functions at all
    "--min-funcs", "5",
    "--min-exports", "1",
    "--min-memories", "1",
    "--min-tables", "1",
    "--min-globals", "2",
    "--max-memories", "2",
    "--max-memory32-bytes", "1048576",
    "--max-memory64-bytes", "1048576",
    "--max-table-elements", "1000",
    "--bulk-memory-enabled", "true",
    "--reference-types-enabled", "true",
    "--simd-enabled", "true",
    "--multi-value-enabled", "true",
    "--saturating-float-to-int-enabled", "true",
    "--sign-extension-ops-enabled", "true",
    "--tail-call-enabled", "true",
    "--extended-const-enabled", "true",
    "--memory64-enabled", "true",
    "--exceptions-enabled", "false",
    "--gc-enabled", "false",
    "--relaxed-simd-enabled", "false",
    "--threads-enabled", "false",
    "--shared-everything-threads-enabled", "false",
    "--custom-page-sizes-enabled", "false",
    "--wide-arithmetic-enabled", "false",
]
CHILD_TIMEOUT_S = 120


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


def low_priority_kwargs() -> dict:
    if os.name == "nt":
        return {"creationflags": subprocess.BELOW_NORMAL_PRIORITY_CLASS}
    return {"preexec_fn": lambda: os.nice(10)}


def yield_to_benchmarks() -> None:
    """Waits while a benchmark holds the machine's lock. This campaign is not
    timed, so it gives way to anything that is. The lock is a directory;
    PENDULUM_BENCH_LOCK_DIR names it (unset: there is no such lock)."""
    lock = os.environ.get("PENDULUM_BENCH_LOCK_DIR")
    waited = False
    while lock and os.path.isdir(lock):
        if not waited:
            print("  a benchmark holds the lock; pausing", flush=True)
            waited = True
        time.sleep(15)


def child(cmd, stdin: bytes | None = None):
    """Run a child at low priority. Returns (returncode or None on timeout, stdout, seconds)."""
    t0 = time.perf_counter()
    try:
        r = subprocess.run(cmd, input=stdin, capture_output=True, timeout=CHILD_TIMEOUT_S, **low_priority_kwargs())
        return r.returncode, r.stdout, time.perf_counter() - t0
    except subprocess.TimeoutExpired as e:
        return None, e.stdout or b"", time.perf_counter() - t0


def module_bytes_for_seed(seed: int) -> bytes:
    rng = random.Random(seed)
    return rng.randbytes(rng.choice([1024, 4096, 16384, 65536]))


# Generator revision 2 adds a declared maximum to every memory and table.
# Revision 1 (the first campaign) lacked it: --max-memory64-bytes bounds only
# what a module declares, so a memory declared without a maximum could grow
# to gigabytes, and hashing it then exceeded the per-module timeout on both
# engines. Revision 1 is kept so that the first campaign's seeds still
# regenerate the same modules.
REVISION_2_FLAGS = ["--memory-max-size-required", "true", "--table-max-size-required", "true"]
# Generator revision 3 raises the termination counter from the generator's
# default of 100 to 10,000. The counter is one global shared by every call
# made on a module, so with 100 the first call or two used it up and every
# later call trapped after a few instructions. This was changed after two of
# the three planted bugs were not found with revision 2; both sets of results
# are kept in the report.
REVISION_3_FLAGS = ["--fuel", "10000"]
# Generator revision 4 makes the generator data-aware: after wasm-tools smith
# has produced a module, fill_memory() appends an active data segment that
# fills the first 64 KiB of memory 0 with pseudo-random bytes. The generator's
# own memories are almost entirely zero, so loads nearly always read zero and
# a bug in how a loaded value is extended (the planted i32.load16_s bug) is
# invisible however many modules run; reports/fuzz_observability.json has the
# measurement for both revisions.
# Generator revision 5 switches on the exception-handling proposal (throw,
# throw_ref, try_table with every kind of catch clause, tags, exnref). Until
# then the generator produced no exception handling at all, which is how a
# real bug in landing at catch_all survived until milestone 4 (docs/BUILD_LOG.md).
# Everything else is revision 4's.
REVISION_5_FLAGS = {"--exceptions-enabled": "true"}
# Generator revision 6 is not smith: scripts/exngen.py writes modules shaped
# around exception handling (nested try_table with every kind of clause,
# tags with values, throws across calls, rethrows), because revision 5's
# modules almost never land an exception with values in a catch_all clause
# (reports/fuzz_observability_rev5.json). Revision 4's memory fill does not
# apply; the modules write their own memory.
GENERATOR_REVISION = 5
FILL_BYTES = 65536


def _uleb(data: bytes, at: int) -> tuple[int, int]:
    value = shift = 0
    while True:
        b = data[at]
        at += 1
        value |= (b & 0x7F) << shift
        shift += 7
        if not b & 0x80:
            return value, at


def _enc(value: int) -> bytes:
    out = bytearray()
    while True:
        b = value & 0x7F
        value >>= 7
        out.append(b | (0x80 if value else 0))
        if not value:
            return bytes(out)


def fill_memory(module: bytes, seed: int) -> bytes:
    """Returns `module` with one more active data segment: FILL_BYTES
    pseudo-random bytes (a function of the seed) at address 0 of memory 0.
    The module is returned unchanged if it has no memory of its own with at
    least one page, or is laid out in a way this function does not expect."""
    try:
        sections = []  # (id, payload)
        at = 8
        while at < len(module):
            sid = module[at]
            size, at = _uleb(module, at + 1)
            sections.append((sid, module[at:at + size]))
            at += size
        if at != len(module) or any(sid == 2 for sid, _ in sections):
            return module  # truncated, or has imports (the generator is told to make none)
        memory = next((p for sid, p in sections if sid == 5), None)
        if memory is None:
            return module
        count, pos = _uleb(memory, 0)
        flags = memory[pos]
        minimum, _ = _uleb(memory, pos + 1)
        if count == 0 or minimum == 0 or flags & ~0x07:
            return module
        fill = random.Random(seed ^ 0x5EED).randbytes(FILL_BYTES)
        # i64.const 0 or i32.const 0, then end; an active segment for memory 0 has flag 0.
        offset = bytes([0x42 if flags & 0x04 else 0x41, 0x00, 0x0B])
        segment = bytes([0x00]) + offset + _enc(len(fill)) + fill
        out = []
        placed = False
        for sid, payload in sections:
            if sid == 12:  # data count
                n, _ = _uleb(payload, 0)
                payload = _enc(n + 1)
            elif sid == 11:  # data
                n, pos = _uleb(payload, 0)
                payload = _enc(n + 1) + payload[pos:] + segment
                placed = True
            out.append((sid, payload))
        if not placed:
            # The data section is the last of the ordered sections: it goes
            # after the last section that is not a custom section.
            last = max((i for i, (sid, _) in enumerate(out) if sid != 0), default=-1)
            out.insert(last + 1, (11, _enc(1) + segment))
        return module[:8] + b"".join(bytes([sid]) + _enc(len(p)) + p for sid, p in out)
    except (IndexError, ValueError):
        return module


def generate(seed: int, revision: int, path: pathlib.Path) -> tuple[int | None, float]:
    """Writes the module of `seed` to `path`. Returns (wasm-tools smith's exit
    code, seconds spent)."""
    if revision == 6:
        sys.path.insert(0, str(pathlib.Path(__file__).resolve().parent))
        import exngen  # scripts/exngen.py
        rc, _, seconds = child(["wasm-tools", "parse", "-", "-o", str(path)],
                               stdin=exngen.module_text(seed).encode("utf-8"))
        return rc, seconds
    rc, _, seconds = child(["wasm-tools", "smith", *smith_flags_for_seed(seed, revision), "-o", str(path)],
                           stdin=module_bytes_for_seed(seed))
    if rc == 0 and path.exists() and revision >= 4:
        path.write_bytes(fill_memory(path.read_bytes(), seed))
    return rc, seconds


def smith_flags_for_seed(seed: int, revision: int | None = None) -> list[str]:
    """Odd seeds ask the generator for code that cannot trap (it masks
    addresses and guards divisions), which runs much deeper before stopping;
    even seeds keep traps, which exercises the trap paths themselves."""
    revision = revision or GENERATOR_REVISION
    flags = SMITH_FLAGS + ["--disallow-traps", "true" if seed % 2 else "false"]
    if revision >= 2:
        flags += REVISION_2_FLAGS
    if revision >= 3:
        flags += REVISION_3_FLAGS
    if revision >= 5:
        for name, value in REVISION_5_FLAGS.items():
            flags[flags.index(name) + 1] = value
    return flags


def lines_of(transcript: bytes) -> list[str]:
    return [l for l in transcript.decode("utf-8", "replace").splitlines() if l and not l.startswith("#")]


def depth_of(p_transcript: bytes) -> tuple[int, Counter]:
    """How much actually ran: the instructions Pendulum executed (from its
    '# N steps' comment lines) and how each call ended. A count of calls alone
    says little when most of them trap after three instructions."""
    steps = 0
    ends = Counter()
    for line in p_transcript.decode("utf-8", "replace").splitlines():
        if line.startswith("# ") and " steps" in line:
            try:
                steps += int(line.split()[1])
            except ValueError:
                pass
        elif line.startswith("call "):
            parts = line.split()
            ends["returned" if parts[3] == "ok" else "trap " + parts[4]] += 1
    return steps, ends


def engine_view(transcript: bytes) -> list[str]:
    """A Pendulum transcript as two Pendulum engines must agree on it: every
    line, including the step count of every call, without the wall-clock time
    and without the planted-bug counters (which only the reference engine's
    handlers keep)."""
    out = []
    for line in transcript.decode("utf-8", "replace").splitlines():
        if line.startswith("# observable"):
            continue
        if line.startswith("# ") and " steps," in line:
            line = line.split(",", 1)[0]
        out.append(line)
    return out


def compare_engines(a: list[str], b: list[str], name: str) -> str:
    """Returns '' if the two views are identical, else the first difference."""
    for i in range(max(len(a), len(b))):
        x = a[i] if i < len(a) else "<end of transcript>"
        y = b[i] if i < len(b) else "<end of transcript>"
        if x != y:
            return f"line {i + 1}: {name} `{x}` vs reference `{y}`"
    return ""


def compare(p_lines: list[str], w_lines: list[str]) -> tuple[str, str]:
    """Returns (outcome, detail)."""
    if p_lines and p_lines[0] == "load unsupported":
        return "unsupported", ""
    for i in range(max(len(p_lines), len(w_lines))):
        a = p_lines[i] if i < len(p_lines) else "<end of transcript>"
        b = w_lines[i] if i < len(w_lines) else "<end of transcript>"
        if a == b:
            continue
        for line in (a, b):
            if " trap !" in line:
                return "incomparable", line.split(" trap !", 1)[1]
        return "DIVERGENCE", f"line {i + 1}: pendulum `{a}` vs wasmtime `{b}`"
    return "agree", ""


class Campaign:
    def __init__(self, args):
        self.args = args
        self.pendulum = resolve_exe(args.pendulum_run)
        self.wasmtime = resolve_exe(args.wasmtime_run)
        self.work = data_dir() / "fuzz" / args.label.replace(":", "-")
        self.work.mkdir(parents=True, exist_ok=True)
        self.lock = threading.Lock()
        self.counts = Counter()
        self.incomparable = Counter()
        self.divergences = []
        self.findings = []
        self.cpu_seconds = 0.0
        self.calls_compared = 0
        self.steps_executed = 0
        self.call_endings = Counter()
        self.modules_done = 0
        self.stop = False
        self.first_divergence_at = None
        self.engine = args.engine
        self.engine_identical = 0
        self.engine_differences = []
        self.first_engine_difference_at = None
        self.budget = args.cpu_hours * 3600 if args.cpu_hours else None

    def one(self, seed: int) -> None:
        # No early exit when `stop` is set: a batch always runs to the end, so
        # that "the first diverging seed" is exact even with parallel jobs
        # (every lower seed has been tried).
        tmp = self.work / f"seed-{seed}.wasm"
        spent = 0.0
        rc, s = generate(seed, self.args.generator_revision, tmp)
        spent += s
        outcome, detail = "smith-failed", ""
        calls = 0
        steps, ends = 0, Counter()
        if rc == 0 and tmp.exists():
            plant = ["--plant", self.args.plant] if self.args.plant else []
            p_cmd = [self.pendulum] + (["--engine", self.engine] if self.engine != "reference" else []) + plant + [str(tmp)]
            p_rc, p_out, s = child(p_cmd)
            spent += s
            engine_diff = None
            if self.engine != "reference":
                # The same module on the reference engine: the two Pendulum
                # engines must agree on everything, step counts included.
                r_rc, r_out, s = child([self.pendulum] + plant + [str(tmp)])
                spent += s
                if p_rc == 0 and r_rc == 0:
                    engine_diff = compare_engines(engine_view(p_out), engine_view(r_out), self.engine)
                elif p_rc != r_rc:
                    engine_diff = f"exit codes differ: {self.engine} {p_rc}, reference {r_rc}"
                if engine_diff:
                    keep = self.work / f"engines-{seed}"
                    keep.mkdir(exist_ok=True)
                    shutil.copyfile(tmp, keep / "module.wasm")
                    (keep / f"{self.engine}.txt").write_bytes(p_out)
                    (keep / "reference.txt").write_bytes(r_out)
            w_rc, w_out, s = child([self.wasmtime, str(tmp)])
            spent += s
            if p_rc is None:
                outcome, detail = "pendulum-timeout", ""
            elif p_rc != 0:
                outcome, detail = "pendulum-crash", f"exit code {p_rc}"
            elif w_rc is None:
                outcome, detail = "wasmtime-timeout", ""
            elif w_rc != 0:
                outcome, detail = "wasmtime-crash", f"exit code {w_rc}"
            else:
                p_lines, w_lines = lines_of(p_out), lines_of(w_out)
                outcome, detail = compare(p_lines, w_lines)
                calls = sum(1 for a, b in zip(p_lines, w_lines) if a == b and a.startswith("call "))
                steps, ends = depth_of(p_out)
            if outcome in ("DIVERGENCE", "pendulum-crash", "pendulum-timeout"):
                keep = self.work / f"finding-{seed}"
                keep.mkdir(exist_ok=True)
                shutil.copyfile(tmp, keep / "module.wasm")
                (keep / "pendulum.txt").write_bytes(p_out)
                (keep / "wasmtime.txt").write_bytes(w_out)
        tmp.unlink(missing_ok=True)
        with self.lock:
            self.modules_done += 1
            self.counts[outcome] += 1
            self.cpu_seconds += spent
            self.calls_compared += calls
            self.steps_executed += steps
            self.call_endings.update(ends)
            if rc == 0 and self.engine != "reference":
                if engine_diff:
                    self.engine_differences.append({"seed": seed, "detail": engine_diff})
                    if self.first_engine_difference_at is None or seed < self.first_engine_difference_at:
                        self.first_engine_difference_at = seed
                    print(f"ENGINES DIFFER seed {seed}: {engine_diff}", flush=True)
                    if self.args.stop_at_first_divergence:
                        self.stop = True
                elif engine_diff is not None:
                    self.engine_identical += 1
            if outcome == "incomparable":
                self.incomparable[detail] += 1
            if outcome == "DIVERGENCE":
                self.divergences.append({"seed": seed, "detail": detail})
                if self.first_divergence_at is None or seed < self.first_divergence_at:
                    self.first_divergence_at = seed
                print(f"DIVERGENCE seed {seed}: {detail}", flush=True)
                if self.args.stop_at_first_divergence:
                    self.stop = True
            elif outcome in ("pendulum-crash", "pendulum-timeout", "wasmtime-crash", "wasmtime-timeout"):
                self.findings.append({"seed": seed, "kind": outcome, "detail": detail})
                print(f"{outcome.upper()} seed {seed} {detail}", flush=True)
            if self.budget is not None and self.cpu_seconds >= self.budget:
                self.stop = True
            if self.modules_done % 500 == 0:
                print(f"  {self.modules_done} modules, {self.cpu_seconds / 3600:.2f} CPU-hours, "
                      f"{dict(self.counts)}", flush=True)

    def run(self) -> dict:
        t0 = time.time()
        seed = self.args.seed_start
        limit = self.args.max_modules
        batch = self.args.jobs * 8
        with ThreadPoolExecutor(self.args.jobs) as ex:
            while not self.stop and (limit is None or seed - self.args.seed_start < limit):
                yield_to_benchmarks()
                n = batch if limit is None else min(batch, limit - (seed - self.args.seed_start))
                list(ex.map(self.one, range(seed, seed + n)))
                seed += n
        result = {
            "seed_start": self.args.seed_start,
            "seeds_tried": self.modules_done,
            "outcomes": dict(sorted(self.counts.items())),
            "modules_executed_on_both_engines": self.counts["agree"] + self.counts["DIVERGENCE"] + self.counts["incomparable"],
            "calls_compared": self.calls_compared,
            "pendulum_instructions_executed": self.steps_executed,
            "how_calls_ended_on_pendulum": dict(sorted(self.call_endings.items())),
            "incomparable_by_reason": dict(sorted(self.incomparable.items())),
            "divergences": sorted(self.divergences, key=lambda d: d["seed"]),
            "crashes_and_timeouts": self.findings,
            "cpu_seconds": round(self.cpu_seconds, 1),
            "cpu_hours": round(self.cpu_seconds / 3600, 3),
            "wall_seconds": round(time.time() - t0, 1),
            "jobs": self.args.jobs,
            "planted_bug": self.args.plant,
            "pendulum_engine": self.engine,
        }
        if self.engine != "reference":
            result["against_the_reference_engine"] = {
                "what": "the whole transcript, including the step count of every call",
                "modules_identical": self.engine_identical,
                "modules_different": len(self.engine_differences),
                "differences": sorted(self.engine_differences, key=lambda d: d["seed"]),
            }
        if self.args.plant:
            # Seeds are consumed in order from seed_start, so the number of
            # modules it took is the position of the first diverging seed.
            def position(seed):
                return seed - self.args.seed_start + 1 if seed is not None else None
            result["detected_by_the_wasmtime_comparison"] = self.first_divergence_at is not None
            result["detected_by_the_engine_comparison"] = self.first_engine_difference_at is not None
            firsts = [s for s in (self.first_divergence_at, self.first_engine_difference_at) if s is not None]
            result["detected"] = bool(firsts)
            result["modules_until_detected"] = position(min(firsts)) if firsts else None
        return result


def version_line(cmd) -> str:
    try:
        r = subprocess.run(cmd, capture_output=True, text=True)
        return (r.stdout or r.stderr).strip().splitlines()[0]
    except (OSError, IndexError):
        return "unavailable"


def main() -> int:
    ap = argparse.ArgumentParser(description=__doc__.split("\n\n")[0])
    ap.add_argument("--pendulum-run", required=True)
    ap.add_argument("--wasmtime-run", required=True)
    ap.add_argument("--label", required=True, help="name of this run in the report, e.g. campaign")
    ap.add_argument("--cpu-hours", type=float, default=None)
    ap.add_argument("--max-modules", type=int, default=None)
    ap.add_argument("--seed-start", type=int, default=0)
    ap.add_argument("--jobs", type=int, default=4)
    ap.add_argument("--plant", default=None, help="switch on a planted bug in Pendulum (negative control)")
    ap.add_argument("--engine", default="reference",
                    help="Pendulum engine under test. For any engine but the reference engine, every "
                         "module is also run on the reference engine and the two transcripts must be "
                         "identical, step counts included.")
    ap.add_argument("--stop-at-first-divergence", action="store_true")
    ap.add_argument("--generator-revision", type=int, default=GENERATOR_REVISION, choices=[1, 2, 3, 4, 5, 6],
                    help="1: the first campaign; 2: memory and table growth bounded; "
                         "3: also a larger termination counter; 4: memory filled with seed-derived bytes; "
                         "5 (default): also exception handling; 6: scripts/exngen.py, modules shaped "
                         "around exception handling")
    ap.add_argument("--report", default=str(REPO / "reports" / "fuzz.json"))
    ap.add_argument("--no-report", action="store_true")
    args = ap.parse_args()
    args.jobs = max(1, min(args.jobs, 4))
    if args.cpu_hours is None and args.max_modules is None:
        ap.error("give --cpu-hours or --max-modules")

    campaign = Campaign(args)
    result = campaign.run()
    print(json.dumps({k: v for k, v in result.items() if k not in ("divergences", "crashes_and_timeouts")}, indent=1))

    if not args.no_report:
        path = pathlib.Path(args.report)
        report = json.loads(path.read_text(encoding="utf-8")) if path.exists() else {}
        commit = subprocess.run(["git", "rev-parse", "HEAD"], cwd=REPO, capture_output=True, text=True).stdout.strip()
        dirty = bool(subprocess.run(["git", "status", "--porcelain", "--", ".", ":(exclude)reports"], cwd=REPO, capture_output=True,
                                    text=True).stdout.strip())
        result["meta"] = {
            "date": datetime.datetime.now(datetime.timezone.utc).isoformat(timespec="seconds"),
            "machine": platform.machine(),
            "processor": platform.processor(),
            "os": platform.platform(),
            "python": platform.python_version(),
            "wasm_tools": version_line(["wasm-tools", "--version"]),
            "oracle": "wasmtime C API 51.0.0, Cranelift, NaN canonicalisation on",
            "engine_under_test": "Pendulum, engine " + args.engine,
            "git_commit": commit,
            "git_dirty": dirty,
            "command": public_command(sys.argv),
            "generator_revision": args.generator_revision,
            "generator": "scripts/exngen.py" if args.generator_revision == 6 else "wasm-tools smith",
            "smith_flags": None if args.generator_revision == 6 else [f if not (args.generator_revision >= 5 and i > 0 and SMITH_FLAGS[i - 1] in REVISION_5_FLAGS)
                            else REVISION_5_FLAGS[SMITH_FLAGS[i - 1]] for i, f in enumerate(SMITH_FLAGS)]
                           + ["--disallow-traps", "<true for odd seeds, false for even>"]
                           + (REVISION_2_FLAGS if args.generator_revision >= 2 else [])
                           + (REVISION_3_FLAGS if args.generator_revision >= 3 else []),
            "memory_fill": (f"{FILL_BYTES} pseudo-random bytes at address 0 of memory 0, as an appended active "
                            "data segment" if 4 <= args.generator_revision <= 5 else None),
            "smith_input_bytes": (None if args.generator_revision == 6
                                  else "1024, 4096, 16384 or 65536 pseudo-random bytes derived from the seed"),
        }
        report.setdefault("runs", {})[args.label] = result
        path.parent.mkdir(parents=True, exist_ok=True)
        path.write_text(json.dumps(report, indent=1) + "\n", encoding="utf-8", newline="\n")
        print(f"wrote {path}")
    # A planted-bug run succeeds when the bug is found; a campaign always
    # reports, and its divergences are for a human to resolve.
    if args.plant:
        return 0 if result["detected"] else 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
