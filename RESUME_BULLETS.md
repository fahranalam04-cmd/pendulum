# Resume bullets

**Pendulum (WebAssembly Runtime with Time-Travel Debugging) | C++20 · WebAssembly · WASI · Emscripten · Python · Differential Fuzzing**

- Built a WebAssembly runtime from scratch in C++20 with two interpreters checked step for step; it passes 115,233 of 119,205 spec commands with **0 failures** and matches wasmtime byte for byte on 43 of 44 real-program runs[^1]
- Designed reverse execution on 4 KiB dirty-page checkpoints and a log of host-call answers; 31 of 31 real-program recordings replay to identical states, and a step back takes **about 1 ms** for a 10.5% recording cost[^2]
- Implemented a register-form interpreter with fused instructions and computed-goto dispatch, **5.65x** the reference engine and **2.82x** WAMR's classic interpreter on shared workloads, though 0.87x wasm3 and 0.73x wasmi[^3]
- Wrote a differential fuzzer against wasmtime's C API with planted-bug controls: **0 divergences** in 131,261 modules, and an exception generator that caught in 21 modules a planted bug smith missed in 2,000[^4]

## Alternates

- Ported the runtime to the browser with Emscripten and a Web Worker API; SQLite's **2.2B steps** rewind to the native tool's **224 state hashes**, and runs that use a directory match natively, live or replayed[^5]
- Measured a 256 MiB checkpoint-memory bound that thins old history: SQLite's 8.1B-step recording kept **237 MB** of checkpoints instead of **1.19 GB**, at 1.32x a plain run's time against 1.15x unbounded[^6]
- Diagnosed an exception-landing bug that all 115,233 passing spec commands missed, then counted why fuzzing had too: smith reached that path **0 times** in 1,232 modules, a purpose-built generator **1,438 times**[^7]
- Hardened a WASI preview 1 layer (all 46 calls) against sandbox escapes via .., symlinks, drive letters and device names; it passes **67 of 72** WASI tests, the same as wasmtime here, against WAMR's 59[^8]

Read before using: the speed bullet says plainly that Pendulum is slower than
wasm3 and wasmi; keep that half if the bullet is shortened. The WAMR classic
figure is 2.82x over the three workloads both engines completed; the report's
"at least 19.16x" counts WAMR's three timeouts as 600 s and is not the number
to quote. The code was written by AI coding agents under the owner's
direction (README, "How this was built"); be ready to say so.

## Footnotes (every number traces to a file and key)

All measurements on one shared laptop (11th Gen Intel Core i7-11800H, 16 GB, Windows 10, GCC 16.2 Release builds) unless stated.

[^1]: `reports/conformance.json`: `engines.<config>.tiers["wg-2.0"].totals` (52,915 passed, 0 failed, 1,091 skipped of 54,006) and `["wg-3.0"].totals` (62,318 / 0 / 2,881 of 65,199), identical for the reference engine and all seven fast configurations; `.step_comparison`: 406 of 406 files with the reference engine's step count. Skips are a committed list (`conformance/skips.json`: text format, unimplemented proposals). `reports/real_programs.fast.json`: `summary.identical_to_wasmtime` = 43 of `summary.invocations` = 44 (stdout, stderr, exit code and every file written; wasmtime 51.0.0); the 44th prints a clock-seeded hash-table address.
[^2]: `reports/timetravel.json`: `determinism.summary` (31 recordings of CPython, SQLite, QuickJS, Lua and wabt runs replayed with no files, clock or arguments; state checksums compared at 1,098 or more steps each). `reports/timetravel_overhead.json`: `summary.recording_slowdown` (geometric mean 1.105 over six workloads, five interleaved runs each under the benchmark lock, commit `b487fe0`, machine load 9% to 41% between rounds) and `summary.per_workload_by_checkpoint_interval.<workload>["4000000"].reverse_step_ms.median` (0.53 to 1.35 ms; 200 reverse steps per workload). That measurement has no bound on checkpoint memory; with the default 256 MiB bound added later, recording SQLite costs 1.32x instead of 1.15x (`reports/timetravel_bound.json`, `summary.recording_slowdown.per_workload.sqlite`), so say "unbounded" if asked.
[^3]: `reports/benchmarks.json`: `summary.pendulum_fast_versus.<engine>.geometric_mean_speedup`: `pendulum-reference` 5.65, `wasm3` 0.87, `wasmi` 0.73; for `wamr-classic` `geometric_mean_speedup_without_those` = 2.82 (CoreMark, Brotli and c-ray, the three workloads WAMR classic finished within 600 s) (wasm3 over five workloads: it cannot run CPython). Five interleaved runs of each pair, medians, under the machine's benchmark lock at commit `9bde5f3`; CoreMark plus SQLite, CPython, QuickJS, Brotli and c-ray workloads.
[^4]: `reports/fuzz.json`: `runs["campaign-1"]` to `runs["campaign-7-rev5-exceptions"]`, `modules_executed_on_both_engines` summed (131,261), `divergences` empty in each; 1,927,678 calls, 5.99 CPU-hours. `runs["planted-rev6-fast:catch-all-receives-values"].modules_until_detected` = 21 (both comparisons) and `runs["planted-rev5-fast:catch-all-receives-values"]`: `detected` false after `seeds_tried` = 2,000.
[^5]: `reports/conformance.json`: `engines["wasm-node:<config>"]` (reference, fast, fast-switch, fast-switch-plain, fast-goto, fast-goto-plain) and `engines["wasm-node-tailcall:<config>"]` (fast-tail, fast-tail-plain): the same totals as natively, `.step_comparison` 406 of 406 files against the native reference engine. Emscripten 7.0.1, Node 24.19.0. `reports/web.json`: `checks["sqlite3.wasm ..."]` (`steps` 2,230,661,879, `state_hashes_compared` 224, `failed` 0; each hash reached by going backwards from the end); `checks["sqlite3.wasm /work/db.sqlite"]` (`checks` 11, `failed` 0; `state_hashes_compared` 40 live, `across_hosts` 40 + 40 replayed native to browser and browser to native).
[^6]: `reports/timetravel_bound.json`: `summary.per_workload_with_the_default_memory_bound.sqlite.checkpoint_bytes` = 237,021,171 against `summary.per_workload_by_checkpoint_interval.sqlite["4000000"].checkpoint_bytes` = 1,192,200,844 unbounded; `summary.recording_slowdown.per_workload.sqlite` = 1.3245 and `summary.recording_slowdown_without_the_memory_bound.per_workload.sqlite` = 1.1481. Five interleaved runs each, benchmark lock, commit `e906147`, load 13.0% once the lock was held.
[^7]: The bug and its fix: `docs/BUILD_LOG.md`, milestone 4 ("A bug in the reference engine ..."); the spec suite passes with and without it on every configuration. `reports/fuzz_observability_rev5.json`: `per_instruction.catch_all.times_observable` = 0 with `modules_counted` = 1,232; `reports/fuzz_observability_rev6.json`: `per_instruction.catch_all.times_observable` = 1,438 in 1,500 modules.
[^8]: `reports/wasi_testsuite.json`: `runtimes.<name>.preview1` (wasi-testsuite commit `de056c6`, 72 preview-1 tests): Pendulum 67 on each engine, wasmtime 51.0.0 67, WAMR 2.4.3 59. The five failures create symbolic links, which Windows refuses without Developer Mode; the Linux CI job required 72 of 72 at commit `f73a61a`. Sandbox tests: `tests/test_wasi.cpp`.
