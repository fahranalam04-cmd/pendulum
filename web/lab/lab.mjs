// The lab page (the plain test page): load a WASI command, run it to the end in fuel slices in
// the Worker, then drag the timeline to move the program to any step and see
// its output, call stack, locals and written memory as of that step.
//
//   index.html?wasm=<url>&args=<arguments, "quoted" if they have spaces>   loads and runs at once
import { PendulumClient } from '../pendulum-client.mjs';

const $ = (id) => document.getElementById(id);
const engine = new PendulumClient(new URL('../pendulum-worker.mjs', import.meta.url));
let wasm = null;
let end = 0;
let busy = false;

function status(text) {
  $('status').textContent = text;
}

async function show(state) {
  $('timeline').value = String(state.step);
  const where = state.ended ? `${state.end.stop}${state.end.exit_code !== undefined ? ' ' + state.end.exit_code : ''}`
    : `${state.location.name}+${state.location.pc} ${state.location.op ?? ''}`;
  status(`step ${state.step.toLocaleString()} of ${end.toLocaleString()} · ${where} · ${state.checkpoints} checkpoints, ` +
         `${(state.checkpoint_bytes / 1048576).toFixed(1)} MiB${state.replaying ? ' · replaying' : ''}`);
  $('out').textContent = await engine.call('outputText', 1, state.step) + await engine.call('outputText', 2, state.step);
  const frames = await engine.call('frames');
  const locals = frames.length ? await engine.call('locals', 0) : [];
  $('stack').textContent = frames.map((f) => `${f.name}+${f.pc}  ${f.op ?? ''}`).join('\n') +
    (locals.length ? '\n\n' + locals.slice(0, 24).map((l) => `${l.param ? 'param' : 'local'} ${l.index} = ${l.v.value} ${l.v.type}`).join('\n') : '');
  await drawHeat(state.step);
}

async function drawHeat(step) {
  const h = await engine.call('heat', 0, step);
  const c = $('heat');
  const ctx = c.getContext('2d');
  const pages = Math.max(1, h.pages);
  const cols = 512;
  const rows = Math.max(1, Math.ceil(pages / cols));
  c.height = rows;
  ctx.fillStyle = '#0b0d11';
  ctx.fillRect(0, 0, cols, rows);
  const max = h.heat.reduce((m, [, n]) => Math.max(m, n), 1);
  for (const [page, n] of h.heat) {
    const t = Math.sqrt(n / max);
    ctx.fillStyle = `rgb(${Math.round(80 + 175 * t)}, ${Math.round(60 + 120 * (1 - t))}, 60)`;
    ctx.fillRect(page % cols, Math.floor(page / cols), 1, 1);
  }
  $('heatinfo').textContent = `${h.heat.length} of ${h.pages} pages (4 KiB) written by step ${step.toLocaleString()}, ` +
    `over ${h.intervals} checkpoint intervals of about ${h.resolution.toLocaleString()} steps`;
}

// Space-separated, with "double quotes" around an argument that has spaces.
function splitArgs(text) {
  return [...text.matchAll(/"([^"]*)"|(\S+)/g)].map((m) => m[1] ?? m[2]);
}

async function loadAndRun() {
  if (busy) return;
  busy = true;
  try {
    const f = $('file').files[0];
    if (f) wasm = new Uint8Array(await f.arrayBuffer());
    else if ($('url').value) wasm = new Uint8Array(await (await fetch($('url').value)).arrayBuffer());
    if (!wasm) return status('choose a .wasm file or give a URL');
    const name = f ? f.name : $('url').value.split('/').pop();
    const args = [name, ...splitArgs($('args').value)];
    status('loading');
    await engine.load(wasm, { args });
    const t0 = performance.now();
    const st = await engine.runSliced({ slice: 2_000_000 }, (s) => status(`running: step ${s.step.toLocaleString()}`));
    const ms = performance.now() - t0;
    end = st.step;
    $('timeline').max = String(end);
    $('timeline').disabled = false;
    await show(st);
    status($('status').textContent + ` · ran in ${ms.toFixed(0)} ms`);
  } catch (e) {
    status('error: ' + e.message);
  } finally {
    busy = false;
  }
}

let pending = null;
async function seek(step) {
  pending = step;
  if (busy) return;
  busy = true;
  try {
    while (pending !== null) {
      const s = pending;
      pending = null;
      await show(await engine.runTo(s));
    }
  } finally {
    busy = false;
  }
}

$('load').onclick = loadAndRun;
$('timeline').oninput = (e) => seek(Number(e.target.value));
$('back').onclick = async () => show(await engine.reverseStep());
$('fwd').onclick = async () => show(await engine.step());
$('snap').onclick = async () => status(`snapshot at step ${await engine.snapshot()}`);
$('export').onclick = async () => {
  const bytes = await engine.exportRecording();
  const a = document.createElement('a');
  a.href = URL.createObjectURL(new Blob([bytes]));
  a.download = 'recording.pnlog';
  a.click();
};

const params = new URLSearchParams(location.search);
if (params.get('wasm')) {
  $('url').value = params.get('wasm');
  $('args').value = params.get('args') ?? '';
  loadAndRun();
}
window.pendulumDemo = { engine, show, seek };  // for automated checks of this page
