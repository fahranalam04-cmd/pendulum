// The page: picks a guest, runs it in the engine (app/driver.mjs, the
// engine itself in a Web Worker), and keeps every view in step with the
// position in time: the screen, the timeline, the regulator, the call
// stack and instructions, the memory map, the variables.
import { Driver } from './driver.mjs';
import { Timeline } from './timeline.mjs';
import { Regulator } from './regulator.mjs';
import { GameView, BarsView, ConsoleView } from './views.mjs';
import { HeatMap, ByteView } from './heat.mjs';
import { Inspector } from './inspector.mjs';
import { makeFragment, readFragment, download, MAX_LINK } from './share.mjs';
import { $, fmt, hex, field, typeSize, showValue, reducedMotion, invalidateCss } from './util.mjs';

const IN = { left: 1, right: 2, reelIn: 4, reelOut: 8, auto: 64 };
const KEYMAP = { ArrowLeft: IN.left, a: IN.left, A: IN.left, ArrowRight: IN.right, d: IN.right, D: IN.right,
  ArrowUp: IN.reelIn, w: IN.reelIn, W: IN.reelIn, ArrowDown: IN.reelOut, s: IN.reelOut, S: IN.reelOut };

const page = {
  guests: [],
  guest: null,
  view: null,
  consoleView: null,
  playing: false,
  dir: 1,
  speed: 1,
  acc: 0,
  held: 0,
  autopilot: true,
  prevStep: 0,
  reverseUntil: 0,
  lastWrite: null,
  dragged: false,
  wasmCache: new Map(),
  loading: false,
  error: null,
};

const store = {
  get(k) { try { return localStorage.getItem(k); } catch { return null; } },
  set(k, v) { try { localStorage.setItem(k, v); } catch { /* private mode: fine */ } },
};

// ---- the parts ----

const driver = new Driver(onView, setHint);
const timeline = new Timeline($('timeline'), {
  onSeek: (s, { fine, final }) => {
    pause();
    page.dragged = true;
    store.set('pendulum-dragged', '1');
    $('drag-hint').classList.remove('show');
    const target = driver.isGame && !fine ? snapToFrame(s) : Math.round(s);
    timeline.target = final ? null : s;
    driver.seek(target);
  },
  onDragStart: () => document.body.classList.add('scrubbing'),
  onDragEnd: () => document.body.classList.remove('scrubbing'),
});
const regulator = new Regulator();
const inspector = new Inspector({ onFrame: (i) => driver.setFrameLocals(i) });
const heat = new HeatMap($('heat'), $('heat-info'), {
  onPage: (p) => selectPage(p),
});
function selectPage(p) {
  heat.selected = p;
  heat.dirty = true;
  driver.pageSel = p;
  bytes.show(p);
  $('bytes-title').textContent = `Page ${p} · ${hex(p * 4096, 6)}`;
  $('bytes-close').hidden = false;
  $('bytes-info').textContent = 'Each square is a byte; changed bytes flare. Click one: who wrote it?';
  driver.refresh();
}
const bytes = new ByteView($('bytes'), $('bytes-info'), { onByte: (addr) => whoWrote(addr, 1, `the byte at ${hex(addr, 6)}`) });
$('bytes-close').addEventListener('click', () => {
  driver.pageSel = null;
  heat.selected = null;
  heat.dirty = true;
  bytes.show(null);
  $('bytes-title').textContent = 'Bytes';
  $('bytes-close').hidden = true;
  $('bytes-info').textContent = 'Pick a page on the left.';
});

// ---- views follow the engine ----

function onView(st, data) {
  // a view of the previous guest can still arrive while the next one loads
  if (!page.guest || driver.guest !== page.guest) return;
  if (data.codeOnly) {
    inspector.setTape(st.location, st.location && driver.code.get(st.location.func));
    return;
  }
  if (page.guest && (driver.end !== page.cliEnd || !!st.ended !== page.cliEnded)) updateCli();
  const now = performance.now();
  if (st.step < page.prevStep) page.reverseUntil = now + 260;
  page.prevStep = st.step;
  const reversing = now < page.reverseUntil;
  document.body.classList.toggle('reversing', reversing);
  document.body.classList.toggle('live', driver.live && page.playing && page.dir > 0);
  setTimeout(() => {
    if (performance.now() >= page.reverseUntil) document.body.classList.remove('reversing');
  }, 300);

  const g = page.guest;
  const period = g.kind === 'game' ? 7_300_000 : Math.max(1000, driver.end / 6);
  regulator.set(st.step, driver.end, period, g.options.checkpoint_interval);
  setMode(st, reversing);

  timeline.set({
    end: driver.end, step: st.step, checkpoints: driver.checkpoints, frames: driver.frames,
    marks: page.marks ?? [], live: driver.live, reversing,
  });
  if (!timeline.dragging) timeline.target = null;

  if (g.kind === 'game' && data.screen instanceof ArrayBuffer) page.view.draw(new Uint8Array(data.screen));
  if (g.kind === 'bars' && data.bars instanceof ArrayBuffer) page.view.set(new Uint8Array(data.bars), data.frames, data.locals, reversing);
  if (typeof data.out === 'string') page.consoleView?.set(data.out);
  if (data.gstate instanceof ArrayBuffer) setWatch(new Uint8Array(data.gstate));
  if (Array.isArray(data.frames)) {
    inspector.setFrames(data.frames, driver.frameLocals);
    inspector.setLocals(data.locals, data.frames[driver.frameLocals]?.name);
  }
  inspector.setTape(st.location, st.location && driver.code.get(st.location.func));
  if (data.heat) heat.set(data.heat, data.heatRecent, reversing, data.recentFrom ?? 0, st.step);
  if (data.page instanceof ArrayBuffer) bytes.set(new Uint8Array(data.page), reversing);

  $('fork').hidden = !(g.kind === 'game' && st.replaying && !st.ended);
  $('link-step').textContent = fmt(st.step);
  if (driver.isGame && driver.frames.length > (g.maxFrames ?? Infinity) && driver.live && page.playing) {
    pause();
    setHint('Three minutes recorded: the tape is full. Rewind, or take a different path from an earlier moment.');
  }
  maybeShowDragHint(st);
}

function setMode(st, reversing) {
  if (st.ended) return regulator.setMode('history', `finished at step ${fmt(st.step)}`, 'END');
  if (reversing) return regulator.setMode('rewind', 'Rewinding', '◀◀');
  if (driver.isGame && driver.live) return regulator.setMode('live', page.playing ? 'Live · recording' : 'Live · paused', 'LIVE');
  if (driver.isGame) return regulator.setMode('history', 'In the past · replaying', 'PAST');
  if (st.step >= driver.end) return regulator.setMode('history', 'End of the run', 'END');
  return regulator.setMode('history', page.playing ? 'Replaying' : 'Paused in the run', 'PAST');
}

function setHint(html) {
  $('stage-hint').innerHTML = html;
}

function snapToFrame(s) {
  const f = driver.frames;
  if (!f.length) return Math.round(s);
  let lo = 0, hi = f.length - 1;
  while (lo < hi) {
    const m = (lo + hi) >> 1;
    if (f[m] < s) lo = m + 1; else hi = m;
  }
  const a = f[Math.max(0, lo - 1)], b = f[lo];
  return Math.abs(a - s) < Math.abs(b - s) ? a : b;
}

function frameOf(step) {
  const f = driver.frames;
  let lo = 0, hi = f.length;
  while (lo < hi) {
    const m = (lo + hi) >> 1;
    if (f[m] <= step) lo = m + 1; else hi = m;
  }
  return lo;  // frames whose boundary is at or before this step
}

// ---- variables ----

function setWatch(gbytes) {
  const ul = $('watch');
  const g = page.guest;
  const base = driver.addr[g.state.symbol];
  if (!ul.children.length || ul.dataset.guest !== g.id) {
    ul.dataset.guest = g.id;
    ul.replaceChildren(...g.state.fields.map((f) => {
      const li = document.createElement('li');
      li.tabIndex = 0;
      li.innerHTML = `<span class="wn"></span><span class="wv"></span><span class="who" aria-hidden="true">&#8634;</span>`;
      li.querySelector('.wn').textContent = `${g.state.symbol === f.name ? '' : g.state.symbol + '.'}${f.name}`;
      li.title = `${hex(base + f.offset, 6)}: who wrote this?`;
      li.setAttribute('role', 'button');
      li.setAttribute('aria-label', `${f.name}: find the instruction that last wrote it`);
      const go = () => whoWrote(base + f.offset, typeSize(f.type), `${f.name}`);
      li.addEventListener('click', go);
      li.addEventListener('keydown', (e) => { if (e.key === 'Enter' || e.key === ' ') { e.preventDefault(); go(); } });
      return li;
    }));
  }
  g.state.fields.forEach((f, i) => {
    const v = showValue(field(gbytes, f.offset, f.type), f.type);
    const el = ul.children[i].querySelector('.wv');
    if (el.textContent !== v) {
      el.classList.remove('changed');
      void el.offsetWidth;
      if (el.textContent) el.classList.add('changed');
      el.textContent = v;
    }
  });
}

// ---- who wrote this? ----

async function whoWrote(addr, len, what) {
  pause();
  const before = driver.state?.step ?? 0;
  // show the page that holds the address, with the byte outlined
  const pg = Math.floor(addr / 4096);
  if (driver.pageSel !== pg) selectPage(pg);
  bytes.mark = addr % 4096;
  bytes.dirty = true;
  const lw = await driver.whoWrote(addr, len);
  const box = $('whowrote');
  const callout = $('callout');
  box.hidden = false;
  if (!lw) {
    inspector.wrote = null;
    timeline.pin = null;
    const msg = `<b>Who wrote ${esc(what)}?</b> Nothing, before step ${fmt(before)}: it still holds its initial value (zero, or the program's data section).`;
    box.innerHTML = msg;
    showCallout(msg);
    return null;
  }
  inspector.wrote = { func: lw.where.func, pc: lw.where.pc };
  timeline.pin = { step: lw.step, fresh: !reducedMotion(), t0: performance.now() };
  const frame = driver.isGame ? ` in frame ${fmt(Math.max(1, frameOf(lw.step)))}` : '';
  const by = lw.by_host
    ? `a call to the host (<code>${esc(lw.where.name)}</code> calling WASI), whose answer is in the recording`
    : `<code>${esc(lw.where.name)}</code>, instruction ${lw.where.pc} (<code>${esc(lw.where.op ?? '')}</code>)`;
  const msg = `<b>Who wrote ${esc(what)}?</b> ${by}, at step ${fmt(lw.step)}${frame}. ` +
    `The program now stands just after that write${driver.isGame ? '; the rest of that frame is not drawn yet' : ''}.`;
  box.innerHTML = msg;
  showCallout(msg);
  callout.dataset.step = String(lw.step);
  return lw;
}

let calloutTimer = 0;
function showCallout(html) {
  const c = $('callout');
  c.innerHTML = html;
  c.hidden = false;
  clearTimeout(calloutTimer);
  calloutTimer = setTimeout(() => { c.hidden = true; }, 9000);
}
const esc = (s) => String(s).replace(/[&<>"]/g, (c) => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));

// ---- playing ----

function play(dir = 1) {
  if (!driver.state || page.loading) return;
  if (dir > 0 && !driver.isGame && driver.state.step >= driver.end) driver.goto(0);
  if (dir < 0 && driver.state.step === 0) return;
  page.playing = true;
  page.dir = dir;
  page.acc = 0;
  document.body.classList.add('playing');
  $('play').setAttribute('aria-label', 'Pause');
  $('play-back').classList.toggle('on', dir < 0);
  $('callout').hidden = true;
}

function pause() {
  page.playing = false;
  document.body.classList.remove('playing', 'live');
  $('play').setAttribute('aria-label', 'Play');
  $('play-back').classList.remove('on');
  if (driver.state) setMode(driver.state, false);
}

async function takeOver() {
  // The visitor wants a different future: forget the recorded one.
  const from = driver.state.step, oldEnd = driver.end;
  pause();
  document.body.classList.add('forking');
  setHint('Taking a different path: reloading the program and replaying the kept past up to this step&hellip;');
  await driver.fork();
  timeline.ghostFuture = reducedMotion() ? null : { from, to: oldEnd, t0: performance.now() };
  setTimeout(() => document.body.classList.remove('forking'), 700);
  setHint(`<b>A new timeline.</b> The old future after step ${fmt(from)} is gone; what you do now is recorded instead.`);
  page.autopilot = false;
  play(1);
}

function tick() {
  if (!page.playing || driver.busy || !driver.state) return;
  const st = driver.state;
  page.acc += page.speed;
  const n = Math.floor(page.acc);
  if (n < 1) return;
  page.acc -= n;
  if (driver.isGame) {
    if (page.dir > 0) {
      if (st.ended) return pause();
      if (driver.live) driver.liveFrame(page.autopilot ? IN.auto : page.held, n);
      else driver.forward(n);
    } else {
      if (st.step === 0 || (driver.frames.length && st.step <= driver.frames[0])) return pause();
      driver.backward(n);
    }
  } else {
    const per = Math.max(1, Math.round(driver.end / (60 * 9)));
    if (page.dir > 0) {
      if (st.step >= driver.end) return pause();
      driver.forward(per * n);
    } else {
      if (st.step <= 0) return pause();
      driver.backward(per * n);
    }
  }
}

function frameLoop() {
  tick();
  requestAnimationFrame(frameLoop);
}

// ---- input ----

function isTyping(e) {
  const t = e.target;
  return t && (t.tagName === 'INPUT' || t.tagName === 'SELECT' || t.tagName === 'TEXTAREA' || t.isContentEditable);
}

function gameKeysActive() {
  return driver.isGame && page.playing && page.dir > 0;
}

window.addEventListener('keydown', (e) => {
  if (isTyping(e) || e.ctrlKey || e.metaKey || e.altKey) return;
  if (gameKeysActive() && KEYMAP[e.key] !== undefined && !e.shiftKey) {
    e.preventDefault();
    page.held |= KEYMAP[e.key];
    if (page.autopilot) { page.autopilot = false; setHint('<b>You have the controls.</b> Every key you press is recorded. Pause, then drag the timeline back.'); }
    if (!driver.live && driver.state?.replaying) takeOver();
    return;
  }
  switch (e.key) {
    case ' ':
      if (e.target.tagName === 'BUTTON') return;
      e.preventDefault();
      page.playing ? pause() : play(1);
      break;
    case 'ArrowLeft':
      e.preventDefault();
      pause();
      e.shiftKey ? driver.instruction(-1) : driver.backward(driver.isGame ? 1 : Math.max(1, Math.round(driver.end / 500)));
      break;
    case 'ArrowRight':
      e.preventDefault();
      pause();
      e.shiftKey ? driver.instruction(1) : stepForward();
      break;
    case 'r': case 'R':
      page.playing && page.dir < 0 ? pause() : play(-1);
      break;
    case 'Home': e.preventDefault(); pause(); driver.goto(0); break;
    case 'End': e.preventDefault(); pause(); driver.goto(driver.end); break;
    default:
  }
});
window.addEventListener('keyup', (e) => {
  if (KEYMAP[e.key] !== undefined) page.held &= ~KEYMAP[e.key];
});
window.addEventListener('blur', () => { page.held = 0; });

function stepForward() {
  if (driver.isGame && driver.live) return driver.liveFrame(page.autopilot ? IN.auto : 0);
  if (!driver.isGame) return driver.forward(Math.max(1, Math.round(driver.end / 500)));
  return driver.forward(1);
}

for (const b of $('pad').querySelectorAll('button')) {
  const bit = Number(b.dataset.in);
  const down = (e) => {
    e.preventDefault();
    b.setPointerCapture?.(e.pointerId);
    b.classList.add('on');
    page.held |= bit;
    page.autopilot = false;
    if (!driver.isGame) return;
    if (driver.state?.replaying) takeOver();
    else if (!page.playing) play(1);
  };
  const up = () => { b.classList.remove('on'); page.held &= ~bit; };
  b.addEventListener('pointerdown', down);
  b.addEventListener('pointerup', up);
  b.addEventListener('pointercancel', up);
  b.addEventListener('pointerleave', up);
}

$('play').addEventListener('click', () => (page.playing && page.dir > 0 ? pause() : play(1)));
$('play-back').addEventListener('click', () => (page.playing && page.dir < 0 ? pause() : play(-1)));
$('step-back').addEventListener('click', () => { pause(); driver.backward(driver.isGame ? 1 : Math.max(1, Math.round(driver.end / 500))); });
$('step-fwd').addEventListener('click', () => { pause(); stepForward(); });
$('to-start').addEventListener('click', () => { pause(); driver.goto(0); });
$('to-end').addEventListener('click', () => { pause(); driver.goto(driver.end); });
$('speed').addEventListener('change', (e) => { page.speed = Number(e.target.value); });
$('fork').addEventListener('click', () => takeOver());
$('ins-back').addEventListener('click', () => { pause(); driver.instruction(-1); });
$('ins-fwd').addEventListener('click', () => { pause(); driver.instruction(1); });
$('ins-out').addEventListener('click', () => { pause(); driver.finishOut(1); });
$('ins-out-back').addEventListener('click', () => { pause(); driver.finishOut(-1); });

// ---- the drag hint ----

let hintShownAt = 0;
function maybeShowDragHint(st) {
  const hint = $('drag-hint');
  if (page.dragged || store.get('pendulum-dragged')) { hint.classList.remove('show'); return; }
  const ready = driver.isGame ? driver.frames.length > 150 : st.step > driver.end * 0.4;
  if (!ready) return;
  const x = timeline.handleX();
  hint.style.left = `${Math.max(150, x)}px`;
  if (!hint.classList.contains('show')) { hint.classList.add('show'); hintShownAt = performance.now(); }
}

// ---- guests ----

async function fetchWasm(guest, onProgress) {
  if (page.wasmCache.has(guest.id)) return page.wasmCache.get(guest.id);
  const res = await fetch(guest.wasm);
  if (!res.ok) throw new Error(`${guest.wasm}: HTTP ${res.status}`);
  const total = Number(res.headers.get('content-length')) || guest.approxBytes || 0;
  const reader = res.body.getReader();
  const chunks = [];
  let got = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    chunks.push(value);
    got += value.length;
    onProgress(got, Math.max(total, got));
  }
  const out = new Uint8Array(got);
  let at = 0;
  for (const c of chunks) { out.set(c, at); at += c.length; }
  page.wasmCache.set(guest.id, out);
  return out;
}

function setLoading(text, frac) {
  const l = $('loading');
  l.classList.remove('done');
  $('loading-text').textContent = text;
  $('loading-bar').style.width = `${Math.round(Math.min(1, Math.max(0, frac)) * 100)}%`;
}

function renderTabs() {
  const icons = { game: 'G', bars: 'Q', console: 'S' };
  document.querySelector('.picker').replaceChildren(...page.guests.map((g) => {
    const b = document.createElement('button');
    b.type = 'button';
    b.className = 'guest-tab';
    b.setAttribute('role', 'tab');
    b.dataset.id = g.id;
    b.setAttribute('aria-selected', String(page.guest?.id === g.id));
    b.title = g.blurb;
    b.innerHTML = `<span class="gt-icon">${icons[g.kind] ?? '?'}</span><span class="gt-title"></span><span class="gt-tag"></span>`;
    b.querySelector('.gt-title').textContent = g.title;
    b.querySelector('.gt-tag').textContent = g.tag;
    b.addEventListener('click', () => { if (page.guest?.id !== g.id) loadGuest(g); });
    return b;
  }));
}

/** Loads a guest (optionally from a recording); resolves true once it is shown, false if it could not start. */
async function loadGuest(guest, { recording = null, step = null, autoplay = !reducedMotion() } = {}) {
  if (page.loading) return false;
  page.loading = true;
  pause();
  page.guest = guest;
  page.marks = [];
  page.lastWrite = null;
  inspector.wrote = null;
  timeline.pin = null;
  timeline.zoom = null;
  page.autopilot = true;
  page.prevStep = 0;
  renderTabs();
  $('whowrote').hidden = true;
  $('callout').hidden = true;
  $('watch').replaceChildren();
  $('bytes-close').click();
  page.view?.destroy();
  page.consoleView?.destroy();
  page.view = null;
  page.consoleView = null;
  const screen = $('screen'), bars = $('bars'), con = $('console');
  screen.hidden = guest.kind !== 'game';
  bars.hidden = guest.kind !== 'bars';
  con.hidden = guest.kind === 'game';
  con.classList.toggle('mini', guest.kind === 'bars');
  $('pad').classList.toggle('off', guest.kind !== 'game');
  $('pad').hidden = guest.kind !== 'game';
  document.querySelector('.game-keys').hidden = guest.kind !== 'game';
  $('get-wasm').href = guest.wasm;
  $('get-wasm').setAttribute('download', guest.wasm.split('/').pop());
  setHint('');
  try {
    setLoading(`Fetching ${guest.title}`, 0);
    const wasm = await fetchWasm(guest, (got, total) => setLoading(`Fetching ${guest.title} · ${(got / 1048576).toFixed(1)} of ${(total / 1048576).toFixed(1)} MB`, total ? got / total : 0));
    setLoading(recording ? 'Replaying the recording' : guest.kind === 'game' ? 'Starting the game' : `Running ${guest.title} to its end`, 0.05);
    const approx = guest.kind === 'game' ? 0 : guest.approxSteps ?? 1_000_000;
    const st = await driver.load(guest, wasm, {
      recording,
      onProgress: (s) => setLoading(`${recording ? 'Replaying' : 'Running'} · step ${fmt(s.step)}`, approx ? s.step / approx : 0.5),
    });
    if (!st) return false;
    // views
    if (guest.kind === 'game') page.view = new GameView(screen, guest, (x, y) => whoWrote(driver.addr[guest.screen.symbol] + y * guest.screen.width + x, 1, `pixel (${x}, ${y})`));
    if (guest.kind === 'bars') page.view = new BarsView(bars, guest, (i) => whoWrote(driver.addr[guest.bars.symbol] + i * 4, 4, `values[${i}]`));
    if (guest.kind !== 'game') {
      page.consoleView = new ConsoleView(con, guest, (s) => { pause(); driver.goto(s); });
      const [full, marks] = await driver.enqueue(() => driver.client.call('batch', [['output', 1, driver.end], ['outputMarks', 1]]));
      page.consoleView.index(new Uint8Array(full), marks);
      page.marks = page.consoleView.labels(marks);
    }
    const labels = [];
    for (const [sym, size] of [[guest.screen?.symbol, guest.screen ? guest.screen.width * guest.screen.height : 0],
      [guest.state?.symbol, guest.state?.bytes], [guest.bars?.symbol, guest.bars ? guest.bars.count * 4 : 0]])
      if (sym && driver.addr[sym] !== undefined) labels.push({ name: sym, from: driver.addr[sym], to: driver.addr[sym] + size });
    heat.reset(labels);
    $('loading').classList.add('done');
    page.loading = false;
    updateCli();
    // where to start
    if (step != null) {
      await driver.goto(Math.min(step, driver.end));
      setHint(`Opened from a link at step ${fmt(step)}.`);
    } else if (guest.kind === 'game') {
      await driver.refresh();
      if (autoplay && driver.live) {
        play(1);
        setHint('The game is <b>playing itself</b> (autopilot). Press an arrow key to take over, or <b>drag the timeline backwards</b>.');
      } else setHint('Press <b>play</b> (or Space) to start; arrow keys steer while it plays.');
    } else if (autoplay) {
      await driver.goto(0);
      play(1);
      setHint(guest.kind === 'bars'
        ? 'Sorting. Click any bar to find the instruction that put its value there; the recursion is on the call stack.'
        : 'Click a statement to jump to the moment it ran.');
    } else {
      await driver.goto(driver.end);
    }
    if (guest.jump) addJumpChip(guest);
    return true;
  } catch (e) {
    setLoading(`Could not start ${guest.title}: ${e.message}`, 0);
    page.loading = false;
    return false;
  }
}

function addJumpChip(guest) {
  const step = page.consoleView && [...page.consoleView.lineSteps].find(([line]) => line.startsWith(guest.jump.line))?.[1];
  if (step === undefined) return;
  const hint = $('stage-hint');
  const b = document.createElement('button');
  b.type = 'button';
  b.className = 'btn ghost chip';
  b.textContent = `⟲ rewind to ${guest.jump.label}`;
  b.addEventListener('click', () => { pause(); driver.goto(Math.max(0, step - 1)); });
  hint.append(' ', b);
}

// ---- share ----

function updateCli() {
  const g = page.guest;
  const file = g.wasm.split('/').pop();
  const rec = `${g.id}-${driver.end}.pnlog`;
  // A replay runs until the recording runs out (--fuel does not apply to
  // it). A game that has not ended runs out at its next read of input, a
  // few instructions after the last recorded step, so the command asks for
  // the state hash at exactly that step as well.
  const open = driver.isGame && !driver.state?.ended;
  const at = open ? ` --hashes hashes.txt --hash-every ${driver.end}` : '';
  $('cli-cmd').textContent = `pendulum run --replay ${rec}${at} --stats stats.json ${file}`;
  $('cli-note').textContent = open
    ? `The game has not ended, so the replay stops where the recording runs out, at its next read of input. The first line of hashes.txt is the state at step ${fmt(driver.end)}, the moment shown here.`
    : 'stats.json then holds the step count and state hash, the same as here.';
  page.cliEnd = driver.end;
  page.cliEnded = !!driver.state?.ended;
}

$('export-rec').addEventListener('click', async () => {
  const out = $('rec-out');
  out.classList.remove('err');
  try {
    const at = driver.state.step;
    const [rec, , hash] = await driver.enqueue(() => driver.client.call('batch', [['exportRecording'], ['runTo', driver.end], ['stateHash']]));
    await driver.goto(at);
    const name = `${page.guest.id}-${driver.end}.pnlog`;
    download(new Uint8Array(rec), name);
    updateCli();
    out.textContent = driver.isGame && !driver.state?.ended
      ? `Saved ${name} (${fmt(rec.byteLength)} bytes). Natively, hashes.txt starts with step ${fmt(driver.end)} and state hash ${hash}.`
      : `Saved ${name} (${fmt(rec.byteLength)} bytes). Natively it ends at step ${fmt(driver.end)} with state hash ${hash}.`;
  } catch (e) {
    out.classList.add('err');
    out.textContent = `Could not export: ${e.message}`;
  }
});

$('import-rec').addEventListener('change', async (e) => {
  const file = e.target.files[0];
  e.target.value = '';
  if (!file) return;
  const out = $('rec-out');
  out.classList.remove('err');
  const rec = new Uint8Array(await file.arrayBuffer());
  // The recording names its module by digest: try the current guest first.
  const before = page.guest;
  const order = [before, ...page.guests.filter((g) => g !== before)];
  for (const g of order) {
    if (await loadGuest(g, { recording: rec, autoplay: false })) {
      out.textContent = `Replaying ${file.name} on ${g.title}: ${fmt(driver.end)} steps. Its output came from the log, so the console stays empty.`;
      return;
    }
  }
  await loadGuest(before);
  out.classList.add('err');
  out.textContent = `${file.name} does not belong to any program on this page.`;
});

$('make-link').addEventListener('click', async () => {
  const out = $('link-out');
  out.classList.remove('err');
  try {
    const rec = driver.isGame ? await driver.exportRecording() : null;
    const frag = await makeFragment(page.guest.id, driver.state.step, rec);
    if (frag.length > MAX_LINK) {
      out.classList.add('err');
      out.textContent = `The recording is too long for a link (${fmt(frag.length)} characters). Download the recording instead.`;
      return;
    }
    const url = `${location.origin}${location.pathname}#${frag}`;
    try { await navigator.clipboard.writeText(url); out.textContent = `Copied (${fmt(url.length)} characters): `; } catch { out.textContent = 'Your link: '; }
    const a = document.createElement('a');
    a.href = url;
    a.textContent = url.length > 140 ? url.slice(0, 137) + '…' : url;
    a.id = 'share-link';
    out.append(a);
  } catch (e) {
    out.classList.add('err');
    out.textContent = `Could not make a link: ${e.message}`;
  }
});

// ---- theme ----

function applyTheme(t) {
  if (t) document.documentElement.dataset.theme = t;
  else delete document.documentElement.dataset.theme;
  invalidateCss();
  timeline.readColors();
  page.view?.palette?.();
  heat.dirty = true;
  bytes.dirty = true;
  if (page.view) page.view.dirty = true;
  const meta = document.querySelector('meta[name="theme-color"]');
  meta?.setAttribute('content', getComputedStyle(document.documentElement).getPropertyValue('--bg').trim());
}
document.querySelector('.theme-toggle').addEventListener('click', () => {
  const dark = document.documentElement.dataset.theme
    ? document.documentElement.dataset.theme === 'dark'
    : window.matchMedia('(prefers-color-scheme: dark)').matches;
  const next = dark ? 'light' : 'dark';
  store.set('pendulum-theme', next);
  applyTheme(next);
});
window.matchMedia('(prefers-color-scheme: dark)').addEventListener('change', () => applyTheme(document.documentElement.dataset.theme));

// ---- facts ----

async function renderFacts() {
  try {
    const facts = await (await fetch('app/facts.json')).json();
    $('facts').replaceChildren(...facts.facts.map((f) => {
      const d = document.createElement('div');
      d.className = `fact ${f.tone ?? ''}`;
      d.innerHTML = '<div class="num"></div><div class="what"></div><div class="src"></div>';
      d.querySelector('.num').textContent = f.value;
      if (f.unit) { const s = document.createElement('small'); s.textContent = f.unit; d.querySelector('.num').append(s); }
      d.querySelector('.what').textContent = f.what;
      d.querySelector('.src').textContent = f.source;
      return d;
    }));
    $('build-note').textContent = `facts read from ${facts.meta.reports.length} report files by ${facts.meta.generated_by}`;
  } catch {
    $('facts').textContent = 'The facts file could not be read.';
  }
}

// ---- start ----

async function main() {
  const saved = store.get('pendulum-theme');
  if (saved === 'light' || saved === 'dark') applyTheme(saved);
  renderFacts();
  setLoading('Loading the engine', 0.02);
  page.guests = (await (await fetch('guests/guests.json')).json()).guests;
  renderTabs();
  requestAnimationFrame(frameLoop);
  let link = null;
  try { link = location.hash.length > 1 ? await readFragment(location.hash) : null; } catch { link = null; }
  const guest = page.guests.find((g) => g.id === link?.guest) ?? page.guests[0];
  if (link) await loadGuest(guest, { recording: link.recording, step: link.step, autoplay: false });
  else await loadGuest(guest);
  window.addEventListener('hashchange', async () => {
    const l = await readFragment(location.hash).catch(() => null);
    const g = l && page.guests.find((x) => x.id === l.guest);
    if (g) loadGuest(g, { recording: l.recording, step: l.step, autoplay: false });
  });
}

// For automated checks (web/test/e2e.mjs): the engine and the page's state.
window.pendulumPage = { driver, page, loadGuest, whoWrote, play, pause, takeOver, get ready() { return !page.loading && !!driver.state; } };

main();
