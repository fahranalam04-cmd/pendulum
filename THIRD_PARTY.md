# Third-party material

No third-party source code is vendored or fetched into the build. The engine,
tools and tests depend only on the C++20 standard library.

Used at test time, fetched by script at pinned versions (see `conformance/PINS.md`):

| What | Used for | Licence |
|---|---|---|
| WebAssembly/spec test suite, tags `wg-2.0` and `wg-3.0` | conformance oracle | Apache-2.0 (W3C Software and Document licence for the spec text) |
| `wasm-tools` 1.263.0 (Bytecode Alliance) | converting `.wast` scripts to JSON and binaries; generating fuzz inputs (`smith`) | Apache-2.0 WITH LLVM-exception |
| WebAssembly/wasi-testsuite, commit `de056c6` | WASI conformance oracle | Apache-2.0 |
| wasmtime 51.0.0 (Bytecode Alliance), command line and C API | reference runtime for the real-program comparison; fuzzing oracle | Apache-2.0 WITH LLVM-exception |
| WAMR `iwasm` 2.4.3 | comparison runtime for the WASI suite | Apache-2.0 WITH LLVM-exception |
| CPython 3.15.2 (WASI build and `Lib/test`) | real program under test | PSF-2.0 |
| SQLite 3.54.1 | real program under test | public domain |
| QuickJS-ng 0.18.0 | real program under test | MIT |
| Lua 5.5.1 | real program under test | MIT |
| wabt tools compiled to WASI (from the wasm3 repository) | real programs under test | Apache-2.0 (wabt), MIT (wasm3) |

None of these is distributed with this repository; scripts fetch them at the
pins in `conformance/`. `tools/fuzz/wasmtime_side.cpp` is this project's own
code written against wasmtime's public C headers and links to its library
only when the fuzzing oracle is built.

Design influences, read as documentation only (no code was copied from another
WebAssembly implementation):

- The WebAssembly specification, in particular the appendix "Validation
  Algorithm", which `src/wasm/validator.cpp` follows.
- Ben L. Titzer, "A fast in-place interpreter for WebAssembly" (OOPSLA 2022),
  for the idea that validation can resolve all control flow ahead of time.
- The `rr` record-and-replay debugger's published design, for identifying a
  point in an execution by a count of events.
