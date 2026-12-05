# Pendulum

A WebAssembly runtime written from scratch in C++20, designed so that a
running program can be stopped at any instruction, checkpointed, and stepped
**backwards**. Named for what it should eventually do with time.

> **How this was built.** This project is being built by its owner directing AI
> coding agents; the code was not typed by hand. What stands behind it is
> outside verification: the official WebAssembly spec test suites and the WASI
> test suite at pinned commits, real unmodified programs compared byte for
> byte with wasmtime, and differential fuzzing against wasmtime. Every number
> below is reproducible by a script in this repository and traceable to a file
> in `reports/`.

> **Status: milestone 3 of 5.** What exists today is the decoder, validator,
> linker, two engines (a reference interpreter and a fast interpreter that is
> checked against it step for step), WASI preview 1, the conformance,
> comparison and benchmark harnesses and a differential fuzzer. It runs real
> programs (CPython, SQLite, QuickJS, Lua) correctly. There is no
> record/replay and no debugger yet; those are milestones 4 and 5 and are
> designed in [docs/DESIGN.md](docs/DESIGN.md). Do not read the feature list of
> the finished product into this README.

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
build/pendulum run --fuel 1000000 --max-memory-pages 256 untrusted.wasm
build/pendulum validate module.wasm
build/pendulum inspect --code module.wasm   # the pre-decoded code with resolved branches
```

`--engine` takes `reference` (the default: the engine that defines behaviour),
`fast`, or one variant of the fast engine by name: `fast-switch`, `fast-goto`,
`fast-tail`, each also with `-plain` for the form without fused instructions.
The spec runner, the fuzz runner and every harness take the same names.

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
```

## Results

There are two engines. The **reference engine** is a plain interpreter built
for clarity; it defines what Pendulum does. The **fast engine** is what
programs are meant to run on, and every correctness result below is given for
it as well, together with a comparison of the two engines against each other.
Speed has its own section and its own rules.

### Real programs, byte for byte against wasmtime

Unmodified WASI binaries, each run under wasmtime 51.0.0 and under Pendulum with a
private copy of the fixtures. A run matches only if stdout, stderr, the exit
code and every file it left behind are byte-identical. The list of invocations
was committed before Pendulum was first run against it.

**43 of 44 invocations identical to wasmtime, on each engine** [7]. The
44th is the same invocation both times, `lua-program`: it prints the address
of a Lua table, and Lua seeds its hashing from the clock, so the address
changes from one second to the next. On the reference engine's run wasmtime's
own two runs printed different addresses, and the harness, which runs the
oracle twice for exactly this reason, refused to judge it (1 unusable). On the
fast engine's run wasmtime agreed with itself and Pendulum's run fell in a
different second (1 mismatch, reported as one). Running that invocation four
more times gave unusable, match, mismatch, match. It stays in the list and in
the denominator.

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
engines and requires 72 of 72 (the `wasi-linux` job; the reference engine
passed 72 of 72 there at commit `52699d8`, and the fast engine's first CI run
had not happened when this was written).

### Differential fuzzing against wasmtime, and of one engine against the other

Modules from `wasm-tools smith`, run on Pendulum and on wasmtime (through its C
API), comparing the outcome of loading and instantiation, the result or trap
class of every call, and a hash of all exported memories, globals and tables
after every call. Campaigns 1 to 3 ran the reference engine. Campaign 4 ran
the fast engine three ways: against wasmtime as before, and against the
reference engine, where the whole transcript must be identical, including
the number of steps every call took.

| Run | Engine | Modules compared | Calls compared | Instructions executed | Divergences | Not compared | CPU-hours |
|---|---|---:|---:|---:|---:|---:|---:|
| Campaign 1 (generator revision 1) [10] | reference | 14,981 | 222,267 | not recorded | 0 | 19 | 2.09 |
| Campaign 2 (revision 2) [11] | reference | 20,480 | 302,574 | not recorded | 0 | 0 | 0.50 |
| Campaign 3 (revision 3) [11] | reference | 11,472 | 168,477 | 1,213,254,676 | 0 | 0 | 0.30 |
| Campaign 4 (revision 4) [15] | fast | 55,824 | 815,236 | 5,986,169,171 | 0 | 0 | 2.00 |

Campaign 4 against the reference engine: **55,824 of 55,824 modules with
identical transcripts and step counts** [15]. Against wasmtime, over all four
campaigns: 102,757 modules, 1,508,554 calls, 4.89 CPU-hours, **no divergence
found**. In campaign 4, 200,907 of 825,195 calls returned normally and the
rest trapped; 744 modules ended in stack exhaustion on one engine, where the
limit is implementation-defined, and are compared up to that point. Zero is a
statement about this generator and this budget, not a proof, and the
generator needed three corrections on the way:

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

The spec suite catches each of the first three (4 to 74 failing commands on
the fast engine) and the step miscount (35 files differ in step count while
every command passes). It does **not** catch the signedness bug: all 115,233
commands pass with it switched on, because the suite tests comparisons by
their value, never by branching on them. The fuzzer's `min` result is luck
either way: in 1,500 generated modules `f32.min`/`f64.min` execute 20 times.

Why `i32.load16_s` was never found before revision 4 was measured rather than
guessed [13]: with revision 3, in 1,242 generated modules that ran to
completion the instruction executed 73,472 times, and the loaded value had
its top bit set, the only case in which the planted bug changes anything, 0
times. With revision 4's memory fill it is 20,009 times of 80,141, in 8
modules. Differential fuzzing with random modules and a hand-written
conformance suite cover different things, in both directions.

### Spec conformance

Over the whole of both pinned suites. A "command" is one module, assertion or action of a `.wast` script.
Tier A is run under WebAssembly 2.0 rules, Tier B under 3.0 rules. The table
is the same for the reference engine and for all seven configurations of the
fast engine that the tools can select (three dispatch forms, each with and
without fused instructions, and `fast` itself) [16]. Each fast configuration
also reproduces the reference engine's step count on every file: 406 of 406
files, 93,083,205 steps.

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
4. `["wg-3.0"].skipped_by_category`, keys `proposal:function-references`, `proposal:gc`, `proposal:relaxed-simd`
5. `["wg-3.0"].by_directory`
6. `["wg-2.0"].by_directory`
7. `reports/real_programs.json` (reference engine) and `reports/real_programs.fast.json` (fast engine): `summary.identical_to_wasmtime`, `summary.invocations`, `summary.by_program`; each invocation's hashes are under `invocations`. The table is the fast engine's run, which is also what the reference engine's run shows
8. `reports/real_programs.json`: `invocations[*].pendulum.seconds_incidental` and `.wasmtime.seconds_incidental`. One run on a shared laptop with other work in progress, outside the benchmark lock
9. `reports/wasi_testsuite.json`: `runtimes.<name>.preview1`, `.preview1_by_language`, `.preview1_failing_tests`
10. `reports/fuzz.json`: `runs["campaign-1"]` (`modules_executed_on_both_engines`, `calls_compared`, `divergences`, `crashes_and_timeouts`, `cpu_hours`, `note`)
11. `reports/fuzz.json`: `runs["campaign-2"]`, `runs["campaign-3"]` (also `pendulum_instructions_executed` and `how_calls_ended_on_pendulum`, which the earlier runs did not record)
12. `reports/fuzz.json`: `runs["planted:<bug>"]` (revision 2), `runs["planted-rev3:<bug>"]` and `runs["planted-rev4-fast:<bug>"]`: `.detected`, `.modules_until_detected`, `.seeds_tried`, and for revision 4 `.detected_by_the_wasmtime_comparison`, `.detected_by_the_engine_comparison`
13. `reports/fuzz_observability.json` (revision 3) and `reports/fuzz_observability_rev4.json`: `per_instruction` (`times_executed`, `times_observable`, `modules_where_observable`), `modules_counted`
14. `reports/real_programs.fast.json`: `summary.against_the_reference_engine`; per invocation `invocations[*].compared_with_reference_engine` (`steps`, `reference_steps`, `state_hash`, `reference_state_hash`) and `invocations[*].pendulum.stats`
15. `reports/fuzz.json`: `runs["campaign-4-fast"]`, including `.against_the_reference_engine`
16. `reports/conformance.json`: `engines.<name>.tiers.<tier>.totals` and `.step_comparison` for `fast`, `fast-switch`, `fast-switch-plain`, `fast-goto`, `fast-goto-plain`, `fast-tail`, `fast-tail-plain`

How to read these numbers honestly:

- A pass rate on the spec suite is the entry ticket for a WebAssembly engine,
  not an achievement, and this README shows a planted bug it cannot see. The
  claims this project is meant to be judged on are the real programs, the
  two engines agreeing step for step, speed against other interpreters, and
  time travel, which is **not yet built**.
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

- **WASI preview 1**: all 46 functions, on Windows and POSIX, sandboxed to
  pre-opened directories. `..`, absolute paths, symbolic links and (on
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
                      driver: host calls, fuel; later record / replay / checkpoints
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

- **It is an interpreter, and not the fastest one.** The Performance section
  has the numbers, including the engines that beat it. What was left undone
  in the fast engine is listed at the end of [docs/DESIGN.md](docs/DESIGN.md).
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
- The fuzzer generates no exception-handling code, so exceptions on the fast
  engine rest on the spec suite, unit tests and the Lua programs. It did not
  find the planted `min` bug in its last control, and found the planted
  signedness bug only after 12,285 modules.
- **Compilers.** Built and tested locally with GCC 16 on Windows only,
  including the switch-only build that stands in for MSVC. MSVC itself has
  never compiled it. The tail-call dispatch was compiled for WebAssembly with
  wasi-sdk's Clang and `-mtail-call` (an object file, never run); there is no
  Emscripten build yet. CI on Linux (GCC; Clang with ASan and UBSan; the WASI
  suite) was green for the milestone 2 code; the milestone 3 code, with the
  new CI steps for the fast engine, had not been through CI when this was
  written.
- Every number here was measured on one shared laptop.

## Repository map

| Path | Contents |
|---|---|
| `src/wasm` | types, the instruction table (`opcodes.def`), decoder, validator |
| `src/runtime` | store, linker, thread, reference interpreter (`interp.cpp`), fast interpreter (`fast_*.cpp`, `fast_ops.*`), numeric and SIMD semantics, driver |
| `src/wasi` | WASI preview 1 and the host filesystem backends |
| `tools/pendulum` | the command-line tool |
| `tools/spectest` | the spec-script runner used by the harness |
| `tools/fuzz` | the two transcript programs of the differential fuzzer, and the libFuzzer entry point |
| `scripts` | fetch scripts and the harnesses (`conformance.py`, `wasi_testsuite.py`, `real_programs.py`, `fuzz.py`, `bench.py`) |
| `bench` | the benchmark set, procedure and targets, fixed before the fast engine was written |
| `conformance` | pins, the skip list, the WASI adapter, the real-program manifest and fixtures |
| `tests` | unit tests (`ctest`) |
| `reports` | machine-written results |
| `docs` | design, build log |

## Licence

MIT. No third-party code is vendored; see [THIRD_PARTY.md](THIRD_PARTY.md) for
the external tools and test suites used.
