# Interview notes

Questions an interviewer is likely to ask about Pendulum, from the first
layer (what is it, why) to the third (how exactly, what went wrong, what
would you change). Every answer points at the code. Read the answer, then
open the file and find the function: the point is to be able to explain it
from the code, not to recite it.

A note on how it was built, because it will come up: it was built by its
owner directing AI coding agents, which wrote the code. Say so plainly, and
then talk about what stands behind it, the outside verification (spec
suites, wasmtime as an oracle, planted bugs), which is where the
interesting engineering is.

---

## First layer: what it is and why

### 1. What is Pendulum, in two sentences?

A WebAssembly runtime written from scratch in C++20 that can stop a running
program at any instruction, checkpoint it, and move it backwards as well as
forwards. It runs real unmodified programs (CPython, SQLite, QuickJS, Lua)
under WASI, and the same engine compiles to WebAssembly with Emscripten and
runs in a browser's Web Worker.

Where to point: `src/debug/session.h` is the whole idea in one interface
(`run_to(step)` goes either direction); the README's results table is the
evidence.

### 2. What does "go backwards" actually mean here? You can't un-execute an instruction.

It means "be in the state the program was in at step N, for any N already
reached". Every position is a step count: the number of WebAssembly
instructions completed since the invoked function began
(`Thread::steps`, `src/runtime/thread.h`). Going back to N is: restore the
newest checkpoint at or before N (`Session::checkpoint_before`,
`Session::restore` in `src/debug/session.cpp`), then re-execute forward to
N. Re-execution is only correct if the program sees the same inputs, so
every answer a host function gave (the clock, random bytes, file reads) is
logged the first time (`Session::live_host_call`) and replayed from the log
afterwards (`Session::replay_host_call`). Nothing outside the program is
touched during replay.

The analogy that teaches it: a video codec. Checkpoints are keyframes; the
input log plus deterministic execution are the delta frames.

### 3. Why WebAssembly, and why write a runtime instead of using wasmtime?

WebAssembly is deterministic apart from a handful of documented places (NaN
bit patterns, resource limits), it has a small, fully specified instruction
set, and every input from the outside world comes through imported
functions. That is exactly what record-and-replay needs: one choke point for
nondeterminism. A JIT like wasmtime compiles to machine code, where
"stop after instruction 1,234,567 and give me the value stack" is not
available; an interpreter has the instruction boundary as a natural unit.
So the design is an interpreter whose state is plain data
(`docs/DESIGN.md` section 3).

### 4. How do you know it is correct?

Four independent kinds of evidence, each with its own report:

- The official spec test suites at pinned commits: 115,233 of 119,205
  commands pass and none fail; the rest are skipped by a committed list with
  a reason each (text format, unimplemented proposals). `scripts/conformance.py`,
  `reports/conformance.json`.
- Real programs compared byte for byte with wasmtime: stdout, stderr, exit
  code and every file left behind. 43 of 44 on the fast engine; the 44th
  prints a hash-table address seeded from the clock. `scripts/real_programs.py`.
- Differential fuzzing against wasmtime's C API, and the two engines
  against each other step for step. `scripts/fuzz.py`.
- Planted bugs: deliberately wrong behaviour compiled into test builds
  (`src/runtime/planted.h`), switched on one at a time, to prove each check
  can fail. This is the habit worth talking about (question 15).

### 5. How fast is it, honestly?

Slower than the two best interpreters. On the benchmark set (CoreMark plus
five real programs, five interleaved runs each, under a machine-wide
benchmark lock) the fast engine runs at 0.87 of wasm3's speed and 0.73 of
wasmi's (geometric means), 1.12 times WAMR's fast interpreter and 2.82 times
WAMR's classic interpreter on the three workloads WAMR classic completed.
`reports/benchmarks.json`, `summary.pendulum_fast_versus`. The design pays
for exact time travel: operands must be in their stack slots at every
segment boundary so the two engines can hand over (question 8), which rules
out some register caching.

Do not say "faster than WAMR" without "classic interpreter, on the three
workloads both completed"; the 19x figure in the report counts timeouts as
600 s and is not the number to quote.

---

## Second layer: how the pieces work

### 6. Walk me through what happens to a module from bytes to the first instruction.

1. `load_module` (`src/wasm/decoder.cpp`) decodes the binary format with
   every "malformed" check, producing a `Module` (`src/wasm/module.h`).
2. The validator (`src/wasm/validator.cpp`) runs the specification's
   algorithm and, in the same pass, emits the code the engine runs: one
   16-byte pre-decoded `Instr` per source instruction, with every branch
   resolved to a target index and the stack height it lands at. Validation
   and code emission share one walk because the validator already knows the
   heights; recomputing them later would be a second chance to disagree.
3. `Linker::instantiate` (`src/runtime/linker.cpp`) resolves imports,
   allocates memories, tables and globals in the `Store`
   (`src/runtime/store.h`, everything index-addressed), and runs the start
   function under the same fuel as everything else.
4. `invoke` (`src/runtime/exec.cpp`) pushes a frame on a `Thread` and calls
   the engine's `run(thread, step_limit)`, which returns Finished, Trapped,
   Paused (limit reached) or HostCall. Host calls are serviced by the driver
   (`service_host_call`), never by the engine.

### 7. What is the "step counter" and why does everything hinge on it?

It is the number of instructions completed, defined on the source
instructions, not on whatever the engine executes internally
(`docs/DESIGN.md` section 4.1). It is the time axis: checkpoints, the input
log, breakpoints, `last-write` answers and the recording format all speak
in steps. It must therefore be identical on both engines for every program,
which is checked on every spec file (406 of 406, 93,083,205 steps) and on
the real programs (323 billion steps, `reports/real_programs.fast.json`).
The fuel limit is the same counter: `--fuel N` stops at exactly step N on
either engine.

### 8. There are two engines. Why, and how do they stay in agreement?

The reference engine (`src/runtime/interp.cpp`, a `switch` over
pre-decoded instructions in stack form) is written for clarity and defines
behaviour. The fast engine (`src/runtime/fast_translate.cpp`,
`fast_run.cpp`) translates each function on first call into a
register-style form: operands are read where they live (a `local.get` costs
nothing), constants and compare-and-branch pairs are fused, and steps are
charged once per straight-line segment, in the instruction that ends it.

They agree because they share the state: the same `Thread` (one slot stack,
plain-data frames) and the same `Store`. At every segment head the fast
engine's state is exactly the reference engine's state for that step, so
either can continue what the other started. The fast engine uses that
itself: SIMD, bulk-memory, table and exception instructions are not
translated; `fast_fallback` in `fast_run.cpp` runs that one instruction on
the reference engine in place and resumes fast code at the next
instruction. And the driver lets the reference engine take the last few
steps before a step limit, because the fast engine only checks the limit on
taken branches, calls and returns.

### 9. How is a checkpoint taken without copying all of memory every time?

A software write barrier. Every guest-visible write gets its pointer from
one function, `Memory::write_ptr` (`src/runtime/memory.h`); with tracking
on, it also marks the 4 KiB pages the write touches in a byte map.
`Session::take_checkpoint` copies only the marked pages and clears the map;
the first checkpoint copies every page that is not zero, so "the page at
checkpoint k" always has an answer (the newest copy at or before k, or
zero). `Session::restore(k)` rewrites only pages written after k (the page
lists of later checkpoints plus the currently marked ones), each from its
newest copy at or before k, found by binary search in `page_copies_`.

Why not `mprotect` or `GetWriteWatch`? The barrier is identical on Windows,
Linux and in the browser, where there is no page protection, and the same
hook answers watchpoints and `last-write`. Its cost was measured rather
than assumed: recording slows the fast engine by 10.5% (geometric mean,
`reports/timetravel_overhead.json`), 25% on Brotli, which stores the most.
That was measured without a memory bound; question 10 has what the bound
adds.

### 10. Checkpoints accumulate. What stops a long run from eating all memory?

A budget, 256 MiB by default (`SessionOptions::checkpoint_budget_bytes`).
When a new checkpoint takes the total over it, `Session::thin_checkpoints`
drops checkpoints until the total is under seven eighths of the budget. It
picks the one with the smallest gap-over-age score: the gap its removal
leaves between its neighbours, divided by how far back it is. That keeps
recent history dense and lets old history become sparse, so reverse steps
near the present stay fast. `drop_checkpoint` folds the dropped one's pages
into its successor (where both have a page, the newer copy wins), so
restoring anything later stays correct. The first, newest, pinned
(`snapshot`) and base checkpoints are never dropped.

The cost is real and in the README: with the bound, recording SQLite's
8-billion-step workload costs 1.32x instead of 1.15x, and the slowest
random jump into thinned history took 583 ms
(`reports/timetravel_bound.json`). A good follow-up answer: the budget is a
goal, not a hard ceiling. The first checkpoint holds every non-zero page,
and the newest, once everything between has been folded into it, can hold
every page written since, so the floor is up to two copies of the program's
memory (plus any pinned and base checkpoints); `thin_checkpoints` stops
there ("nothing left that may go").

### 11. How does `last-write` ("who wrote this address last?") work?

It is `reverse-continue` with nothing armed but a watchpoint on the range
(`Session::last_write`). `reverse_continue` walks the checkpoint intervals
newest first; for each one, `interval_may_stop` asks whether anything could
stop there (for a watchpoint: did any checkpoint in that interval copy a
page of the range); only intervals that pass are replayed, instruction by
instruction with the write hook reporting writes to the watched range. The
last hit is the answer. If the step was a host call, the log entry at that
step says so (`WriteInfo::by_host`), because a host function's memory
writes are recorded in the log, not executed.

### 12. How do host calls stay out of the engines, and why does that matter?

Neither engine calls a host function. When the next instruction is a call
to one, `run` returns HostCall with the thread positioned at the call, and
the driver services it (`service_host_call` in `exec.cpp`; in a session,
`Session::host_call`). That gives one place where every input enters, which
is the place that logs it, and it means a recording made on one engine
replays on the other. WASI (`src/wasi/wasi.cpp`) reaches guest memory only
through `GuestMemory`, which takes every write pointer from
`Memory::write_ptr`, so host writes are tracked like guest writes.

### 13. What does the WASI sandbox guarantee?

A guest path is resolved one component at a time against the directory
descriptor it is relative to (`Wasi` path resolution in
`src/wasi/wasi.cpp`). `..` cannot climb above that descriptor, absolute
paths are refused, symbolic links are followed inside the sandbox only, and
on Windows components that mean something special to the host (drive
letters, device names like `NUL`, backslashes, alternate data streams) are
refused by `hostfs::unsafe_component`. It is sound against the guest; it is
not race-free against another host process changing the tree during a
call, which the README states.

The rules are chosen by which file system is underneath, not by which
compiler built the tool. The tools compiled to WebAssembly and run under
Node on Windows reach Win32 through Node, so they need the Windows rules
too. They did not have them until 5 failing unit tests, which looked like a
path quirk, were diagnosed (`src/wasi/noderawfs.cpp`). A failing test left
as "not diagnosed" was hiding a device-name hole.

### 14. How does the browser build work?

The same sources compiled with Emscripten (`CMakeLists.txt`, the
`EMSCRIPTEN` block; `scripts/build_web.sh`). `web/src/pendulum_web.cpp` is a
C interface over one `Session` and WASI; `web/engine.mjs` wraps it as a
class; `web/pendulum-worker.mjs` runs it in a Web Worker, executing in fuel
slices (`run(steps)`) and yielding to the event loop between slices so a
pause message can get in. Standard output is captured with the step of
every write, so "output as of step N" is a filter, not a re-run. The memory
heat map comes from the page lists checkpoints already hold, so it costs no
execution. Recordings use the command-line tool's format: one made in the
browser build replays natively, and one made natively replays in the
browser build, with a pre-opened directory too; `web/test/node_check.mjs`
checks both, and live `--deterministic` runs of the two must also agree
step for step.

Two Emscripten details worth knowing: computed goto has no WebAssembly
equivalent, so LLVM lowers the `goto` dispatch to a `br_table` switch; and
tail-call dispatch needs the WebAssembly tail-call feature
(`-mtail-call`), built with `-Werror=unknown-attributes` because without it
Clang ignores `[[clang::musttail]]` with a warning and the handler chain
overflows the stack at run time. All dispatch forms pass both spec tiers
under Node with the native reference engine's step counts
(`reports/conformance.json`, entries `wasm-node:*`).

---

## Third layer: what broke, and what you would change

### 15. Your conformance numbers look perfect. Why should anyone believe them?

Because the harness was made to fail on purpose first. After the first
build passed almost everything, three bugs were planted in the engine
(`f32.min` ignoring the sign of zero, `i32.load16_s` zero-extending,
`br_table` taking the wrong default); the harness had to report each, and
did (2, 4 and 61 failing Tier A commands, in the build log and again in
CI's negative controls on both engines). Later a fourth, a fused
`i32.lt_u; br_if` comparing as signed, was planted in the fast engine, and
the spec suite did **not** see it: all 115,233 passing commands still pass,
because the suite checks comparisons by returning their value, never by
branching on them. A unit test and the fuzzer (after 12,285 modules) catch
it. So the honest statement is "the suite is the entry ticket; here is a
bug class it cannot see", and that sentence is in the README.

### 16. Tell me about a bug the fuzzer could not find, and what you did about it.

`i32.load16_s` zero-extending, planted. The fuzzer did not find it in
20,000 modules with generator revisions 2 or 3. Instead of guessing why,
the planted-bug code was given counters (`planted::Observability`): how
often the instruction ran, and how often the loaded value had its top bit
set, the only case where the bug changes anything. Answer: 73,472
executions in 1,242 modules, 0 observable, because `wasm-tools smith`'s
memories are almost all zero. Revision 4 appends 64 KiB of seed-derived
bytes to memory 0 of every module; the bug was then found after 118
modules. `scripts/fuzz_observability.py`, `reports/fuzz_observability*.json`.

Milestone 5 repeated the move for exceptions. Smith with exceptions
switched on (revision 5) landed an exception in a `catch_all` handler for a
tag with values 0 times in 1,232 modules, so a planted bug in exactly that
path was not found in 2,000 modules. A small purpose-built generator,
`scripts/exngen.py` (revision 6), writes that shape directly: 1,438 such
landings in 1,500 modules, and the planted bug found after 21 modules by
both comparisons.

One is still a miss: `f32.min` ignoring the sign of zero. Revision 3 found
it after 7,428 modules; revision 4 did not in 20,000. The counters say why
neither result means much. `min` was given a zero and a zero of the other
sign 0 times, in 20 executions with revision 4 and 10,022 with revision 5.
The spec suite catches it, and CI runs that control. A float-edge-case
generator would be the fix, and it has not been written. The README says
so instead of quoting the revision-3 find.

### 17. What was the worst real bug, and how was it found?

The reference engine, which defines behaviour, was wrong about
`catch_all`. Landing in a `catch_all` or `catch_all_ref` handler, it pushed
the exception's values as well, as if the handler had named the tag. The
reference engine works from the top of the stack, so it still got right
answers over a stray slot. The fast engine addresses slots by the
validator's heights, read the payload where the reference should be, and
threw the wrong thing. It was found by a unit test written for something
else (checkpoints of exception objects): the plain run on the fast engine
trapped where the reference engine returned. The spec suite passed with the
bug on every configuration, the fuzzer generated no exception handling, and
Lua's one handler names its tag. Fix: `do_throw` in `interp.cpp` carries the
values only when the clause takes them. Then every correctness run was
repeated, because the engine that defines behaviour had changed.

### 18. Tell me about a bug in the test infrastructure itself.

Three, all of the "a check that can silently not happen" kind:

- The benchmark harness looked for the machine's benchmark lock with
  Python's `shutil.which`, which on Windows only finds `PATHEXT` extensions,
  so it never found `with-bench-lock.sh` and silently ran unlocked. The
  report's own `ran_under_bench_lock: false` gave it away; the run was
  thrown away and `find_on_path` in `scripts/bench.py` now looks the file up
  by name and refuses to run without it.
- The harness compared every workload's output with wasmtime's, and SQLite
  printed `disk I/O error` on every engine but wasm3 (no temporary
  directory). A shared failure passed the comparison. Every workload now
  carries its known output, which the oracle must produce first.
- In milestone 5 the fuzzer reported eight divergences that were the
  oracle's: wasmtime returns an exception thrown out of a start function as
  an *error* from `wasmtime_instance_new`, not a trap, and the oracle
  printed every error as a link error. `tools/fuzz/wasmtime_side.cpp` now
  tells them apart by the message; the campaign was rerun with no
  divergence.

### 19. You found undefined behaviour in your own engine late. How?

A new unit test for the planted `catch_all` bug passed in the full run and
failed when run alone. Flaky tests are usually telling the truth about
something: here, with the planted bug on, a bogus exception reference
reached `throw_ref`, which indexed `store.exns` without a bounds check, an
out-of-bounds vector read whose result depended on what happened to be in
memory. `Op::ThrowRef` in `interp.cpp` now checks the index and traps.
Only a planted bug can make such a reference, but undefined behaviour in
the engine that defines behaviour is not acceptable, and it was an engine
change, so the full conformance run on all eight configurations followed.

### 20. How do you make two engines agree on step counts when one charges per segment?

Steps are charged at the end of a segment, in the branch, call or return
that ends it (which runs anyway), not at its head (which would cost one
more dispatch per basic block, the main risk to the speed target). The
fast engine therefore only checks the limit on taken branches, calls and
returns, and the driver keeps it at least one function length away from the
limit, letting the reference engine take the last steps exactly
(`docs/DESIGN.md` section 4.3). A planted bug that charges a fused
compare-and-branch as one step instead of two leaves every result right;
only the step comparison sees it (35 spec files in CI's negative control,
run 48071635278; 6 fuzz modules in `reports/fuzz.json`). That is
why the step count is compared everywhere, not only results.

### 21. A breakpoint was missed on one engine only. What happened?

Breakpoints work by the fast engine stopping at the head of any segment
that contains one, then single-stepping. The first scripted debugger
session printed different steps on the two engines: the fast engine missed
the first hit of a breakpoint inside a loop. Its driver finishes the last
few steps before any step limit on the reference engine, and a session sets
a step limit at every checkpoint, so near each checkpoint code ran on the
reference engine with nobody looking for breakpoints. With breakpoints
declared, the driver now returns to the session instead. Found by comparing
the two engines' debugger transcripts (`tests/debugger`, run by `ctest` on
both engines).

### 22. What would you do differently?

- **Types on the operand stack.** Slots carry no type tags, so the debugger
  shows operand slots raw and a collector cannot tell an exception
  reference from an integer. The validator knows every slot's type at every
  instruction and could emit stack maps; that would fix both.
- **Host state in time travel.** After going back, the future is the
  recorded one; a session cannot go back and make the program read
  something else. Snapshotting the WASI descriptor table and file
  positions would allow forking a new future.
- **Lazy code emission.** The pre-decoded form is eager and 16 bytes per
  instruction, about eight times the binary; it should be per function on
  first call.
- **Thinning that knows the debugger.** The budget drops checkpoints by age;
  a debugger session has places it keeps returning to (breakpoint hits),
  which should be kept denser.
- **Audit the host interface first, not after a failure.** The
  deterministic host was built one fix at a time (clock, entropy,
  timestamps, file numbers). Then the browser build and the native tool
  disagreed on SQLite with a directory, bisected to the `lstat()` of the
  directory (Emscripten's in-memory file system says 4,096 bytes). Reading
  every WASI call for what it reveals of the host found four more fields
  that passed through: listing order, inode numbers in directory entries,
  inode reuse after a removal, and the standard streams' type. Each was
  latent, not yet seen in a failure. The audit is DESIGN section 10.1,
  checked by a probe program and a planted control. It should have come
  before the first deterministic run.
- **Stdin that can wait.** In the browser build a read with no input queued
  is end of file. A host call that can suspend the run (return to the
  Worker, wait for input, resume) needs a new stop reason in the driver and
  the session, and was left out rather than rushed.

### 23. If you had to defend one design decision, which one?

Plain-data execution state. A `Thread` is one slot array and a vector of
plain frames; a function instance is trivially copyable; the store is
index-addressed. Everything in the project leans on it: checkpoints are
copies of plain data, the two engines can hand over at any segment head,
the state hash is a hash over bytes, and the browser build needed no
change to the engine. It was not free: `FuncInst` originally held a
`std::function`, and a host function that instantiated another module
while running could reallocate the vector and move the callable being
executed. Making it plain data (host callables in a `std::deque` with
stable addresses) fixed a real hazard and is what made the rest possible.
