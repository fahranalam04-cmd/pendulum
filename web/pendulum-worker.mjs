// The engine in a Web Worker. The page talks to it through
// web/pendulum-client.mjs; nothing here touches the DOM.
//
// Protocol: the page posts {id, method, args}; the worker answers
// {id, result} or {id, error}. Byte results (memory, output, recordings)
// come back as transferred ArrayBuffers. "runSliced" runs forward in slices
// of fuel, posting {event: "progress", id, state} after each slice and
// yielding to the event loop between slices, so that a {method: "pause"}
// posted meanwhile stops it at the next slice boundary. With
// {through: "breakpoints"} it does not stop at breakpoints inside recorded
// history but lists the steps where it passed one (state.stops), e.g. to
// find every frame of a recording in one call; it stops at the first
// breakpoint reached live. "batch" runs a list of calls, [[method, ...args],
// ...], in one message and answers with the list of their results (byte
// results transferred), so a page that needs several things per frame
// waits for one round trip.
import createPendulum from './dist/pendulum-web.mjs';
import { PendulumEngine } from './engine.mjs';

const enginePromise = PendulumEngine.create(createPendulum);
let pauseRequested = false;

const yieldToEvents = () => new Promise((resolve) => setTimeout(resolve, 0));

async function runSliced(engine, id, { slice = 1_000_000, maxSteps = Infinity, through } = {}) {
  pauseRequested = false;
  const start = engine.state().step;
  const stops = through === 'breakpoints' ? [] : undefined;
  const done = (st) => (stops ? { ...st, stops } : st);
  for (;;) {
    const left = maxSteps - (engine.state().step - start);
    let st = engine.run(Math.max(0, Math.min(slice, left)));
    while (stops && st.reason.stop === 'breakpoint' && st.replaying && st.step - start < maxSteps) {
      stops.push(st.step);
      st = engine.run(Math.max(0, Math.min(slice, maxSteps - (st.step - start))));
    }
    self.postMessage({ event: 'progress', id, state: st });
    if (st.reason.stop !== 'step') return done(st);    // ended, breakpoint or watchpoint
    if (st.step - start >= maxSteps) return done(st);
    await yieldToEvents();
    if (pauseRequested) return done({ ...engine.state(), reason: { stop: 'paused' } });
  }
}

function call(engine, method, args) {
  if (typeof engine[method] !== 'function' || method.startsWith('_') || method === 'constructor')
    throw new Error(`no such method: ${method}`);
  return engine[method](...args);
}

const isBytes = (v) => v instanceof Uint8Array;
const detach = (u8) => u8.buffer.slice(u8.byteOffset, u8.byteOffset + u8.byteLength);

const bytesResults = new Set(['readMemory', 'output', 'exportRecording', 'readFile']);

self.onmessage = async (event) => {
  const { id, method, args = [] } = event.data;
  if (method === 'pause') {
    pauseRequested = true;
    self.postMessage({ id, result: true });
    return;
  }
  try {
    const engine = await enginePromise;
    let result;
    if (method === 'runSliced') result = await runSliced(engine, id, args[0]);
    else if (method === 'batch') {
      const results = [];
      const transfer = [];
      for (const [name, ...callArgs] of args[0]) {
        let r;
        try {
          r = call(engine, name, callArgs);
        } catch (e) {
          r = { error: String(e && e.message ? e.message : e) };
        }
        if (isBytes(r)) {
          r = detach(r);
          transfer.push(r);
        }
        results.push(r);
      }
      self.postMessage({ id, result: results }, transfer);
      return;
    } else result = call(engine, method, args);
    if (bytesResults.has(method)) {
      const buffer = result.buffer.slice(result.byteOffset, result.byteOffset + result.byteLength);
      self.postMessage({ id, result: buffer, bytes: true }, [buffer]);
    } else {
      self.postMessage({ id, result });
    }
  } catch (e) {
    self.postMessage({ id, error: String(e && e.message ? e.message : e) });
  }
};
