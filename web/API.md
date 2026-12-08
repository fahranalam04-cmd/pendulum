# Pendulum in the browser: the JavaScript API

The engine compiled to WebAssembly with Emscripten, run in a Web Worker so
that the page stays responsive while a program runs, and driven by
messages. This is the interface a front end (a timeline scrubber, a memory
heat map, a call-stack view, a small game rewound) is written against.

| File | What it is |
|---|---|
| `web/dist/pendulum-web.mjs`, `.wasm` | the engine: built by `scripts/build_web.sh`, not committed |
| `web/engine.mjs` | `PendulumEngine`: the engine's C interface as a synchronous class (Worker or Node) |
| `web/pendulum-worker.mjs` | the Worker: one `PendulumEngine`, a message protocol, sliced runs |
| `web/pendulum-client.mjs` | `PendulumClient`: the page's side; every engine method as an async call |
| `web/src/pendulum_web.cpp` | the C interface over `Session` (`src/debug/session.h`) and WASI |
| `web/lab/` | the plain test page: load any WASI program, run it, drag a slider through it |
| `web/index.html`, `web/app/` | the showpiece page (the game, timeline, heat map, call stack); `web/guests/` holds the programs it runs |
| `web/test/node_check.mjs` | the automated check of the build under Node (CI job `wasm-node`) |

## Model

One Worker holds at most one loaded program: one WASI command, one session
over its `_start`. Every position in the run is a **step**, the number of
WebAssembly instructions executed since `_start` began (docs/DESIGN.md
section 3.1). Steps are JavaScript numbers; they are exact up to 2^53, about
104 days at a billion steps a second.

A program is recorded as it runs: every answer a host function gave (clock,
random bytes, input, file reads) goes into the input log, and checkpoints of
the whole state are taken every `checkpoint_interval` steps. Any earlier
step is reached by restoring the newest checkpoint at or before it and
re-executing from there with the host calls answered from the log. Nothing
outside the program's state is touched during that replay; in particular
the virtual file system and the captured output are *not* rewound (output
is filtered by step instead, below).

## Starting

```js
import { PendulumClient } from './pendulum-client.mjs';
const p = new PendulumClient(new URL('./pendulum-worker.mjs', import.meta.url));
const state = await p.load(wasmBytes, { args: ['sqlite3', ':memory:', 'select 1;'] });
await p.runSliced({ slice: 2_000_000 }, (s) => timeline.setEnd(s.step));
```

Inside a Worker or in Node, `PendulumEngine` is the same thing without the
messages:

```js
import createPendulum from './dist/pendulum-web.mjs';
import { PendulumEngine } from './engine.mjs';
const e = await PendulumEngine.create(createPendulum);
e.load(wasmBytes, { deterministic: true });
let s; do s = e.run(10_000_000); while (s.reason.stop === 'step');
```

## Types

```ts
type LoadOptions = {
  args?: string[];              // argv, including argv[0] (default ["program.wasm"])
  env?: string[];               // "NAME=value"
  preopens?: { host: string; guest: string }[];  // directories of the virtual file system
  engine?: string;              // "fast" (default) or "reference"; see "Dispatch" below
  deterministic?: boolean;      // fixed clock and "random" bytes, as `pendulum run --deterministic`
  checkpoint_interval?: number; // steps between checkpoints (default 1,000,000)
  checkpoint_budget_mb?: number;// bound on checkpoint memory (default 64; 0: none)
  max_memory_pages?: number;    // per-memory limit in 64 KiB pages
  invoke?: string;              // export to run instead of _start (no parameters)
  replay?: string;              // path in the virtual file system of a recording to replay
  replay_strict?: boolean;      // running past the recording's end is a divergence (default true)
};

type Location = { func: number; name: string; pc: number; op?: string; offset?: number };
// func: store address; name: from the name section, else the export name,
// else "func[i]"; pc: instruction index in the function; offset: byte
// offset of the instruction in the module (what "@offset" breakpoints use).

type Stop = { stop: 'step' | 'finished' | 'trapped' | 'exited' | 'diverged' | 'breakpoint'
                  | 'watchpoint' | 'start' | 'paused';
              trap?: string; exit_code?: number; message?: string };

type State = {
  reason?: Stop;          // why the call that returned this state stopped
  step: number;
  ended: boolean;         // at the end of the run (end says how it ended)
  end?: Stop;
  location?: Location;    // the next instruction (absent once ended)
  depth: number;          // call depth
  replaying: boolean;     // inside history: what happens next is already decided
  checkpoints: number; checkpoint_bytes: number; checkpoints_thinned: number;
  log_entries: number; log_bytes: number; memory_bytes: number;
};

type Value = { type: string; value: number | string | null; bits: string };
// i32 and references: numbers (null for a null reference); i64, f32, f64:
// strings, so that 64-bit integers, NaNs and -0 survive; v128: hex string.
// bits: the raw 64-bit slot in hex.

type Heat = { page_size: 4096; pages: number; resolution: number; intervals: number;
              heat: [page: number, intervals: number][] };
```

## Calls and what they cost

Costs are for the Worker's thread; the page only waits for the message.
"Replay" means re-executing instructions from a checkpoint: up to
`checkpoint_interval` steps, more where the memory bound has thinned old
checkpoints out (docs/DESIGN.md section 3.3). For scale: natively the
recorded SQLite workload re-executes up to 4 million steps per reverse step
where its checkpoints were kept (more across a stretch the bound thinned),
in roughly 1.4 ms median (reports/timetravel_bound.json); the
WebAssembly build has not been timed against native yet
(`scripts/bench.py --web` writes reports/web_bench.json when it is; see the
README, "In a browser"), so scale these by an unknown factor.

| Call | Returns | Cost |
|---|---|---|
| `load(wasm, options)` | `State` at step 0 | decode and validate the module, linear in its size; functions are translated for the fast engine on their first call |
| `unload()` | | frees everything |
| `state()` | `State` | constant |
| `run(steps)` | `State` | executes up to `steps` instructions; at full speed when no breakpoint or watchpoint is set, otherwise instruction by instruction around them. Takes checkpoints as it goes |
| `runSliced({slice, maxSteps, through}, onProgress)` (client) | `State` | `run(slice)` repeatedly, a progress message after each, until the end, a breakpoint, a watchpoint, `maxSteps` or `pause()`. With `through: 'breakpoints'` it runs on past breakpoints inside recorded history (`replaying`) and returns their steps in `state.stops` (every frame of a recorded game, in one call); it stops at the first breakpoint reached live |
| `batch([[method, ...args], ...])` (client) | array of results | the calls one after another in the Worker, answered in one message; byte results are transferred `ArrayBuffer`s, a failed call is `{error}` in its place. For a page that needs several things per frame or per drag event |
| `pause()` (client) | | takes effect at the next slice boundary |
| `runTo(step)` | `State` | forwards: executes (or replays) the distance. Backwards: one checkpoint restore (copies the pages that differ) plus a replay of up to one checkpoint interval |
| `step()`, `reverseStep()` | `State` | one instruction; backwards is a restore plus replay as for `runTo` |
| `next()`, `finish()` | `State` | executes until the call depth comes back: as long as the call takes |
| `reverseNext()`, `reverseFinish()` | `State` | searches backwards interval by interval: a restore and a replay per checkpoint interval searched |
| `reverseContinue()` | `State` | backwards to the previous breakpoint or watchpoint hit: replays each interval that could contain one, newest first |
| `snapshot()` | step | copies the pages written since the last checkpoint; that checkpoint is never thinned out |
| `fork()` | `State` | from inside history: forgets the recorded future and goes on live from here (below). Loads the module again and replays from step 0 to here at full speed: linear in the distance from the start |
| `checkpoints()` | `[step, pinned][]`, oldest first | linear in the number of checkpoints |
| `setBreakpoints(list)` | `{set: Location[], unknown: string[]}` | constant per breakpoint; while any is set, the fast engine stops at the segments that hold one |
| `watch(addr, len)` | | constant; while set, runs go instruction by instruction (len 0 clears) |
| `lastWrite(addr, len)` | `{step, where: Location, by_host, state}` or `null` | checks each checkpoint interval's dirty pages backwards, then replays only the intervals that wrote the range; moves to just after the write |
| `frames()` | `Location[]`, innermost first | linear in the depth |
| `locals(frame = 0)` | `{index, param, v: Value}[]` | linear in the locals (64 per declared group at most) |
| `stack()` | hex strings, top first | linear in the operand stack (slots carry no types) |
| `functions()` | `{index, name, imported, instructions}[]` | linear in the functions |
| `disassemble(func, from, count)` | `{name, instructions, code: {pc, offset, op, arg?}[]}` | linear in `count`. `func` is a store address as in a `Location`; `pc` is the engine's instruction index (what `Location.pc` and breakpoints use), `arg` the immediate as `pendulum inspect --code` prints it |
| `readMemory(addr, len)` | `Uint8Array` (transferred) | a copy of `len` bytes |
| `output(fd, step?)`, `outputText(fd, step?)` | bytes / string | linear in the output kept: what the program wrote to fd 1 or 2 *before* `step` (default: the current position) |
| `outputMarks(fd)` | `[step, bytes][]` | linear in the number of writes |
| `pushStdin(data)` | | appends to standard input |
| `heat(from, to)` | `Heat` | one pass over the page lists of the checkpoints in the range; executes nothing |
| `stateHash()` | hex string | hashes the whole state (all memory): linear in memory size |
| `exportRecording()` | `Uint8Array` | serialises the input log: linear in its size |
| `loadRecording(wasm, recording, options)` | `State` | `load` plus reading the log |
| `writeFile(path, data)`, `readFile(path)` | | the virtual file system (Emscripten MEMFS); give a directory to the program with `preopens` |

## Standard streams

Standard output and error are kept in the Worker, each write stamped with
the step at which the program made it, so `outputText(1, s)` is what the
program had printed when it stood at step `s`, and a scrubber shows the
output growing and shrinking without re-running anything. `outputMarks`
gives the stamps, for markers on a timeline.

Standard input is a queue filled with `pushStdin`. A read when the queue is
empty is the end of the input: the program is not suspended to wait for
more, so a program that reads its input should be given it before it runs
(for a game, the moves). Input is consumed only when the program is live;
replay answers the reads from the log.

When a recording is replayed (`loadRecording`, or a run rewound past an
earlier `load`), writes to standard output are answered from the log and do
not reach the capture: the log holds what the host returned, not the bytes
sent. Output of an imported recording is therefore empty.

## Forking: a different path from the past

Going back and running forward again replays what was recorded: the
session is *replaying* (`state.replaying`) until it reaches the end of its
log, and input pushed meanwhile waits in the queue. `fork()` makes the
current position the present instead. The session cannot cut its own log,
so the Worker loads the module again with the same options, gives the new
session the log entries made before this step (non-strict, so that past
the last of them it is live), replays to this step and swaps it in. Kept:
the output captured before this step, breakpoints, the watchpoint. Not
kept: checkpoints and pinned snapshots (they are taken again during the
replay), the standard input queue (emptied), and host state that is not in
the log, which only matters to a program that uses a deterministic host's
clock or random bytes after the fork: those start again from their first
value. A recording exported afterwards is the kept entries plus the new
ones, and replays natively like any other (`web/test/e2e.mjs` checks this
for the game).

## The heat map

`heat(from, to)` says which 4 KiB pages of memory 0 were written between
two steps and in how many checkpoint intervals, from the page lists the
checkpoints already hold. It runs nothing, so it is cheap enough to
redraw on every scrubber movement, and it is coarse: its resolution is the
checkpoint interval (`resolution`); intervals merged by thinning count
once; a checkpoint added while replaying after a jump back covers every page
written since the checkpoint the replay started from, so counts are an
upper bound. Pages written since the newest checkpoint before the current
position count as one more interval when that position is inside the
range. For exact per-instruction attribution use `lastWrite` or a
watchpoint.

## Recordings

`exportRecording()` produces the command-line tool's format, tied to the
module by a digest: a recording made in the browser replays with
`pendulum run --replay FILE program.wasm`, and one made with
`pendulum run --record` loads here. `web/test/node_check.mjs` checks the
first direction against the native binary.

## Dispatch

Under Emscripten `fast` means `fast-goto`, as natively, but WebAssembly has
no indirect jump: Clang compiles the computed goto (labels as values) into
a `br_table`, so `fast-goto` and `fast-switch` both dispatch through a
table switch there, from differently shaped code. Tail-call dispatch needs the WebAssembly
tail-call proposal (`scripts/build_web.sh --tail-call`). All of them pass
both spec tiers under Node with the native reference engine's step counts
(reports/conformance.json, entries `wasm-node:*` and
`wasm-node-tailcall:*`). How fast each runs has not been measured.

## Limits

- One program per Worker; start more Workers for more programs.
- Calls posted while a `runSliced` is between slices run in between its
  slices; send only `pause()` while one is in progress.
- The host side (virtual file system, captured output) is not rewound.
- Standard input does not block (above).
- No threads, no sockets: WASI preview 1 as the native build has it.
- Memory: the Worker's WebAssembly heap holds the program's memory, the
  checkpoints (bounded by `checkpoint_budget_mb`) and the log; the heap
  is limited to 4 GiB.
