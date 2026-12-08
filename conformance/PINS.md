# Pinned external oracles

Everything Pendulum is measured against is pinned here. The machine-readable
copy that the scripts read is `pins.json` in this directory; the two must agree.

## WebAssembly spec test suite

Source: <https://github.com/WebAssembly/spec>, directory `test/core`, `.wast` files only.

| Tier | Tag | Commit | Files | Commands |
|---|---|---|---|---|
| A | `wg-2.0` | `fffc6e12fa454e475455a7b58d3b5dc343980c10` | 148 | 54,006 |
| B | `wg-3.0` | `9d36019973201a19f9c9ebb0f10828b2fe2374aa` | 258 | 65,199 |

A "command" is one entry of the `commands` array that `wasm-tools json-from-wast`
produces for a `.wast` script (a module definition, an assertion, an action or a
`register`). The per-type breakdown of both totals is in `pins.json`.

`scripts/fetch_spec.py` clones each tag shallowly with `core.autocrlf=false`
(some tests are about carriage returns, so the files must be byte-exact) and
refuses to continue if `HEAD` is not the commit above. `scripts/conformance.py`
re-derives the file and command counts, including the per-type counts, from its
own conversion on every run and stops if any differs from the pin.

## Converter

`wasm-tools json-from-wast`, wasm-tools 1.263.0. wabt's `wast2json` 1.0.42 was
not used because it cannot parse 23 of the 258 files in the `wg-3.0` suite.
On the 148 `wg-2.0` files both tools produce the same 54,006 commands.

Pendulum has no text-format parser (a stated non-goal). Commands that exist
only as text (`assert_malformed` with `module_type: "text"`) cannot be run and
are counted as the `text-format` skip category. A text command for which the
converter also emitted a binary (`binary_filename`) is run from that binary.

## WASI test suite

Source: <https://github.com/WebAssembly/wasi-testsuite>, branch
`prod/testsuite-base`, commit `de056c60895ff589996da758c91200cda41feebe`
(127 test binaries). `scripts/fetch_wasi_testsuite.py` fetches exactly that
commit and verifies it.

Pendulum implements WASI preview 1, so the denominator is the **72 preview-1
tests**: AssemblyScript 12, C 14, Rust 46. The other 55 are preview-3 tests,
which need the component model; they are reported as a counted out-of-scope
category and never appear in a pass rate. `scripts/wasi_testsuite.py` checks
these counts on every run and stops if they differ.

Comparison runtimes for that suite, run in the same session on the same
machine: wasmtime 51.0.0 (release binary) and WAMR `iwasm` 2.4.3 at commit
`fd3c104` (fast interpreter, built locally from source).

## Real programs

`conformance/real_programs/programs.json` pins every download by SHA-256:

| Program | Version | Where the binary comes from |
|---|---|---|
| CPython | 3.15.2 | `brettcannon/cpython-wasi-build` release `v3.15.2` (the build repository of CPython's WASI maintainer; python.org publishes no WASI binaries) |
| CPython's own tests | 3.15.2 | `Lib/test` from the `python/cpython` source tag `v3.15.2` |
| QuickJS-ng | 0.18.0 | the project's own `qjs-wasi.wasm` release asset |
| SQLite | 3.54.1 | built locally from the official amalgamation with wasi-sdk 34 (no trustworthy WASI binary is published) |
| Lua | 5.5.1 | built locally from lua.org's source with wasi-sdk 34; uses the exception-handling proposal for `setjmp`/`longjmp` |
| wabt tools | (as in wasm3 `28ecb9a`) | `wat2wasm`, `wasm-objdump`, `wasm2wat` compiled to WASI, from the wasm3 repository's test programs |

The oracle for these is wasmtime 51.0.0. The list of invocations
(`conformance/real_programs/invocations.json`) was committed before Pendulum
was first run against it, and entries are never removed.

## Differential fuzzing

Generator: `wasm-tools smith` 1.263.0 with the flags recorded in
`scripts/fuzz.py` and in every fuzz report. Oracle: wasmtime 51.0.0 through its
C API (`wasmtime-v51.0.0-x86_64-mingw-c-api.zip`, SHA-256
`7380597d71b0a6ccbe19cdb0fa53dde11fcae7ce68915dd84eab650cedc6f64c`), Cranelift
with NaN canonicalisation switched on.

## Benchmarks

The set, the procedure and the targets are in `bench/` and were committed
before the fast engine was written. Programs:

| Workload | Program | Where it comes from |
|---|---|---|
| CoreMark | `coremark.wasm` (34,896 bytes) | the wasm3 repository at commit `28ecb9a`, `test/wasi/coremark` (wasi-sdk, `-O3`); pinned by SHA-256 in `conformance/real_programs/programs.json` |
| SQLite | `sqlite3.wasm` 3.54.1 | the binary of the real-program list above; workload `bench/workloads/workload.sql` |
| CPython | `python.wasm` 3.15.2 | the binary of the real-program list; workload `bench/workloads/workload.py` |
| Script engine | QuickJS-ng 0.18.0 `qjs-wasi.wasm` | the binary of the real-program list; workload `bench/workloads/workload.js` |
| Compression | `brotli.wasm`, input `alice29.txt` (152,089 bytes), quality 11 | the wasm3 repository at `28ecb9a`, `test/wasi/brotli`; both pinned by SHA-256 |
| Numeric kernel | `c-ray.wasm`, its `scene` file, 640x480 | the wasm3 repository at `28ecb9a`, `test/wasi/c-ray`; both pinned by SHA-256 |

Baselines, all on the same machine in the same session as Pendulum:

| Engine | Version | Build |
|---|---|---|
| wasm3 | 0.9.2, commit `28ecb9af` | from source, GCC 16.2, CMake `Release` (its default flags) |
| WAMR classic interpreter | 2.4.3, commit `fd3c104f` | from source, GCC 16.2, CMake `Release`, `-DWAMR_BUILD_INTERP=1 -DWAMR_BUILD_FAST_INTERP=0 -DWAMR_BUILD_AOT=0 -DWAMR_BUILD_JIT=0 -DWAMR_BUILD_FAST_JIT=0 -DWAMR_BUILD_SIMD=0 -DWAMR_BUILD_LIBC_WASI=1 -DWAMR_BUILD_TAIL_CALL=1 -DWAMR_BUILD_CALL_INDIRECT_OVERLONG=1 -DWAMR_BUILD_EXTENDED_CONST_EXPR=1 -DWAMR_BUILD_REF_TYPES=1`, plus a one-line patch so that it builds with MinGW |
| WAMR fast interpreter | same commit | the same with `-DWAMR_BUILD_FAST_INTERP=1` and SIMD on |
| wasmi | 2.0.4 | the project's prebuilt Windows release binary |
| wasmtime, Pulley interpreter | 51.0.0 | the release binary, `wasmtime run --target pulley64` |
| wasmtime, Cranelift JIT (context only) | 51.0.0 | the release binary, default settings |

Run-time settings are the engines' defaults, with the exceptions listed in
`bench/README.md`. WAMR's own build passes `-mindirect-branch-register` to
every file; that was left as its build system sets it.

## Browser build

| Tool | Version | Used for |
|---|---|---|
| Emscripten SDK | 7.0.1 (`emsdk install 7.0.1`) | `scripts/build_web.sh`: the browser build and, with `--tools`, the command-line tools and unit tests as WebAssembly; the CI job pins the same version |
| Node.js | 24.19.0, the one the SDK ships (the system's 24.12.0 also used for the Node check) | running those under `web/test/node_check.mjs`, `scripts/conformance.py --runner build-web/...` and the unit tests; CI uses Node 22 |

Built and checked with these only. Not pinned by a script: the SDK is
installed by hand locally and by `mymindstorm/setup-emsdk` in CI.
