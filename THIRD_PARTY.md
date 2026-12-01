# Third-party material

No third-party source code is vendored or fetched into the build. The engine,
tools and tests depend only on the C++20 standard library.

Used at test time, fetched by script at pinned versions (see `conformance/PINS.md`):

| What | Used for | Licence |
|---|---|---|
| WebAssembly/spec test suite, tags `wg-2.0` and `wg-3.0` | conformance oracle | Apache-2.0 (W3C Software and Document licence for the spec text) |
| `wasm-tools` 1.263.0 (Bytecode Alliance) | converting `.wast` scripts to JSON and binaries | Apache-2.0 WITH LLVM-exception |

Design influences, read as documentation only (no code was copied from another
WebAssembly implementation):

- The WebAssembly specification, in particular the appendix "Validation
  Algorithm", which `src/wasm/validator.cpp` follows.
- Ben L. Titzer, "A fast in-place interpreter for WebAssembly" (OOPSLA 2022),
  for the idea that validation can resolve all control flow ahead of time.
- The `rr` record-and-replay debugger's published design, for identifying a
  point in an execution by a count of events.
