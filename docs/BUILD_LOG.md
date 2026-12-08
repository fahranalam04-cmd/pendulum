# Build log

What actually happened while building, including the mistakes. This is the
raw material for the interview notes written at the end of the project.

## Milestone 1

**The first full run was better than expected, and that was a reason for
suspicion.** The first complete build passed 52,418 of the 54,006 Tier A
commands, and after one harness fix all of them outside the text-format
category. A harness that reports success this easily might be checking
nothing, so before trusting it three bugs were planted in the engine
(`f32.min` ignoring the sign of zero, `i32.load16_s` zero-extending,
`br_table` using the wrong default label) and the harness was required to
report each: it reported 2, 4 and 61 failing commands respectively. The same
suite was then run in a build with trap-mode UBSan including
float-to-integer cast checks, with no trap.

**Harness bug: negative expected values.** 497 `assert_return` commands
failed on the first run with messages like "got i32:4294967278, expected
i32:-18". The engine was right. A few scripts in the converter's JSON write
expected integers with a minus sign, and the comparison parsed the string as
an unsigned 64-bit number and compared it to a 32-bit result. Fixed in
`tools/spectest/compare.cpp` (`parse_u64`), with a unit test
(`result_matching`).

**Validation bug: table initialisers saw too many globals.** Found by
`global.wast:675` in the 3.0 suite after table initialiser expressions were
added: a table initialiser that reads a global *defined in the same module*
must be rejected, because tables precede globals in a module's context. The
first version validated it with every global visible. Fixed in
`validate_module`.

**A wrong test, not a wrong decoder.** The first version of
`decode_rejects_structural_errors` asserted that truncating a valid binary at
any byte makes it malformed. It failed, correctly: cutting exactly between two
sections leaves a shorter, complete module. The test now computes the section
boundaries and exempts them.

**Caught in review before it ran: integer promotion in SIMD multiplies.**
`i16x8.extmul` and `i16x8.mul` multiply two `u16` lanes. In C++ both operands
promote to `int`, and 0xFFFF * 0xFFFF overflows it, which is undefined
behaviour that usually happens to give the right low bits. The helpers widen
through 64-bit unsigned first; `simd_multiplication_does_not_overflow_int`
pins the case.

**Design correction: function instances had to become plain data.**
`FuncInst` first held a `std::function` for host functions, in a
`std::vector`. A host function that instantiates another module while it is
running would reallocate that vector and move the very callable that is
executing. Host callables now live in a `std::deque` (stable addresses),
`FuncInst` is trivially copyable, and the driver copies the entry it is
running.

**Design correction: an empty memory needs a non-null pointer.** A memory of
zero pages had a null data pointer, and `memory.copy` of zero bytes at
address zero is legal WebAssembly but `memcpy(null, null, 0)` is undefined in
C++. `Memory` now always owns at least one byte.

**Exceptions without a handler stack.** The validator emits a table of
protected instruction ranges per function. `throw` searches the frame stack
read-only and unwinds only when a handler is known to exist, so an uncaught
exception leaves the thread exactly as it was before the `throw`, like any
other trap. A plain `catch` copies the values straight to the handler's
frame; an exception object is allocated only for `catch_ref` and
`catch_all_ref`.

**Nine passes that were not passes.** A review of the harness asked what
happens to an `assert_invalid` whose module uses a proposal Pendulum does not
implement. The answer was: the decoder rejects the unknown encoding as
malformed, the runner sees a rejection, and the command passes without the
engine ever having judged the thing the test is about. Counting them needed a
way to tell the two rejections apart, so the decoder gained a separate
outcome, `ErrorKind::Unsupported`, for encodings that belong to an
unimplemented 3.0 proposal (only at the 3.0 feature level; at the 2.0 level
those bytes are simply malformed). The runner reports such commands as "not
judged" and fails them. Nine Tier B commands in six files turned from passed
to failed and are now line-level skip entries, each checked against the
`.wast` source. Tier B went from 62,327 to 62,318 passed. Tier A was
unaffected, and its seven phase mismatches (an `assert_malformed` rejected by
the validator instead of the decoder) were inspected and are genuine
rejections of the right thing.

**A crashing runner could pass the gate.** The harness recorded a non-zero
exit code only as a note. A runner that printed every result and then died
(a sanitizer report at exit, for instance) would have left the tier green.
An abnormal exit, a timeout or a missing final `steps` line now fails the
run.

## Milestone 2

**The first CI run failed to build on Linux, in both jobs, on code that had
compiled cleanly on Windows.** Two portability bugs MinGW could not show.
(1) With Clang and libstdc++, `json::Value` holding a
`std::vector<std::pair<std::string, Value>>` of itself is ill-formed: the pair
needs `Value` to be complete. The object members became a struct defined
after `Value`. (2) On Linux `u64` is `unsigned long` and a `ull` literal is a
different type, so `num::div_s<i64>(0x8000000000000000ull, ~0ull, r64)` could
not deduce one operand type; on Windows both are `unsigned long long`. The
unsigned type is now derived from the explicit signed one and never deduced.
Since there is no host Clang on the development machine, a script now runs
the wasi-sdk Clang front end over every source file; it cannot see libstdc++
or LP64 problems, but it does catch Clang-only diagnostics before a push.

**CPython would not start, and the cause was an error code.** SQLite, QuickJS
and Lua ran on the first try; CPython died in `getpath` with `EINVAL`. A
`--trace-wasi` option, added on the spot, showed it opening
`<data directory>/realprog/pyvenv.cfg`: it had derived a directory from `argv[0]`,
which Pendulum set to the host path of the module. Two fixes: `argv[0]` is the
file's base name, as wasmtime does it, and a path component that the host
would treat specially (here `D:`) now yields `ENOENT`, "there is no such
thing in the sandbox", instead of `EINVAL`, which programs do not expect from
`open`.

**The sandbox boundary was drawn in the wrong place.** The first path
resolver stopped `..` at the pre-opened directory. `wasi-testsuite`'s
`interesting_paths` opens a subdirectory and then asks for
`dir/nested/../../../dir/nested/file` relative to it; the right answer is
"not permitted", because the path leaves the directory it is relative to even
though it stays inside the pre-open. Pendulum returned "no such file", having
walked up. The floor is now the directory descriptor. Two smaller failures
from the same first run: `fd_allocate` on a directory returned `ENOTSUP`
rather than `EBADF`, and `O_TRUNC` was honoured through a directory whose
`path_filestat_set_size` right had been dropped.

**The fuzzing oracle crashed on one module in twelve, and it was the oracle.**
The wasmtime side of the differential fuzzer died with an abort on 17 of the
first 200 modules. Every one had a function whose signature mentioned
`v128`: wasmtime's C API cannot describe such a type through its generic
reflection and aborts with "support for v128 is not implemented". The oracle
now reads the export signatures from the binary itself, with a few dozen
lines of parsing that deliberately do not use Pendulum's decoder.

**Half the fuzzed modules contained no code.** Before starting the campaign,
the generated modules were inspected instead of trusted: more than half had
zero functions, and the comparison was agreeing on nothing but instantiation.
`wasm-tools smith` emits no functions when it has generated no function
types, whatever `--min-funcs` says. Adding `--min-types`, larger inputs and
minimum counts for memories, tables and globals gave every module at least
five exported functions. Half the seeds also ask the generator for code that
cannot trap, which runs much deeper.

**The reference interpreter is slow enough to matter.** One of CPython's own
test modules (`test_set`, 644 tests) took about ten minutes on the reference
engine against six seconds on wasmtime's JIT. Correct, and far from usable;
milestone 3 is the answer.

**Real programs matched on the first run against the frozen list.** The list
of 44 invocations was committed before Pendulum saw it, and the script was
first checked with wasmtime in both roles. Pendulum then matched wasmtime on
44 of 44: stdout, stderr, exit code and every file left behind, including
thirteen of CPython's own test modules, a SQLite database file and the
binaries `wat2wasm` wrote.

**Nineteen fuzz modules timed out, and the timeouts were hiding a difference
in limits.** The first campaign ended with no divergence but 19 modules where
one side ran past the two-minute limit. Eighteen declare a memory with no
maximum and call `memory.grow`: the generator's size options bound what a
module declares, not what it may grow to, so those memories reached gigabytes
and the per-call state hash, not the engines, was what took minutes. Capping
Pendulum's memory at 16 MiB makes each of them finish in about a second. The
nineteenth has no `memory.grow` at all, only a `table.grow` on a table with no
maximum; Pendulum finishes it in milliseconds while wasmtime's side was
stopped after four minutes holding 5.8 GB. Pendulum's table limit and
wasmtime's are different numbers, which the specification allows. The lesson
for the harness: a timeout is an outcome that needs an explanation, and
"unbounded growth" belongs in the generator's configuration, not in luck.
The generator now requires a declared maximum on every memory and table.

**The fuzzer could not find two of its three planted bugs, and "calls
compared" had been hiding why.** With the generator fixed (revision 2), the
planted `br_table` bug was found after 111 modules, but the planted
`i32.load16_s` and `min` bugs were not found in 20,000 modules each, although
the spec suite catches both with a handful of commands. The first explanation
written down was a guess about operand values. A review pointed at something
already visible in the transcripts: `wasm-tools smith --ensure-termination`
compiles a counter into each module, the counter starts at 100, and it is a
global shared by every call the harness makes on that module. The first call
or two used it up and every later call trapped after three instructions, so
hundreds of thousands of "calls compared" were mostly comparisons of the same
immediate trap. The generator has a `--fuel` option (missed at first because
the option listing had been filtered for lines beginning with `--`, and this
one has a short form). Revision 3 sets it to 10,000, and the fuzz report now
records instructions executed and how calls ended, not just how many there
were. Revision 3's results on the planted bugs are reported next to revision
2's, with the caveat that the change was made after seeing the failures.

**The fuzzer's blind spot was measured.** Raising the counter (revision 3)
made the planted `min` bug findable (7,428 modules) but not the planted
`i32.load16_s` bug (still nothing in 20,000). Instead of guessing again, the
interpreter was given counters, compiled in only with the planted bugs, for
the one situation in which each bug changes a result. Over 1,500 generated
modules `i32.load16_s` executed 73,472 times and never once loaded a value
with its top bit set; `br_table` received an out-of-range index 81,792 times.
An earlier attempt to explain it by inspection ("no module has a non-empty
data segment") came from a wrong regular expression and was discarded before
it reached any document. The honest conclusion is that random modules from
this generator cannot see that class of bug, and that the spec suite and the
fuzzer are complements rather than substitutes.

**The oracle disagreed with itself, and the harness was built for that.**
The first run against the frozen list matched 44 of 44. The final run, on a
busier machine, reported 43 matches and one invocation as unusable:
`lua-program` prints the address of a Lua table, Lua seeds its hash from the
clock, and this time wasmtime's two runs fell either side of a second and
printed different addresses. Because the script always runs wasmtime twice,
this showed up as "the oracle cannot repeat itself" instead of as a Pendulum
mismatch. The invocation stays in the list, as the rule fixed in advance
requires, and the count is reported as 43 of 44 with one unusable.

## Milestone 3

**The benchmark set was fixed first, and then the baseline everything is
measured against turned out to be pathological on half of it.** The set and
procedure were committed (`bench/`) before any fast-engine code existed. The
first trial of the baselines, one run each, found WAMR's classic interpreter
taking 882 seconds for the SQLite workload that its own fast interpreter runs
in 4.4, and still running the QuickJS workload after 17 minutes. The cause is
in WAMR's source, not in how it was run: the classic interpreter finds the end
of a block by scanning the function body, with a 64-entry cache
(`BLOCK_ADDR_CACHE_SIZE` in its `config.h`), and the dispatch functions of
SQLite and QuickJS are single functions hundreds of kilobytes long. This
matters for honesty in both directions. The brief's target "beat WAMR classic
on the geometric mean" becomes trivial on those workloads, so the report
gives the mean with and without them. And five runs of an 882-second workload
are not a good use of a shared laptop, so a timeout rule was added to the
procedure before the fast engine was first run: a run is stopped at 600
seconds, the pair is recorded as a timeout, and ratios against it are lower
bounds and flagged as such.

**WAMR on Windows needed its working directory.** `iwasm --map-dir=/::<dir>`
resolved guest paths only when `<dir>` was also the process's working
directory; from anywhere else every open failed with "Invalid argument", which
first showed up as CPython and Brotli "not running" on both WAMR builds. The
harness now starts WAMR inside the directory, as it already did for wasm3 and
wasmi. Recorded because the first reading of the trial ("WAMR cannot run
CPython") would have been a false statement about someone else's runtime.

**The step counter moved from the head of a segment to its end.** The design
written in milestone 1 charged a segment's steps in its first instruction and
refused to enter a segment that would pass the step limit. Before writing it,
a review pointed out that this is one more dispatched instruction per basic
block, in every loop iteration, and that it was the main risk to the speed
target. The engine as built charges in the instruction that ends the segment
(the branch, call or return, which is executed anyway) and checks the limit
only on taken branches, calls and returns; the driver keeps it one
function-length away from the limit and lets the reference engine take the
last steps. Exactness is unchanged and is tested the same way.

**It passed everything the first time, which again proved little.** The first
build of the fast engine passed its unit tests, both spec tiers on all six
configurations, and reproduced the reference engine's step count on all 406
spec files. Two bugs were then planted in the fast engine only. The one that
miscounts steps was reported by the step comparison on 35 spec files with
every command still passing, and by the fuzzer after 6 modules. The one that
makes a fused `i32.lt_u; br_if` compare as signed was **not** reported by the
spec suite at all: all 115,233 commands that pass without it pass with it
switched on, because the
suite tests comparisons by returning their value, not by branching on them.
A unit test catches it, and the fuzzer found it after 12,285 modules in the
recorded control (1,527 in an earlier trial on other seeds). The conformance
number alone would have called that engine correct.

**Equal step counts on real programs needed a host with no outside inputs.**
The first comparison of the two engines on the real-program list reported
CPython taking 880 more steps on one engine than the other on one invocation,
with identical output. It was not an engine bug: running the same engine
twice gave different counts too. Step counts depend on everything the host
tells the program, including things that look harmless: random bytes for
seeding, the clock, and file metadata (the size of an inherited stderr that
happened to be a growing log file changed the count by 3,451 steps). The
comparison now runs both engines with `--deterministic`: a fixed clock, fixed
entropy, one timestamp for every file, and files numbered in order of first
sight. With that, the count and a hash of the final memory, globals and
tables can be required to be equal. This is a small piece of milestone 4's
record-and-replay arriving early, because the step oracle is useless on real
programs without it.

**The fuzzer's blind spot from milestone 2 was closed by filling memory.**
Generator revision 4 appends a data segment of 64 KiB of seed-derived bytes
to every generated module. The planted `i32.load16_s` bug, never found in
40,000 modules across revisions 2 and 3, was found after 46 modules in the
first trial and after 118 in the recorded control; the counters put in for
milestone 2 show why (the loaded value has its top bit set 20,009 times in
1,500 modules, where it had been 0). The same recorded controls did *not*
find the planted `min` bug in 20,000 modules, which revision 3 had found
after 7,428 on other seeds: `min` executes 20 times in 1,500 generated
modules, so finding it is luck, and the table in the README says so.

**The benchmark harness timed a failing run and called it a match.** With the
fast engine finished, a trial of the harness showed wasm3's SQLite output
"differing from wasmtime's". wasm3 was right and wasmtime, Pendulum, WAMR and
wasmi were all printing `disk I/O error` after five seconds: the workload ran
SQLite with no directory mounted, and SQLite wanted a temporary file for the
index build. wasm3 mounts the working directory without being asked, so it
alone finished. The harness's check was "same output as wasmtime", which a
shared failure passes. Two consequences. The workload gained
`pragma temp_store=memory;`, and every workload now carries its known output,
which the oracle itself must produce before anything is timed. And the 882
seconds recorded above for WAMR's classic interpreter were for that failing
run; the paragraph is left as written because the timeout rule was decided on
it, and the reported numbers come from the corrected workload.

**The laptop was not quiet, and the first full measurement was thrown away.**
It reported the reference engine at 442 CoreMark where two days earlier it had
scored 525 to 568. Another session's stray Python process had been using a
whole core for three hours, the browser most of another, and a second project
was running a simulation at four jobs. None of that is covered by the
benchmark lock, which only serialises benchmarks. The harness was changed in
three ways before measuring again: runs are interleaved across engines (one
run of every engine, then the next run of every engine), so a slow spell
falls on all of them; it waits for the machine's CPU load to drop below 15%
before starting and says so in the report if it gives up waiting; and it
records the load between rounds. The discarded run's numbers are not used
anywhere.

**A complete, quiet, five-run measurement was thrown away because it had not
held the lock.** The harness re-executes itself under `with-bench-lock.sh`,
which it looked for with Python's `shutil.which`. On Windows that function
only finds names whose extension is in `PATHEXT`, so it never finds a `.sh`
file; it returned nothing, and the harness's "if there is a lock, take it"
quietly became "run without it". The report's own meta block said
`ran_under_bench_lock: false`, which is how it was noticed, after the run.
The harness now looks the file up by name, refuses to run without it unless
told to, and the measurement was repeated. The lesson is the same as the
SQLite one: a check that can silently not happen is not a check.

**The same Linux-only compile error as in milestone 1, and this time a guard
instead of an audit.** The first CI run of the fast engine did not get as far
as running it: `for (u64 k : {1ull, ..., x.steps - 1})` in a test does not
compile on Linux, where `u64` is `unsigned long` and a `ull` literal is a
different type, and compiles silently on Windows, where they are the same.
Milestone 1 had the same mistake in another form, and the answer then was to
read through the tree for more of it, which found none and prevented nothing.
The answer now is mechanical. `scripts/clang_syntax_check.sh` gained a second
pass that compiles every source and test for a target whose `long` is 64
bits, with `u64` and `i64` defined as `unsigned long` and `long`
(`PENDULUM_LP64_TYPE_CHECK`), so the Windows machine sees the types Linux
sees. Run on the commit that failed, it reports the same line with the same
message Clang gave in CI; it also reports the milestone 1 form. It is a
`ctest` test (`portability`) wherever a wasi-sdk is configured, so it runs
with the unit tests.

**What the measurement finally said, and what it had cost to get.** The
numbers in the README come from the fourth attempt: the first ran each engine
in a block on a busy machine, the second was quiet but had silently not held
the lock, the third never started because the laptop's owner was using it at
95% CPU. The fourth was a detached script that waited for a quiet machine,
checked again once it held the lock, and measured a frozen checkout so that
work on the next milestone could not change the binary under test. Result:
CoreMark 3,308 against WAMR classic's 1,369 and wasm3's 3,837 (86%), all
three targets met. The honest reading is narrower than "met". The geometric
mean against WAMR classic is 2.82 on the three workloads that interpreter
finished; the "at least 19" that the report also contains comes from three
workloads on which it was stopped at ten minutes, and says more about its
block lookup than about Pendulum. And two interpreters are simply faster:
wasm3 by about 15% and wasmi by about 37%, on every workload they ran. The
fast engine was frozen as soon as the correctness evidence existed, because
changing it would have meant collecting that evidence again; the list of
what was left undone is at the end of DESIGN.md.

A footnote on trusting one's own trial numbers: a two-run trial early in the
milestone had shown the fast engine at 6.2 times the reference engine on
CoreMark; the measurement shows 4.9. Both binaries were run side by side
under the lock to see whether something had regressed. Nothing had: the two
scored the same, and the trial had simply been a good moment on a machine
that has few of them.

## Milestone 4

**The design moved one thing out of the checkpoint: the host.** The brief
lists host-side WASI state among the things to snapshot. The design written
before the code (DESIGN 3.3, 9.2) does not snapshot it, on the argument that
going back always continues in replay, where host calls are answered from the
log, so the log cursor is all the host state there is. That made checkpoints
engine-neutral and small, and it made a recording self-contained: the
determinism check replays every program with no files, no arguments and no
environment. The price is stated in the README: a session cannot go back and
then take a different path through the outside world.

**Everything passed the first time again, so two bugs were planted before
believing it.** The first build of the session passed its unit tests,
including "go to N, go back k, compare with a fresh run to N - k" on four
engine configurations. A write that marks only the first of two pages dirty,
and a host call whose memory writes are not logged, each break that property
in the unit test, and each is reported by the property-test tool.

**But the property test's generated modules cannot see the first of those
bugs.** With the dirty-page bug switched on, 20,220 trials on 2,048 generated
modules found nothing; SQLite found it on the second program tried. Random
modules rarely store across a 4 KiB boundary, and when they do the second
page has usually been written anyway. This is milestone 2's `load16_s`
lesson a third time: a generator has blind spots, the count of trials says
nothing about them, and only a planted bug shows where they are. The README
reports the 10,146 clean trials together with this.

**Comparing the two engines' debugger transcripts found a real bug within
minutes.** Breakpoints work by the fast engine stopping at the head of any
segment that contains one. The first scripted session printed different
steps on the two engines: the fast engine had missed the first hit of a
breakpoint in a loop. Its driver finishes the last few steps before any step
limit on the reference engine, and a session sets a step limit at every
checkpoint, so near each checkpoint code ran on the reference engine with
nobody looking. With breakpoints declared the driver now returns to the
session instead of running anything on the reference engine by itself. A
unit test then compared breakpoint hits, forwards and backwards, with a
plain instruction-by-instruction walk on every engine and three checkpoint
intervals; it would have caught this, and was written after.

**The Linux type guard, one day old, and the same mistake again.** While
replacing `PRIu64` in the debugger (the guard's libc disagrees with Linux
about that macro, which was a false alarm), a search-and-replace produced
`std::min(n, now())` with a `u64` and an `unsigned long long`: exactly the
mistake that had broken CI twice, and one that compiles silently on Windows.
It was noticed in the diff and fixed before the guard ran, so the guard did
not catch it; what it shows is how easily the mistake is made here, and that
the guard is checking for something that keeps happening.

**What time travel costs, and how long it took to be allowed to measure
it.** Recording slows the fast engine by 10.5% (geometric mean of the six
workloads; 4% on CoreMark, 25% on Brotli, which stores the most). A step
back takes about a millisecond at the default checkpoint interval of four
million steps, and checkpoints take from 3 KiB (CoreMark, c-ray) to 144 KiB
(SQLite) per million steps. The SQLite figure adds up to 1.1 GB over the
workload's 8 billion steps, which is the plainest statement of the missing
memory bound. The measurement sat in the queue for almost six hours behind
another project's benchmark series; the harness's rule of looking at the load
again once it holds the lock, and giving the lock back if the machine is
busy, was used for real during that wait (at 02:11, when the other series restarted the moment the lock came free).

**A bug in the reference engine, as old as its exception handling, found by
a test written for something else.** Exception objects live in the store
and have to shrink and grow with the checkpoints, so the last unit test of
the milestone loops over `catch_all_ref` and `throw_ref` and walks a
session back and forth through it. It never got that far: on the fast
engine the plain run trapped with an uncaught exception, where the
reference engine returned normally. The reference engine was the one in the
wrong. Landing in a `catch_all` or `catch_all_ref` handler it pushed the
exception's values as well, as if the handler had named the tag, so for a
tag with a parameter the stack stood one value higher than the validator
says. The reference engine works from the top of the stack, popped the
reference it had just pushed, and got the right answer over a stray slot.
The fast engine addresses slots by the validator's heights, read the
payload where the reference should be, and threw that.

Why nothing had seen it: the spec suite passes on every engine
configuration with the bug and without it; the fuzzer generates no
exception handling at all; and of the real programs only Lua has a handler,
one, and it names its tag (checked by disassembling all ten modules: no
`catch_all` clause in any). The engine-agreement results of milestone 3 are
true of what they ran and say nothing about this shape. Both shapes are now
in the engine-comparison unit tests. The fix is a few lines in `do_throw`,
but it is a change to the engine that defines behaviour, so the correctness
runs were made again on the fixed build: the spec suite on all eight engine
configurations, the WASI suite, the real-program list on each engine and
engine against engine, the time-travel checks with their controls, and a
fifth fuzz campaign on new seeds. Nothing moved except `lua-program`, the
invocation whose output depends on the second it runs in: this time the
reference engine's run matched and the fast engine's was unusable. Not
repeated: the earlier fuzz campaigns and their planted-bug controls (the
generator has no exception handling), and the two timed measurements (no
benchmark program has an exception handler).

## Milestone 5

**The memory bound, and what it changed in the controls.** Checkpoints now
have a budget (256 MiB by default); over it, old checkpoints are thinned and
their pages folded into the next one. The reverse property test now picks a
budget at random per module, from none to one that thins everything it may,
and pins one position in six. A third planted bug came with it: thinning
that drops a checkpoint's pages instead of folding them. Unlike the
dirty-page bug, generated modules alone find it (after 1,137 modules; the
commit that added the report, `eed1ae2`, says "after 950", which is the
number of those modules that had trials). One thing moved that nobody
asked to move: the dirty-page control, which SQLite caught in milestone 4,
is now caught only by CPython, the last of the seven WASI programs. The
random budgets presumably change where checkpoints fall, and with them
whether a cross-page write is followed by a restore that needs the second
page; that was not investigated further. It is still caught; it is also one more sign that this control rests on a few
programs, not on the generated modules.

What the bound costs was measured on the two workloads that store the
most, bounded and unbounded in the same session: SQLite's recording
slowdown went from 1.15 to 1.32, and a jump into thinned history took up to
583 ms. Brotli barely notices (39 checkpoints thinned). The cost is in the
README next to the result; it was not broken down further.

**A test that passed in the full run and failed alone.** Revision 5 of the
fuzz generator came with the milestone 4 bug put back as a planted control
(`catch-all-receives-values`) and a unit test that switches it on. That test
passed with the rest of the suite and failed when run by itself. The planted
bug makes the fast engine take a payload value for an exception reference;
`throw_ref` then indexed the store's vector of exception objects with it,
without a bounds check, and the outcome depended on what lay in the heap
past the end. Validation makes such a reference impossible without the
planted bug, but undefined behaviour in the engine that defines behaviour is
not acceptable either way: `throw_ref` now traps on an index the store does
not hold, and that engine change was followed by the full conformance run on
all eight configurations (run at `b65d244`, report in `a062f4b`: no
failures, step counts equal on 406 of 406 files each).

**Measuring the blind spot before building around it.** With exceptions
switched on, `smith` generates `try_table`, `throw` and `throw_ref`, and
campaign 7 ran it. But the counters compiled in with the planted bugs showed
that in 1,232 modules an exception carrying values landed in a `catch_all`
handler 0 times out of 3,353 catches, and that landing is the only case in
which milestone 4's bug changes anything. The planted version of the bug
duly went unfound in 2,000 modules. Rather than run `smith` longer,
`scripts/exngen.py` (revision 6) writes that shape on purpose: 1,438 such
landings in 1,500 modules, and the planted bug found after 21 modules, by
the comparison with wasmtime and by the engine comparison alike. Its
modules are small and loop-free; it is next to `smith`, not instead of it.

**Eight divergences that were the oracle's.** The first exception runs
reported eight divergences in campaign 7 and one in revision 5's control,
every one the same shape: Pendulum said `instantiate trap
uncaught-exception`, the oracle said `instantiate link-error`. wasmtime
reports an exception that escapes a start function as an error from
`wasmtime_instance_new`, not as a trap, and the oracle program printed every
instantiation error as a link error. Pendulum was right. The oracle now
recognises wasmtime's message for that case, and every exception run was
repeated from scratch on the fixed oracle (commit `15467c4`); the first runs
are kept in the history (`57ed406`). That commit's message has a wrong
number: it says revision 6 lands the shape "in 415 of 1,232 modules", but
1,232 is revision 5's count of modules; revision 6's is 415 of 1,500, as the
report says. Also met on the way: the oracle program crashes at start-up
when run without the tool environment (`env.sh`) loaded, which looks like a
finding and is not.

**The browser build: nothing in `src/` changed.** Emscripten compiled the
engine as it was. What needed work was around it: `-fwasm-exceptions` and a
4 MiB stack for the decoder and validator, a C interface over one session,
standard streams that remember the step of every write. The check of the
result compares state hashes at fixed steps with the native tool's, and
reaches every one of them by going *backwards* from the end, since moving
backwards is what the browser build is for: on the debugger tests' program
and on SQLite (224 hashes over 2.2 billion steps), all equal.

SQLite under the browser build first took a different number of steps from
the native tool. Two differences in what the program could see, not in the
engine: `argv[0]` (the native tool passes the file name without its
directory) and the file type of the standard streams, which the program
asks about and which the browser build first reported as a character
device, where under the native tool, run by a harness, they are pipes. With
both made the same, the step counts and every hash agree. The lesson is the
determinism one again: "same program, same steps" holds only when every
answer the host gives is the same, including the ones nobody thinks of as
input.

Under Emscripten, computed goto becomes a `br_table` switch, so `fast-goto`
and `fast-switch` are the same idea there; tail-call dispatch needs the
WebAssembly tail-call feature, and without `-Werror=unknown-attributes`
Clang would accept `[[clang::musttail]]` with a warning and build a handler
chain that overflows the stack at run time. Every form passes both spec
tiers under Node with the native reference engine's step counts.

Not solved: the unit tests compiled to WebAssembly (`--tools`) fail 5 of 99
under Node on Windows, all of them tests of WASI pre-opened directories,
and every failing call returns error 8 (bad descriptor), `fd_prestat_get`
on the pre-opened directory itself included, which looks as if the
pre-open never opened. The tools are linked with Node's direct file-system
mode (`NODERAWFS`); a mismatch between it and Windows paths is the
suspicion, not a diagnosis. The tests were not changed; the CI job that
runs them on Linux has been written and has not run.

**Machine paths in committed files.** Reports recorded the command that
produced them with every path as typed, which put directories of the
development machine into six committed reports and one line of this log.
The harnesses now record paths relative to the repository or to
`$PENDULUM_DATA`, and anything else as `<local>/` and a file name;
`scripts/public_paths.py --check` looks for home directories, absolute
paths, the host name and e-mail addresses in every tracked file, is part of
`ctest`, and first checks that it flags a set of planted strings. What it
cannot fix is commit metadata: the author address of every commit is in the
history, and changing it would mean rewriting the history, which is not done
here.

**A slip in the commit trailer.** Ten commits of this milestone (`57ed406`
to `a52ff8f`) end in `Co-Authored-By: Claude Opus 5.5` rather than the
`Co-Authored-By: Claude` the project uses. They were not rewritten.

**The clean-clone check found a flaky exit code.** A fresh clone, built and
tested by following the README with no data directory set, passed
everything (8 of 8 `ctest` tests, 115,233 spec commands, 0 failures), and
the browser build from the same clone passed its Node check, then printed a
libuv assertion and exited with 127. On Windows, Node 24 sometimes aborts in
`process.exit()` after the script is done: 3 of 8 runs with the system's
Node 24.12, 7 of 8 with the SDK's 24.19. The check now sets
`process.exitCode` and lets Node finish (0 of 10 on each), and a planted
wrong expectation still exits 1. Earlier runs in this milestone were not
affected in what they reported, only, at random, in their exit code.

**The browser build's speed was not measured.** `scripts/bench.py --web`
times CoreMark under Node in every dispatch form against the native build,
under the same rules as every other timed result: the benchmark lock, and a
start only once the machine's CPU load over 30 seconds is below 15%. On the
night of 7 to 8 December it waited about 17 minutes (stopped by hand so
that other work could go on) and then 2 hours, and gave up: 41 samples between 15.9%
and 65.0%, median 30.0%, most of it from programs that are not this
project's and were left alone. The harness is committed and the README says
"not measured"; an untimed CoreMark run under Node from development is not
quoted anywhere.

**The WASI side of the browser build, checked last, and one honest
failure.** A review at the end pointed out that standard input, standard
error and the virtual file system had no automated check, only the demo
page by hand. The Node check gained `--dir` and `--stdin`: SQLite, a
directory with a SQL file, a script on standard input that reads it, writes
a database and makes one error. Steps, standard output, standard error,
exit code and the files left behind all agree with the native tool. The
state hashes do not, from about step 75,000: bisecting at 100-step
resolution put the first difference inside `__wasilibc_nocwd_fstatat`,
called from SQLite's `unixFullPathname` as it opens the database, that is,
an `lstat()` of the pre-opened directory. The deterministic host normalises
timestamps and file numbers but passes a directory's size and link count
through, and Emscripten's in-memory file system reports 4,096 bytes for a
directory. So `--deterministic` is repeatable on one file system, not
across two. The check reports 2 failed of 7 and was left failing; the fix
(fixing those fields in deterministic mode) would change what every earlier
deterministic run saw, and was not made at the end of the milestone.

The same review moved the browser build's long CI steps (WebAssembly unit
tests and spec suites) behind a manual start, leaving the build and its
Node check on every push, as the project's rule for cheap default jobs
asks.

## After milestone 5: the open ends

**The five unit tests that failed under Node on Windows were a sandbox
hole.** Built with Emscripten and run under Node (`NODERAWFS`, Node's
direct file-system access), 5 of the 99 unit tests failed with error 8, a
bad descriptor, on the pre-opened directory itself. The same tests passed
on Linux (CI at `98dabc5`: `99 tests, 64001 checks, 0 failed tests`),
which pointed at Windows. The cause was in
Emscripten's `realpath()`, which understands neither a path that starts
with a drive letter nor `/tmp`. The pre-open was resolved through it, failed, and was
never opened. The fix takes the path as given, made absolute with the
working directory, when `realpath()` fails. Four tests then passed. The
fifth, `wasi_host_specific_path_tricks_name_nothing`, now failed for a
better reason: names such as `NUL`, `a:b` or a trailing dot passed the
POSIX backend's rules, and the backend reaches the Win32 API through Node,
where those names mean something else. So the browser build's tools could
reach a device name on Windows. Under Node on Windows the POSIX backend now
applies the Windows rules for names (`hostfs_names.cpp`, switched on by
`src/wasi/noderawfs.cpp`): 99 of 99 tests, 64,001 checks (100 and 64,016
once the next change added its test). The failures had
been put down to "a mismatch with Windows paths, not diagnosed". The
diagnosis found a real hole that the broken pre-open had been hiding.

**Deterministic mode, audited call by call.** Milestone 5 ended with SQLite
on a pre-opened directory giving different state hashes in the browser
build and the native tool. The cause was a directory's size and link count,
which deterministic mode passed through. Rather than fix those two fields,
every WASI preview 1 call was read for what it lets a program see of the
host. The result is the table in DESIGN section 10.1. Four more things were
passed through and differ between file systems:

- the order of a directory listing (NTFS collation, ext4 hash order,
  Emscripten creation order);
- inode numbers in directory entries;
- the reuse of a freed inode number, which ext4 does and the others do not;
- the type of the standard streams (a terminal, a file or a pipe, which
  changes libc's buffering).

Deterministic mode now gives the same answer for each. Directories report
4,096 bytes and one link. Listings are in byte order. File numbers are
handed out in the order the program first sees each file and are forgotten
when it removes the file. Standard streams behave as pipes. Recordings did
not need any of this: they log every answer and every byte written. A
recording made natively already replayed in the browser build, and that is
now part of the check, in both directions. The recording format did not
change, and older recordings still replay. What changed is what a live
`--deterministic` run sees, so every report built on one was run again.

The check is the Node check with a pre-opened directory, on SQLite and on a
small probe (`web/test/wasi/probe.c`) that asks each question in the table:

- before: 7 checks, 2 failed;
- after: SQLite 39,532,067 steps, 40 state hashes equal live and 40 + 40
  across hosts, 11 checks, 0 failed;
- negative control (`deterministic-dir-metadata-passthrough`, which passes
  the directory fields through again): 4 checks failed.

ext4's inode reuse is known from its documented behaviour, not seen here.
The CI job that runs the probe on Linux is the first place it can show up.

**`--fuel` was ignored in three of four modes.** `pendulum run --fuel N`
stopped a plain run. With `--record`, `--replay` or `--hashes`, which go
through a debugging session, it was ignored without a word: the run went to
the end. It came up because the page needed a native command for a game
that is still open, and could not say "stop at step N". It printed a
`--hashes` command instead. Now the session stops at the fuel too. It
reports the same trap, exit code and step count, and `stopped_by_fuel` in
`--stats`. `pendulum debug --fuel` is refused, because the debugger has
`goto`. The page's command is now `--fuel <end>`. `tests/cli/fuel.py` has
19 failures against the old binary and none against the new one.

**The page on a phone hid the one thing to do.** At 390 x 844 the timeline
began at 1,076 px and its "drag me backwards" hint at 1,042 px, both below
the first screen, under the header and the introduction. On narrow screens
the header is now compact and the introduction one line. The timeline sits
directly under the game, with the hint between them. The timeline now spans
544 to 616 px, and the page does not scroll sideways. The end-to-end check
now opens the page at that size and fails if any of these leaves the first
screen.

**The Pages build's warnings, read one by one.** Run 48053175443 succeeded
with six warning annotations and eleven compiler warnings in its log.

- **The rebuilt guests differed on Linux.** Every guest rebuilt on the
  Linux runner differed from the copy built on Windows, SQLite included
  (2,151,713 bytes against 2,148,733). The workflow only warned. A
  section-by-section comparison showed what moves with the host: the DWARF
  that wasi-sdk's libc carries (its strings name the directory it was built
  in, a drive-letter path on Windows) and the `producers` section (clang's version
  string, `23.1.0-rc3` on Windows and `23.1.0-wasi-sdk` on Linux, for the
  same LLVM commit). `build.py` now drops every custom section except
  `name` and `target_features`. Step counts and state hashes stay the same
  on both engines for all three guests (checked against the old files).
  The files themselves are smaller. A difference is now an error that
  stops the deploy and prints the per-section table.

  The next push failed there, which is what the hard failure is for. The
  small guests were now identical, but SQLite was not: 1,775,813 bytes on
  Linux against 1,775,797, with only the code and data sections different.
  Data was 16 bytes longer. `shell.c` keeps its `assert()`s, each stores
  `__FILE__`, and the file had been compiled from an absolute path. That
  path is the data directory on Windows and the runner's workspace on Linux,
  19 bytes longer, and every address after the string moved. To test that
  cause, SQLite was rebuilt on Windows with the Linux path mapped in
  (`-fmacro-prefix-map`) and the output named `sqlite3.wasm`, since the
  module name also goes into the name section. The result was the Linux
  file, SHA-256 for SHA-256. `build.py` now compiles SQLite from inside its
  source directory with bare file names. It no longer copies the
  real-program comparison's binary, and two builds from directories of
  different lengths are identical. The page's SQLite has the same 981,121
  steps and output as before but another state hash, so its end-to-end
  report was run again.
- **The wasi-sdk download was not pinned.** It is now checked against the
  SHA-256 that GitHub publishes for the release asset, which equals the
  digest the run printed.
- **Eleven compiler warnings.** These `-Wshorten-64-to-32` warnings came from
  the 32-bit build: table and memory indices narrowed after their bounds
  checks. They are now explicit casts, plus one in the debugger that the
  page's build does not compile.

One annotation said that four actions still targeted Node 20; they were
moved to the majors that run on Node 24. The other three came from the
cache service, which answered 400 and "services aren't available". That
was an outage, and the workflow cannot fix it.

**`f32.min` stays a documented miss.** The fuzzer's counters already said
why: `min` was given zeros of opposite sign 0 times, with generator
revision 4 and with revision 5. Revision 3's find is described as luck, and
no new generator was written.

## Before the repository went public: an outside reading

An independent verifier read a fresh clone against its own claims and
found these, all fixed in one commit:

- **Claims stronger than the evidence.** The README said Pendulum runs
  CPython, SQLite, QuickJS and Lua "natively and in a browser"; only SQLite,
  a WASI probe and the page's own programs have run in a browser. The page
  said it records "every instruction"; it records the host's answers and
  checkpoints, and re-executes. "All 46" WASI calls: 46 are registered, and
  six of them only return an error. The README's opening said every number
  traces to `reports/`; a few come from this log or from CI logs, and now
  say so where they appear.
- **Stale statements.** "Milestone 5's commits have not been through CI" and
  "the probe step has not run yet" were false by then: CI was green on all
  four jobs at `922b0ba` and `63d459d`, the probe at 11 checks, 0 failed,
  and the WASI suite at 72 of 72 on both engines. The README now cites run
  ids. The summary table gained a column naming the commit each result was
  measured at and the engine changes made since.
- **One wrong number**: 283,281 checkpoints thinned in the property test;
  the report says 283,279.
- **"4 to 74 failing commands"** for the three planted bugs could not be
  traced to anything; CI's negative controls print 2, 4 and 61 on Tier A for
  both engines, the same as this log's first run, and the README now says
  that.
- **The resume bullets** repeated verb roots and opened one bullet with a
  word that implies hand-typed code. They were rewritten, and
  `scripts/check_bullets.py` (in `ctest`, with a self-test that plants four
  kinds of error) now fails if a bullet's number is missing from its
  footnote or a cited report key is missing or holds another value.
- **A sister project's path** was the default for Playwright in
  `web/test/pw.mjs`. The default is now `$PENDULUM_DATA/playwright`, and
  `scripts/public_paths.py` checks code and configuration files for
  drive-letter paths as well as documents, with a planted line it must
  flag.
- `THIRD_PARTY.md` now lists the benchmark inputs and comparison engines,
  and the wasi-libc linked into the committed guest binaries.
- **Reports measured before later engine changes.** The reference engine's
  real-program list was run again at `63d459d` (21 minutes, not timed), in a
  clean worktree of that commit with the main checkout's `build/pendulum`
  (the same sources; the build was up to date, hence `<local>/pendulum` in
  the report's command): 44 of 44, as before; the report it replaces was of `2f515bc`, before the
  `throw_ref` bounds check and the WASI host's changes. Both spec suites
  were run again at `63d459d` on the reference and `fast` engines without
  replacing the report (of `b65d244`), in a tree whose only uncommitted
  changes were to documents and scripts: the same totals and the same step
  count on all 406 files. The real-program SQLite is still compiled from
  absolute paths, so its SHA-256 depends on the build directory; it was
  left so, since every real-program report was measured on that binary,
  and the README says so.
