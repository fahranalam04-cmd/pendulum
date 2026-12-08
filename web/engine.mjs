// PendulumEngine: the engine's C interface (web/src/pendulum_web.cpp) as a
// JavaScript class. It runs wherever the Emscripten module runs: in a Web
// Worker (web/pendulum-worker.mjs), or directly in Node (web/test). Every
// method is synchronous and runs on the calling thread; the costs are in
// web/API.md. Step counts are plain numbers (exact up to 2^53).

const MOVES = { step: 0, reverseStep: 1, next: 2, reverseNext: 3, finish: 4, reverseFinish: 5, reverseContinue: 6 };

export class PendulumEngine {
  /** @param {object} module  what createPendulum() from dist/pendulum-web.mjs resolved to */
  constructor(module) {
    this.m = module;
    this.fs = module.FS;
    this.decoder = new TextDecoder();
  }

  /** Creates the Emscripten module and wraps it. */
  static async create(createPendulum, moduleOptions = {}) {
    return new PendulumEngine(await createPendulum(moduleOptions));
  }

  // ---- marshalling ----

  #cstr(text) {
    const n = this.m.lengthBytesUTF8(text) + 1;
    const p = this.m._malloc(n);
    this.m.stringToUTF8(text, p, n);
    return p;
  }

  #bytes(u8) {
    const p = this.m._malloc(Math.max(1, u8.length));
    this.m.HEAPU8.set(u8, p);
    return p;
  }

  #json(ptr) {
    if (!ptr) throw new Error(this.m.UTF8ToString(this.m._pw_error()));
    return JSON.parse(this.m.UTF8ToString(ptr));
  }

  // ---- loading ----

  /**
   * Loads a module and starts its _start at step 0.
   * @param {Uint8Array} wasm
   * @param {object} options  LoadOptions in web/API.md
   * @returns {object} State
   */
  load(wasm, options = {}) {
    const w = this.#bytes(wasm);
    const c = this.#cstr(JSON.stringify(options));
    try {
      return this.#json(this.m._pw_load(w, wasm.length, c));
    } finally {
      this.m._free(w);
      this.m._free(c);
    }
  }

  unload() {
    this.m._pw_unload();
  }

  // ---- the virtual file system (Emscripten MEMFS) ----

  writeFile(path, data) {
    const dir = path.slice(0, path.lastIndexOf('/'));
    if (dir) this.fs.mkdirTree(dir);
    this.fs.writeFile(path, data);
  }

  readFile(path) {
    return this.fs.readFile(path);
  }

  // ---- moving ----

  state() {
    return this.#json(this.m._pw_state());
  }

  /** Forward at most `steps`; stops at the end, a breakpoint or the watchpoint. */
  run(steps) {
    return this.#json(this.m._pw_run(steps));
  }

  /** To an exact step, either direction. */
  runTo(step) {
    return this.#json(this.m._pw_run_to(step));
  }

  step() { return this.#move('step'); }
  reverseStep() { return this.#move('reverseStep'); }
  next() { return this.#move('next'); }
  reverseNext() { return this.#move('reverseNext'); }
  finish() { return this.#move('finish'); }
  reverseFinish() { return this.#move('reverseFinish'); }
  reverseContinue() { return this.#move('reverseContinue'); }

  #move(name) {
    return this.#json(this.m._pw_move(MOVES[name]));
  }

  /** Pins a checkpoint here; returns its step. */
  snapshot() {
    return this.m._pw_snapshot();
  }

  /**
   * Forgets the recorded future after the current position so that the run
   * goes on live from here (a different path). Replays from step 0 to get
   * here; see web/API.md.
   */
  fork() {
    return this.#json(this.m._pw_fork());
  }

  /** [[step, pinned], ...] for every checkpoint, oldest first. */
  checkpoints() {
    return this.#json(this.m._pw_checkpoints());
  }

  // ---- breakpoints, watchpoints, history ----

  /** @param {string[]} locations  "name", "name+pc", "#index+pc" or "@offset" */
  setBreakpoints(locations) {
    const c = this.#cstr(locations.join('\n'));
    try {
      return this.#json(this.m._pw_set_breakpoints(c));
    } finally {
      this.m._free(c);
    }
  }

  /** Watches [addr, addr+len) of memory 0; len 0 clears. */
  watch(addr, len) {
    if (!this.m._pw_watch(addr, len)) throw new Error(this.m.UTF8ToString(this.m._pw_error()));
  }

  /** The last write to [addr, addr+len) before here; moves there. null if none. */
  lastWrite(addr, len) {
    return this.#json(this.m._pw_last_write(addr, len));
  }

  // ---- inspecting ----

  frames() { return this.#json(this.m._pw_frames()); }
  locals(frame = 0) { return this.#json(this.m._pw_locals(frame)); }
  stack() { return this.#json(this.m._pw_stack()); }
  functions() { return this.#json(this.m._pw_functions()); }
  /** Instructions [from, from + count) of function `func` (a store address, as in a Location). */
  disassemble(func, from = 0, count = 32) { return this.#json(this.m._pw_disassemble(func, from, count)); }
  stateHash() { return this.m.UTF8ToString(this.m._pw_state_hash()); }

  /** A copy of [addr, addr+len) of memory 0. */
  readMemory(addr, len) {
    const p = this.m._pw_memory(addr, len);
    if (!p) throw new Error(this.m.UTF8ToString(this.m._pw_error()));
    return this.m.HEAPU8.slice(p, p + len);
  }

  /** Bytes written to fd 1 or 2 before position `step` (default: here). */
  output(fd = 1, step = undefined) {
    const at = step ?? this.state().step;
    const p = this.m._pw_output(fd, at);
    if (!p) throw new Error(this.m.UTF8ToString(this.m._pw_error()));
    return this.m.HEAPU8.slice(p, p + this.m._pw_result_len());
  }

  outputText(fd = 1, step = undefined) {
    return this.decoder.decode(this.output(fd, step));
  }

  /** [[step, bytes], ...] for every write to fd 1 or 2. */
  outputMarks(fd = 1) {
    return this.#json(this.m._pw_output_marks(fd));
  }

  /** Queues bytes (Uint8Array or string) on standard input. */
  pushStdin(data) {
    const u8 = typeof data === 'string' ? new TextEncoder().encode(data) : data;
    const p = this.#bytes(u8);
    try {
      this.m._pw_stdin_push(p, u8.length);
    } finally {
      this.m._free(p);
    }
  }

  /** Per-page write counts in (from, to], at checkpoint resolution. */
  heat(from, to) {
    return this.#json(this.m._pw_heat(from, to));
  }

  // ---- recordings ----

  /** The recording so far, in the command-line tool's format. */
  exportRecording() {
    const path = '/tmp/pendulum-recording.log';
    this.fs.mkdirTree('/tmp');
    const c = this.#cstr(path);
    try {
      if (!this.m._pw_save_recording(c)) throw new Error(this.m.UTF8ToString(this.m._pw_error()));
    } finally {
      this.m._free(c);
    }
    const bytes = this.fs.readFile(path);
    this.fs.unlink(path);
    return bytes;
  }

  /** Loads `wasm` to replay `recording` (from exportRecording or `pendulum run --record`). */
  loadRecording(wasm, recording, options = {}) {
    const path = '/tmp/pendulum-replay.log';
    this.fs.mkdirTree('/tmp');
    this.fs.writeFile(path, recording);
    try {
      return this.load(wasm, { ...options, replay: path });
    } finally {
      this.fs.unlink(path);
    }
  }
}
