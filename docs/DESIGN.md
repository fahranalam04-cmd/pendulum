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
- the **fast engine** (M3, planned): translates a function once, on first call,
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

### 3.3 Snapshots (M4, planned)

A checkpoint is `(steps, thread.slots[0..sp), thread.frames, globals, tables,
segment-dropped flags, memory pages dirtied since the previous checkpoint,
memory sizes, host WASI state, input-log cursor)`.

- The thread part is two `memcpy`s of the live prefix of two arrays.
- Memory is the large part, so it is incremental. Every guest write already
  goes through one function per memory (`Memory::write_ptr`, section 8); in M4
  that function also sets a bit in a per-4 KiB dirty bitmap. A checkpoint
  copies only dirty pages and clears the bitmap. Restoring walks checkpoints
  backwards to find the newest copy of each page.
- A software write barrier was chosen over `mprotect`/`GetWriteWatch` because
  it is identical on Windows, Linux and in the browser, and because the same
  hook implements watchpoints and "last write to this address". Its cost is a
  measured number in M4, not an assumption.

Checkpoints are only ever taken at *canonical points* (section 4.3), so a
checkpoint written by one engine can be restored by another.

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

### 4.3 How the fast engine keeps the same count (M3, planned)

The fast engine does not count per instruction. Its translator cuts each
function into **segments**: maximal straight-line runs of source instructions.
A segment ends at every branch, every label, every call (direct, indirect or
host) and every `return`. The first internal instruction of a segment adds the
segment's source-instruction count to `steps`.

Rules the fast engine must obey; each one is a test in M3:

1. **Canonical points.** At every segment boundary the thread is in exactly
   the canonical state of section 3.1: every live operand is in its own stack
   slot in canonical form, and `pc` maps to a source instruction. This forbids
   carrying a cached top-of-stack register, an aliased local or a fused
   compare across a boundary. Inside a segment the translator is free.
2. **Never overshoot.** If `steps + segment_length > step_limit` at a segment
   head, the fast engine does not enter the segment. It returns to the driver,
   which runs the remaining instructions on the reference engine (the state is
   canonical, so the hand-over is a no-op) and pauses at exactly `step_limit`.
3. **Exact counts at traps.** Each instruction that can trap mid-segment
   records how many source instructions of the segment precede it; on a trap
   the count is corrected before the trap is reported.
4. **Host calls are boundaries**, because the input log is keyed by step.
5. **Limits are defined on canonical state** (section 7), so every engine
   traps at the same step.

Consequence: "hash the state at step N" gives the same answer on every engine
configuration whenever N is a canonical point, and the driver can always reach
an arbitrary N exactly. The conformance report already records the total step
count per spec file for the reference engine (`per_file[*].steps` in
`reports/conformance.json`); in M3 the fast engine must reproduce every one of
those numbers.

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
  self-comparison per float operator, to be measured in M3.
- `min`/`max`, `nearest`, and every float-to-integer conversion are written
  out explicitly with range checks before the cast, because the C++ cast is
  undefined out of range.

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

### 9.2 Input log (M4, planned)

A log entry is `(step, host function, results, memory writes made by the
host)`. Recording a host call's *effects on guest state* rather than its
meaning (clock, random, read) keeps replay independent of WASI: replay applies
the writes and results and never touches the outside world. Arguments,
environment variables and pre-opened directory names are the first entries.

### 9.3 Reverse execution (M4, planned)

- reverse-step from step N: restore the newest checkpoint at or before N-1,
  run forward to N-1.
- reverse-continue: restore checkpoints backwards; in each interval run
  forward with breakpoints and watchpoints armed, remember the last hit before
  N, stop at the first interval that has one.
- "last write to address A": the same search with a write watchpoint on A.

The correctness test is a property: for random programs and random N and k,
`state(run to N, reverse k) == state(run to N-k from the start)`, with planted
bugs (an untracked dirty page, an unlogged host result) as negative controls.

## 10. WASI preview 1 (M2)

`src/wasi`: all 46 `wasi_snapshot_preview1` functions as a host module
registered through the `Linker`. Four layers:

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
- **Negative controls.** The three planted bugs (`src/runtime/planted.h`) are
  switched on one at a time; the fuzzer must find each, and the report states how many
  modules it took.

Until M3 "Pendulum" here means the reference interpreter only.

## 11. Browser build (M5, planned)

The engine is plain C++20 with no threads and no OS dependency below the
`Host*` interfaces, so Emscripten compiles it unchanged. Dispatch is selected
at build time: `musttail` where the compiler guarantees it (GCC, Clang, and
Emscripten with `-mtail-call`, built with `-Werror=unknown-attributes` because
Clang otherwise ignores the attribute silently), computed goto, or a portable
`switch`. Checkpoints are in-memory. The JavaScript API runs the engine in a
Web Worker in fuel slices (section 4.2) so the page stays responsive.

## 12. Known risks, written down now

- **Memory for large modules.** 16 bytes per pre-decoded instruction is about
  8x the binary size; a 32 MB CPython module needs roughly 200 MB if all code
  is emitted eagerly. Mitigation designed in: emission is per function and can
  be deferred to first call.
- **Canonical points cost speed.** Flushing operands at every segment boundary
  forbids some optimisations (top-of-stack caching across branches). The M3
  ablation will measure what that costs; the design accepts it because it is
  what makes time travel exact.
- **Exception objects** are the one kind of heap object referenced from
  untyped stack slots. They are index-addressed in the store like everything
  else, but today they are never reclaimed. Because slots carry no type tags,
  a collector cannot tell an exception reference from an integer by looking;
  it would need per-instruction stack maps from the validator. The practical
  mitigation so far is that objects are only created by `catch_ref` and
  `catch_all_ref`, not by every throw, and that the store caps the number of
  live objects (section 7), so a leak ends in a trap rather than in host
  memory exhaustion.
- **The reference engine is slow, and M2 ran real programs on it.** CPython's
  own test modules take minutes each. That is acceptable for a correctness
  oracle, and it is what M3 exists to change.
- **The WASI sandbox is not race-free** (section 10). It is sound against the
  guest, not against a hostile process on the host changing the directory
  tree underneath it.

## 13. Status and what would be done differently

Implemented at the end of milestone 2: sections 3.1, 4.1, 4.2, 5, 6, 7, 8,
9.1, 10 and 10a. Everything marked "(planned)" is design only.
Two properties the later milestones depend on are already tested on the
reference engine: an execution can be paused at every step and resumed without
ever overshooting the limit (`execution_can_pause_at_every_step_and_resume`),
and the thread state at a step is plain data that can be copied out and
restored (`thread_state_at_a_step_is_deterministic_and_restorable`).

With more time, or done again:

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
- **The instruction table drives the decoder and validator but the
  interpreter's `switch` is written by hand.** `-Wswitch` catches a missing
  case, not a wrong one; the spec suite is what checks the semantics.
