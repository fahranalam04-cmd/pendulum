// The page's side of the engine: one PendulumClient (the engine runs in a
// Web Worker), one request in flight at a time, the latest seek target
// winning over older ones, and every move answered together with what the
// page shows at the new position, in one batched message.
import { PendulumClient } from '../pendulum-client.mjs';
import { exportedAddresses } from './wasm-meta.mjs';

const RUN_TO_FRAME = 50_000_000;  // a frame is ~120,000 steps; this only bounds a runaway

export class Driver {
  constructor(onView, onStatus) {
    this.client = new PendulumClient(new URL('../pendulum-worker.mjs', import.meta.url));
    this.onView = onView;
    this.onStatus = onStatus;
    this.guest = null;
    this.wasm = null;
    this.addr = {};
    this.state = null;
    this.end = 0;          // the furthest step reached: the present
    this.frames = [];      // game: the step of every frame boundary (read_input reached)
    this.checkpoints = [];
    this.marks = [];
    this.live = false;
    this.busy = false;
    this.queue = [];
    this.seekTarget = null;
    this.frameLocals = 0;  // which frame's locals the inspector shows
    this.code = new Map(); // func -> {from, to, name, instructions, code}
    this.heatTick = 0;
    this.generation = 0;   // bumped on every load, so stale answers are dropped
  }

  get isGame() { return this.guest?.kind === 'game'; }

  // ---- scheduling ----

  /** Runs `fn` when nothing else is in flight; resolves with its result. */
  enqueue(fn) {
    return new Promise((resolve, reject) => {
      this.queue.push(async () => {
        try { resolve(await fn()); } catch (e) { reject(e); }
      });
      this.pump();
    });
  }

  /** Moves to `step`; while a move is in flight only the newest target is kept. */
  seek(step) {
    this.seekTarget = Math.max(0, Math.min(Math.round(step), this.end));
    this.pump();
  }

  async pump() {
    if (this.busy) return;
    this.busy = true;
    try {
      for (;;) {
        let job = this.queue.shift();
        if (!job && this.seekTarget !== null) {
          const t = this.seekTarget;
          this.seekTarget = null;
          job = () => this.move([['runTo', t]], 'full');
        }
        if (!job) break;
        await job();
      }
    } finally {
      this.busy = false;
    }
  }

  // ---- loading ----

  async load(guest, wasm, { recording = null, onProgress } = {}) {
    const gen = ++this.generation;
    this.guest = guest;
    this.wasm = wasm;
    this.addr = exportedAddresses(wasm);
    this.code.clear();
    this.frames = [];
    this.marks = [];
    this.frameLocals = 0;
    this.live = false;
    const options = { ...guest.options, args: guest.args, env: guest.env };
    let st = recording
      ? await this.client.call('loadRecording', wasm, recording, { ...options, replay_strict: false })
      : await this.client.load(wasm, options);
    if (this.isGame) {
      await this.client.call('setBreakpoints', [guest.frameBreakpoint]);
      st = await this.client.runSliced({ slice: 20_000_000, through: 'breakpoints' }, (s) => onProgress?.(s));
      this.frames = [...(st.stops ?? [])];
      if (st.reason.stop === 'breakpoint') this.frames.push(st.step);
      this.live = !st.replaying && !st.ended;
    } else {
      st = await this.client.runSliced({ slice: 2_000_000 }, (s) => onProgress?.(s));
    }
    if (gen !== this.generation) return null;
    this.end = st.step;
    this.state = st;
    return st;
  }

  // ---- moves; each returns after the view of the new position is shown ----

  /** Calls that read what the page shows, in a fixed order, for one position. */
  viewCalls(level) {
    const g = this.guest;
    const calls = [];
    if (g.kind === 'game') {
      calls.push(['screen', ['readMemory', this.addr[g.screen.symbol], g.screen.width * g.screen.height]]);
      calls.push(['gstate', ['readMemory', this.addr[g.state.symbol], g.state.bytes]]);
    } else if (g.kind === 'bars') {
      calls.push(['bars', ['readMemory', this.addr[g.bars.symbol], g.bars.count * 4]]);
      calls.push(['gstate', ['readMemory', this.addr[g.state.symbol], g.state.bytes]]);
    }
    if (g.kind !== 'game') calls.push(['out', ['outputText', 1]]);
    if (this.pageSel != null) calls.push(['page', ['readMemory', this.pageSel * 4096, 4096]]);
    calls.push(['frames', ['frames']]);
    calls.push(['locals', ['locals', this.frameLocals]]);
    if (level === 'full' || ++this.heatTick % 6 === 0) {
      const recent = this.recentWindow();
      calls.push(['heat', ['heat', 0, '@step']]);
      calls.push(['heatRecent', ['heat', '@recent', '@step']]);
      calls.push(['cps', ['checkpoints']]);
      if (g.kind !== 'game') calls.push(['marks', ['outputMarks', 1]]);
      calls.recent = recent;
    }
    return calls;
  }

  recentWindow() {
    const interval = this.guest.options.checkpoint_interval;
    return this.isGame ? interval * 4 : Math.max(interval * 3, Math.round(this.end / 40));
  }

  /**
   * Runs `moves` ([method, ...args] each) and then reads the view. Calls in
   * the view that need the new step ('@step') are resolved in a second
   * batch only when present; the common path is one round trip.
   */
  async move(moves, level = 'tick') {
    const gen = this.generation;
    const view = this.viewCalls(level);
    const stepless = view.filter(([, c]) => !c.includes('@step') && !c.includes('@recent'));
    const later = view.filter(([, c]) => c.includes('@step') || c.includes('@recent'));
    const res = await this.client.call('batch', [...moves, ...stepless.map(([, c]) => c)]);
    if (gen !== this.generation) return null;
    const moveResults = res.slice(0, moves.length);
    for (const r of moveResults) if (r && r.error) throw new Error(r.error);
    let st = [...moveResults].reverse().find((r) => r && typeof r.step === 'number') ?? this.state;
    if (st && st.state && typeof st.state.step === 'number') st = st.state;  // lastWrite's answer
    const data = { moves: moveResults };
    stepless.forEach(([key], i) => { data[key] = res[moves.length + i]; });
    if (later.length) {
      const recent = Math.max(0, st.step - view.recent);
      const calls = later.map(([, c]) => c.map((a) => (a === '@step' ? st.step : a === '@recent' ? recent : a)));
      const res2 = await this.client.call('batch', calls);
      if (gen !== this.generation) return null;
      later.forEach(([key], i) => { data[key] = res2[i]; });
      data.recentFrom = recent;
    }
    this.absorb(st, data);
    return { state: st, data };
  }

  absorb(st, data) {
    this.state = st;
    if (this.isGame && st.reason?.stop === 'breakpoint' && !st.replaying) {
      // a live frame boundary: the present moves on
      if (!this.frames.length || st.step > this.frames[this.frames.length - 1]) this.frames.push(st.step);
    }
    if (!st.replaying) this.end = Math.max(this.end, st.step);
    this.live = this.isGame && !st.replaying && !st.ended;
    if (Array.isArray(data.cps)) this.checkpoints = data.cps;
    if (Array.isArray(data.marks)) this.marks = data.marks;
    this.onView(st, data);
    this.fetchCode(st);
  }

  /** Fetches instructions around the current one if the cache does not cover them. */
  fetchCode(st) {
    const loc = st.location;
    if (!loc) return;
    const have = this.code.get(loc.func);
    // covered: ten instructions of context on each side, or the function's start or end
    if (have && (have.from === 0 || loc.pc >= have.from + 10) && (have.to >= have.instructions || loc.pc < have.to - 10)) return;
    if (this.codePending) return; // one request at a time; the next view asks again
    this.codePending = true;
    const from = Math.max(0, loc.pc - 48);
    const gen = this.generation;
    this.queue.push(async () => {
      let c;
      try { c = await this.client.call('disassemble', loc.func, from, 112); } finally { this.codePending = false; }
      if (gen !== this.generation) return;
      this.code.set(loc.func, { ...c, from, to: from + c.code.length });
      this.onView(this.state, { codeOnly: true });
      // the program may have moved on while this was in flight
      const now = this.state?.location;
      if (now && (now.func !== loc.func || now.pc !== loc.pc)) this.fetchCode(this.state);
    });
    this.pump();
  }

  // ---- the operations the page offers ----

  /** One live frame of the game with this input byte. */
  liveFrame(input, frames = 1) {
    const moves = [];
    for (let i = 0; i < frames; i++) moves.push(['pushStdin', new Uint8Array([input])], ['run', RUN_TO_FRAME]);
    return this.enqueue(() => this.move(moves));
  }

  /** Forward through history (or a non-game program) by `count` frames or steps. */
  forward(count = 1) {
    if (this.isGame) return this.enqueue(() => this.move(Array.from({ length: count }, () => ['run', RUN_TO_FRAME])));
    return this.enqueue(() => this.move([['runTo', Math.min(this.end, (this.state?.step ?? 0) + count)]]));
  }

  /** Backward by `count` frames (game: the previous read_input) or steps. */
  backward(count = 1) {
    if (this.isGame) return this.enqueue(() => this.move(Array.from({ length: count }, () => ['reverseContinue'])));
    return this.enqueue(() => this.move([['runTo', Math.max(0, (this.state?.step ?? 0) - count)]]));
  }

  instruction(dir) {
    return this.enqueue(() => this.move([[dir > 0 ? 'step' : 'reverseStep']], 'full'));
  }

  finishOut(dir) {
    return this.enqueue(() => this.move([[dir > 0 ? 'finish' : 'reverseFinish']], 'full'));
  }

  goto(step) {
    return this.enqueue(() => this.move([['runTo', Math.max(0, Math.min(step, this.end))]], 'full'));
  }

  refresh() {
    return this.enqueue(() => this.move([['state']], 'full'));
  }

  /** "Who wrote this?": moves to just after the last write to [addr, addr+len). */
  whoWrote(addr, len) {
    return this.enqueue(async () => {
      const out = await this.move([['lastWrite', addr, len]], 'full');
      const lw = out?.data.moves[0];
      return lw && lw.step !== undefined ? lw : null;
    });
  }

  /** Makes the current position the present (web/API.md, Forking). */
  fork() {
    return this.enqueue(async () => {
      const at = this.state.step;
      await this.client.call('fork');
      this.frames = this.frames.filter((s) => s <= at);
      this.end = at;
      await this.move([['state']], 'full');
      return at;
    });
  }

  setFrameLocals(i) {
    this.frameLocals = i;
    return this.refresh();
  }

  exportRecording() {
    return this.enqueue(() => this.client.call('exportRecording'));
  }

  stateHash() {
    return this.enqueue(() => this.client.call('stateHash'));
  }
}
