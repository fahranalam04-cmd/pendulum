// The engine in a Web Worker. The page talks to it through
// web/pendulum-client.mjs; nothing here touches the DOM.
//
// Protocol: the page posts {id, method, args}; the worker answers
// {id, result} or {id, error}. Byte results (memory, output, recordings)
// come back as transferred ArrayBuffers. "runSliced" runs forward in slices
// of fuel, posting {event: "progress", id, state} after each slice and
// yielding to the event loop between slices, so that a {method: "pause"}
// posted meanwhile stops it at the next slice boundary.
import createPendulum from './dist/pendulum-web.mjs';
import { PendulumEngine } from './engine.mjs';

const enginePromise = PendulumEngine.create(createPendulum);
let pauseRequested = false;

const yieldToEvents = () => new Promise((resolve) => setTimeout(resolve, 0));

async function runSliced(engine, id, { slice = 1_000_000, maxSteps = Infinity } = {}) {
  pauseRequested = false;
  const start = engine.state().step;
  for (;;) {
    const left = maxSteps - (engine.state().step - start);
    const st = engine.run(Math.max(0, Math.min(slice, left)));
    self.postMessage({ event: 'progress', id, state: st });
    if (st.reason.stop !== 'step') return st;          // ended, breakpoint or watchpoint
    if (st.step - start >= maxSteps) return st;
    await yieldToEvents();
    if (pauseRequested) return { ...engine.state(), reason: { stop: 'paused' } };
  }
}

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
    else if (typeof engine[method] === 'function' && !method.startsWith('_')) result = engine[method](...args);
    else throw new Error(`no such method: ${method}`);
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
