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
