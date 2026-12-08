# Pendulum design

This document was written before the interpreter and is kept current as the
code changes. It covers the whole system across all five milestones, because
the main risk of this project is a late rewrite of the core. Each section says
which milestone implements it; "(planned)" marks anything not yet in the tree.

## 1. Goals and non-goals

Goals, in priority order:

1. **Correct.** Full WebAssembly 2.0 including fixed-width SIMD, then the 3.0
   proposals in the order tail calls, extended constants, multi-memory,
   memory64, exception handling, typed function references. Exact float
   semantics, exact validation, exact trap conditions.
2. **Deterministic and rewindable.** Every point of an execution has a number
   (the step count). Any engine configuration, given the same module and the
   same inputs, is in the same state at the same step. That property is what
   record/replay, checkpoints, reverse execution and differential testing are
   all built on.
3. **Safe against hostile modules.** A module can produce a trap or an error,
   never a host crash, a host stack overflow or unbounded host memory use.
4. **Fast for an interpreter**, measured against wasm3, WAMR and wasmi.
5. **Portable.** GCC, Clang, MSVC and Emscripten; Windows, Linux and the browser.

Non-goals: a JIT, the component model and WASI preview 2, threads, a text
format parser, garbage-collected types (unless everything else is finished).

## 2. The shape of the system

```
 .wasm bytes
     |  decode (src/wasm/decoder)            malformed -> error
     v
  Module  (immutable, shareable)
     |  validate (src/wasm/validator)        invalid -> error
     |    the validator is the only abstract interpreter of the stack
     |    machine; it also emits the pre-decoded code the engines run
     v
  Module + Code per function
     |  instantiate / link (src/runtime/store, linker)   unlinkable -> error
     v
  Store: memories, tables, globals, functions, instances   <- mutable state #1
  Thread: slot stack + frame stack + step counter           <- mutable state #2
     |
     |  run(thread, step_limit) -> Finished | Trapped | Paused | HostCall
     v
  driver (src/runtime/exec): services host calls, enforces fuel,
  and later records / replays / checkpoints (M4)
```

Two engines implement `run` over the *same* state:

- the **reference engine** (M1, `src/runtime/interp.cpp`): a `switch` over the
  pre-decoded instruction array. Kept forever as the oracle and as the engine
  that can stop at any step;
- the **fast engine** (M3, `src/runtime/fast_*.cpp`): translates a function once, on first call,
  into register-style internal code and runs it with threaded dispatch.

## 3. Execution state: the decision everything else depends on

### 3.1 What the state is

All mutable state of a running program lives in exactly two places.

**The store** owns every memory, table, global, function instance, tag and
module instance, in vectors. Everything refers to everything else by index
(a "store address"), never by pointer, so the store can be serialised and
restored without fixing anything up.

**A thread** is the state of one activation chain:

```
slots   : uint64_t[]   one contiguous value stack for all frames
frames  : Frame[]      Frame { func, pc, base }   (three 32-bit integers)
sp      : index of the first free slot
steps   : uint64_t     instructions completed so far
```

A frame's slots are `[parameters][other locals][operands]`, starting at
`base`. A callee's frame starts at the caller's first argument slot, so
arguments become the callee's first locals without copying, and results are
written back to the same place on return.

Rules that make this state *canonical*, i.e. comparable across engines:

- Every value takes one 64-bit slot, except `v128`, which takes two (low half
  first). `i32` and `f32` are stored zero-extended. Floats are stored as bit
  patterns and are only ever turned into host floats inside an arithmetic
  operator.
- References are integers: 0 is null, a function reference is its store
  address plus one, an external reference is the host's 64-bit handle plus one.
  All-zero is therefore the correct default for every local.
- Nothing above `sp` is part of the state.
- `pc` is an index into the function's instruction sequence in source order,
  so it means the same thing in every engine.

**No WebAssembly call ever uses the host C++ stack.** A call pushes a `Frame`;
the run loop is flat. That gives three things at once: a hostile module cannot
overflow the host stack, call depth is an exact and portable limit, and the
whole activation chain is plain data that can be copied.

### 3.2 Why this representation

Alternatives considered:

- *Recursive C++ interpreter (one host frame per wasm frame).* The simplest
  to write, and the usual first version. Rejected: the activation chain would
  live on the host stack where it cannot be snapshotted or bounded portably
  (stack-overflow recovery differs on Windows, POSIX and in the browser).
- *Tagged values (`struct { type; union }`).* Easier to debug. Rejected:
  doubles memory traffic and gives the two engines different natural layouts.
  Validation already guarantees types, so tags carry no information at run
  time. The debugger gets types from the validator's per-function metadata.
- *A separate label/control stack per frame.* The textbook stack machine
  keeps one. Rejected: it is extra state to snapshot and it is unnecessary,
  because validation knows the operand height at every branch. Each branch is
  resolved once to `(target pc, result slots, height to unwind to)`.
- *Interpreting the original bytes in place with a side table* (Titzer, "A
  fast in-place interpreter for WebAssembly", 2022). Attractive for memory
  use, and it influenced the "validator resolves all control flow" decision.
  Rejected for the reference engine because LEB decoding in the hot loop and
  keeping a side-table cursor in lockstep with `pc` are both subtle, and the
  reference engine exists to be obviously right. The cost is memory: 16 bytes
  per instruction (section 12 lists this as a known risk for 30 MB modules).

### 3.3 Checkpoints (M4)

A checkpoint is the canonical state at one step, stored so that the memories
cost only what changed:

    steps, input-log cursor
    thread: slots[0..sp), frames
    every global, every table (whole), every exception object
    per instance: which element and data segments have been dropped
    per memory: its size, and a copy of every 4 KiB page written since the
                previous checkpoint

- **Dirty pages.** Every guest-visible write already gets its pointer from
  one function per memory (`Memory::write_ptr`, section 8). With tracking on,
  that function also marks the 4 KiB pages the write touches in a byte map.
  Taking a checkpoint copies the marked pages and clears the map. The first
  checkpoint, taken before the first step, copies every page that is not
  zero, so that "the page as it was at checkpoint k" always has an answer:
  the newest copy at or before k, or zero.
- **Restoring checkpoint k** from wherever the execution is now: the thread,
  globals, tables and the rest are copied back whole. For memory, only pages
  written after k can differ from their state at k; those are exactly the
  pages in the page sets of checkpoints k+1 onwards plus the pages marked now.
  Each is rewritten from its newest copy at or before k. A per-page list of
  the checkpoints holding a copy makes that lookup a binary search.
- **Memory size.** A memory only grows, but a restore can go back to before a
  `memory.grow`. `Memory::restore_pages` shrinks the logical size, returns the
  pages to the store's budget and zeroes the part given up, so that growing
  again finds zeroes as the specification requires.
- **Why a software write barrier** and not `mprotect`/`GetWriteWatch`: it is
  identical on Windows, Linux and in the browser, and the same hook answers
  watchpoints and "last write to this address". Its cost is measured (the
  recording overhead in `reports/timetravel_overhead.json`), not assumed.
- **Where.** Checkpoints are only taken at canonical points (section 4.3):
  the session runs the engine with `step_limit` set to the next checkpoint's
  step, and both engines stop exactly there. A checkpoint is therefore
  engine-neutral.
- **No host state in a checkpoint.** The brief lists host-side WASI state
  among the things to snapshot. This design does not snapshot it, because it
  never needs restoring: going back in time always continues in replay mode
  (section 9.2), where host calls are answered from the log and the host is
  not touched. The log cursor is the host state. The cost of that choice is
  stated in section 9.3: a session cannot go back and then take a different
  path through the outside world.
- **Interval.** The interval is a number of steps, configurable
  (`--checkpoint-interval`); `reports/timetravel_overhead.json` has the
  measured trade-off between checkpoint memory and reverse-step latency at
  three settings.
- **Memory bound (M5).** Checkpoints have a budget
  (`SessionOptions::checkpoint_budget_bytes`, 256 MiB by default,
  `--checkpoint-budget MB`, 0 for none). When a new checkpoint takes the
  total over it, `Session::thin_checkpoints` drops checkpoints until the
  total is under seven eighths of the budget, so that thinning is not
  repeated at every checkpoint that follows. It drops the checkpoint with
  the smallest *gap over age*: the distance between its neighbours, divided
  by how far its predecessor lies behind the newest checkpoint. That keeps
  recent history dense and lets spacing grow with age, so reverse steps near
  the present stay short and jumps far back pay for a longer replay.
  `Session::drop_checkpoint` folds the dropped checkpoint's pages into its
  successor (where both have a page, the successor's copy is newer and
  wins), so the invariant above still holds: the newest copy at or before k
  is the page as it was at k. The first checkpoint, the newest, the one the
  current replay is based on and every pinned one (`snapshot`) are never
  dropped. That makes the budget a goal rather than a ceiling: when only
  those are left, thinning stops, and the first and the newest can each
  hold a full copy of memory. The cost was measured on the two workloads
  that store the most (`reports/timetravel_bound.json`): recording SQLite
  costs 1.32 times a plain run with the bound against 1.15 without, and a
  jump into thinned history replays up to 583 ms.

## 4. The step counter

### 4.1 Definition

`steps` is the number of WebAssembly instructions that have **completed**.
An instruction is one opcode of the original function body. Precisely:

- Every instruction that control reaches counts 1 when it completes, including
  `block`, `loop`, `if`, `else`, `end` and `nop`.
- A taken branch to a `block` or `if` label continues at the instruction after
  that construct's `end`; the `end` is not reached and does not count.
- A taken branch to a `loop` label continues at the `loop` instruction, which
  counts again on every iteration.
- A branch to the function's own label continues at the function's final
  `end`, which then counts and returns.
- `if` with a false condition continues after the `else` (or after the `end`
  when there is no `else`). An `else` that is reached by falling out of the
  "then" arm counts 1 and continues after the `end`.
- A `call` counts 1 (pushing the frame); the callee's instructions count as
  they run. A call to a host function counts 1 and the host's work counts 0.
- An instruction that traps has not completed. A trap "at step N" means N
  instructions completed and the next one trapped.
- A `throw` or `throw_ref` that is caught counts 1 (control reached the
  handler). One that nothing catches is a trap like any other: it has not
  completed and nothing is unwound.
- Constant expressions evaluated during instantiation count 0.

So `(steps)` alone names a point in an execution, and "the state at step N" is
well defined: the state after exactly N instructions.

Alternative considered: counting only control transfers (rr identifies a
point by a retired-branch count plus the program counter). That would let the
fast engine count less often, but every position would need a `(count, pc,
depth)` triple and "run to step N" would need a search. One integer is simpler
to reason about, to log against and to test, and section 4.3 shows the fast
engine can still count cheaply.

### 4.2 One limit check for everything

`run(thread, step_limit)` stops with `Paused` when `steps == step_limit`,
before executing the next instruction. That one comparison implements:

- fuel (a budget for untrusted code): `step_limit = steps + fuel`;
- "run to step N" for replay and reverse execution;
- the checkpoint interval;
- time slices in the browser, so the worker can yield to its event loop.

### 4.3 How the fast engine keeps the same count (M3)

The fast engine does not count per instruction. Its translator cuts each
function into **segments**: straight-line runs of source instructions. A
segment ends at every branch (taken or not), every label a branch can reach,
every call (direct, indirect or host), every `return`, and before and after
every instruction the fast engine leaves to the reference engine. The *last*
internal instruction of a segment, which is the branch, call or return
itself, adds the segment's source-instruction count to the step counter; a
segment that simply runs into a label ends in a `Charge` instruction that
does only that.

Rules the fast engine obeys, and the test that holds it to each:

1. **Canonical points.** At every segment head the thread is in exactly the
   canonical state of section 3.1: every live operand is in its own stack
   slot in canonical form, `steps` is exact, and the position is a source
   instruction index. Inside a segment the translator is free.
   (`fast_engine_stops_on_every_step_in_the_reference_engines_state` compares
   slots, frames, steps and memory with the reference engine at thousands of
   stopping points, for every dispatch variant, with and without fusion.)
2. **Never overshoot.** The engine checks the step limit only where control
   goes backwards or changes frame: on a taken branch, a call and a return.
   Between two checks it can only move forwards inside one function, so it
   completes at most as many steps as that function has instructions. The
   driver therefore keeps the fast engine `slack` steps away from the limit,
   where `slack` is the length of the longest function translated so far, and
   lets the reference engine take the remaining steps one by one. A run stops
   on the exact step whichever engine ran most of it. With no step limit the
   check never fires.
3. **Exact counts at traps.** For every internal instruction the translator
   records the source instruction it implements and the first source
   instruction of its segment. On a trap, their difference is added to the
   count: the steps the segment had completed, which no terminator had
   charged yet. (`fast_engine_traps_at_the_reference_engines_position`.)
4. **Host calls are boundaries**, because the input log is keyed by step.
5. **Limits are defined on canonical state** (section 7), so every engine
   traps at the same step.

One thing is deliberately *not* canonical: after a trap, the operand slots of
the trapping frame. An operand that was still "in" a local when the trap
happened was never copied to its stack slot. Frames, positions, locals,
memories, globals, tables and the step count are exact; `hash_state` must not
be given a thread that trapped on the fast engine. Milestone 4's answer to
"show me the operand stack at the trap" is to replay to that step on the
reference engine, which it has to be able to do anyway.

How this differs from the plan written in milestone 1: the plan charged a
segment at its head and refused to enter a segment that would pass the limit.
That needs one extra dispatched instruction per basic block, in every loop
iteration. Charging at the end costs an addition inside an instruction that
is executed anyway, and the slack rule gives the same exactness.

The oracle for all of this is the step count itself. `scripts/conformance.py`
compares the step total of every spec file with the reference engine's and
fails on any difference; the fuzzer compares the step count of every call;
`scripts/real_programs.py` compares the step count and a hash of the final
state of every real-program invocation, with the program's clock, entropy and
file metadata fixed (`pendulum run --deterministic`) so that nothing but the
engine differs. Two planted bugs that exist only in the fast engine check the
checkers: one produces wrong results, the other a right result in the wrong
number of steps, which nothing but the step comparison can see.

## 5. Decoder (M1)

`src/wasm/decoder.cpp` turns bytes into a `Module`: types, imports, function
declarations, tables, memories, globals, exports, start, element and data
segments, the code section as byte ranges, and the name section if present.

- It checks everything the spec calls *malformed*: section order and sizes,
  LEB128 length and padding bits, UTF-8 in names, reserved bytes, counts that
  disagree between sections.
- Errors are C++ exceptions (`DecodeError`) inside the decoder and validator,
  caught at the API boundary and returned as a value. Decoding is a cold path
  with hundreds of failure sites; exceptions keep it readable and make it
  impossible to forget a check in a loop driven by an attacker-chosen count.
  The execution path never throws (section 6.3).
- Vector lengths are never trusted for allocation: a count is checked against
  the bytes remaining before anything is reserved.
- One table, `src/wasm/opcodes.def`, lists every instruction once: name,
  encoding, immediate kind and, for simple instructions, the stack signature.
  The decoder, validator, interpreter and disassembler are all driven by it.
- A `Features` value selects the language level. The spec suites are run at
  the level they were written for: Tier A under 2.0 rules (where, for example,
  two memories are invalid and `return_call` is not an opcode), Tier B under
  3.0 rules with every proposal this build implements switched on: tail
  calls, extended constants, multi-memory, memory64, exception handling and
  table initialiser expressions.

## 6. Validator and code emission (M1)

`src/wasm/validator.cpp` implements the algorithm from the spec appendix: a
stack of operand types with a bottom type for unreachable code, and a stack of
control frames.

It has a second job. Because it already knows the operand height at every
instruction, it emits the function's **pre-decoded code** as it validates:

```
struct Instr { uint16_t op; uint8_t x; uint8_t y; uint32_t a; uint64_t b; };   // 16 bytes
```

one `Instr` per source instruction, in source order, with

- every branch resolved to `(target index, slots carried, height to unwind to)`;
- every local resolved to a slot offset and width;
- `drop` and `select` resolved to slot widths;
- `max_slots`, the frame's maximum extent, so a call needs one stack check;
- for exception handling, a per-function handler table (protected
  instruction range, clauses, target), so `throw` needs no run-time handler
  stack: it walks the frame stack looking each frame's current instruction up
  in that table. The search is read-only and unwinding happens only once a
  handler is found. A plain `catch` receives the values directly; only
  `catch_ref`/`catch_all_ref` allocate an exception object in the store.

Why emit from the validator rather than in a separate pass: the stack
simulation is the hard part and should exist once. A second pass would need
its own copy of the typing rules for unreachable code, and the two could
disagree. Production single-pass compilers (V8 Liftoff, wasmi) are structured
the same way.

The fast translator in M3 will be a second emitter driven by the same
validation pass, run lazily per function on first call. Pre-decoded code for
the reference engine can be made lazy in the same way if memory requires it.

### 6.3 Reference engine (M1)

`run` is a loop: check `steps == step_limit`, fetch `code[pc]`, `switch`.
Traps are a return value. Numeric semantics live in `src/runtime/numeric.h`
and `simd.h` as small pure functions that are unit-tested on their own.

Float rules:

- Built with `-ffp-contract=off` and without any fast-math flag. Arithmetic
  uses the host's IEEE 754 binary32/binary64 in round-to-nearest-even.
- **NaN policy.** The spec lets an arithmetic operator return any NaN from an
  allowed set. Pendulum always returns the canonical NaN with the sign bit
  clear (`0x7fc00000` / `0x7ff8000000000000`) from every operator the spec
  calls arithmetic (add, sub, mul, div, sqrt, min, max, ceil, floor, trunc,
  nearest, promote, demote and their SIMD forms). `neg`, `abs`, `copysign`,
  `reinterpret`, loads, stores and constants are bit-exact as required. This
  is a legal choice everywhere, and it makes results independent of the host
  CPU (x86 produces a negative default NaN, ARM and wasm hosts a positive
  one), so state hashes and recordings are portable across builds. Cost: one
  self-comparison per float operator. That cost was never measured on its
own: no build without the canonicalisation exists to compare against, and
the benchmarks (README, Performance) time the engine with it.
- `min`/`max`, `nearest`, and every float-to-integer conversion are written
  out explicitly with range checks before the cast, because the C++ cast is
  undefined out of range.

## 6a. Fast engine (M3)

`src/runtime/fast_translate.cpp`, `fast_run.cpp`, `fast_ops.def`,
`fast_ops.inc`. The reference engine stays the definition of behaviour; the
fast engine is checked against it, never the other way round.

**Code form.** 16 bytes per internal instruction: a 64-bit `op` (an opcode
number for switch dispatch, a handler address for threaded dispatch) and four
16-bit fields that are frame slot numbers or immediates. It is a *register*
form over the same frame the reference engine uses: `i32.add` is
`fp[a] = fp[b] + fp[c]`, where `b` and `c` may be locals. There is no second
register file to keep in step with the canonical one, which is the point:
between segments nothing has to be converted.

**Translation**, one forward pass per function, on first call. The translator
keeps a picture of the operand stack in which each slot is *in place*, *a
local* (the value is still in that local's slot) or *a constant*. An
instruction reads each operand from wherever the picture says it is:

- `local.get` emits nothing;
- a constant on the right of an integer operation becomes an immediate form
  (`i32.add` + `i32.const` is one instruction);
- an i32 comparison followed by `br_if` or `if` becomes one
  compare-and-branch;
- a result that the next instruction stores with `local.set` is written to
  the local directly, and likewise a single function result to slot 0.

The picture is flushed (every pending value written to its own slot)
wherever control can leave or join. The cases that make this subtle, each
covered by a unit test: a local overwritten while an older operand still
names it (the older operand is copied out first, and the direct write is then
not used, since the copy must read the old value); results that land on the
locals they are read from (`swap`); a conditional branch that carries values
past other operands (the moves are placed on the taken path only); and
`br_table` whose targets need different moves (left to the reference engine).

The translator never derives stack heights from types. The validator records
the operand height before every instruction (`Code::heights`), and the
translator starts every segment from that number and follows only the fixed
stack effect of the instructions it handles. If its own count ever disagrees
with the validator's at a label, the function is marked unusable and runs on
the reference engine; no real program has triggered this.

**What is native.** Control flow, calls, locals, one-slot globals and
`select`, every integer and float operation of WebAssembly 1.0 plus sign
extension and saturating truncation, and loads and stores on memory 0 with
32-bit addresses. Everything else (SIMD, bulk memory, tables, references,
exceptions, memory64, multi-memory, `memory.size`/`grow`) is a `Fallback`
instruction: the engine writes the thread back and calls the reference engine
for exactly those source instructions, in place. Each fallback costs a call
into the reference engine's loop, so SIMD-heavy code is no faster than on the
reference engine (not measured separately; no benchmark in the set is SIMD
code). A function whose frame needs more than 65,535 slots runs
entirely on the reference engine. `pendulum run --stats` reports how many
source instructions were left to the reference engine.

**Dispatch.** The handlers are written once (`fast_ops.inc`) and compiled
three ways: as the cases of a `switch` (every compiler, and the only form on
MSVC), as labels reached by computed `goto` (GCC, Clang), and as functions
chained by guaranteed tail calls (`[[clang::musttail]]`/`[[gnu::musttail]]`;
under Emscripten only with `-mtail-call`). All three are in one binary where
the compiler allows and are selected at run time, which is how the ablation
measures them. `-DPENDULUM_PORTABLE_DISPATCH_ONLY=ON` builds what MSVC would.

**Measured** (`reports/ablation.json`, CoreMark and the SQLite workload,
times the reference engine): the register form with per-segment step
counting, still dispatched by a `switch`, 2.65 and 2.82; with fusion, 4.09
and 4.21; with computed goto, 4.86 and 4.98; with tail calls instead, 4.58
and 4.83. Against other interpreters on the whole set
(`reports/benchmarks.json`) the fast engine is behind wasmi (0.73 of its
speed) and wasm3 (0.87), ahead of WAMR's fast interpreter (1.12) and
wasmtime's Pulley (2.24).

**Hand-over.** Frames hold source positions, never internal code addresses,
so any engine can continue any frame. A return finds the caller's internal
position through `entry_of[source pc]`; if the caller is not at a segment
head (it was paused mid-segment earlier) or is not translatable, the fast
engine stops and the driver (`run_engine`) continues on the reference engine
until a head is reached. Memory writes go through `Memory::write_ptr`, the
same single hook the reference engine uses.

## 7. Limits and hostile modules (M1 core, M2 completes)

All limits are defined on canonical state, never on host bytes or host
behaviour, so every engine traps at the same step:

| Limit (`StoreLimits`) | Default | Enforced |
|---|---|---|
| call depth (frames) | 65,536 | at each call; trap "call stack exhausted" |
| value stack (slots) | 1,048,576 | at each call, using the callee's `max_slots` |
| pages per memory | 65,536 (4 GiB) | in `memory.grow` and instantiation |
| pages, all memories | 262,144 (16 GiB) | same places; a store-wide budget |
| elements per table | 10,000,000 | in `table.grow` and instantiation |
| elements, all tables | 20,000,000 | same places |
| memories / tables in the store | 1,024 / 4,096 | at instantiation |
| live exception objects | 1,048,576 | when `catch_ref` creates one; trap "resource limit exceeded" |
| nested host re-entry | 64 | in `invoke` |
| steps (fuel) | unlimited | `step_limit`, also for the start function |

Per-object caps alone do not bound a hostile module (it can declare many
memories), hence the store-wide budgets. `memory.grow` and `table.grow`
succeed or fail by these limits and the declared maximum only; if the host
cannot provide what the limits allow, the grow returns -1 (in M4 that result is
an input-log entry, since it is non-determinism from the host). No allocation
on an execution path lets `std::bad_alloc` escape. Decoder limits (locals per
function, vector counts against the bytes remaining) bound host memory use
during loading. The hostile-module corpus in `tests/test_hostile.cpp` has one
test per way of exhausting something.

## 8. Store, instances, linking (M1)

- `Store` holds `funcs`, `memories`, `tables`, `globals`, `tags`, `instances`.
  An `Instance` holds index vectors mapping its module's index spaces to store
  addresses.
- **Function types are interned store-wide.** `call_indirect` and import
  matching compare two integers.
- `Linker` maps `(module name, field name)` to an extern and resolves imports.
  Host functions are registered there.
- Instantiation follows the spec order: check imports, allocate, evaluate
  global initialisers and element expressions, run active element segments,
  active data segments, then the start function. **A failed instantiation is
  never rolled back**: writes made by earlier segments persist and functions
  already placed in a shared table stay callable, as the spec requires. The
  store owns every instance until the store is destroyed.
- `Memory` is the only way to reach guest memory. Reads and writes are
  bounds-checked with 64-bit arithmetic (`addr + offset + size` cannot wrap),
  and every write obtains its pointer from `Memory::write_ptr`, the single
  place where M4 adds dirty-page marking and watchpoints.
- A memory **reserves** its maximum size (the declared maximum, or the
  store's per-memory cap) as inaccessible address space and **commits** ranges
  as it grows (`src/base/vmem.cpp`: `VirtualAlloc`, or `mmap` + `mprotect`).
  The base pointer therefore never moves, which the fast engine relies on, and
  a 4 GiB maximum costs nothing until pages are used. Where address space
  cannot be reserved (32-bit hosts, Emscripten, or after too many
  reservations) the memory falls back to a heap block that may move;
  `Memory::stable_base()` says which.

## 9. Host calls, record and replay

### 9.1 One choke point (M1)

The engine never calls a host function itself. When a `call` targets a host
function, `run` returns `HostCall` with the arguments on top of the slot stack.
The **driver** (`src/runtime/exec.cpp`) invokes the host function, writes the
results over the arguments, counts the step, and resumes. Consequences:

- there is exactly one place where the outside world enters an execution;
- replay (M4) is a different driver: it does not call the host function, it
  pops the next input-log entry and applies it;
- the engines stay free of host-call plumbing.

Re-entrancy: a host function may call back into WebAssembly through the API.
That runs a nested thread, bounded by a nesting limit. A program that does
this cannot be recorded, because the nested activation lives partly on the
host stack. WASI never re-enters, so every WASI program is recordable.

### 9.2 Input log and replay (M4)

A log entry is one completed host call:

    step                       the step count when the call was made
    host function              which import, checked on replay
    outcome                    results | trap | "ended the program" + exit code
    memory writes              (memory, address, bytes) for every range the
                               host function wrote, as the bytes stood when
                               the call returned

Recording a host call's *effect on guest state* rather than its meaning
(clock, random, read) keeps the log independent of WASI. The host's writes are
found by the same hook that tracks dirty pages: while a host function runs,
`Memory::write_ptr` also notes each range it hands out. Arguments and
environment variables need no special entry: the program fetches them with
host calls like everything else.

**Replay** is a second way of servicing `HostCall`: it does not call the host
function. It checks that the step count and the function are the ones the
next entry names (if not, the replay has diverged, and says at which step),
applies the entry's memory writes through `write_ptr`, writes the results and
counts the step, exactly as the live driver does. Nothing outside the store
is touched, so a recording replays without the files it read, at any time, on
either engine. Output is suppressed with everything else: a replay prints
nothing the program printed. (The bytes are still in the program's memory at
each `fd_write`, which is where a later "show me the output so far" would
read them.)

What cannot be recorded: a host function that calls back into WebAssembly, or
that changes a global, a table or a memory's size. WASI does none of these.
The recorder refuses the first (the nested activation lives partly on the
host stack); the others would show up as a replay divergence.

A log can be saved to a file and replayed later (`pendulum run --record`,
`pendulum run --replay`); the file carries a checksum of the module's bytes
and replay refuses another module.

### 9.3 Going backwards (M4)

A **session** (`src/debug/session.*`) owns a store, a thread, an input log
and a list of checkpoints, and moves one execution forwards and backwards.
Every position is a step count.

- **run to step N**, N ahead: run the engine with `step_limit = N`, taking
  checkpoints on the way. Past the end of the log the session is *live*: host
  calls really happen and are appended to the log. Before the end of the log
  it is *replaying*.
- **run to step N**, N behind: restore the newest checkpoint at or before N
  and run forward from it in replay mode. `reverse-step k` is "run to
  now - k".
- **reverse-continue**, **reverse-next**, **reverse-finish** and **last write
  to an address** are one search with different predicates. Walk the
  checkpoint intervals backwards from the current position; in each, replay
  forward one instruction at a time on the reference engine, remembering the
  last step at which the predicate held (a breakpoint's position was reached,
  the call depth dropped to a level, a watched range was written); stop at
  the first interval that has one and go to that step. For "last write", an
  interval whose checkpoint has no copy of the page containing the address
  cannot have written it and is skipped without being replayed, so the search
  costs one interval's replay per interval that touched the page, not the
  whole history.
- **Forward breakpoints** must not cost a check per instruction on programs
  that run billions of steps. A breakpoint at instruction p patches the
  first internal instruction of the fast-engine segment containing p with a
  `Break` instruction; the engine stops there (a canonical point), the
  session single-steps the reference engine through that segment looking for
  p, and the fast engine takes over again at the next segment head. Code
  without breakpoints runs at full speed. One more rule makes this sound:
  while breakpoints are declared, the driver never runs anything on the
  reference engine by itself (the last steps before a step limit, a function
  the fast engine cannot run, the rest of a segment a run was paused in). It
  returns to the session, which steps and looks. Without that rule a
  breakpoint near a checkpoint boundary was missed; see the build log.
- **Forward watchpoints** cost nothing until they fire. The write hook
  counts writes to the watched range. The session runs the fast engine one
  checkpoint interval at a time; if the count moved, it goes back to where
  that stretch began and steps forward to the first instruction that moved
  it. Going back to find something is the same operation as everything else
  here.
- **`next` and `finish`** put a temporary breakpoint on the position the
  frame in question returns to, and ignore it while the stack is deeper
  (recursion). Their reverse forms need "the last position at which the
  call depth was at most d". The engines keep the smallest depth they pass
  through (`Thread::min_depth`, updated on returns and unwinding), so an
  interval can be replayed at full speed to learn whether it contains such a
  position, and only one that does is stepped through.
- **The present.** After going back, the future is what was recorded. The
  session cannot go back and then make different host calls: that would need
  the host itself (files, descriptors, the terminal) to be restorable. When a
  replay reaches the end of the log it is at the present again, the host is
  where it was left, and execution continues live.

The correctness test is a property: for generated programs and random N and
k, `state(run to N, reverse k) == state(run to N-k from the start)`, compared
by `hash_state` and, on a sample, byte for byte. Two planted bugs are the
negative controls: a page whose write is not marked dirty, and a host call
whose memory writes are not logged.

### 9.4 The debugger (M4)

`pendulum debug program.wasm [args]` is a command interpreter over a session:
`break`, `delete`, `watch`, `continue`, `step`, `next`, `finish`, their
`reverse-` forms, `goto <step>`, `backtrace`, `locals`, `stack`, `x` (memory
dump), `last-write <address>`, `info`. Function names come from the
name section; locals have their declared types (the validator keeps them);
operand-stack slots are shown raw, because the engine keeps no types at run
time. It reads commands from a file or standard input and prints nothing
that depends on the machine, so a session is a test: a command file plus the
transcript it must produce. Tests run with `--deterministic` so the recording
itself is the same every time. DWARF line tables and a Debug Adapter Protocol
server are stretch goals and are not designed here.

## 10. WASI preview 1 (M2)

`src/wasi`: all 46 `wasi_snapshot_preview1` functions as a host module
registered through the `Linker`, of which six only return an error
(`sock_accept`, `sock_recv`, `sock_send`, `sock_shutdown`: no socket is ever
open; `fd_allocate`: `ENOTSUP`; `proc_raise`: `ENOSYS`). Four layers:

- `hostfs.h`: about fifteen filesystem primitives on absolute host paths and
  open files, with a Win32 backend and a POSIX backend. Nothing in this layer
  decides what a guest may reach.
- `WasiHost`: clocks, random bytes and sleeping, as a virtual interface. Tests
  substitute a fake; every other source of non-determinism is the filesystem.
- `WasiState`: the descriptor table, arguments, environment and exit status in
  one struct, so a checkpoint has one thing to capture.
- `Wasi`: the calls, marshalling, and **path resolution**.

Path resolution is where the sandbox lives. A guest path is relative to a
directory descriptor and is resolved one component at a time:

- `..` may not climb above the directory the path is relative to (not merely
  above the pre-open: `wasi-testsuite`'s `interesting_paths` checks this, and
  the first implementation got it wrong);
- absolute paths are refused;
- a symbolic link is read and its target spliced into the remaining path, at
  most 40 times, and an absolute target is refused, so links cannot leave the
  sandbox either;
- a component the host would interpret specially names nothing. On Windows
  that is anything containing `\`, `:`, a control character or a wildcard,
  ending in a dot or space, or naming a device (`NUL`, `COM1`, `nul.txt`).
  The Win32 API is then called with `\\?\` paths, which switch off its own
  normalisation, so the system uses exactly the components that were checked.

Guest memory is reached only through `GuestMemory`, which bounds-checks and
takes every write pointer from `Memory::write_ptr`. `proc_exit` is not a trap:
the host function sets `HostContext::exit`, the driver stops, and
`InvokeResult::exited` carries the code; the `call` to `proc_exit` does not
complete and is not a step.

Known limitations, chosen deliberately:

- Resolution is check-then-use, not atomic. A process on the host that swaps
  a directory for a symbolic link between the check and the open can defeat
  the sandbox. Production runtimes close this with `openat`-style
  handle-relative opens; that is the right fix and is not done here.
- A directory descriptor is a path, not a host handle, so renaming an open
  directory on the host changes what the descriptor refers to.
- `poll_oneoff` supports clock subscriptions; descriptor subscriptions are
  reported ready immediately. No sockets. No CPU-time clocks. `fd_allocate`
  is refused. Rights are tracked and can be dropped, but only the ones
  `wasi-testsuite` checks are enforced.
- Creating symbolic links on Windows needs Developer Mode or administrator
  rights; without them the system refuses, for every runtime.
- Under Node on Windows (the tools and unit tests compiled with Emscripten
  and `NODERAWFS`), the POSIX backend's calls reach the Win32 API through
  Node, so the Windows rules for path components apply there too
  (`hostfs_names.cpp`, switched on by `src/wasi/noderawfs.cpp`). Before
  that, those builds could not open a pre-open at all (Emscripten's
  `realpath()` does not understand drive letters), which hid the hole; see
  the build log.

### 10.1 What a program can observe of the host, and what makes it repeatable

Two mechanisms make a run repeatable, and they cover different needs.

**A recording** (`--record`, the browser build's `exportRecording`) holds,
for every host call, its results and every byte it wrote into guest memory
(section 9.2). Replay applies those and consults nothing: no file system,
no clock, no entropy, not even the `--deterministic` flag. So every row
below is "logged" in the record column, and a recording made on one host
replays on any other, natively or in the browser build. The recording
format did not change for this section, and recordings made before it
still replay.

**Deterministic mode** (`--deterministic`, `deterministic: true` in the
browser build) runs live, against the real files, but gives the program
the same answers on every run and on every host, so that two live runs can
be compared step for step (the two engines on real programs; the native
tool against the browser build). It cannot fix what is genuinely input
(the files' contents, standard input, arguments), and it does not try to
fix outcomes that the host's file system itself decides; those are
"passed through" and listed as residuals. Until this audit it passed a
directory's size and link count, the order of a directory listing, the
type of the standard streams and reused inode numbers through, so the
browser build and the native tool disagreed on SQLite with a directory
from step 75,000 on (build log, milestone 5).

| Field (WASI call) | Record | Live, `--deterministic` | Why |
|---|---|---|---|
| realtime and monotonic clock (`clock_time_get`, the clock in `poll_oneoff`) | logged | normalised: starts at 2026-01-01T00:00:00Z (monotonic at 0) and advances 1 ms per read | the host's clock differs on every run |
| clock resolution (`clock_res_get`) | logged | constant 1 µs on every host (never read from the host) | |
| CPU-time clocks | logged | `ENOTSUP` everywhere | not provided |
| sleeping (`poll_oneoff` with only clocks) | logged | normalised: advances the fixed clock, never waits | a real sleep would make the clock depend on the scheduler |
| descriptor subscriptions (`poll_oneoff`) | logged | ready at once, on every host | never waits on the host |
| entropy (`random_get`) | logged | normalised: a fixed splitmix64 stream | |
| arguments, environment (`args_*`, `environ_*`) | logged | input, not normalised: `argv[0]` is the file name without its directory, the environment only what `--env` gives | they are what the run is asked to do; both builds take them from the caller |
| pre-open names (`fd_prestat_*`) | logged | input (`--dir HOST::GUEST`) | the guest name is chosen by the caller, never the host path |
| device (`filestat.dev`) | logged | normalised to 1 | volume serial numbers differ per machine |
| inode numbers (`filestat.ino`, `dirent.d_ino`) | logged | normalised: numbered in the order the program first sees each file; the number is forgotten when the program removes the file's last name | ext4 reuses a freed number for the next file, NTFS and Emscripten's in-memory file system do not; SQLite keeps inode numbers in memory |
| timestamps (`atim`, `mtim`, `ctim`) | logged | normalised to 2026-01-01, also after the program sets them | creation and copy times differ on every run |
| a directory's size | logged | normalised to 4,096 | NTFS says 0, ext4 4,096 or more, Emscripten 4,096; SQLite stats its directory |
| a directory's link count | logged | normalised to 1 | ext4 says 2 plus the number of subdirectories, NTFS and Emscripten 1; 1 is the value that means "not maintained", which `find` and its kind read correctly |
| a regular file's size, a symbolic link's size, file types | logged | passed through | they are the files' contents, the same wherever the same tree is given |
| a regular file's link count | logged | passed through | it reflects hard links in the tree given; Emscripten's in-memory file system cannot make hard links at all (a residual, below) |
| order of a directory listing (`fd_readdir`) | logged | normalised: `.` and `..`, then the names in byte order | NTFS lists in its collation order, ext4 in hash order, Emscripten in creation order |
| listing cookies | logged | follow from the order (an index into the listing) | |
| standard streams: type and metadata (`fd_fdstat_get`, `fd_filestat_get` on 0 to 2) | logged | normalised: pipes (type unknown, size 0, one link) | a terminal, a redirected file and a pipe answer differently, and libc takes different paths (buffering, `isatty`) |
| standard streams: seeking, positional I/O, the wrong direction | logged | normalised: `ESPIPE`; reading standard output or writing standard input is `EBADF` | as a pipe behaves, and as the browser build's streams always did |
| bytes returned by one read of standard input | logged | passed through | a pipe returns what its writer has written so far; a harness that writes the whole input at once (as `node_check.mjs` does) gives the same reads everywhere. Not normalised because waiting for a full buffer would make an interactive run wait for end of file |
| descriptor numbers, `fdstat` flags and rights of files and directories | logged | not host-derived | computed from the flags the program asked for and fixed rights masks |
| `errno` of the same operation | logged | passed through | one mapping table on every backend, and the WASI test suite holds both backends to the same answers (section 10); the residuals are where the file system itself decides, below |

Residuals of deterministic mode, all of them outcomes the host's file
system decides rather than metadata it reports: names that differ only in
case are the same file on NTFS and two files elsewhere; names with `:`,
`\`, a trailing dot or a device name (`NUL`) name nothing on Windows and
are ordinary names elsewhere; creating a symbolic link needs Developer
Mode on Windows; Emscripten's in-memory file system cannot make hard links;
a full disk. A program that depends on one of these is repeatable in
deterministic mode on one kind of file system only; its recording is
repeatable anywhere.

The check is `web/test/node_check.mjs` with a pre-opened directory
(`reports/web.json`): SQLite, and `web/test/wasi/probe.c`, a small program
that asks every question in the table and prints the answers. Live in
deterministic mode the native tool and the browser build must agree on the
output and on the state hash at every sampled step; and a recording made on
either side, against its own real host, must replay on the other with the
recording side's hashes. CI runs the probe on Linux (ext4) against the
browser build. Its negative control is a planted bug
(`deterministic-dir-metadata-passthrough`) that passes a directory's size
and link count through again, which the live comparison must report; the
recorded legs have theirs in `host-writes-not-logged`.

## 10a. Differential fuzzing (M2)

`scripts/fuzz.py` generates modules with `wasm-tools smith` from reproducible
seeds and runs each on Pendulum and on wasmtime.

- **What is compared.** Each engine is driven by a small program
  (`tools/fuzz`) that prints a transcript: load and instantiation outcome,
  then for every exported function three calls with arguments that are a pure
  function of (export, call, parameter), each followed by its results or trap
  class and a hash of every exported memory, global and table. Transcripts
  are compared line by line.
- **The oracle is wasmtime's C API**, not its command line: the command line
  cannot show memory contents, and without them a wrong `store` goes unseen
  until something reads the byte back. The oracle program shares only
  `transcript.h` with Pendulum's; it even reads export signatures from the
  binary with its own few lines of parsing, because wasmtime's C type
  reflection aborts on `v128` and borrowing Pendulum's decoder would make the
  oracle depend on the thing under test.
- **Same semantics on both sides.** The generator is restricted to
  implemented features and to modules without imports; every memory and
  table must declare a maximum (at most 1 MiB and 1,000 elements), so growth
  never depends on either engine's own limits (the first campaign lacked this
  requirement and paid for it in timeouts; see the build log); modules canonicalise NaNs
  themselves and wasmtime is configured to as well; every module terminates
  by construction (a counter compiled into it by the generator, shared by all
  calls on the module and started at 10,000; the generator's default of 100
  turned out to end almost every call at once), so no timeout is part of the
  comparison.
- **Depth is reported, not assumed.** The report records the instructions
  Pendulum executed and how calls ended. A count of modules or calls says
  little by itself.
- **Not every difference is a bug.** Stack depth is implementation-defined,
  so a stack-exhaustion trap on either side ends the comparison for that
  module and is counted as *incomparable*. A module Pendulum refuses as
  unsupported is counted as such. Everything else that differs is a
  divergence, saved with both transcripts.
- **Process isolation.** Each engine runs in its own child process per
  module, so a crash is a recorded finding rather than the end of the run.
- **Negative controls.** The planted bugs (`src/runtime/planted.h`) are
  switched on one at a time; the fuzzer must find each, and the report states how many
  modules it took, or that it did not.
- **Data, not only code (generator revision 4, M3).** The generator's
  memories are almost entirely zero, which made a whole class of bug
  invisible (the planted `i32.load16_s` bug; the counters in `planted.h`
  measured it). `scripts/fuzz.py` now appends a data segment of 64 KiB of
  seed-derived bytes at address 0 of memory 0 to every generated module.
- **Exceptions (generator revisions 5 and 6, M5).** Revision 5 is `smith`
  with exception handling switched on. Counters (`planted::Observability`)
  showed it never lands an exception that carries values in a `catch_all`
  handler, the shape of milestone 4's real bug (0 of 3,353 catches in 1,232
  modules), and the planted version of that bug went unfound in 2,000
  modules. Revision 6 (`scripts/exngen.py`) is a small generator written
  for the purpose: one to four tags with zero to three values each, nested
  `try_table` blocks with every kind of clause, throws at any depth in the
  same function or a callee, and handlers that fold what they caught into
  the result, an exported global and exported memory, and sometimes rethrow
  it with `throw_ref`. No loops, tables or SIMD: it covers what `smith`
  leaves out, next to it. It lands an exception carrying values in a
  `catch_all` handler 1,438 times in 1,500 modules and found the planted bug
  after 21. Revision 6 also needs no
  memory fill and no `smith` seed bytes; the harness records which revision
  produced each run.
- **The oracle's own mistake (M5).** wasmtime returns an exception that
  escapes a start function as an error from `wasmtime_instance_new` (with
  "thrown Wasm exception" in its message), not as a trap. The oracle
  printed every instantiation error as a link error, so Pendulum's correct
  `instantiate trap uncaught-exception` showed up as eight divergences.
  `tools/fuzz/wasmtime_side.cpp` now prints that case as the trap it is,
  with wasmtime's message as a comment line, and every exception run was
  repeated.
- **Engine against engine (M3).** With `--engine fast` every module also
  runs on the reference engine, and the two Pendulum transcripts must be
  identical line for line, including the step count of every call. This
  comparison has no "incomparable" class: limits are defined on canonical
  state, so even stack exhaustion must happen on the same step. It is the
  only comparison that can see a bug that leaves results right and step
  counts wrong, and one of the planted bugs is exactly that.

## 11. Browser build (M5)

The engine is plain C++20 with no threads and no OS dependency below the
`Host*` interfaces, so Emscripten compiles it unchanged; nothing under
`src/` was changed for the browser.

- **Build** (`CMakeLists.txt`, the `EMSCRIPTEN` block; `scripts/build_web.sh`).
  `-fwasm-exceptions` (the decoder and validator report errors with C++
  exceptions; this flag compiles them to WebAssembly's own exception
  handling rather than Emscripten's emulation through JavaScript, which
  puts a trampoline on every call), `ALLOW_MEMORY_GROWTH` up to 4 GiB, and a
  4 MiB stack (the engine never recurses on the host stack for WebAssembly
  calls, but the validator's frames outgrow Emscripten's default 64 KiB). The command-line tools and unit tests can be built too
  (`--tools`), linked with `NODERAWFS` so that under Node they read the real
  file system; that is what lets the spec harness run the WebAssembly build
  of its runner (`scripts/conformance.py --runner build-web/pendulum-spectest.js`).
- **Dispatch.** Computed goto has no WebAssembly equivalent; Clang lowers
  the labels-as-values form to a `br_table`, so under Emscripten `fast-goto`
  is a switch as well. Guaranteed tail calls need the WebAssembly tail-call
  feature: `build_web.sh --tail-call` adds `-mtail-call`, and the build uses
  `-Werror=unknown-attributes` because without the feature Clang ignores
  `[[clang::musttail]]` with only a warning, and the handler chain would
  then grow the stack until it overflowed at run time. Without the feature
  `fast-tail` is not compiled in and selecting it is an error. Every form
  passes both spec tiers under Node with the native reference engine's step
  counts (`reports/conformance.json`, `wasm-node:*`). Which is fastest there
  is not known: the CoreMark measurement under Node (`scripts/bench.py
  --web`) never found the machine quiet enough to start.
- **The C interface** (`web/src/pendulum_web.cpp`) holds one program: a
  store, a WASI instance over Emscripten's in-memory file system, a session.
  Results are JSON strings or pointers into the heap. Standard output and
  error are captured with the step of every write (`CaptureStream`), so the
  output as of step N is a filter over what was captured, never a re-run;
  the streams report themselves as pipes, as they are when the native tool
  runs under a harness, because a program that asks (SQLite does) otherwise
  takes a different path and a different number of steps than natively.
  Standard input is a queue that the page fills; a read from an empty queue
  is end of file (a read that waits would need the run to suspend in the
  middle of a host call, a new stop reason for the driver and the session).
- **Worker and slices** (`web/pendulum-worker.mjs`). The engine runs in a
  Web Worker. `runSliced` calls `run(slice)` repeatedly and yields to the
  Worker's event loop between slices, so a pause message from the page gets
  in; a slice is a step budget (section 4.2), so a pause always lands on a
  canonical point.
- **Heat map.** Which pages were written between two steps comes from the
  page lists that checkpoints already hold (plus the pages marked since the
  last one), so it costs no execution; its resolution is the checkpoint
  interval, and it is an upper bound at that resolution.
- **Recordings** are the command-line tool's format, with the module
  identified by the same checksum, so a recording made in a browser replays
  natively and the other way round (`web/test/node_check.mjs` checks the
  first direction).
- **Determinism across file systems.** The deterministic host fixes
  everything a program can observe of the host that is not its input
  (section 10.1), including a directory's size and link count, listing
  order and the standard streams, so a program given a directory takes the
  same steps and reaches the same state hashes in the browser build
  (Emscripten's in-memory file system) as natively on NTFS or ext4
  (`reports/web.json`, the SQLite and probe entries with a directory).
  Until the audit of section 10.1 it passed a directory's size and link
  count through, and the state hashes of SQLite with a directory differed
  from step 75,000 on; recordings were never affected.
- **The host is not rewound.** As natively, going back changes the program's
  state, not the virtual file system or what was captured; output as of a
  step is answered from the capture.
- **The page** (`web/index.html`, `web/app/`, guests in `web/guests/`) adds
  nothing to the engine. Its game reads one byte of standard input per
  frame, so every key press is an ordinary logged host answer; a breakpoint
  on the game's `read_input` marks frame boundaries, and data addresses come
  from symbols the guests export (`-Wl,--export=`). **Fork** (taking a
  different path from a past step) is in the web layer only: it rebuilds the
  program from the same bytes and options, gives it the input log truncated
  to the entries before the current step, and replays to that step; host
  state such as the clock restarts deterministically, so the result equals a
  fresh run with that input (`web/test/node_check.mjs` and the browser check
  `web/test/e2e.mjs` both compare it with the native tool). The driver keeps
  one request to the Worker in flight, keeps only the newest seek while one
  is running, and reads everything a view needs in one batched round trip.
  A replay in the native tool of an unfinished game would run past its
  recording into live reads of input, so the page's command stops it at
  the last recorded step with `--fuel`. (Until the end of milestone 5,
  `--fuel` was silently ignored with `--record`, `--replay` and `--hashes`,
  and the page asked for a hash at that step with `--hash-every` instead;
  `tests/cli/fuel.py` now holds the session path to the plain path's stop,
  state and report.)
- **The guests are pinned bytes.** A recording names the checksum of the
  module it was made from, and the page's step counts, hashes and share
  links describe one exact file. `web/guests/build.py` therefore drops the
  custom sections that record the build host: wasi-sdk's DWARF paths and
  clang's `producers` string. Those differed between the Windows and Linux
  releases of wasi-sdk 34, and no instruction reads them. It also compiles
  SQLite from inside its source directory, because `shell.c`'s `assert()`s
  store `__FILE__`, and an absolute path put the build machine's directory
  into the data segment. The Pages workflow refuses to deploy a guest that
  differs from the committed or pinned one.

## 12. Known risks, written down now

- **Memory for large modules.** 16 bytes per pre-decoded instruction is about
  8x the binary size; a 32 MB CPython module needs roughly 200 MB if all code
  is emitted eagerly. Mitigation designed in: emission is per function and can
  be deferred to first call.
- **Canonical points cost speed.** Flushing operands at every segment boundary
  forbids some optimisations (top-of-stack caching across branches, keeping a
  deferred local read alive past a conditional branch). The design accepts
  that because it is what makes time travel exact; section 6a and
  `reports/ablation.json` show what the engine achieves within it.
- **Exception objects** are the one kind of heap object referenced from
  untyped stack slots. They are index-addressed in the store like everything
  else, but today they are never reclaimed. Because slots carry no type tags,
  a collector cannot tell an exception reference from an integer by looking;
  it would need per-instruction stack maps from the validator. The practical
  mitigation so far is that objects are only created by `catch_ref` and
  `catch_all_ref`, not by every throw, and that the store caps the number of
  live objects (section 7), so a leak ends in a trap rather than in host
  memory exhaustion.
- **The reference engine is slow.** CPython's own test modules take minutes
  each on it. That is acceptable for a correctness oracle; the fast engine
  (section 6a) is what programs normally run on.
- **The WASI sandbox is not race-free** (section 10). It is sound against the
  guest, not against a hostile process on the host changing the directory
  tree underneath it.

## 13. Status and what would be done differently

Implemented at the end of milestone 5: every section above.
The properties milestone 4 depends on are tested on both engines: an
execution can be paused at every step and resumed without ever overshooting
the limit, the thread state at a step is plain data that can be copied out
and restored, and the fast engine stopped on a step is in the reference
engine's state for that step (`tests/test_interp.cpp`, `tests/test_fast.cpp`).
Time travel is tested by a property (going back equals a fresh run forward,
`tools/ttcheck`), by replaying recordings of real programs against recorded
state checksums (`scripts/timetravel.py`), by comparing every debugger search
with a plain walk over the execution (`tests/test_session.cpp`), and by
scripted debugger sessions on both engines (`tests/debugger`).

With more time, or done again:

- **Time travel has no types on the operand stack, and its memory bound is
  blunt.** The bound (section 3.3) thins by age alone; a debugger session
  has places it keeps returning to, which should stay dense, and the
  thinning's cost on SQLite (recording 1.32 times a plain run instead of
  1.15) was not broken down. The debugger shows operand slots raw; the validator knows their types at every
  instruction and could record them. Recording begins at the invoked
  function, so a module whose start function makes host calls is not
  recordable from its first instruction. A recording is tied to the module
  by a checksum and to this build's numbering of host functions, not to a
  stable format.

- **The fast engine stops at what the targets needed.** Things known to be
  left on the table, none of them measured: 64-bit float constants cost a
  two-word instruction every time they are used (a constant pool or float
  immediates would help the numeric kernel most); only i32 comparisons fuse
  with branches, not i64 or float ones; a segment ends at every conditional
  branch even when it is not taken, which flushes operands that could have
  stayed where they were; stores of constants and loads from constant
  addresses take two instructions; calls look the callee's code up through
  two tables. Guard pages instead of explicit bounds checks were not tried,
  because the write hook milestone 4 needs sits on the same path.

- **Typed function references were left out of the value-type model's
  implementation.** `ValType` already carries nullability and a heap type and
  the validator's `matches` already does nullable subtyping, but type indices
  as heap types, non-defaultable locals and `call_ref` are not implemented,
  which leaves 725 Tier B commands skipped. They need store-wide
  canonicalisation of types that mention other types.
- **Skip rules are mostly whole files.** That is what makes them easy to
  audit, but it also skips commands in those files that would pass. The
  decoder now reports "uses an unimplemented proposal" as its own outcome
  (`ErrorKind::Unsupported`), which the harness refuses to count as a correct
  rejection; the same outcome could drive exact, per-module skip rules
  instead of per-file ones.
- **The pre-decoded form is eager and 16 bytes per instruction.** Fine for the
  spec suite; for 30 MB modules it should become lazy per function (the
  validator API already validates one function at a time).
- **The browser build's standard input cannot wait.** A read with nothing
  queued is end of file. Its unit tests, which failed 5 of 99 under Node on
  Windows, now pass. The cause was Emscripten's `realpath()`, and fixing it
  closed a sandbox hole (section 10).
- **The sandbox resolves names, not handles.** On Windows, device names are
  refused by name, and under Node the same rules have to be switched on
  separately (`noderawfs.cpp`). Handle-relative opens (`openat`, `NtCreateFile`
  relative to a directory handle) would remove both the check-then-use race
  and the need for a name list.
- **The instruction table drives the decoder and validator but the
  interpreter's `switch` is written by hand.** `-Wswitch` catches a missing
  case, not a wrong one; the spec suite is what checks the semantics.
