# Pendulum

A WebAssembly runtime written from scratch in C++20, designed so that a
running program can be stopped at any instruction, checkpointed, and stepped
**backwards**. Named for what it should eventually do with time.

> **How this was built.** This project is being built by its owner directing AI
> coding agents; the code was not typed by hand. What stands behind it is
> outside verification: the official WebAssembly spec test suites at pinned
> commits, with every number below reproducible by a script in this repository
> and traceable to a file in `reports/`.

> **Status: milestone 1 of 5.** What exists today is the decoder, validator,
> linker, a reference interpreter and the conformance harness. There is no
> WASI, no fast engine, no record/replay and no debugger yet; those are
> milestones 2 to 5 and are designed in [docs/DESIGN.md](docs/DESIGN.md). Do not
> read the feature list of the finished product into this README.

## Quickstart

Requirements: a C++20 compiler (GCC 13+ or Clang 16+), CMake 3.20+, Ninja,
Python 3.9+, git, and [`wasm-tools`](https://github.com/bytecodealliance/wasm-tools)
1.263.0 on `PATH` for the conformance run.

```sh
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build -j4
ctest --test-dir build                      # unit tests

python scripts/fetch_spec.py                # clone the two pinned spec suites
python scripts/conformance.py --runner build/pendulum-spectest
                                            # run all 119,205 commands, write reports/conformance.json

build/pendulum validate module.wasm
build/pendulum inspect --code module.wasm   # the pre-decoded code with resolved branches
build/pendulum run module.wasm --invoke fib 20
```

Set `PENDULUM_DATA` to choose where the suites are kept (default `./.data`).

## Results

Spec conformance of the **reference engine**, over the whole of both pinned
suites. A "command" is one module, assertion or action of a `.wast` script.
Tier A is run under WebAssembly 2.0 rules, Tier B under 3.0 rules.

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

How to read these numbers honestly:

- A pass rate on the spec suite is the entry ticket for a WebAssembly engine,
  not an achievement. The claims this project is meant to be judged on (real
  programs, speed against other interpreters, time travel, differential
  fuzzing) belong to later milestones and are **not yet made**.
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
- Negative controls: three deliberately planted engine bugs, each switched on
  in a test build, are each reported as failures by the harness
  (`python scripts/conformance.py ... --runner-arg=--plant --runner-arg=min-zero-sign --expect-failures`).

## What is implemented

- **Decoder** for the binary format, with every "malformed" check.
- **Validator** implementing the specification's algorithm. It also emits the
  code the engine runs: one 16-byte pre-decoded instruction per source
  instruction, with every branch resolved to a target and a stack height.
- **Linking and instantiation** across modules, with host functions.
- **Reference interpreter** for all of WebAssembly 2.0 including fixed-width
  SIMD, plus from 3.0: tail calls, extended constant expressions, multiple
  memories, 64-bit memories and tables, and exception handling.
- **Limits**: call depth, value-stack size, memory pages, table size and a
  step budget ("fuel"). Runaway recursion ends in a trap, not a host stack
  overflow, because no WebAssembly call uses the host stack.
- **Conformance harness** and a CI workflow (GCC release; Clang with ASan and
  UBSan).

## Architecture in one picture

```
 bytes --decode--> Module --validate + emit--> pre-decoded code
                                                   |
            Store (memories, tables, globals, functions; index-addressed)
            Thread (one slot stack, plain-data frames, step counter)
                                                   |
                 run(thread, step_limit) -> Finished | Trapped | Paused | HostCall
                                                   |
                      driver: host calls, fuel; later record / replay / checkpoints
```

The state of a running program is two plain-data structures, and every point
in an execution has a number: the count of instructions completed. A test in
this repository already pauses a computation at every step, copies the thread
state out, restores it into a fresh thread and finishes with the same answer.
The reasons for each choice, and the alternatives rejected, are in
[docs/DESIGN.md](docs/DESIGN.md).

## Limitations

- No WASI yet, so real programs cannot run; `pendulum run` can only call an
  export with numeric arguments.
- One engine only (the reference interpreter), and it has not been
  benchmarked. Expect it to be several times slower than tuned interpreters.
- Not implemented from WebAssembly 3.0: typed function references, GC,
  relaxed SIMD. No threads, no component model, no text format.
- Exception objects captured by `catch_ref` are never reclaimed.
- A linear memory is one `realloc`ed block: growing can move it, and a module
  that declares a multi-gigabyte minimum makes the host try to allocate it
  (bounded by `StoreLimits::max_memory_pages`).
- The CI workflow has not been run yet; Clang, Linux, ASan and MSVC builds are
  unverified. Locally the suite passes with GCC 16.2 on Windows, in a release
  build and under trap-mode UBSan.
- Every number above was measured on one laptop.

## Repository map

| Path | Contents |
|---|---|
| `src/wasm` | types, the instruction table (`opcodes.def`), decoder, validator |
| `src/runtime` | store, linker, thread, reference interpreter, numeric and SIMD semantics, driver |
| `tools/pendulum` | the command-line tool |
| `tools/spectest` | the spec-script runner used by the harness |
| `scripts` | `fetch_spec.py`, `conformance.py` |
| `conformance` | pins and the skip list |
| `tests` | unit tests (`ctest`) |
| `reports` | machine-written results |
| `docs` | design, build log |

## Licence

MIT. No third-party code is vendored; see [THIRD_PARTY.md](THIRD_PARTY.md) for
the external tools and test suites used.
