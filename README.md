# Pendulum

A WebAssembly runtime written from scratch in C++20, designed so that a
running program can be stopped at any instruction, checkpointed, and stepped
**backwards**. Named for what it does with time.

> **How this was built.** This project was built by its owner directing AI
> coding agents; the code was not typed by hand. What stands behind it is
> outside verification: the official WebAssembly spec test suites and the
> WASI test suite at pinned commits, real unmodified programs compared byte
> for byte with wasmtime, and differential fuzzing against wasmtime. A
> measured figure that carries a bracketed footnote was written into a file
> in `reports/` by a script in this repository, and the footnote names the
> file and key (a figure added up from several keys, such as 3,972 skipped
> commands, says what it sums). Figures that no report holds say where they
> come from instead: the build log (`docs/BUILD_LOG.md`) for the browser
> benchmark's wait, the first run's planted-bug counts, the browser check
> before deterministic mode was fixed and the unit tests compiled to
> WebAssembly on Windows, and a CI run's log, named by its id, for what CI
> checked on Linux.
> `scripts/check_bullets.py` (part of `ctest`) holds `RESUME_BULLETS.md` to
> the reports, and `scripts/site_facts.py --check` does the same for the page.

> **Status: complete (milestone 5 of 5).** The decoder, validator, linker, two
> engines (a reference interpreter and a fast interpreter that is checked
> against it step for step), WASI preview 1, record and replay, checkpoints
> with a memory bound, reverse execution, a command-line debugger, a browser
> build with a JavaScript API in a Web Worker, and the conformance,
> comparison, benchmark, time-travel and fuzzing harnesses. Natively it runs
> real programs (CPython, SQLite, QuickJS, Lua, wabt) with output identical
> to wasmtime's, and records, replays and steps them backwards. The browser
> build has been checked against the native tool on SQLite, a probe of the
> WASI host and the page's own two programs; CPython, QuickJS and Lua have
> not been run in a browser. What it does not do is under Limitations.

## Live demo

**[fahranalam04-cmd.github.io/pendulum](https://fahranalam04-cmd.github.io/pendulum/)**
(published by `.github/workflows/pages.yml` once the repository is public;
until then, build it locally as under Quickstart). The engine, compiled to
WebAssembly, runs in your browser with three programs: **Clapper**, a small
game written for the page, which plays itself until you take the controls;
a **quicksort** to watch; and the real **SQLite** shell. Drag the timeline
backwards and the screen, memory, call stack and output un-run. Ask who
wrote any pixel, bar, byte or variable, and the page goes to the
instruction that did it. From any past step, take a different path. Share
a link to a moment, or download the recording and replay it with the
native tool. It is checked end to end in a browser against the native tool
(see [In a browser](#in-a-browser)); how fast it runs in a browser is not
measured.

![The page with Clapper playing: the regulator, the game, the call stack and the timeline](docs/img/page-desktop-dark.jpg)

| Mid-rewind | Who wrote this? |
|---|---|
| ![Dragging the timeline back: the game un-runs](docs/img/page-rewind.jpg) | ![The memory heat map, a page of bytes and the answer to who wrote the clapper's position](docs/img/page-memory.jpg) |
| **Quicksort, light theme** | **Phone** |
| ![Quicksort paused mid-run: the bars, the printed partitions, the recursion on the call stack](docs/img/page-desktop-light.jpg) | ![The page on a phone](docs/img/page-phone.jpg) |

The pictures are taken by `web/test/screenshots.mjs`; `docs/img/page-tablet.jpg` shows SQLite at tablet width.

## Quickstart

Requirements: a C++20 compiler (GCC 13+ or Clang 16+), CMake 3.20+, Ninja,
Python 3.9+, git, and [`wasm-tools`](https://github.com/bytecodealliance/wasm-tools)
1.263.0 on `PATH` for the conformance run.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build                      # unit tests (and, with -DPENDULUM_WASI_SDK=<dir>, the
                                            # portability check: a second compiler, Linux's integer types)

python scripts/fetch_spec.py                # clone the two pinned spec suites
python scripts/conformance.py --runner build/pendulum-spectest
                                            # run all 119,205 commands, write reports/conformance.json

build/pendulum run --engine fast --dir .::/ python.wasm -c "print(6 * 7)"   # a WASI program; --dir HOST::GUEST
build/pendulum run --invoke fib module.wasm 20                # or call one export with numbers
build/pendulum run --engine fast --stats s.json prog.wasm     # s.json: exact step count, state hash
build/pendulum run --engine fast --record run.plog prog.wasm  # record every answer the host gives
build/pendulum run --replay run.plog prog.wasm                # replay it: no files, no clock, same steps
build/pendulum debug --engine fast prog.wasm                  # break, step, reverse-step, last-write, ...
build/pendulum run --fuel 1000000 --max-memory-pages 256 untrusted.wasm
build/pendulum validate module.wasm
build/pendulum inspect --code module.wasm   # the pre-decoded code with resolved branches
```

`--engine` takes `reference` (the default: the engine that defines behaviour),
`fast`, or one variant of the fast engine by name: `fast-switch`, `fast-goto`,
`fast-tail`, each also with `-plain` for the form without fused instructions.
The spec runner, the fuzz runner and every harness take the same names.

The `state_hash` in `--stats` covers every memory, global and table; it
also covers the thread (the call stack and operand values) when the run is
a session (`--record`, `--replay`, `--hash-every`, `--session`, the
debugger, the browser build) or was stopped by `--fuel`, and not when a plain run ends. So a
plain run and a recorded run of the same program that ends normally can
print different hashes (they do for `tests/debugger/demo.wasm`) while their
steps and output agree (a session that ends in a trap leaves the thread
out as well); compare hashes between runs of the same kind.

Set `PENDULUM_DATA` to choose where suites and programs are kept (default
`./.data`). The other harnesses:

```sh
python scripts/fetch_wasi_testsuite.py && python scripts/wasi_testsuite.py --pendulum build/pendulum
python scripts/fetch_real_programs.py  && python scripts/real_programs.py  --pendulum build/pendulum
python scripts/fuzz.py --pendulum-run build/pendulum-fuzz-run --wasmtime-run build/wasmtime-fuzz-run \
       --engine fast --label campaign --cpu-hours 2      # needs -DPENDULUM_WASMTIME_C_API=<wasmtime C API dir>
python scripts/conformance.py --runner build/pendulum-spectest --engine fast   # also compares step counts
python scripts/bench.py --pendulum build/pendulum                 # the benchmark set; see bench/README.md
python scripts/bench.py --pendulum build/pendulum --ablation
python scripts/timetravel.py determinism --pendulum build/pendulum      # record, replay, compare states
python scripts/timetravel.py property --ttcheck build/pendulum-ttcheck  # going back equals going forward
```

The browser build needs the [Emscripten SDK](https://emscripten.org) 7.0.1,
activated (`source emsdk_env.sh`), and Node. The browser reports in
`reports/` were made with the system's Node v24.12.0 (their `meta.node`);
the Node check was also run ten times with the SDK's own v24.19.0 (build
log, milestone 5), and CI uses Node 22. The pages need a static server that sends `.mjs`
files as JavaScript; Python 3.14's `http.server`, used here, does.

```sh
bash scripts/build_web.sh              # web/dist/pendulum-web.mjs and .wasm (the API is in web/API.md)
node web/test/node_check.mjs           # check it under Node against web/test/expected.json
WASI_SDK_PATH=<wasi-sdk 34> python web/guests/build.py --sqlite-only   # SQLite for the page (the other guests are committed)
bash scripts/build_site.sh             # assemble the page into _site/, as GitHub Pages serves it
python -m http.server -d _site 8000    # then open http://localhost:8000/ (the page) or /lab/ (load any WASI program)
bash scripts/web-e2e.sh                # the page end to end in headless Chromium against build/pendulum
                                       # (Playwright from $PLAYWRIGHT_DIR, default $PENDULUM_DATA/playwright; see web/test/pw.mjs)
bash scripts/build_web.sh --tools      # also the command-line tools as WebAssembly, for node:
python scripts/conformance.py --runner build-web/pendulum-spectest.js --engine fast --label wasm-node:fast
```

## Results

There are two engines. The **reference engine** is a plain interpreter built
for clarity; it defines what Pendulum does. The **fast engine** is what
programs are meant to run on, and every correctness result below is given for
it as well, together with a comparison of the two engines against each other.
Speed has its own section and its own rules.

### Summary

Every figure is explained, with its caveats, in the sections that follow;
the bracketed numbers are footnotes naming the report and key it comes from.

| What | Result | Measured at; engine changes since |
|---|---|---|
| Official spec suites, both tiers (WebAssembly 2.0 and 3.0 rules) | 115,233 of 119,205 commands pass, **0 fail**, 3,972 skipped by a committed list: three whole WebAssembly 3.0 proposals are not implemented (garbage collection, 841 commands; typed function references, 734; relaxed SIMD, 77), whole core 3.0 files that use them are skipped, 325 of the skipped commands would pass (321 + 4), and 2,320 are text-format modules Pendulum cannot parse (1,091 + 1,229) [3][4]; the same on the reference engine, all seven fast configurations [1][2][16] and the WebAssembly build under Node in every dispatch form [30] | native `b65d244`, WebAssembly build `a062f4b`; later: P, C (native reference and `fast` re-run at `63d459d`: identical) |
| Fast engine against the reference engine, step counts on the spec suites | 406 of 406 files equal, 93,083,205 steps, on every configuration [16]; the WebAssembly build's configurations against the native reference engine, 406 of 406 each [30] | native `b65d244`, WebAssembly build `a062f4b`; later: P, C (native reference and `fast` re-run at `63d459d`: identical) |
| Real programs (CPython, SQLite, QuickJS, Lua, wabt), byte for byte against wasmtime 51.0.0 | **43 of 44** on the fast engine, 44 of 44 on the reference engine [7] | fast `7b09187`, later: C; reference `63d459d`, none later |
| The two engines on the same real programs | 44 of 44 with the same output, files, step count and state hash; 323 billion steps [14] | `7b09187`; later: C |
| WASI test suite, preview 1 | 67 of 72 on both engines, the same as wasmtime on this machine [9] | `bde85b7`; none later |
| Differential fuzzing against wasmtime, seven campaigns | 131,261 modules, 1,927,678 calls, 5.99 CPU-hours, 0 divergences [10][11][15][27] | `374b478` to `48c7a63`; later: P, C after campaigns 6 and 7; X and B after campaign 5; for campaigns 1 to 4 also the fast engine's and milestone 4's changes |
| Fast engine against reference engine in fuzzing (campaigns 4 to 7) | 84,328 of 84,328 modules with identical transcripts and step counts [15][27] | `5683c26` to `48c7a63`; later: P, C; X and B after campaign 5; milestone 4's changes after campaign 4 |
| Planted engine bugs found by the fuzzer (negative controls) | 5 of 6 with the latest generator revision tried on each; the planted `f32.min` bug was not found in 20,000 modules [12][28] | `f327459` and `48c7a63`; later: P, C (and X, B and milestone 4's changes after `f327459`) |
| Speed of the fast engine, geometric means | **0.87 of wasm3**, **0.73 of wasmi**, 1.12 times WAMR's fast interpreter, 2.82 times WAMR's classic interpreter on the three workloads it completed [17] | `9bde5f3`; later: milestones 4 and 5 (see Performance) |
| Record and replay of real programs | 31 of 31 recordings replay to identical states [21] | `bde85b7`; none later |
| Going backwards equals running forward | 10,146 trials, 0 mismatches [22] | `bde85b7`; none later |
| Cost of recording, without a memory bound | 10.5% slower, geometric mean of six workloads; a step back about 1 ms [25] | `b487fe0`; later: B, X, P, C and two exception fixes |
| Cost of recording with the default 256 MiB bound | SQLite 1.3245 times (1.1481 unbounded), Brotli 1.2313 (1.23); SQLite's 8.1 billion steps held in 237,021,171 bytes of checkpoints instead of 1,192,200,844 [26] | `e906147`; later: X, P, C |
| Browser build under Node, against the native tool | debugger checks 54 of 54; SQLite 2,230,661,879 steps with 224 state hashes, reached backwards, equal; SQLite with a directory and standard input: steps, output, exit code, files and 40 state hashes equal, and recordings replay across hosts both ways, **11 of 11** checks (5 of 7 before deterministic mode stopped passing directory metadata through, per the build log); the same for a probe of every host-dependent field, whose planted control fails [31] | `bde85b7`; none later |
| The page in headless Chromium, against the native tool | 53 of 53 checks over 3 programs: hashes forward, after shuffled moves and natively agree; exported recordings replay natively; who-wrote-this confirmed by a watchpoint; share links reopen [32] | `4c291f2`; none later |
| Browser build's speed | **not measured**: the machine was never quiet enough in a 2-hour wait (In a browser) |  |

Later engine changes, by commit (the reports are not re-run after every
commit; a row says which came after its measurement): **C** `bde85b7`,
casts to `std::size_t` in `interp.cpp` and `fast_run.cpp`, no change in
behaviour; **P** `7b09187`, a planted-bug switch that is off unless a test
turns it on, and deterministic mode's directory metadata in the WASI host;
**X** `0e1914e`, a bounds check on `throw_ref`'s exception reference that
only a planted bug can reach, and that bug's switch; **B** `2d696d2`, the
checkpoint memory bound. `a21bacd` changed only the WASI host's file-system
layer (pre-opens under Node on Windows, and the path rules it shares with
the native backends). Nothing under `src/` changed after `bde85b7`.

### Real programs, byte for byte against wasmtime

Unmodified WASI binaries, each run under wasmtime 51.0.0 and under Pendulum with a
private copy of the fixtures. A run matches only if stdout, stderr, the exit
code and every file it left behind are byte-identical. The list of invocations
was committed before Pendulum was first run against it.

**43 of 44 invocations identical to wasmtime on the fast engine, 44 of 44 on
the reference engine** [7]. The one that separates them is not a difference
between the engines. `lua-program` prints the address of a Lua table, and Lua
seeds its hashing from the clock, so the address changes from one second to
the next. On the fast engine's run wasmtime's own two runs printed different
addresses, and the harness, which runs the oracle twice for exactly this
reason, refused to judge it (1 unusable, counted as not identical). On the
reference engine's run (at `63d459d`) all three runs printed the same address. The same two
lists run earlier, before the correction to exception handling
described under Limitations, gave unusable on the reference engine and a
mismatch on the fast one (wasmtime agreed with itself and Pendulum's run fell
in a different second), and four more tries of that invocation alone gave
unusable, match, mismatch, match. It stays in the list and in the
denominator, and the figure to quote is 43 of 44.

**The two engines against each other: 44 of 44** [14]. Each invocation was
also run on both engines with a fixed clock, fixed entropy and fixed file
metadata (`--deterministic`), so that nothing but the engine differs. On all
44 the fast engine produced the same output and files, took exactly the same
number of steps (323 billion in total; the longest single run is 86 billion)
and ended with the same hash of every memory, global and table. In those
runs the fast engine translated 78,632 functions; none had to be left to the
reference engine whole, and of 21.7 million translated source instructions
11,234 were instructions it hands to the reference engine one at a time.

| Program | Identical | Invocations |
|---|---:|---:|
| CPython 3.15.2, scripts and one-liners | 12 | 12 |
| CPython 3.15.2, its own test modules | 13 | 13 |
| SQLite 3.54.1 | 5 | 5 |
| QuickJS-ng 0.18.0 | 5 | 5 |
| Lua 5.5.1 (needs exception handling) | 3 | 4 |
| wabt `wat2wasm` | 3 | 3 |
| wabt `wasm-objdump` | 1 | 1 |
| wabt `wasm2wat` | 1 | 1 |

The thirteen CPython test modules are `test_int`, `test_float`, `test_bool`,
`test_list`, `test_tuple`, `test_dict`, `test_set`, `test_bisect`,
`test_heapq`, `test_textwrap`, `test_struct`, `test_operator` and `test_long`,
from the CPython 3.15.2 source tag. "Identical" there means the same tests
pass, fail and are skipped as under wasmtime; it does not mean every test
passes on WASI. Several invocations exist to compare failure paths: uncaught
exceptions, non-zero exit codes, a type error from `wat2wasm`. Three others
end in an error without having been written to (`py-bigint` hits CPython's
integer-to-string digit limit, `lua-coroutines` resumes a finished coroutine,
and `test_float` has two errors on WASI); they fail identically under both
runtimes and were left in, since the list is never edited after the fact.

This is correctness, not speed; the seconds in these reports are incidental
and were not measured under benchmark conditions [8].

The programs that are built rather than downloaded are built by
`scripts/fetch_real_programs.py` from pinned sources with wasi-sdk. SQLite
is compiled there from absolute source paths, which its `assert` messages
keep through `__FILE__`, so its binary, and the SHA-256 the reports record
for it, depend on the directory it was built in; another machine gets a
different file (Lua is built the same way and was not checked for this).
The page's copy of SQLite is built with bare file names for that reason
(`web/guests/build.py`); this build was not changed, because the reports
above were measured on its binary.

### WASI test suite

`WebAssembly/wasi-testsuite` at commit `de056c6`. The denominator is the 72
preview-1 tests; the 55 preview-3 tests need the component model and are out
of scope. All runtimes were run in one session on this machine [9].

| Runtime | AssemblyScript | C | Rust | Total |
|---|---:|---:|---:|---:|
| Pendulum, reference engine | 12/12 | 14/14 | 41/46 | **67/72** |
| Pendulum, fast engine | 12/12 | 14/14 | 41/46 | **67/72** |
| wasmtime 51.0.0 | 12/12 | 14/14 | 41/46 | **67/72** |
| WAMR 2.4.3 (fast interpreter) | 10/12 | 13/14 | 36/46 | **59/72** |

Pendulum's 5 failures are the same tests wasmtime fails here
(`nofollow_errors`, `path_exists`, `readlink`, `symlink_create`, `symlink_filestat`). Each creates a
symbolic link, which Windows refuses without Developer Mode or administrator
rights. They are reported as failures, not excused: on this machine they
fail. On Linux, where the links can be made, CI runs the same suite on both
engines and requires 72 of 72 from each: the `wasi-linux` job printed
`passed 72  failed 0` for both engines as of CI run 48071635278 (commit
`63d459d`), as it had in runs 48068985707 (`922b0ba`) and 47474774209
(`f73a61a`). Those are CI logs, not files in `reports/`.

### Differential fuzzing against wasmtime, and of one engine against the other

Modules from `wasm-tools smith`, run on Pendulum and on wasmtime (through its C
API), comparing the outcome of loading and instantiation, the result or trap
class of every call, and a hash of all exported memories, globals and tables
after every call. Campaigns 1 to 3 ran the reference engine. Campaigns 4 to 7
ran the fast engine two ways: against wasmtime as before, and against the
reference engine, where the whole transcript must be identical, including
the number of steps every call took. Campaigns 6 and 7 are about exception
handling: revision 5 is `wasm-tools smith` with exceptions switched on, and
revision 6 is a small generator of this project's own
(`scripts/exngen.py`) that writes modules shaped around `try_table`,
`throw`, `throw_ref` and their handlers.

| Run | Engine | Modules compared | Calls compared | Instructions executed | Divergences | Not compared | CPU-hours |
|---|---|---:|---:|---:|---:|---:|---:|
| Campaign 1 (generator revision 1) [10] | reference | 14,981 | 222,267 | not recorded | 0 | 19 | 2.09 |
| Campaign 2 (revision 2) [11] | reference | 20,480 | 302,574 | not recorded | 0 | 0 | 0.50 |
| Campaign 3 (revision 3) [11] | reference | 11,472 | 168,477 | 1,213,254,676 | 0 | 0 | 0.30 |
| Campaign 4 (revision 4) [15] | fast | 55,824 | 815,236 | 5,986,169,171 | 0 | 0 | 2.00 |
| Campaign 5 (revision 4, new seeds, after milestone 4's engine changes) [15] | fast | 21,808 | 318,822 | 2,340,361,119 | 0 | 0 | 0.75 |
| Campaign 6 (revision 6, exception-shaped modules) [27] | fast | 4,968 | 75,126 | 1,719,230 | 0 | 0 | 0.25 |
| Campaign 7 (revision 5, `smith` with exceptions) [27] | fast | 1,728 | 25,176 | 180,642,160 | 0 | 0 | 0.10 |

Campaigns 4 to 7 against the reference engine: **84,328 of 84,328 modules
with identical transcripts and step counts** [15][27]. Against wasmtime, over all
seven campaigns: 131,261 modules, 1,927,678 calls, 5.99 CPU-hours, **no
divergence found**. In campaign 4, 200,907 of 825,195 calls returned normally and the
rest trapped; 744 modules ended in stack exhaustion on one engine, where the
limit is implementation-defined, and are compared up to that point (56 in
campaign 7). In campaign 6, 57,454 calls returned and 17,672 ended in an
uncaught exception; its calls are short (about 23 instructions each), by
design. Zero is a
statement about this generator and this budget, not a proof, and the
generator needed four corrections on the way:

- Campaign 1 left 19 modules uncompared (timeouts). All trace to memories and
  tables without a declared maximum growing without bound; revision 2 requires
  a maximum.
- The generated modules stop themselves with a counter that starts at 100 and
  is shared by every call, so in campaigns 1 and 2 most calls trapped after a
  few instructions. A call count alone hid that. Revision 3 starts the
  counter at 10,000; in campaign 3, 40,510 of 170,436 calls returned normally
  and the rest trapped. 147 of its modules ended in stack exhaustion on one
  engine, where the limit is implementation-defined; they are compared up to
  that point and counted as compared.
- The generator's memories are almost all zero, so loads read zero and a bug
  in how a loaded value is extended cannot show. Revision 4 appends 64 KiB of
  seed-derived bytes to memory 0 of every module (measured effect below).
- Until milestone 5 the generator made no exception-handling code at all,
  which hid a real bug in the reference engine (see Limitations). With
  exceptions switched on in `smith` (revision 5), an exception carrying
  values landed in a `catch_all` handler, the path of that bug, 0 times in
  1,232 modules [29]. Revision 6 writes that shape on purpose: 1,438 times in
  415 of 1,500 modules.

The oracle needed a correction too. The first exception campaigns reported
eight divergences, and all eight were the oracle's: wasmtime reports an
exception thrown out of a start function as an error from instantiation,
not as a trap, and the oracle program printed every instantiation error as a
link error. It now tells the two apart by wasmtime's message, and campaigns
6 and 7 and the exception controls were run again from scratch; the table
has the second runs (the first are in the repository's history, commit
`57ed406`).

Negative controls [12]: can the fuzzer find a bug that is known to be there?
Bugs were planted in the engine and switched on one at a time. Each later
revision of the generator was introduced *after* an earlier one had failed to
find something, so the later columns are not independent results. Revisions 2
and 3 were run on the reference engine, revision 4 on the fast engine with
both comparisons; each column used its own range of seeds.

| Planted bug | Generator revision 2 | Revision 3 | Revision 4 (fast engine) |
|---|---|---|---|
| `br_table` takes the last label instead of the default | found after 111 modules | found after 360 modules | found after 36 modules |
| `i32.load16_s` zero-extends | **not found** in 20,000 modules | **not found** in 20,000 modules | found after 118 modules |
| `f32.min`/`f64.min` ignore the sign of zero | **not found** in 20,000 modules | found after 7,428 modules | **not found** in 20,000 modules |
| fast engine only: a fused `i32.lt_u; br_if` compares as signed | | | found after 12,285 modules, by both comparisons |
| fast engine only: a fused compare-and-branch counts one step instead of two | | | found after 6 modules, by the engine comparison only (the results are right) |

And for exception handling, on the fast engine with both comparisons [28]:

| Planted bug | Revision 5 (`smith` with exceptions) | Revision 6 (exception-shaped) |
|---|---|---|
| landing in `catch_all`/`catch_all_ref`, the handler also receives the exception's values (the real bug of milestone 4, put back) | **not found** in 2,000 modules | found after 21 modules, by both comparisons |

The spec suite catches each of the first three (2, 4 and 61 failing Tier A
commands, on both engines) and the step miscount (35 files differ in step
count while every command passes). Those counts are from CI's negative
controls, as of run 48071635278 (commit `63d459d`), not from a report; the
first run that planted the three, in milestone 1, gave the same 2, 4 and 61
(build log). It does **not** catch the signedness bug: all 115,233
commands pass with it switched on, because the suite tests comparisons by
their value, never by branching on them.

The `min` bug stays a documented miss of the fuzzer, and revision 3's find was
luck [13][29]. The bug changes a result only when `f32.min`/`f64.min` is given
a zero and a zero of the other sign. Of 1,242 modules counted with revision 4,
`min` executes 20 times and never on such a pair. Revision 5 executes it
10,022 times in 1,232 modules, and still never on such a pair. Random modules
almost never make `-0.0` and `+0.0` meet in one instruction. A generator
built around float edge cases would find it, as revision 6 found the
exception bug, but none has been written. The spec suite finds it on every
CI run (the negative-control step of `ci.yml`).

Why `i32.load16_s` was never found before revision 4 was measured rather than
guessed [13]: with revision 3, in 1,242 generated modules that ran to
completion the instruction executed 73,472 times, and the loaded value had
its top bit set, the only case in which the planted bug changes anything, 0
times. With revision 4's memory fill it is 20,009 times of 80,141, in 8
modules. Differential fuzzing with random modules and a hand-written
conformance suite cover different things, in both directions.

### Performance

The set (CoreMark and five real workloads), the engines and the procedure are in [bench/README.md](bench/README.md), fixed before the fast engine was written; the four changes made to them afterwards are listed there. Five runs of every pair, none dropped; each cell is the median with the minimum and maximum. CoreMark is the program's own score (higher is better); the others are wall-clock seconds for the whole process, start-up and loading included (lower is better). Every timed run's output is checked. Runs are interleaved across engines and the whole measurement holds the machine's benchmark lock [17].

| Engine | CoreMark, iterations/s | SQLite, s | CPython, s | QuickJS, s | Brotli, s | c-ray, s |
|---|---:|---:|---:|---:|---:|---:|
| **Pendulum, fast engine** | 3,308 (3,281 to 3,344) | 6.26 (6.10 to 6.37) | 4.70 (4.64 to 4.77) | 3.32 (3.29 to 3.44) | 1.77 (1.69 to 1.95) | 0.80 (0.77 to 0.84) |
| Pendulum, reference engine | 674 (663 to 691) | 30.45 (30.14 to 30.80) | 23.63 (23.38 to 23.75) | 24.61 (24.53 to 24.78) | 11.26 (11.24 to 11.33) | 4.62 (4.55 to 4.65) |
| wasm3 0.9.2 | 3,837 (3,813 to 3,896) | 5.96 (5.80 to 6.11) | cannot run [19] | 3.12 (3.05 to 3.14) | 1.48 (1.41 to 1.50) | 0.63 (0.62 to 0.66) |
| WAMR 2.4.3, classic interpreter | 1,369 (1,358 to 1,376) | over 600, stopped [18] | over 600, stopped [18] | over 600, stopped [18] | 6.05 (5.96 to 6.13) | 2.18 (2.09 to 2.23) |
| WAMR 2.4.3, fast interpreter | 2,881 (2,786 to 2,965) | 6.55 (6.43 to 6.64) | 5.26 (5.21 to 5.34) | 3.71 (3.65 to 3.79) | 2.48 (2.42 to 2.56) | 0.74 (0.71 to 0.78) |
| wasmi 2.0.4 | 4,433 (4,391 to 4,488) | 4.63 (4.53 to 4.72) | 3.75 (3.73 to 3.82) | 2.42 (2.34 to 2.61) | 1.31 (1.28 to 1.31) | 0.49 (0.46 to 0.50) |
| wasmtime 51.0.0, Pulley interpreter | 2,068 (2,062 to 2,097) | 12.22 (11.98 to 12.27) | 8.64 (8.59 to 8.87) | 6.19 (6.05 to 7.21) | 4.75 (4.48 to 4.76) | 3.55 (3.46 to 3.61) |
| *wasmtime 51.0.0, Cranelift JIT (context, not a peer)* | 28,592 (28,431 to 29,038) | 0.44 (0.39 to 0.46) | 0.38 (0.36 to 0.39) | 0.24 (0.23 to 0.28) | 0.28 (0.27 to 0.30) | 0.11 (0.11 to 0.12) |

How many times faster Pendulum's fast engine is than each other engine (below 1 means slower), as ratios of medians, and the geometric mean over the workloads both could run:

| Against | Geometric mean | CoreMark | SQLite | CPython | QuickJS | Brotli | c-ray |
|---|---:|---:|---:|---:|---:|---:|---:|
| Pendulum, reference engine | 5.65 | 4.91 | 4.86 | 5.03 | 7.41 | 6.35 | 5.77 |
| wasm3 0.9.2 | 0.87 | 0.86 | 0.95 |  | 0.94 | 0.84 | 0.79 |
| WAMR 2.4.3, classic interpreter | **2.82** over the 3 it finished (at least 19.16 if its 3 timeouts count as 600 s [18]) | 2.42 | 95.78+ | 127.70+ | 180.55+ | 3.41 | 2.72 |
| WAMR 2.4.3, fast interpreter | 1.12 | 1.15 | 1.05 | 1.12 | 1.12 | 1.40 | 0.92 |
| wasmi 2.0.4 | 0.73 | 0.75 | 0.74 | 0.80 | 0.73 | 0.74 | 0.61 |
| wasmtime 51.0.0, Pulley interpreter | 2.24 | 1.60 | 1.95 | 1.84 | 1.86 | 2.68 | 4.44 |
| *wasmtime 51.0.0, Cranelift JIT (context, not a peer)* | 0.10 | 0.12 | 0.07 | 0.08 | 0.07 | 0.16 | 0.14 |

The three targets were written into the project brief before anything was measured:

1. Beat WAMR's classic interpreter on CoreMark: **met**, 3,308 against 1,369 (2.42 times).
2. Beat WAMR's classic interpreter on the geometric mean of the set: **met, at 2.82 times**, judged on the three workloads both engines completed (CoreMark, Brotli, c-ray). WAMR classic did not complete the other three: it was stopped at the 600-second limit on SQLite, CPython and QuickJS [18]. Counting those as 600 seconds gives "at least 19.2 times", which is in the report but is not the figure to quote: it measures a weakness of that interpreter on very large functions, not Pendulum's speed.
3. Reach at least 70% of wasm3's CoreMark score: **met**, 86% (3,308 against 3,837).

Where that leaves it among interpreters, plainly: **Pendulum's fast engine is slower than wasm3** (0.87 of its speed, geometric mean of the five workloads wasm3 could run) **and slower than wasmi** (0.73; wasmi wins every workload). It is 1.12 times as fast as WAMR's fast interpreter (which wins c-ray), 2.24 times as fast as wasmtime's Pulley, and 5.7 times as fast as its own reference engine. Cranelift is a compiler and is shown only so that nobody mistakes any of these interpreters for one: it is about ten times as fast as Pendulum.

**Tuning disclosure.** One choice was made by looking at a benchmark in the set: which dispatch form `fast` means on this compiler (computed goto), picked from a two-run CoreMark trial and confirmed by the ablation below. Nothing else in the engine was tuned on the set: which instructions are fused was decided from how compilers emit WebAssembly, before the first measurement, and the fast engine's translator and handlers did not change between their first working build and the measured commit (`9bde5f3`). The sizes of the SQLite, CPython and QuickJS workloads were chosen on the reference engine so that a run takes tens of seconds there.

**Conditions.** 11th Gen Intel(R) Core(TM) i7-11800H @ 2.30GHz, 16 GB, Windows-10-10.0.19045-SP0; CMake `Release` builds with GCC 16.2 of Pendulum, wasm3 and WAMR, the projects' release binaries of wasmi and wasmtime (versions and build flags in [conformance/PINS.md](conformance/PINS.md)). The laptop is shared and was not idle. The harness waited 37 minutes for the machine's CPU load, averaged over 30 seconds, to fall below 15% (it had been as high as 97.5%), started at 11.5%, measured 10.7% again once it held the lock, and between rounds, with no benchmark process running, saw 1% to 31% (median 9%): other people's programs were using about one and a half of the sixteen logical processors throughout. The run took an hour. These are relative comparisons made in one session on one machine, not capacity claims [17].

**What changed after the measurement.** The tables are of commit `9bde5f3` and were not measured again. Milestone 4 then added to the fast engine (a stop at the head of a segment that holds a breakpoint, bookkeeping of the call depth on return) and corrected how the reference engine lands in a `catch_all` handler, which no benchmark program contains. The only later figures are the plain runs inside the time-travel cost measurement below, taken at commit `b487fe0` in another, busier session: CoreMark 3,345, SQLite 6.23 s, CPython 4.86 s, QuickJS 3.36 s, Brotli 1.78 s, c-ray 0.81 s [25]. Five of the six lie inside the ranges in the table. CPython does not: 4.86 s (4.84 to 4.92) against 4.70 s (4.64 to 4.77), 3.4% slower. That may be the busier machine or it may be the new bookkeeping on every return, which a call-heavy program would feel first; the two were not separated, and this is not a like-for-like repeat of the table. Milestone 5 changed the engines once more, a bounds check in the reference engine's `throw_ref` (the exception path, which no benchmark program takes), and did not measure the native engines again.

#### Ablation: what each design step is worth

Five configurations of Pendulum, selectable at run time with `--engine`, each of which passes both spec tiers with the reference engine's step counts. CoreMark and the SQLite workload, five interleaved runs each [20].

| Configuration | What it adds | CoreMark, iterations/s | times reference | SQLite, s | times reference |
|---|---|---:|---:|---:|---:|
| `reference` | one pre-decoded instruction per source instruction, stack form, `switch`, step limit checked before every instruction | 677 (668 to 687) | 1.00 | 30.95 (30.56 to 31.10) | 1.00 |
| `fast-switch-plain` | register form (operands read in place, `local.get` free), steps charged per segment, limit checked only on taken branches, calls and returns; still a `switch` | 1,795 (1,775 to 1,837) | 2.65 | 10.96 (10.95 to 11.07) | 2.82 |
| `fast-switch` | fused instructions: immediates, compare-and-branch, results written straight to locals | 2,769 (2,753 to 2,819) | 4.09 | 7.36 (7.28 to 7.37) | 4.21 |
| `fast-goto` | computed-goto dispatch | 3,291 (3,259 to 3,358) | 4.86 | 6.22 (6.10 to 6.40) | 4.98 |
| `fast-tail` | tail-call dispatch instead of computed goto | 3,103 (3,018 to 3,120) | 4.58 | 6.40 (6.36 to 6.44) | 4.83 |

Read as steps: the register form with per-segment counting is worth 2.65 times on CoreMark and 2.82 on SQLite; fusion a further 1.54 and 1.49; computed goto over `switch` a further 1.19 and 1.18. Tail calls against computed goto: 0.94 and 0.97 (GCC, x86-64 Windows calling convention; no claim about other compilers).

What this ablation does not separate: the first step changes three things at once (register form, per-segment step counting, and far fewer limit checks), because the fast engine was never built in a stack form. Of the candidate techniques in the brief, top-of-stack caching was not built (operands must be in their slots at every segment boundary, which is what lets the engines hand over to each other), bounds checks are one comparison against a cached size and were not compared with guard pages, and indirect calls compare interned type numbers with no further cache; none of those three is measured here. This run followed the first directly: load 11.5% at the start, 10.8% once it held the lock, 3% to 22% between rounds (median 7%).

### Time travel

A session records every answer the host gives a program, takes incremental
checkpoints, and can then move the execution to any step, forwards or
backwards. `pendulum debug` is a debugger on top of it.

**Record and replay: 31 of 31 recorded runs replay to identical states** [21].
Each of 31 real-program runs (12 of CPython, 5 of SQLite, 5 of QuickJS, 4 of
Lua, 5 of the wabt tools) was recorded on the fast engine against the real
host: the real clock, real entropy, real files. While recording, a checksum
of the whole state (every memory, global and table, the call stack and the
value stack) was written at 1,098 or more evenly spaced step counts. Each
recording was then replayed with nothing but the module and the log, with no
files, no directories, no environment and no arguments, and the checksum at
every one of those steps had to be the recorded one. All 31 are, on the fast
engine; the 21 runs of up to 700 million steps were also replayed on the
reference engine, with the same result. Together the recordings cover 18.5
billion steps and 14,461 host calls, in 7.4 MB of log. The check has its own
negative control [23]: a recording made with the memory that host calls
write left out of the log is reported as not replaying (the replay of a
SQLite run leaves the recorded path at step 7,346 of 475,396).

**Going backwards: 10,146 trials, 0 mismatches** [22]. One trial: a session
is run to a random step N and then back by a random k; a fresh instance, with
no write tracking, no checkpoints and no log, is run forward to N - k; the two
states are compared field by field and by checksum. 10,104 trials were on 849
modules from the fuzzer's generator (it produced 1,031; the rest do nothing
when called) and 42 on seven WASI programs (SQLite, QuickJS, Lua, CPython).
The checkpoint interval is chosen at random per module, from every step to
never, and so is the bound on checkpoint memory (below), from none to one
that thins out everything it may; one position in six is pinned with a
snapshot, and the two engines alternate. Over the 10,146 trials 283,279
checkpoints were thinned out and 1,750 positions pinned.

Negative controls [23], each a bug planted in the time-travel code:

| Planted bug | Reverse property test | Unit test |
|---|---|---|
| a write that crosses a 4 KiB page boundary marks only its first page dirty | caught, by a WASI program (CPython, the seventh and last tried; in milestone 4's run, before the memory bound, SQLite, the second); **not caught by generated modules alone in 20,220 trials** | caught |
| the memory a host function writes is left out of the log | caught, by the first WASI program tried; generated modules cannot see it at all, they make no host calls | caught |
| thinning drops a checkpoint's pages instead of folding them into its successor | caught, by SQLite, the second WASI program tried; and by generated modules alone, after 1,137 modules | caught |

The first row is the same lesson as the fuzzer's `load16_s`: random modules
almost never write across a page boundary with the second page otherwise
untouched. The property test's zero is as strong as its WASI programs and the
unit tests make it, not as strong as 10,000 sounds.

**The debugger** has `break` (by function name from the name section, by
instruction, or by code offset), `continue`, `step`, `next`, `finish`,
`reverse-continue`, `reverse-step`, `reverse-next`, `reverse-finish`, `goto
<step>`, `watch`, `last-write <address>`, `backtrace`, `locals`, `stack` and
`x` (memory dump). Every command is exercised by scripted sessions whose
transcripts are checked byte for byte on both engines (`tests/debugger`, run
by `ctest`), and unit tests check breakpoints, `last-write` and the stepping
commands against a plain instruction-by-instruction walk. On a real program
[24], a session on SQLite running three statements, stopped at the second
`sqlite3_step`:

```
(pendulum) last-write 0x47fb8 4
0x47fb8 was last written at step 382823 by sqlite3VdbeCreate+85  i32.store
step 382824: sqlite3VdbeCreate+86  local.get
(pendulum) backtrace
#0  sqlite3VdbeCreate+86  local.get
#1  sqlite3GetVdbe+17  call
#2  sqlite3StartTable+482  call
#3  yy_reduce+377  call
...
```

**What it costs** [25]. The same six workloads, the fast engine with and
without a session that tracks writes, takes a checkpoint every 4 million
steps and logs host calls; five interleaved runs each under the benchmark
lock. Recording slows a program down by **10.5%** (geometric mean of the
"slowdown" column). After each run, 200 single reverse steps were timed from
random positions, at three checkpoint intervals; the default is in bold.

| Workload | Recording slowdown | Steps | Checkpoint memory per million steps, at a checkpoint every 1M / **4M** / 16M steps | One step back, median (99th percentile) in ms, at 1M / **4M** / 16M |
|---|---:|---:|---:|---:|
| CoreMark | 1.04 | 31.6 billion | 12.9 / **3.2** / 0.8 KiB | 0.28 (0.7) / **0.93 (2.0)** / 3.73 (8.8) |
| SQLite | 1.15 | 8.1 billion | 318.3 / **143.8** / 60.6 KiB | 0.55 (1.4) / **1.35 (4.7)** / 5.10 (19.0) |
| CPython | 1.11 | 7.5 billion | 73.4 / **23.1** / 8.7 KiB | 0.41 (1.2) / **1.29 (5.6)** / 4.78 (15.7) |
| QuickJS | 1.10 | 10.8 billion | 61.5 / **19.5** / 6.4 KiB | 0.17 (0.6) / **0.53 (2.2)** / 1.62 (12.1) |
| Brotli | 1.25 | 4.0 billion | 201.7 / **64.9** / 20.6 KiB | 0.44 (0.9) / **1.15 (2.5)** / 3.85 (8.2) |
| c-ray | 0.99 | 1.1 billion | 11.6 / **3.7** / 1.8 KiB | 0.39 (1.0) / **1.29 (3.5)** / 5.60 (15.1) |

So at the default interval a step back takes about a millisecond (the
slowest of the 1,200 timed was 5.6 ms), and the interval trades memory
against that latency roughly in proportion. Two things to read with it. This
table was measured without a memory bound, which milestone 5 added (next
paragraph): unbounded, the 8.1-billion-step SQLite run ends with 1.1 GB of
checkpoints. And the machine was busier for this
measurement than for the main one: its CPU load was 14% when the run was
allowed to start, after waiting almost six hours behind another project's
benchmarks, and 9% to 41% between rounds (median 23%), so the slowdown
figures carry more noise than the table's two decimals suggest; c-ray's
"0.99" is that noise. The measurement is of commit `b487fe0` and was not
repeated after the changes that followed it: two small corrections (to how
a session restores exception objects, and to exception landing in the
reference engine), the memory bound itself, and the later changes listed
under the Summary; no workload here throws an exception, and the
measurement has no memory bound, while the default now has one (below).

**The memory bound** [26]. Checkpoints now have a budget, 256 MiB by
default (`--checkpoint-budget`, 0 for none). When it is exceeded, old
checkpoints are thinned out, each dropped one's pages folded into its
successor, so that recent history stays dense and older history gets
sparser; the first checkpoint, the newest and any snapshot the user pinned
are kept. On the two workloads that store the most, measured in one session
at commit `e906147`, five interleaved runs each under the benchmark lock
(not repeated after the engine changes that followed: a bounds check on
`throw_ref` that only a planted bug reaches, deterministic mode's directory
metadata, and the `std::size_t` casts; see the legend under the Summary):

| Workload | Recording slowdown, bounded (unbounded) | Checkpoints kept, thinned | Checkpoint bytes, bounded (unbounded) | One step back, median (99th percentile), ms | Jump to a random step, median (99th percentile; slowest), ms |
|---|---:|---:|---:|---:|---:|
| SQLite, 8.1 billion steps | 1.3245 (1.1481) | 119, 2,087 | 237,021,171 (1,192,200,844) | 1.4005 (5.829) | 71.4612 (578.4893; 583.0694) |
| Brotli, 4.0 billion steps | 1.2313 (1.23) | 972, 39 | 234,192,132 (268,562,663) | 1.1954 (4.3957) | 1.4934 (5.0554; 6.6174) |

The bound is not free. On SQLite, which had 2,087 checkpoints thinned, it
roughly doubles what recording costs (thinning copies pages into successors
while the program runs; the time was not broken down further), and a jump
into thinned-out history replays a long gap: up to 583 ms, where Brotli,
with 39 thinned, stays under 7 ms. A reverse step right after such a jump
is short either way, because the replay leaves a checkpoint near where it
lands. The budget is a goal, not a hard ceiling: the first checkpoint holds
every non-zero page and the newest can come to hold every page written
since, so what cannot be thinned away can reach two copies of the program's
memory. The load was 13.0% once the run held the lock and 6% to 23% between
rounds (median 14%).

What it does not do: there are no source lines (no DWARF) and no Debug
Adapter Protocol server, both stretch goals, not attempted; operand-stack
slots are shown without types; and after going back, the future is the
recorded one: a session cannot go back and then make the program read
something else. That last one follows from a decision that departs from
the brief: a checkpoint holds the WebAssembly state only, not the host's
side of WASI (open files and their positions); the log of host answers
stands in for it. Step 0 is the call of the function that was invoked, so
instantiation and a module's start function are not part of a recording.

### In a browser

`scripts/build_web.sh` compiles the same engine sources with Emscripten
7.0.1, unchanged, into `web/dist/pendulum-web.mjs` and `.wasm`.
`web/pendulum-worker.mjs` runs it in a Web Worker, in slices of a fixed
number of steps so that the page stays responsive and a pause gets in;
`web/pendulum-client.mjs` is the page's side. The API
([web/API.md](web/API.md), with the cost of every call) loads a WASI
program with a virtual file system, arguments, environment and standard
input; records; runs, steps and goes backwards (to any step,
`reverseStep`, `reverseNext`, `reverseFinish`, `reverseContinue`); sets
breakpoints and watchpoints; answers "who last wrote this address"; reads
memory, locals, the value stack and the call stack with function names;
pins snapshots; gives the standard output as it was at any step and a
per-page map of where memory was written; and exports and imports
recordings in the command-line tool's format, so a recording made in the
browser replays natively and the other way round. `web/lab/` is a test
page: load a program, run it, drag a timeline back and forth through it.

What shows that it is the same engine:

- **The spec suites under Node** [30]. The spec runner, compiled to
  WebAssembly, passes the same 115,233 commands with 0 failures in every
  dispatch form: reference, `fast-switch`, `fast-goto` (Clang lowers
  computed goto to a `br_table` switch for WebAssembly, so this is a switch
  too), and `fast-tail` in a second build with the WebAssembly tail-call
  feature (`--tail-call`), each with and without fused instructions. Each
  reproduces the native reference engine's step count on 406 of 406 files.
- **Against the native tool, through the browser API** [31]
  (`web/test/node_check.mjs`, also part of the CI job). On the debugger tests' program,
  54 checks: state hashes at every 50th step, each reached by going
  *backwards* from the end, equal to the native tool's; watchpoints,
  breakpoints, `reverse-continue`, `last-write`, call stacks and locals give
  the native debugger transcript's answers; a recording exported from
  the browser build replays in the native tool to the same step and state
  hash; and `fork()` (a different path from a past step, used by the page)
  gives the state a fresh run would have. On SQLite (200,000 rows inserted and indexed), 2,230,661,879 steps,
  the same as natively, and 224 state hashes, one every 10 million steps,
  each reached backwards, equal to the native tool's.
- **The WASI side: a directory and standard input** [31]
  (`web/test/wasi`). SQLite gets a pre-opened directory, copied into the
  browser build's virtual file system, and a script on standard input,
  pushed through the API; it reads a SQL file from the directory, writes a
  database there and prints an error. Against the native tool: the same
  39,532,067 steps, the same standard output, standard error and exit code,
  the same two files left in the directory, and the same state hash at 40
  steps, each reached backwards. A recording made by either side, against
  its own file system, replays on the other with the recording side's 40
  hashes. `web/test/wasi/probe.c` asks every question in DESIGN section
  10.1's table (directory sizes and link counts, listing order, inode
  numbers before and after a removal, the standard streams' type) and is
  held to the same checks; CI runs it on Linux against the browser build.
  Until the audit behind that table, deterministic mode passed a
  directory's metadata, a listing's order and the standard streams' type
  through from the host, and these hashes differed from step 75,000 on (2
  of 7 checks failed; build log, milestone 5, as that run wrote no report). A planted bug that passes a directory's size and
  link count through again makes the check fail (4 checks), and so does
  one that leaves host writes out of the recording. Only live
  `--deterministic` runs changed; the recording format did not, and
  recordings made before still replay against the same module. The page's
  three guest files did change (their build-host sections were removed),
  so a recording of an old guest file is refused as made from a different
  module.
- **The page, in a real browser** [32] (`scripts/web-e2e.sh`, headless
  Chromium, the site served under `/pendulum/` as on GitHub Pages): 53 of
  53 checks over its three programs. For each, state hashes at 8 steps taken
  going forward equal those after moving to the same steps in a shuffled
  order (starting from the end), and those of a native run with the same
  input; the native run also gives the same step count, final hash and
  standard output, and the recording the page exports, replayed with the
  command the page shows, ends at the same step and hash. For the game the
  run includes 120 frames of seeded input, a fork back to frame 60 and 40
  different frames. "Who wrote this?" lands on a step whose instruction
  writes the address (a watchpoint set there fires on the next
  instruction), a share link reopens the same step and state, and nothing
  logs an error or fails to load. At 390 x 844, a phone's size, the game,
  the timeline, its "drag me backwards" hint and the play button are all on
  the first screen, with no sideways scrolling. Nothing there is timed.

How fast it runs: **not measured.** The harness for it exists
(`scripts/bench.py --web DIR --web-tail DIR`: CoreMark under Node in each
dispatch form, interleaved with the native build, five runs each, under the
benchmark lock, writing `reports/web_bench.json`), but like every timed
result here it only starts once the machine's CPU load, averaged over 30
seconds, is below 15%. It waited 2 hours on 8 December and gave up (build
log, milestone 5; no report was written): 41
samples from 15.9% to 65.0%, median 30.0%, with other people's programs
running (a wait of about 17 minutes before that was stopped
by hand).
An untimed run under Node during development is not a measurement and is
not quoted. Which dispatch form is fastest under Emscripten is therefore
also not known; all of them are correct.

The unit tests compiled to WebAssembly pass under Node on Windows: at
`7c1ffc1`, `100 tests, 64016 checks, 0 failed tests` (a local run, in the
build log; the unit-test counts are in no report). Until this round 5
of 99 failed with a bad
descriptor on the pre-opened directory, and finding why closed a sandbox
hole: Windows device names reached Win32 through Node (build log, after
milestone 5). On Linux they had passed all along: the CI job started by
hand at `98dabc5` (run 48020021212) printed `99 tests, 64001 checks, 0
failed tests`, and the spec suites under Node gave the same totals as
natively.

### Spec conformance

Over the whole of both pinned suites. A "command" is one module, assertion or action of a `.wast` script.
Tier A is run under WebAssembly 2.0 rules, Tier B under 3.0 rules. The table
is the same for the reference engine and for all seven configurations of the
fast engine that the tools can select (three dispatch forms, each with and
without fused instructions, and `fast` itself) [16], and for the WebAssembly
build of the runner under Node in every dispatch form it has [30]. Each fast
configuration also reproduces the reference engine's step count on every
file: 406 of 406 files, 93,083,205 steps. The native runs are of commit
`b65d244`. Two later commits touched the engine: `7b09187` added a
planted-bug switch that is off unless a test turns it on, and `bde85b7`
added casts to `std::size_t` in `interp.cpp` and `fast_run.cpp`, with no
change in behaviour. Both suites were run again at `63d459d`, after both,
on the reference and `fast` engines, without replacing the report: the same
totals, and the same step count on every one of the 406 files.

| Suite | Passed | Failed | Skipped | Total |
|---|---:|---:|---:|---:|
| Tier A: `wg-2.0` (WebAssembly 2.0) [1] | 52,915 | 0 | 1,091 | 54,006 |
| Tier B: `wg-3.0` (WebAssembly 3.0) [2] | 62,318 | 0 | 2,881 | 65,199 |

What is skipped, and why (the committed list is `conformance/skips.json`):

| Category | Tier A | Tier B | Reason |
|---|---:|---:|---|
| text format [3] | 1,091 | 1,229 | `assert_malformed` on modules that exist only as text; Pendulum has no text parser (a non-goal) |
| typed function references [4] | 0 | 734 | proposal not implemented (14 files, and 15 commands in 6 other files) |
| garbage collection [4] | 0 | 841 | proposal not implemented, a stated non-goal (21 files and 4 commands of one more) |
| relaxed SIMD [4] | 0 | 77 | proposal not implemented (7 files) |

Tier B by directory [5]:

| Directory | Passed | Failed | Skipped | Total |
|---|---:|---:|---:|---:|
| (top level) | 19,752 | 0 | 1,476 | 21,228 |
| `bulk-memory` | 7,460 | 0 | 3 | 7,463 |
| `exceptions` | 86 | 0 | 14 | 100 |
| `gc` | 0 | 0 | 743 | 743 |
| `memory64` | 8,627 | 0 | 59 | 8,686 |
| `multi-memory` | 912 | 0 | 0 | 912 |
| `relaxed-simd` | 0 | 0 | 77 | 77 |
| `simd` | 25,481 | 0 | 509 | 25,990 |

Tier A by directory [6]: top level 27,437 passed / 581 skipped of 28,018;
`simd` 25,478 passed / 510 skipped of 25,988. No failures.

Footnotes. All keys are in `reports/conformance.json` under
`engines.reference.tiers`; the run's machine, tool versions, commit and exact
command are in `engines.reference.meta`.

1. `["wg-2.0"].totals`
2. `["wg-3.0"].totals`
3. `["wg-2.0"].skipped_by_category["text-format"]`, `["wg-3.0"].skipped_by_category["text-format"]`
4. `["wg-3.0"].skipped_by_category`, keys `proposal:function-references`, `proposal:gc`, `proposal:relaxed-simd`; `["wg-3.0"].skipped_that_would_pass` (321 + 4 = 325)
5. `["wg-3.0"].by_directory`
6. `["wg-2.0"].by_directory`
7. `reports/real_programs.json` (reference engine) and `reports/real_programs.fast.json` (fast engine): `summary.identical_to_wasmtime`, `summary.invocations`, `summary.by_program`; each invocation's hashes are under `invocations`. The table is the fast engine's run; the reference engine's run differs in one cell, Lua at 4 of 4. Both lists were run again on the corrected engines; the earlier reports are in the repository's history (commits `c29d1de` and `4b94a5c`). The reference engine's list was run once more at `63d459d`, after the last engine change, with the same result (44 of 44); the run it replaces, at `2f515bc`, predated the `throw_ref` bounds check and the WASI host's changes
8. `reports/real_programs.json`: `invocations[*].pendulum.seconds_incidental` and `.wasmtime.seconds_incidental`. One run on a shared laptop with other work in progress, outside the benchmark lock
9. `reports/wasi_testsuite.json`: `runtimes.<name>.preview1`, `.preview1_by_language`, `.preview1_failing_tests`
10. `reports/fuzz.json`: `runs["campaign-1"]` (`modules_executed_on_both_engines`, `calls_compared`, `divergences`, `crashes_and_timeouts`, `cpu_hours`, `note`)
11. `reports/fuzz.json`: `runs["campaign-2"]`, `runs["campaign-3"]` (also `pendulum_instructions_executed` and `how_calls_ended_on_pendulum`, which the earlier runs did not record)
12. `reports/fuzz.json`: `runs["planted:<bug>"]` (revision 2), `runs["planted-rev3:<bug>"]` and `runs["planted-rev4-fast:<bug>"]`: `.detected`, `.modules_until_detected`, `.seeds_tried`, and for revision 4 `.detected_by_the_wasmtime_comparison`, `.detected_by_the_engine_comparison`
13. `reports/fuzz_observability.json` (revision 3) and `reports/fuzz_observability_rev4.json`: `per_instruction` (`times_executed`, `times_observable`, `modules_where_observable`), `modules_counted`
14. `reports/real_programs.fast.json`: `summary.against_the_reference_engine`; per invocation `invocations[*].compared_with_reference_engine` (`steps`, `reference_steps`, `state_hash`, `reference_state_hash`) and `invocations[*].pendulum.stats`
15. `reports/fuzz.json`: `runs["campaign-4-fast"]` and `runs["campaign-5-fast-after-m4"]`, including `.against_the_reference_engine`. Campaign 5 ran after milestone 4 had added breakpoints to the fast engine and corrected the reference engine's `catch_all` landing; it says nothing about that correction itself, since the generator produces no exception handling
16. `reports/conformance.json`: `engines.<name>.tiers.<tier>.totals` and `.step_comparison` for `fast`, `fast-switch`, `fast-switch-plain`, `fast-goto`, `fast-goto-plain`, `fast-tail`, `fast-tail-plain`
17. `reports/benchmarks.json`: `results.<engine>.<workload>` (`median`, `min`, `max`, `runs`), `summary.pendulum_fast_versus`, `summary.targets`; `meta` has the machine, versions, command, `ran_under_bench_lock`, `quiet_machine_check_before_starting` and `background_cpu_load_percent`
18. A run still going after 600 seconds is stopped and its remaining runs are not attempted, so these cells rest on one attempt, not five. A ratio against such a cell uses 600 seconds as that engine's time and is therefore a lower bound (marked `+`). `summary.pendulum_fast_versus["wamr-classic"]` has both means. WAMR's classic interpreter finds the end of a block by scanning the function, with a 64-entry cache; SQLite's, CPython's and QuickJS's main loops are single very large functions
19. wasm3's command line cannot set environment variables for the guest, which CPython needs to find its library
20. `reports/ablation.json`: `results`, `summary.speedup_over_reference`, `meta`
21. `reports/timetravel.json`: `determinism.summary` and `determinism.runs[*]` (`steps`, `steps_sampled`, `host_calls_logged`, `log_bytes`, `replays.<engine>.identical`)
22. `reports/timetravel.json`: `property` (`trials`, `mismatches`, `by_kind`, `modules`, `modules_with_trials`, `checkpoints_thinned`, `snapshots`, `what_a_trial_is`)
23. `reports/timetravel.json`: `control:dirty-page-not-tracked`, `control:host-writes-not-logged`, `control:thinning-drops-pages` (`detected`, `modules_until_detected`, `problems`) and `control-generated-modules-only:dirty-page-not-tracked`, `control-generated-modules-only:thinning-drops-pages`; the unit test is `time_travel_planted_bugs_break_the_reverse_property`. The control of the determinism check is `control:determinism:host-writes-not-logged` (`reported_as_different`, and the replay's own message under `runs[0].replays`)
24. `reports/timetravel.json`: `debugger_on_sqlite.transcript`, the whole session
25. `reports/timetravel_overhead.json`: `results` (plain and recording, per workload), `summary.recording_slowdown`, `summary.per_workload_by_checkpoint_interval` (`checkpoint_bytes_per_million_steps`, `reverse_step_ms`), and the load in `meta`
26. `reports/timetravel_bound.json`: `summary.recording_slowdown.per_workload` (bounded), `summary.recording_slowdown_without_the_memory_bound.per_workload`, `summary.per_workload_with_the_default_memory_bound.<workload>` (`checkpoints`, `checkpoints_thinned`, `checkpoint_bytes`, `reverse_step_ms`, `jump_ms`), the unbounded bytes in `summary.per_workload_by_checkpoint_interval.<workload>["4000000"].checkpoint_bytes`, and the load in `meta`
27. `reports/fuzz.json`: `runs["campaign-6-rev6-exceptions"]` and `runs["campaign-7-rev5-exceptions"]` (`modules_executed_on_both_engines`, `calls_compared`, `pendulum_instructions_executed`, `how_calls_ended_on_pendulum`, `incomparable_by_reason`, `cpu_hours`, `against_the_reference_engine`); the totals over seven campaigns add those of footnotes 10, 11 and 15
28. `reports/fuzz.json`: `runs["planted-rev5-fast:catch-all-receives-values"]` and `runs["planted-rev6-fast:catch-all-receives-values"]` (`detected`, `modules_until_detected`, `seeds_tried`, `detected_by_the_wasmtime_comparison`, `detected_by_the_engine_comparison`, `divergences`)
29. `reports/fuzz_observability_rev5.json` and `reports/fuzz_observability_rev6.json`: `per_instruction.catch_all`, `.catch_all_ref` and `.min` (`times_executed`, `times_observable`, `modules_where_observable`), `modules_counted`
30. `reports/conformance.json`: `engines["wasm-node:<configuration>"]` for `reference`, `fast`, `fast-switch`, `fast-switch-plain`, `fast-goto`, `fast-goto-plain`, and `engines["wasm-node-tailcall:<configuration>"]` for `fast-tail`, `fast-tail-plain`: `.tiers.<tier>.totals` and `.step_comparison` (against the native reference engine's entry)
31. `reports/web.json`: `checks["demo.wasm"]`, `checks["sqlite3.wasm :memory: ..."]`, `checks["sqlite3.wasm /work/db.sqlite"]` and `checks["probe.wasm"]` (`checks`, `failed`, `failed_checks`, `steps`, `state_hashes_compared`, `wasi`, `across_hosts`, `meta`); the controls `checks["control:deterministic-dir-metadata-passthrough"]` and `checks["control:host-writes-not-logged"]` (`negative_control`, `detected`, `failed_checks`)
32. `reports/web-e2e.json`: `summary` (`checks`, `failed`, `guests`, `hashes_compared`), `guests[*]` (`steps`, `state_hash`, `native`, `hash_steps`, `shuffled_order`, `replay_command`, `who_wrote`, `mid_game`, `wasm_sha256`), `meta` (browser, commit, seed)

How to read these numbers honestly:

- A pass rate on the spec suite is the entry ticket for a WebAssembly engine,
  not an achievement, and this README shows a planted bug it cannot see. The
  claims this project is meant to be judged on are the real programs, the
  two engines agreeing step for step, speed against other interpreters, and
  time travel.
- The denominators are fixed in `conformance/pins.json` and re-derived on every
  run from the harness's own conversion; the run stops if they differ.
- Assertions are judged by outcome class (rejected before instantiation,
  failed to link, trapped, returned these bits), never by error-message text.
- A module that uses an unimplemented proposal is refused as *unsupported*,
  which is a different outcome from malformed or invalid. An `assert_invalid`
  on such a module is reported as "not judged" and has to be in the skip
  list; it is never counted as a pass.
- Whole-file skip rules for a proposal also skip commands in those files that
  would pass; they are counted as skipped, not passed
  (`skipped_that_would_pass` in the report).
- A runner process that crashes, times out or exits abnormally fails the run.
- Negative controls: deliberately planted engine bugs, each switched on in a
  test build. Three are reported as failures by the harness on both engines
  (`python scripts/conformance.py ... --runner-arg=--plant --runner-arg=min-zero-sign --expect-failures`),
  a fourth as a step-count difference with every command passing
  (`--engine fast --runner-arg=--plant --runner-arg=fast-fused-branch-steps --expect-step-mismatch`),
  and a fifth is not reported at all (see the fuzzing section).

## What is implemented

- **WASI preview 1**: all 46 functions are registered, on Windows and POSIX,
  sandboxed to pre-opened directories; six of them only return an error:
  `sock_accept`, `sock_recv`, `sock_send` and `sock_shutdown` (there are no
  sockets to give them), `fd_allocate` (preallocation is not offered) and
  `proc_raise`. `..`, absolute paths, symbolic links and (on
  Windows) drive letters, device names and backslashes cannot leave the
  directory a path is relative to.
- **Decoder** for the binary format, with every "malformed" check.
- **Validator** implementing the specification's algorithm. It also emits the
  code the engine runs: one 16-byte pre-decoded instruction per source
  instruction, with every branch resolved to a target and a stack height.
- **Linking and instantiation** across modules, with host functions.
- **Reference interpreter** for all of WebAssembly 2.0 including fixed-width
  SIMD, plus from 3.0: tail calls, extended constant expressions, multiple
  memories, 64-bit memories and tables, and exception handling.
- **Fast interpreter** on the same state. Each function is translated on
  first call into register-style code: operands are read from where they
  are, constants and comparisons are fused into the instructions that use
  them, and steps are counted once per straight-line run. It has three
  dispatch forms built from one set of handlers (a portable `switch`,
  computed goto, guaranteed tail calls). Control flow, calls, integer and
  float arithmetic, and memory access run natively; SIMD, bulk memory,
  tables and exceptions are handed to the reference engine one instruction
  at a time, in place. It takes exactly the reference engine's number of
  steps, and a run can be stopped on any step in the state the reference
  engine would be in.
- **Time travel.** A session records every host call (its results and the
  memory it wrote), takes incremental checkpoints of the whole state (4 KiB
  dirty pages, tracked in the one function every write goes through), and
  moves the execution to any step: forwards, or backwards by restoring a
  checkpoint and replaying. A recording replays without the files, clock or
  arguments of the original run, on either engine. On top of it:
  breakpoints, watchpoints, `reverse-continue`, `reverse-step`,
  `reverse-next`, `reverse-finish` and "which instruction wrote this address
  last?", in a scriptable command-line debugger (`pendulum debug`).
  Checkpoint memory is bounded (256 MiB by default) by thinning out old
  checkpoints.
- **A browser build**: the engine compiled with Emscripten, behind a
  JavaScript API that runs it in a Web Worker in fuel slices, with
  everything the debugger has plus output as of any step, a per-page heat
  map of memory writes and recordings interchangeable with the native tool
  (`web/`, [web/API.md](web/API.md)).
- **A deterministic host** (`--deterministic`): a fixed clock, fixed entropy
  and fixed file metadata, so that a program takes the same steps on every
  run. This is what lets two engines be compared step for step on programs
  like CPython.
- **Limits** against hostile modules: call depth, value-stack size, pages per
  memory and in total, table sizes, object counts and a step budget ("fuel")
  that also covers start functions. Runaway recursion ends in a trap, not a
  host stack overflow, because no WebAssembly call uses the host stack. A
  corpus of modules written to exhaust each resource is part of the unit
  tests (`tests/test_hostile.cpp`).
- **Memories** reserve address space and commit on growth, so the base never
  moves and a large maximum costs nothing until used.
- **Harnesses**: spec conformance, the WASI suite, the real-program
  comparison, the differential fuzzer, the benchmark harness, and CI on Linux
  (GCC release, including a build with switch dispatch only; Clang with ASan
  and UBSan on every dispatch form; the WASI suite on the POSIX backend; a
  manually started libFuzzer job for the decoder and validator).

## Architecture in one picture

```
 bytes --decode--> Module --validate + emit--> pre-decoded code
                                                   |
            Store (memories, tables, globals, functions; index-addressed)
            Thread (one slot stack, plain-data frames, step counter)
                                                   |
        reference engine  <---- hand over at any segment head ---->  fast engine
        (defines behaviour)                                   (register code, 3 dispatch forms)
                                                   |
                 run(thread, step_limit) -> Finished | Trapped | Paused | HostCall
                                                   |
                      driver: host calls, fuel
                                                   |
        session: input log, checkpoints, run to any step, breakpoints, watchpoints
                                                   |
                     pendulum debug     |     JavaScript API in a Web Worker (Emscripten)
```

The state of a running program is two plain-data structures, and every point
in an execution has a number: the count of instructions completed. Both
engines work on that state and produce that count, so either can continue
what the other started. Tests in this repository pause a computation at every
step, on either engine, compare the two states, copy the thread state out,
restore it into a fresh thread and finish with the same answer.
The reasons for each choice, and the alternatives rejected, are in
[docs/DESIGN.md](docs/DESIGN.md).

## Limitations

- **It is an interpreter, and not the fastest one.** wasm3 and wasmi are both
  faster (Pendulum runs at 0.87 and 0.73 of their speed); the Performance
  section has every number. What was left undone in the fast engine is listed
  at the end of [docs/DESIGN.md](docs/DESIGN.md).
- **SIMD, bulk memory, table and exception instructions are no faster on the
  fast engine**: it hands each of them to the reference engine. No workload in
  the benchmark set is SIMD code, so that cost is not measured.
- After a trap on the fast engine, the operand slots of the trapping frame
  are not in the reference engine's form (positions, locals, memory and the
  step count are). Stopping on a step limit has no such exception.
- A function whose frame needs more than 65,535 slots runs on the reference
  engine. No real program tried here has one.
- The WASI sandbox is sound against the guest but is not race-free against a
  hostile process on the host changing the directory tree during a call.
  Sockets, CPU-time clocks and `fd_allocate` are not provided; `poll_oneoff`
  only waits on clocks.
- Creating symbolic links on Windows needs Developer Mode or administrator
  rights. Without them five WASI tests fail, for Pendulum and wasmtime alike.
- Not implemented from WebAssembly 3.0: typed function references, GC,
  relaxed SIMD. No threads, no component model, no text format.
- Exception objects captured by `catch_ref` are never reclaimed.
- **Exceptions were the least tested part until milestone 5.** The fuzzer
  generated no exception-handling code before then, and that gap hid a real
  bug: landing in `catch_all` or `catch_all_ref`, the reference engine left
  the exception's values on the stack, and the fast engine then read the
  wrong slot (found by a unit test written for checkpoints, fixed in
  milestone 4, in the build log). The fuzzer now covers exceptions (campaigns
  6 and 7), but only the purpose-built generator reaches that path;
  `smith`'s modules almost never do. No real program run here has such a
  handler; Lua's one handler names its tag. The fuzzer did not find the
  planted `min` bug in its last control, and found the planted signedness
  bug only after 12,285 modules.
- **The time-travel memory bound has a floor and a cost.** It keeps the
  first and newest checkpoints, which can hold up to two copies of the
  program's memory, and on SQLite it doubled the cost of recording and made
  jumps into thinned history take up to 583 ms (Time travel).
- **The browser build** (web/API.md, Limits): one program per Worker; the
  host side (the virtual file system, captured output) is not rewound with
  the program; a read from standard input with nothing queued is end of
  file rather than a wait; the Worker's heap, which holds the program's
  memory and the checkpoints, is limited to 4 GiB. Built with Emscripten
  7.0.1 only. Its speed has not been measured. `--deterministic` is
  repeatable across the file systems checked here (NTFS, and Emscripten's
  in-memory one, under Node on Windows) but not against what a file system
  itself decides: case-insensitive names, names Windows refuses, symbolic
  links without Developer Mode, hard links in the in-memory file system
  (DESIGN section 10.1); a recording is repeatable anywhere. ext4 is
  covered only by the CI job's probe step: `11 checks, 0 failed (against
  the native tool)` on Linux as of CI run 48071635278 (commit `63d459d`),
  and in run 48068985707 (`922b0ba`). The WebAssembly unit tests and spec
  suites run in that job only when it is started by hand; they last ran in
  run 48020021212 (`98dabc5`), green.
- **Compilers.** Built and tested locally with GCC 16 on Windows only,
  including the switch-only build that stands in for MSVC. MSVC itself has
  never compiled it. Emscripten 7.0.1 (Clang) builds the engine and the tools
  for WebAssembly, where every dispatch form passes the spec suites under
  Node. CI on Linux (GCC, including the switch-only build; Clang with ASan
  and UBSan, which is where tail-call dispatch runs natively; the WASI suite
  on both engines; the browser build under Node) was green on all four jobs
  as of run 48071635278 (commit `63d459d`) and in run 48068985707
  (`922b0ba`), both after the last engine change (`bde85b7`); before it in
  runs 48053175516 (`16bf16c`) and 48019460876 (`98dabc5`) of milestone 5,
  and at `f73a61a` (milestone 3) and `b487fe0` (milestone 4).
  The first CI run of the fast engine failed to compile a test, a mistake
  only Linux's integer types show; `scripts/clang_syntax_check.sh` now shows
  it on Windows.
- Every number here was measured on one shared laptop, except those quoted
  from CI logs, which come from GitHub's Linux runners.

## Repository map

| Path | Contents |
|---|---|
| `src/wasm` | types, the instruction table (`opcodes.def`), decoder, validator |
| `src/runtime` | store, linker, thread, reference interpreter (`interp.cpp`), fast interpreter (`fast_*.cpp`, `fast_ops.*`), numeric and SIMD semantics, driver |
| `src/debug` | sessions: the input log, checkpoints, going backwards, breakpoints and watchpoints |
| `src/wasi` | WASI preview 1 and the host filesystem backends |
| `tools/pendulum` | the command-line tool and the debugger |
| `tools/ttcheck` | the reverse-execution property test |
| `tools/spectest` | the spec-script runner used by the harness |
| `tools/fuzz` | the two transcript programs of the differential fuzzer, and the libFuzzer entry point |
| `web` | the browser build: the C interface (`src/pendulum_web.cpp`), the JavaScript API (`engine.mjs`), the Worker and its client, the page (`index.html`, `app/`), its guest programs (`guests/`), the plain test page (`lab/`), the Node and browser checks (`test/`); [web/API.md](web/API.md) |
| `scripts` | fetch scripts, the harnesses (`conformance.py`, `wasi_testsuite.py`, `real_programs.py`, `fuzz.py`, `bench.py`, `timetravel.py`), the exception generator (`exngen.py`), `build_web.sh`, and the check that keeps machine-specific paths out of the repository (`public_paths.py`) |
| `bench` | the benchmark set, procedure and targets, fixed before the fast engine was written |
| `conformance` | pins, the skip list, the WASI adapter, the real-program manifest and fixtures |
| `tests` | unit tests (`ctest`) |
| `reports` | machine-written results |
| `docs` | design, build log, interview notes |

## Licence

MIT. No third-party code is vendored; see [THIRD_PARTY.md](THIRD_PARTY.md) for
the external tools and test suites used.
