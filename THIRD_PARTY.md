# Third-party material

No third-party source code is vendored or fetched into the build. The engine,
tools and tests depend only on the C++20 standard library.

Committed binaries that contain third-party code: `web/guests/clapper/clapper.wasm`,
`web/guests/quicksort/quicksort.wasm` and `web/test/wasi/probe.wasm` are this
project's own C (`clapper.c`, `quicksort.c`, `probe.c`) compiled with wasi-sdk 34,
which links **wasi-libc** and compiler-rt into each statically. (The page's
`sqlite3.wasm` is not committed: `web/guests/build.py` builds it, and the
site distributes it; see below.) wasi-libc's own code is
under Apache-2.0 WITH LLVM-exception, Apache-2.0 or MIT, at the user's choice;
the parts it incorporates keep their licences: musl (MIT), cloudlibc
(BSD-2-Clause), dlmalloc (CC0), musl-fts (BSD-3-Clause). That is what the
`LICENSE` file of WebAssembly/wasi-libc says on its main branch, which was read
for this; the SDK's exact revision ships no licence files. compiler-rt is
Apache-2.0 WITH LLVM-exception. `tests/debugger/demo.wasm` and
`conformance/real_programs/fixtures/add.wasm` contain no third-party code
(`demo.c` is built with `-nostdlib`).

The browser build is the exception in what it *produces*: compiling with
Emscripten links Emscripten's runtime into the output, so
`web/dist/pendulum-web.mjs` and `.wasm` (and the tools built with
`scripts/build_web.sh --tools`) contain third-party code under these
licences. That output is not committed (`web/dist/` is ignored); whoever
distributes a build carries these notices with it.

| What | In the output as | Licence |
|---|---|---|
| Emscripten 7.0.1: the JavaScript runtime it emits around the module (loading, the virtual file system, the heap) | `pendulum-web.mjs` | MIT or University of Illinois/NCSA, at the user's choice |
| musl libc, as adapted by Emscripten | `pendulum-web.wasm` | MIT |
| LLVM libc++, libc++abi and compiler-rt, as shipped with Emscripten | `pendulum-web.wasm` | Apache-2.0 WITH LLVM-exception |
| dlmalloc (Doug Lea), Emscripten's default allocator | `pendulum-web.wasm` | public domain (CC0) |

The page published with GitHub Pages (`web/index.html`, assembled by
`scripts/build_site.sh`, deployed by `.github/workflows/pages.yml`)
distributes, besides the engine build above:

| What | In the site as | Licence |
|---|---|---|
| SQLite 3.54.1, the shell and library, compiled with wasi-sdk 34 | `guests/sqlite/sqlite3.wasm` | public domain |
| wasi-libc and compiler-rt, as shipped with wasi-sdk 34, linked into each guest | `guests/*/*.wasm` | as above: wasi-libc Apache-2.0 WITH LLVM-exception, Apache-2.0 or MIT, with musl (MIT), cloudlibc (BSD-2-Clause), dlmalloc (CC0) and musl-fts (BSD-3-Clause) inside; compiler-rt Apache-2.0 WITH LLVM-exception |

The two small guests (`web/guests/clapper`, `web/guests/quicksort`) are this
project's own code. The page also asks Google Fonts for three typefaces at
run time (Big Shoulders Display, Instrument Sans, JetBrains Mono, all SIL
Open Font License 1.1); nothing of them is in the repository or the site, and
the page falls back to system fonts when they do not load.

Used to build and check the page, not distributed: wasi-sdk 34 (Apache-2.0
WITH LLVM-exception) and Playwright with Chromium (Apache-2.0; Chromium under
BSD-style and other licences), installed outside the repository.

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
| Emscripten SDK 7.0.1 and the Node.js it ships | compiling and checking the browser build | MIT or University of Illinois/NCSA (Emscripten); MIT (Node.js) |

Benchmark inputs (`bench/`), downloaded by `scripts/fetch_real_programs.py`
from the wasm3 repository at commit `28ecb9a` (`test/wasi/...`) and checked
against the SHA-256 in `conformance/real_programs/programs.json`; not
distributed with this repository:

| What | Used for | Licence |
|---|---|---|
| CoreMark (EEMBC), `coremark.wasm` | integer benchmark | Apache-2.0, with EEMBC's CoreMark acceptable-use agreement for the name and published scores |
| Brotli 1.2.0 (Google), `brotli.wasm` | compression benchmark | MIT |
| `alice29.txt` (152,089 bytes) of the Canterbury corpus, Lewis Carroll's *Alice's Adventures in Wonderland* | Brotli's input | the 1865 text is in the public domain; the corpus file's own terms were not checked |
| c-ray (John Tsiombikas), `c-ray.wasm` and its `scene` file | floating-point benchmark | GPL-2.0-or-later (header of `c-ray-f.c` in the same directory); only the compiled binary is run, nothing of it is distributed |

Comparison engines for the benchmarks, obtained by hand at the versions in
`conformance/PINS.md` and given to `scripts/bench.py` by path (`--wasm3`,
`--iwasm-classic`, `--iwasm-fast`, `--wasmi`, `--wasmtime`); not distributed:

| What | How obtained | Licence |
|---|---|---|
| wasm3 0.9.2, commit `28ecb9af` | built from source (CMake `Release`) | MIT |
| WAMR `iwasm` 2.4.3, commit `fd3c104f`, classic and fast interpreters | built from source with the flags in `conformance/PINS.md` | Apache-2.0 WITH LLVM-exception |
| wasmi 2.0.4 | the project's prebuilt Windows release binary | MIT or Apache-2.0, at the user's choice (`license` in its `Cargo.toml`, main branch) |
| wasmtime 51.0.0, Pulley and Cranelift | the release binary (also listed above) | Apache-2.0 WITH LLVM-exception |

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
