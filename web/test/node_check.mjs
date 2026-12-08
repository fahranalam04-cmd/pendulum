// The browser build, checked under Node: the same module the Worker loads,
// driven through the same PendulumEngine class, on the debugger tests'
// program (tests/debugger/demo.wasm). What it checks:
//
//   - the program runs to the end and prints what it prints natively;
//   - step counts and state hashes at fixed steps, reached by going
//     *backwards* from the end, equal the native tool's (`pendulum run
//     --deterministic --hashes F --hash-every N`): with --native, against a
//     live run of the native binary; without, against web/test/expected.json,
//     which a native run wrote (--write-expected);
//   - breakpoints, call stack with names, locals, watchpoint,
//     reverse-continue and last-write give the answers the native
//     debugger's transcript (tests/debugger/watch.expected) gives;
//   - output as of a step, the heat map, snapshots;
//   - fork (go back, then go on live), the checkpoint list, disassembly;
//   - a recording exported here replays in a fresh load to the same hash,
//     and (with --native) in the native tool.
//
//   node web/test/node_check.mjs [--native build/pendulum.exe] [--write-expected]
//                                [--program file.wasm [--every N] [--dir HOST::GUEST]... [--stdin FILE] [--cross]
//                                 [--native-arg ARG]... [--expect-failures] [--label KEY] -- program arguments...]
//
// --native-arg passes ARG to every run of the native tool; with a planted
// bug (--native-arg --plant --native-arg NAME, a build with planted bugs)
// and --expect-failures it is a negative control, which passes when the
// checks fail. --label names the report entry.
//
// --program runs the hash comparison only, on another program (SQLite, say),
// and needs --native. With --dir and --stdin it also checks the WASI side of
// the browser build: each HOST directory is copied twice, into a scratch
// directory for the native tool and into the browser build's virtual file
// system, the program gets FILE on standard input (pushed through the API),
// and standard output, standard error, the exit code and every file in the
// directories afterwards must be the same as natively. --report FILE adds this run's result to FILE (JSON,
// one entry per program, keyed by program and arguments), with the commit,
// Node version and machine; paths in it are made public as
// scripts/public_paths.py does.
import { execFileSync, spawnSync } from 'node:child_process';
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import { fileURLToPath, pathToFileURL } from 'node:url';

const here = path.dirname(fileURLToPath(import.meta.url));
const root = path.resolve(here, '..', '..');
const args = process.argv.slice(2);
const opt = (name) => {
  const i = args.indexOf(name);
  return i >= 0 ? args[i + 1] : undefined;
};
const native = opt('--native');
const writeExpected = args.includes('--write-expected');
const program = opt('--program');
const dashdash = args.indexOf('--');
const programArgs = dashdash >= 0 ? args.slice(dashdash + 1) : [];
const ownArgs = dashdash >= 0 ? args.slice(0, dashdash) : args;
const dirs = ownArgs.flatMap((a, i) => (a === '--dir' ? [ownArgs[i + 1].split('::')] : []));
const stdinPath = opt('--stdin');
const dist = opt('--dist') ?? path.join(root, 'web', 'dist');
const reportPath = opt('--report');
// A negative control (--expect-failures) passes when the checks fail.
const expectFailures = args.includes('--expect-failures');
// Passed to every run of the native tool (for a negative control: --native-arg --plant --native-arg NAME).
const nativeExtra = ownArgs.flatMap((a, i) => (a === '--native-arg' ? [ownArgs[i + 1]] : []));

const { default: createPendulum } = await import(pathToFileURL(path.join(dist, 'pendulum-web.mjs')).href);
const { PendulumEngine } = await import(pathToFileURL(path.join(root, 'web', 'engine.mjs')).href);
const engine = await PendulumEngine.create(createPendulum);

let checks = 0;
let failures = 0;
const failed = [];
const facts = {};
function check(what, ok, detail = '') {
  checks++;
  if (!ok) {
    failures++;
    failed.push(what);
    console.log(`FAIL ${what}${detail ? ': ' + detail : ''}`);
  }
}
function equal(what, got, want) {
  const g = JSON.stringify(got);
  const w = JSON.stringify(want);
  check(what, g === w, `got ${g}, want ${w}`);
}

const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'pendulum-web-check-'));

// Every file under a directory, as {relative path: hex of its bytes}.
function filesOf(read, list, dir) {
  const out = {};
  const walk = (d, rel) => {
    for (const [name, isDir] of list(d).sort((a, b) => (a[0] < b[0] ? -1 : 1))) {
      const r = rel ? `${rel}/${name}` : name;
      if (isDir) walk(`${d}/${name}`, r);
      else out[r] = Buffer.from(read(`${d}/${name}`)).toString('hex');
    }
  };
  walk(dir, '');
  return out;
}
const hostList = (d) => fs.readdirSync(d, { withFileTypes: true }).map((e) => [e.name, e.isDirectory()]);
const memfsList = (d) => engine.fs.readdir(d).filter((n) => n !== '.' && n !== '..')
  .map((n) => [n, engine.fs.isDir(engine.fs.stat(`${d}/${n}`).mode)]);

// The native tool's step count, final hash, hashes every `every` steps, and
// (for --dir/--stdin) its output and the files it left. `mode` is
// 'deterministic' (the default), 'record' (against the real host: real
// clock, real entropy, real files; the recording is returned) or 'replay'
// (from `recording`, with no directories and nothing on standard input:
// the host is not consulted).
let nativeRuns = 0;
function nativeRun(wasmPath, every, programArguments, mode = 'deterministic', recording = null) {
  const n = nativeRuns++;
  const hashes = path.join(tmp, `hashes-${n}.txt`);
  const stats = path.join(tmp, `stats-${n}.json`);
  const rec = path.join(tmp, `native-${n}.plog`);
  const dirArgs = [];
  if (mode !== 'replay') {
    dirs.forEach(([host, guest], i) => {
      const copy = path.join(tmp, `native-${n}-dir-${i}`);
      fs.cpSync(host, copy, { recursive: true });
      dirArgs.push('--dir', `${copy}::${guest}`);
    });
  }
  const modeArgs = mode === 'deterministic' ? ['--deterministic'] : mode === 'record' ? ['--record', rec] : ['--replay', rec];
  if (mode === 'replay') fs.writeFileSync(rec, recording);
  const r = spawnSync(native, ['run', ...nativeExtra, ...modeArgs, '--engine', 'fast', '--hashes', hashes, '--hash-every', String(every),
    '--stats', stats, ...dirArgs, wasmPath, ...programArguments],
  { input: stdinPath && mode !== 'replay' ? fs.readFileSync(stdinPath) : Buffer.alloc(0), maxBuffer: 1 << 30 });
  if (r.error) throw r.error;  // a nonzero exit code is the program's business
  const s = JSON.parse(fs.readFileSync(stats, 'utf8'));
  const lines = fs.readFileSync(hashes, 'utf8').trim().split(/\r?\n/).map((l) => l.split(' '));
  return {
    steps: s.steps, hash: s.state_hash, hashes: lines.map(([st, h]) => [Number(st), h]),
    stdout: r.stdout.toString('latin1'), stderr: r.stderr.toString('latin1'), exit: r.status,
    files: mode === 'replay' ? []
      : dirs.map((_, i) => filesOf((f) => fs.readFileSync(f), hostList, path.join(tmp, `native-${n}-dir-${i}`))),
    recording: mode === 'record' ? fs.readFileSync(rec) : null,
  };
}

// Hashes at the same steps, reached by running to the end and then going
// backwards through them, newest first.
// argv[0] as the native tool gives it: the file name without its directory.
// `mode` as for nativeRun; for the browser build 'record' is a live run on
// the host the browser build has (Emscripten's in-memory file system,
// JavaScript's clock and entropy), and its recording is exported.
let wasmRuns = 0;
function wasmHashes(wasm, argv0, programArguments, every, mode = 'deterministic', recording = null) {
  const n = wasmRuns++;
  const preopens = mode === 'replay' ? [] : dirs.map(([host, guest], i) => {
    const into = `/check/run-${n}/dir-${i}`;
    for (const [rel] of Object.entries(filesOf((f) => fs.readFileSync(f), hostList, host)))
      engine.writeFile(`${into}/${rel}`, fs.readFileSync(path.join(host, rel)));
    engine.fs.mkdirTree(into);
    return { host: into, guest };
  });
  const options = {
    deterministic: mode === 'deterministic', args: [argv0, ...programArguments], checkpoint_interval: every * 4, preopens,
  };
  if (mode === 'replay') engine.loadRecording(wasm, recording, options);
  else engine.load(wasm, options);
  if (stdinPath && mode !== 'replay') engine.pushStdin(new Uint8Array(fs.readFileSync(stdinPath)));
  let st;
  do st = engine.run(50_000_000); while (st.reason.stop === 'step');
  const end = st.step;
  const out = [];
  const steps = [];
  for (let s = every; s < end; s += every) steps.push(s);
  for (const s of steps.reverse()) {
    engine.runTo(s);
    out.push([s, engine.stateHash()]);
  }
  engine.runTo(end);
  out.reverse();
  out.push([end, engine.stateHash()]);
  return {
    steps: end, hash: engine.stateHash(), hashes: out,
    stdout: Buffer.from(engine.output(1)).toString('latin1'), stderr: Buffer.from(engine.output(2)).toString('latin1'),
    exit: st.end?.exit_code ?? 0,
    files: preopens.map(({ host }) => filesOf((f) => engine.readFile(f), memfsList, host)),
    recording: mode === 'record' ? engine.exportRecording() : null,
  };
}

if (program) {
  if (!native) throw new Error('--program needs --native');
  const wasm = fs.readFileSync(program);
  const every = Number(opt('--every') ?? 10_000_000);
  const n = nativeRun(program, every, programArgs);
  const w = wasmHashes(wasm, path.basename(program), programArgs, every);
  equal(`${path.basename(program)}: step count`, w.steps, n.steps);
  equal(`${path.basename(program)}: final state hash`, w.hash, n.hash);
  equal(`${path.basename(program)}: ${n.hashes.length} hashes, reached backwards`, w.hashes, n.hashes);
  if (dirs.length || stdinPath) {
    equal(`${path.basename(program)}: standard output`, w.stdout, n.stdout);
    equal(`${path.basename(program)}: standard error`, w.stderr, n.stderr);
    equal(`${path.basename(program)}: exit code`, w.exit, n.exit);
    equal(`${path.basename(program)}: files in the directories afterwards`, w.files, n.files);
    Object.assign(facts, {
      wasi: {
        directories: dirs.length, stdin_bytes: stdinPath ? fs.statSync(stdinPath).size : 0,
        stdout_bytes: n.stdout.length, stderr_bytes: n.stderr.length, exit_code: n.exit,
        files_compared: n.files.reduce((k, f) => k + Object.keys(f).length, 0),
      },
    });
  }
  Object.assign(facts, { steps: w.steps, native_steps: n.steps, hash_every: every, state_hashes_compared: n.hashes.length });
  console.log(`${path.basename(program)}: ${w.steps} steps, ${w.hashes.length} state hashes compared`);

  // ---- across hosts: a recording made on one replays on the other ----
  // Recorded against each side's real host (its own clock, entropy and file
  // system), replayed on the other side with no directories and nothing on
  // standard input; every state hash must be the recording side's.
  if (dirs.length || stdinPath || args.includes('--cross')) {
    const name = path.basename(program);
    const nr = nativeRun(program, every, programArgs, 'record');
    const wr = wasmHashes(wasm, name, programArgs, every, 'replay', nr.recording);
    equal(`${name}: native recording replayed in the browser build, step count`, wr.steps, nr.steps);
    equal(`${name}: native recording replayed in the browser build, ${nr.hashes.length} hashes`, wr.hashes, nr.hashes);
    const ww = wasmHashes(wasm, name, programArgs, every, 'record');
    const nw = nativeRun(program, every, programArgs, 'replay', ww.recording);
    equal(`${name}: browser recording replayed natively, step count`, nw.steps, ww.steps);
    equal(`${name}: browser recording replayed natively, ${ww.hashes.length} hashes`, nw.hashes, ww.hashes);
    facts.across_hosts = {
      native_recording_replayed_in_browser_build: { steps: nr.steps, state_hashes_compared: nr.hashes.length, log_bytes: nr.recording.length },
      browser_recording_replayed_natively: { steps: ww.steps, state_hashes_compared: ww.hashes.length, log_bytes: ww.recording.length },
    };
    console.log(`${name}: across hosts, ${nr.hashes.length} + ${ww.hashes.length} state hashes compared`);
  }
} else {
  const demoPath = path.join(root, 'tests', 'debugger', 'demo.wasm');
  const demo = fs.readFileSync(demoPath);
  const expectedPath = path.join(here, 'expected.json');

  // ---- against the native tool ----
  const w = wasmHashes(demo, 'demo.wasm', [], 50);
  let want;
  if (native) {
    want = nativeRun(demoPath, 50, []);
    if (writeExpected) fs.writeFileSync(expectedPath, JSON.stringify(want, null, 1) + '\n');
  } else {
    want = JSON.parse(fs.readFileSync(expectedPath, 'utf8'));
  }
  equal('demo: step count', w.steps, want.steps);
  equal('demo: final state hash', w.hash, want.hash);
  equal('demo: state hashes every 50 steps, reached backwards', w.hashes, want.hashes);
  Object.assign(facts, { steps: w.steps, hash_every: 50, state_hashes_compared: want.hashes.length });

  // ---- the debugger's answers (tests/debugger/watch.expected) ----
  let st = engine.load(demo, { deterministic: true });
  equal('starts at step 0 in _start', [st.step, st.location.name, st.location.pc], [0, '_start', 0]);
  const fns = engine.functions().map((f) => f.name);
  for (const name of ['_start', 'fill', 'sum', 'square', 'print']) check(`function list has ${name}`, fns.includes(name), fns.join(','));

  engine.watch(0x1000c, 4);
  st = engine.run(1e9);
  equal('watchpoint 1', [st.reason.stop, st.step, st.location.name, st.location.pc], ['watchpoint', 101, 'fill', 17]);
  equal('call stack at watchpoint 1', engine.frames().map((f) => `${f.name}+${f.pc}`), ['fill+17', '_start+1']);
  st = engine.run(1e9);
  equal('watchpoint 2', [st.reason.stop, st.step], ['watchpoint', 432]);
  st = engine.run(1e9);
  equal('the end', [st.ended, st.end.stop, st.step], [true, 'finished', 936]);
  equal('standard output', engine.outputText(1), '1345\n');
  check('output marks', engine.outputMarks(1).length === 1);
  const printedAt = engine.outputMarks(1)[0][0];
  equal('output as of the step of the write', engine.outputText(1, printedAt), '');
  equal('output as of the step after it', engine.outputText(1, printedAt + 1), '1345\n');
  equal('memory at 0x10000', Array.from(engine.readMemory(0x10000, 16)), [1, 0, 0, 0, 2, 0, 0, 0, 5, 0, 0, 0, 0x63, 0, 0, 0]);

  st = engine.reverseContinue();
  equal('reverse-continue 1', [st.reason.stop, st.step], ['watchpoint', 432]);
  st = engine.reverseContinue();
  equal('reverse-continue 2', [st.reason.stop, st.step], ['watchpoint', 101]);
  st = engine.reverseContinue();
  equal('reverse-continue 3', [st.reason.stop, st.step], ['start', 0]);
  engine.watch(0, 0);
  st = engine.run(1e9);
  const lw = engine.lastWrite(0x1000c, 4);
  equal('last-write 0x1000c', [lw.step, lw.where.name, lw.where.pc, lw.where.op, lw.state.step], [431, '_start', 4, 'i32.store', 432]);
  const lw2 = engine.lastWrite(0x10004, 4);
  equal('last-write 0x10004', [lw2.step, lw2.where.name, lw2.where.pc], [48, 'fill', 16]);
  equal('last-write of a range nothing wrote', engine.lastWrite(0x30000, 4), null);
  equal('memory now (step 49)', Array.from(engine.readMemory(0x10000, 12)), [1, 0, 0, 0, 2, 0, 0, 0, 0, 0, 0, 0]);
  equal('output as of step 49', engine.outputText(1), '');

  // ---- breakpoints, locals, stepping ----
  engine.runTo(0);
  const bp = engine.setBreakpoints(['square', 'nowhere']);
  equal('breakpoints set', [bp.set.map((l) => l.name), bp.unknown], [['square'], ['nowhere']]);
  st = engine.run(1e9);
  equal('breakpoint in square', [st.reason.stop, st.location.name], ['breakpoint', 'square']);
  equal('call stack in square', engine.frames().map((f) => f.name), ['square', 'fill', '_start']);
  const locals = engine.locals(0);
  equal('square(0): param 0', [locals[0].param, locals[0].v.type, locals[0].v.value], [true, 'i32', 0]);
  st = engine.run(1e9);
  equal('square(1): param 0', engine.locals(0)[0].v.value, 1);
  const at = st.step;
  st = engine.reverseStep();
  equal('reverse step', st.step, at - 1);
  st = engine.step();
  equal('step', st.step, at);
  st = engine.reverseFinish();
  equal('reverse-finish from square: back to the call in fill', [st.location.name, st.location.op, st.step], ['fill', 'call', at - 1]);
  engine.runTo(at);
  st = engine.finish();
  equal('finish: out of square into fill', [st.location.name, st.depth], ['fill', 2]);
  engine.setBreakpoints([]);
  check('operand stack is a list of hex slots', engine.stack().every((s) => /^[0-9a-f]{16}$/.test(s)));

  // ---- snapshot and heat map ----
  engine.runTo(300);
  equal('snapshot', engine.snapshot(), 300);
  st = engine.runTo(936);
  const heat = engine.heat(0, 936);
  check('heat map covers the memory', heat.pages === st.memory_bytes / 4096, JSON.stringify(heat).slice(0, 200));
  check('heat map: page 0x10 (0x10000, the table) was written', heat.heat.some(([p]) => p === 0x10), JSON.stringify(heat.heat));

  // ---- recordings ----
  const recording = engine.exportRecording();
  check('recording has bytes', recording.length > 0);
  const hashAtEnd = engine.stateHash();
  st = engine.loadRecording(demo, recording, { deterministic: true });
  check('replaying from the start', st.replaying === true);
  do st = engine.run(1e9); while (st.reason.stop === 'step');
  equal('replay reaches the same end', [st.step, engine.stateHash()], [936, hashAtEnd]);
  equal('replay output (fd_write answered from the log, not re-run)', engine.outputText(1), '');
  if (native) {
    const rec = path.join(tmp, 'demo.log');
    fs.writeFileSync(rec, recording);
    const stats = path.join(tmp, 'replay-stats.json');
    execFileSync(native, ['run', '--replay', rec, '--stats', stats, demoPath], { stdio: 'ignore' });
    const s = JSON.parse(fs.readFileSync(stats, 'utf8'));
    equal('native replay of the browser recording', [s.steps, s.state_hash], [936, hashAtEnd]);
  }

  // ---- fork, checkpoint list, disassembly ----
  st = engine.load(demo, { deterministic: true, checkpoint_interval: 100 });
  do st = engine.run(1e9); while (st.reason.stop === 'step');
  const cps = engine.checkpoints();
  check('checkpoint list starts at 0 and ascends', cps[0][0] === 0 && cps.every((c, i) => i === 0 || c[0] > cps[i - 1][0]),
    JSON.stringify(cps));
  equal('checkpoint list has one entry per checkpoint', cps.length, st.checkpoints);
  st = engine.runTo(300);
  const code = engine.disassemble(st.location.func, st.location.pc, 3);
  equal('disassembly at the current instruction', [code.name, code.code[0].pc, code.code[0].op, code.code[0].offset],
    [st.location.name, st.location.pc, st.location.op, st.location.offset]);
  check('fork from inside history', st.replaying === true);
  const hash300 = engine.stateHash();
  st = engine.fork();
  equal('fork: same step, now live', [st.step, st.replaying], [300, false]);
  equal('fork: same state', engine.stateHash(), hash300);
  equal('fork: output before the fork kept', engine.outputText(1), '');
  do st = engine.run(1e9); while (st.reason.stop === 'step');
  equal('fork: run on to the same end (the program has no input)', [st.step, engine.stateHash()], [936, hashAtEnd]);
  equal('fork: output made live after the fork', engine.outputText(1), '1345\n');
  equal('fork at a live position does nothing', engine.fork().step, 936);
}

fs.rmSync(tmp, { recursive: true, force: true });
if (reportPath) writeReport();
console.log(`${checks} checks, ${failures} failed${native ? ' (against the native tool)' : ' (against web/test/expected.json)'}`);
// Not process.exit(): on Windows, Node 24 sometimes aborts in libuv (src\win\async.c,
// "!(handle->flags & UV_HANDLE_CLOSING)") when exiting that way, after the checks
// have passed, which turned a pass into exit code 127.
if (expectFailures) console.log(failures ? 'negative control: the checks failed, as they must' : 'negative control NOT detected');
process.exitCode = (expectFailures ? !failures : failures) ? 1 : 0;

// ---- the report ----
function publicPath(p) {
  const norm = (x) => x.replace(/\\/g, '/').replace(/\/+$/, '');
  const n = norm(p);
  const roots = [[norm(root), '.']];
  if (process.env.PENDULUM_DATA) roots.push([norm(path.resolve(process.env.PENDULUM_DATA)), '$PENDULUM_DATA']);
  for (const [r, name] of roots) {
    if (n.toLowerCase() === r.toLowerCase()) return name;
    if (n.toLowerCase().startsWith(r.toLowerCase() + '/')) {
      const rest = n.slice(r.length + 1);
      return name === '.' ? rest : `${name}/${rest}`;
    }
  }
  return `<local>/${path.basename(n)}`;
}
function git(...a) {
  try {
    return execFileSync('git', a, { cwd: root, encoding: 'utf8', stdio: ['ignore', 'pipe', 'ignore'] }).trim();
  } catch {
    return null;
  }
}
function emscriptenVersion() {
  try {
    return fs.readFileSync(path.join(process.env.EMSDK, 'upstream', 'emscripten', 'emscripten-version.txt'), 'utf8')
      .trim().replace(/"/g, '');
  } catch {
    return null;
  }
}
function writeReport() {
  const key = opt('--label') ?? (program ? [path.basename(program), ...programArgs].join(' ') : 'demo.wasm');
  const doc = fs.existsSync(reportPath) ? JSON.parse(fs.readFileSync(reportPath, 'utf8')) : {};
  doc.what = 'The browser build (web/dist/pendulum-web.mjs) checked under Node by web/test/node_check.mjs: '
    + 'step counts and state hashes reached by going backwards, compared with the native tool; for the demo '
    + 'program also the debugger answers of tests/debugger/watch.expected and a recording replayed natively; '
    + 'for a program given --dir/--stdin also its standard output and error, exit code and the files it left.';
  doc.checks = doc.checks ?? {};
  doc.checks[key] = {
    checks, failed: failures, failed_checks: failed,
    ...(expectFailures ? { negative_control: nativeExtra.join(' '), detected: failures > 0 } : {}),
    compared_against: native ? 'the native tool, run live' : 'web/test/expected.json',
    ...facts,
    meta: {
      date: new Date().toISOString(),
      node: process.version,
      // The SDK the environment points at, which scripts/build_web.sh used if
      // web/dist was built in this environment (not read from the build).
      emscripten_sdk: emscriptenVersion(),
      platform: `${os.platform()} ${os.release()}`,
      cpu_name: os.cpus()[0]?.model ?? null,
      git_commit: git('rev-parse', 'HEAD'),
      git_dirty: git('status', '--porcelain', '--', '.', ':(exclude)reports') ? true : false,  // as scripts/bench.py
      // Host paths only (a drive letter, a one-letter mount, a POSIX home
      // directory, as scripts/public_paths.py recognises them); a guest path such as
      // /work/db.sqlite is left as it is.
      command: 'node ' + process.argv.slice(1)
        .map((a) => (/^[A-Za-z]:[\\/]|^\/(?:[a-z]|home|Users)\//.test(a) ? publicPath(a) : a)).join(' '),
      timing: 'none: this is a correctness check, nothing in it is timed',
    },
  };
  fs.writeFileSync(reportPath, JSON.stringify(doc, null, 1) + '\n');
}
