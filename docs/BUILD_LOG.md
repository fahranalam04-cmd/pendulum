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
`D:/tools/realprog/pyvenv.cfg`: it had derived a directory from `argv[0]`,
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
