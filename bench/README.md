# Benchmarks (gate G3)

This file and `benchmarks.json` were committed before the fast engine was
written or tuned. They fix what is measured and how.

## The set

| Workload | Program | What it stresses |
|---|---|---|
| `coremark` | CoreMark 1.0 (the binary in the wasm3 repository) | integer code, calls, small loops |
| `sqlite` | SQLite 3.54.1, `workloads/workload.sql` | a large C program: B-trees, a bytecode VM, memory traffic |
| `cpython` | CPython 3.15.2, `workloads/workload.py` | an interpreter in the guest: indirect calls, reference counting |
| `quickjs` | QuickJS-ng 0.18.0, `workloads/workload.js` | another guest interpreter with a different shape |
| `brotli` | Brotli 1.2.0, quality 11, `alice29.txt` | compression: table lookups, bit manipulation |
| `c-ray` | c-ray ray tracer, 640x480 | double-precision floating point |

The workloads read no clock and print checksums; the harness checks that every
engine prints the same output as wasmtime before it accepts a timing.

## Engines

Pendulum's fast engine and reference engine; the interpreters wasm3, WAMR
(classic and fast), wasmi and wasmtime's Pulley; and wasmtime's Cranelift JIT,
which is shown **for context only** and is not a peer.

Every baseline is a release build at the version in `conformance/PINS.md`,
run with its default settings, with two documented exceptions that are needed
for the programs to run at all: WAMR is given a larger operand stack
(`--stack-size`), since its 64 KiB default overflows on CPython, and Brotli
reads its input from a file because WAMR on Windows cannot read a piped
standard input. If an engine cannot run a workload, the cell says so and why;
it is not replaced by an estimate.

## Procedure

- Five runs of every (engine, workload) pair, none dropped. Report the median,
  the minimum and the maximum.
- Runs are interleaved: for each workload, one run of every engine in turn,
  five times over. The machine is a shared laptop, and other people's work
  on it comes and goes during the hour a measurement takes; interleaving
  makes a slow spell fall on every engine alike. The report records the
  machine's CPU load between rounds so a reader can see how busy it was.
- The whole harness runs under `with-bench-lock.sh`, which serialises
  benchmarks across everything else on the machine.
- Timings are the wall-clock time of the whole process (so they include
  loading, validation and, for the JIT, compilation). CoreMark reports its own
  score, which is used as is.
- Geometric means are over the workloads that both engines being compared
  could run, as ratios of medians.
- A run still going after 600 seconds is stopped. The pair is recorded as a
  timeout and its remaining runs are not attempted. A ratio against a timed-out
  engine uses 600 seconds as that engine's time, so it is a lower bound, and
  every mean that contains one is reported both with and without those
  workloads. (This rule was added when the first trial of the baselines, made
  before the fast engine existed, found WAMR's classic interpreter needing 882
  seconds for one run of the SQLite workload and more than 17 minutes for
  QuickJS; see docs/BUILD_LOG.md.)
- These are relative comparisons on one shared laptop, not capacity claims.

## Changes made to this file's contents after it was first committed

All four were made after the fast engine existed and before any number was
measured for a report; none was made to move a result.

1. **The timeout rule** above (see docs/BUILD_LOG.md).
2. **The SQLite workload gained one line, `pragma temp_store=memory;`.** As
   first committed it failed part-way with "disk I/O error" on every engine
   that implements WASI as specified: no directory is mounted for it, and
   SQLite wanted a temporary file to build the index. wasm3 alone ran it to
   the end, because it mounts the working directory unasked. The harness did
   not notice, because it compared each engine's output with wasmtime's, and
   wasmtime had failed in the same way. So every workload now also carries
   an `expect` entry describing its known output (`benchmarks.json`), and the
   harness stops if wasmtime's own output does not satisfy it.
3. **Interleaved runs**, above. The first full measurement ran each engine's
   25 runs in a block and was stopped part-way when it became clear that
   another program on the laptop was using a whole core throughout.
   The harness also now waits for the machine to be quiet (CPU load under
   15% over 30 seconds) before it starts, checks again once it holds the
   lock, and if it gives up waiting either marks the report as taken under
   load or, when asked to, measures nothing. `scripts/bench_when_quiet.sh`
   runs the set and the ablation that way, unattended, with a status file.
4. **The lock.** The harness always meant to hold `with-bench-lock.sh`, but
   on Windows it could not find it and ran without (docs/BUILD_LOG.md). It
   now refuses to run unlocked. Every number in a report was measured with
   the lock held; `meta.ran_under_bench_lock` says so.

## Targets, fixed in the project brief before any of this was measured

1. Beat WAMR's classic interpreter on CoreMark.
2. Beat WAMR's classic interpreter on the geometric mean of the set.
3. Reach at least 70% of wasm3's CoreMark score.

They are reported as met or missed with the numbers, whichever way they land.

## Tuning disclosure

CoreMark and the workloads above are the only programs the fast engine's
performance has been looked at on. Any optimisation that was chosen because
of what one of these benchmarks showed is listed in the README's results
section. There is no held-out benchmark set; that is a limitation.

## Ablation

Each step of the fast engine's design is a configuration that can be selected
at run time, and each configuration must pass the whole conformance suite
before its numbers count. Every configuration is measured on CoreMark and on
the SQLite workload.
