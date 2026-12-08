// The page's side of the Worker: every PendulumEngine method as an async
// call, plus runSliced/pause and progress events. See web/API.md.
//
//   const p = new PendulumClient(new URL('./pendulum-worker.mjs', import.meta.url));
//   await p.load(wasmBytes, { args: ['sqlite3', ':memory:', 'select 1;'] });
//   await p.runSliced({ slice: 1_000_000 }, (state) => drawTimeline(state));
//   await p.runTo(12345);
//   const bytes = await p.readMemory(0x1000, 256);
export class PendulumClient {
  constructor(workerUrl) {
    this.worker = new Worker(workerUrl, { type: 'module' });
    this.nextId = 1;
    this.pending = new Map();
    this.worker.onmessage = (e) => this.#receive(e.data);
    this.worker.onerror = (e) => {
      for (const { reject } of this.pending.values()) reject(new Error(e.message || 'worker error'));
      this.pending.clear();
    };
    return new Proxy(this, {
      get(target, name) {
        if (name in target || typeof name !== 'string') {
          const v = target[name];
          return typeof v === 'function' ? v.bind(target) : v;
        }
        if (name === 'then') return undefined;  // not a thenable
        return (...args) => target.call(name, ...args);
      },
    });
  }

  #receive(msg) {
    const p = this.pending.get(msg.id);
    if (!p) return;
    if (msg.event === 'progress') {
      p.onProgress?.(msg.state);
      return;
    }
    this.pending.delete(msg.id);
    if (msg.error !== undefined) p.reject(new Error(msg.error));
    else p.resolve(msg.bytes ? new Uint8Array(msg.result) : msg.result);
  }

  /** Calls `method` on the engine in the worker. */
  call(method, ...args) {
    return this.#post(method, args);
  }

  #post(method, args, onProgress, transfer = []) {
    const id = this.nextId++;
    return new Promise((resolve, reject) => {
      this.pending.set(id, { resolve, reject, onProgress });
      this.worker.postMessage({ id, method, args }, transfer);
    });
  }

  /** Loads a module; the bytes are copied to the worker. */
  load(wasm, options = {}) {
    return this.#post('load', [wasm, options]);
  }

  /** Runs forward in fuel slices; `onProgress(state)` after each slice. */
  runSliced(options = {}, onProgress = undefined) {
    return this.#post('runSliced', [options], onProgress);
  }

  /** Stops a runSliced at its next slice boundary. */
  pause() {
    return this.#post('pause', []);
  }

  terminate() {
    this.worker.terminate();
  }
}
