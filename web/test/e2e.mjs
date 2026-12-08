// End-to-end check of the assembled site (scripts/build_site.sh) in a real
// browser, against the native tool. Run through scripts/web-e2e.sh.
//
//   node web/test/e2e.mjs [--site _site] [--native build/pendulum.exe]
//                         [--seed N] [--report reports/web-e2e.json] [--shots DIR]
//
// For every guest of web/guests/guests.json, in one headless Chromium, with
// the site served under /pendulum/ (as on GitHub Pages):
//   - the page loads without console errors, failed requests or 4xx, and does
//     not start playing on its own when the visitor prefers reduced motion;
//   - a scripted run (the game: 120 frames of seeded input, then a fork from
//     frame 60 and 40 different frames, then quit);
//   - state hashes at several steps, taken going forward from step 0, then
//     again after moving to each step in a shuffled order (starting from the
//     end, so the first move is backwards): all must be equal;
//   - the same program run natively (build/pendulum run, the same input on
//     standard input) must give the same step count, final state hash,
//     standard output, and hashes at those steps (--hashes);
//   - the recording exported by the page, replayed with the command the page
//     shows (only paths replaced), must give the same steps and final hash;
//     for the game also mid-game, where the command carries --fuel;
//   - "who wrote this?" lands on a step whose instruction writes the address:
//     a watchpoint set there fires on the next instruction;
//   - a share link made by the page reopens the guest at the same step with
//     the same state hash.
// The game also gets a short check of the real controls (timeline drag,
// arrow keys, Shift+arrow, Space). Nothing here measures time.
import fs from 'node:fs';
import os from 'node:os';
import path from 'node:path';
import crypto from 'node:crypto';
import { spawnSync, execFileSync } from 'node:child_process';
import { fileURLToPath, pathToFileURL } from 'node:url';
import { serve } from './serve.mjs';
import { playwright } from './pw.mjs';

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..');
const arg = (name, dflt) => {
  const i = process.argv.indexOf(name);
  return i > 0 ? process.argv[i + 1] : dflt;
};
const site = path.resolve(repo, arg('--site', '_site'));
const native = path.resolve(repo, arg('--native', process.platform === 'win32' ? 'build/pendulum.exe' : 'build/pendulum'));
const seed = Number(arg('--seed', String(Date.now() % 1_000_000)));
const reportPath = arg('--report', null);
const shots = arg('--shots', null);
const only = arg('--guest', null);
const { exportedAddresses } = await import(pathToFileURL(path.join(repo, 'web/app/wasm-meta.mjs')).href);

// ---- small helpers ----
function rng(s) { // mulberry32
  let a = s >>> 0;
  return () => {
    a = (a + 0x6d2b79f5) >>> 0;
    let t = a;
    t = Math.imul(t ^ (t >>> 15), t | 1);
    t ^= t + Math.imul(t ^ (t >>> 7), t | 61);
    return ((t ^ (t >>> 14)) >>> 0) / 4294967296;
  };
}
function shuffle(list, rand) {
  const a = list.slice();
  for (let i = a.length - 1; i > 0; i--) {
    const j = Math.floor(rand() * (i + 1));
    [a[i], a[j]] = [a[j], a[i]];
  }
  return a;
}
const sha256 = (b) => crypto.createHash('sha256').update(b).digest('hex');
const tmp = fs.mkdtempSync(path.join(os.tmpdir(), 'pendulum-e2e-'));

let checks = 0, failed = 0;
const failures = [];
function check(ok, what, detail = '') {
  checks++;
  if (!ok) { failed++; failures.push(`${what}${detail ? ': ' + detail : ''}`); }
  console.log(`${ok ? 'ok  ' : 'FAIL'} ${what}${detail ? '  (' + detail + ')' : ''}`);
  return ok;
}

/** Runs the native tool in the guest's directory (so argv[0] is the file's own name). */
function runNative(args, { cwd, input }) {
  const r = spawnSync(native, args, { cwd, input: input ?? Buffer.alloc(0), maxBuffer: 64 << 20 });
  if (r.error) throw r.error;
  return { code: r.status, stdout: r.stdout, stderr: r.stderr.toString() };
}
function readHashes(file) {
  const m = new Map();
  for (const line of fs.readFileSync(file, 'utf8').split('\n')) {
    const [s, h] = line.trim().split(/\s+/);
    if (s && h) m.set(Number(s), h);
  }
  return m;
}
/** The command the page shows, with only the paths replaced. */
function shownCommand(text, recFile, statsFile, hashesFile) {
  const words = text.trim().split(/\s+/);
  if (words[0] !== 'pendulum') throw new Error(`unexpected command: ${text}`);
  const out = [];
  for (let i = 1; i < words.length; i++) {
    const w = words[i];
    if (w.endsWith('.pnlog')) out.push(recFile);
    else if (w === 'stats.json') out.push(statsFile);
    else if (w === 'hashes.txt') out.push(hashesFile);
    else out.push(w);
  }
  return out;
}

// ---- the browser ----
const guests = JSON.parse(fs.readFileSync(path.join(site, 'guests/guests.json'), 'utf8')).guests
  .filter((g) => !only || g.id === only);
const server = await serve({ root: site, port: 0, base: '/pendulum/' });
const pw = await playwright();
const browser = await pw.chromium.launch();
const browserVersion = browser.version();
const context = await browser.newContext({ viewport: { width: 1440, height: 900 }, reducedMotion: 'reduce' });
// The page's only outside request is the optional font stylesheet; answer it
// here with an empty one, so the check never depends on the network and the
// page is seen with its fallback fonts.
await context.route(/fonts\.(googleapis|gstatic)\.com/, (route) =>
  route.fulfill({ status: 200, contentType: route.request().url().includes('googleapis') ? 'text/css' : 'font/woff2', body: '' }));
const problems = [];
function watchPage(page, label) {
  page.on('console', (m) => { if (m.type() === 'error') problems.push(`${label}: console error: ${m.text()}`); });
  page.on('pageerror', (e) => problems.push(`${label}: page error: ${e.message}`));
  page.on('requestfailed', (r) => problems.push(`${label}: request failed: ${r.url()} ${r.failure()?.errorText ?? ''}`));
  page.on('response', (r) => { if (r.status() >= 400) problems.push(`${label}: HTTP ${r.status()} ${r.url()}`); });
}
async function openPage(url, label) {
  const page = await context.newPage();
  watchPage(page, label);
  await page.goto(url);
  await page.waitForFunction(() => window.pendulumPage?.ready, null, { timeout: 120000 });
  return page;
}
async function selectGuest(page, id) {
  const current = await page.evaluate(() => window.pendulumPage.page.guest?.id);
  if (current === id) return;
  await page.click(`.guest-tab[data-id="${id}"]`);
  await page.waitForFunction((g) => window.pendulumPage?.ready && window.pendulumPage.page.guest?.id === g, id, { timeout: 120000 });
}
// worker calls, queued behind the page's own work
const call = (page, method, ...args) => page.evaluate(([m, a]) => {
  const d = window.pendulumPage.driver;
  return d.enqueue(async () => {
    const r = await d.client.call(m, ...a);
    const plain = (x) => (x instanceof Uint8Array || x instanceof ArrayBuffer ? Array.from(new Uint8Array(x)) : x);
    return Array.isArray(r) ? r.map(plain) : plain(r);
  });
}, [method, args]);
const batch = (page, items) => call(page, 'batch', items);
/** Clicks the page's "download the recording" button; returns the command the page then shows. */
async function exportWithButton(page, file) {
  await page.locator('#export-rec').scrollIntoViewIfNeeded();
  const [dl] = await Promise.all([page.waitForEvent('download'), page.click('#export-rec')]);
  await dl.saveAs(file);
  await page.waitForFunction(() => /Saved/.test(document.getElementById('rec-out').textContent));
  return page.evaluate(() => document.getElementById('cli-cmd').textContent);
}
const pageState = (page) => page.evaluate(() => {
  const d = window.pendulumPage.driver;
  return { step: d.state.step, end: d.end, ended: !!d.state.ended, frames: d.frames.slice(), playing: !!window.pendulumPage.page.playing };
});

const results = [];
try {
  for (const g of guests) {
    console.log(`\n== ${g.id}`);
    const wasmPath = path.join(site, g.wasm);
    const wasm = fs.readFileSync(wasmPath);
    const addrs = exportedAddresses(wasm);
    const label = g.id;
    const page = await openPage(`${server.url}`, label);
    await selectGuest(page, g.id);
    const r = { id: g.id, wasm: g.wasm, wasm_sha256: sha256(wasm) };

    // reduced motion: nothing plays by itself
    const s0 = await pageState(page);
    await page.waitForTimeout(1200);
    const s1 = await pageState(page);
    check(!s1.playing && s0.step === s1.step, `${g.id}: does not autoplay under reduced motion`, `step ${s1.step}`);
    if (g.kind !== 'game') {
      // the play button plays: from the start, the view keeps moving
      await page.click('#play');
      await page.waitForTimeout(1500);
      const p1 = await pageState(page);
      await page.waitForTimeout(800);
      const p2 = await pageState(page);
      await page.evaluate(() => window.pendulumPage.pause());
      check(p1.playing && p2.step > p1.step && p1.step > 0, `${g.id}: the play button plays`, `step ${p1.step} then ${p2.step}`);
    }

    // ---- the scripted run ----
    let input = Buffer.alloc(0);
    if (g.kind === 'game') {
      const rand = rng(seed ^ 0x5eed);
      const pick = () => [0, 0, 1, 2, 4, 8, 1 | 4, 2 | 8][Math.floor(rand() * 8)];
      const first = Array.from({ length: 120 }, pick);
      for (const b of first) await page.evaluate((x) => window.pendulumPage.driver.liveFrame(x), b);
      let st = await pageState(page);
      check(st.frames.length === 121, `${g.id}: 120 scripted frames played live`, `${st.frames.length - 1} frames, step ${st.step}`);
      // fork: back to frame 60, a different future
      await page.evaluate((s) => window.pendulumPage.driver.goto(s), st.frames[60]);
      // takeOver() hands the controls to the visitor and plays on; pause at once
      await page.evaluate(async () => { await window.pendulumPage.takeOver(); window.pendulumPage.pause(); });
      st = await pageState(page);
      check(st.end === st.step && st.frames.length === 61, `${g.id}: fork at frame 60 makes it the present`, `step ${st.step}, end ${st.end}`);
      const second = Array.from({ length: 40 }, () => [1, 8, 2, 4, 1 | 8][Math.floor(rand() * 5)]);
      for (const b of second) await page.evaluate((x) => window.pendulumPage.driver.liveFrame(x), b);
      input = Buffer.from([...first.slice(0, 60), ...second]);

      // mid-game export: the shown command carries --fuel
      st = await pageState(page);
      const hashMid = await call(page, 'stateHash');
      const recFile = path.join(tmp, `${g.id}-mid.pnlog`), statsFile = path.join(tmp, `${g.id}-mid.json`);
      const hashesFile = path.join(tmp, `${g.id}-mid.hashes`);
      const cmdMid = await exportWithButton(page, recFile);
      check(cmdMid.includes(`--fuel ${st.end} `), `${g.id}: mid-game command stops the replay at the last recorded step`, cmdMid);
      runNative(shownCommand(cmdMid, recFile, statsFile, hashesFile), { cwd: path.dirname(wasmPath) });
      const sm = JSON.parse(fs.readFileSync(statsFile, 'utf8'));
      check(sm.steps === st.end && sm.stopped_by_fuel === true && sm.state_hash === hashMid,
        `${g.id}: native replay of the mid-game recording: same state at step ${st.end}`,
        `browser ${hashMid}; native ${sm.state_hash} at step ${sm.steps}, stopped by fuel: ${sm.stopped_by_fuel}`);
      r.mid_game = { step: st.end, state_hash: hashMid, native_state_hash: sm.state_hash, native_steps: sm.steps, command: cmdMid };

      // quit
      await page.evaluate(() => window.pendulumPage.driver.liveFrame(0xff));
      input = Buffer.concat([input, Buffer.from([0xff])]);
      st = await pageState(page);
      check(st.ended, `${g.id}: quit ends the program`, `step ${st.step}`);
      r.frames = { played: 120, forked_at_frame: 60, after_fork: 40, quit: true };
    } else {
      const st = await pageState(page);
      check(st.end > 0, `${g.id}: ran to its end on load`, `${st.end} steps`);
    }

    // ---- hashes: forward, then shuffled ----
    const end = (await pageState(page)).end;
    const endHash = (await batch(page, [['runTo', end], ['stateHash']]))[1];
    const every = Math.floor(end / 9) + 1;
    const steps = Array.from({ length: 8 }, (_, i) => (i + 1) * every).filter((s) => s < end);
    const fwd = await batch(page, [['runTo', 0], ...steps.flatMap((s) => [['runTo', s], ['stateHash']])]);
    const forward = new Map(steps.map((s, i) => [s, fwd[2 + 2 * i]]));
    const order = shuffle(steps, rng(seed + g.id.length));
    const back = await batch(page, [['runTo', end], ...order.flatMap((s) => [['runTo', s], ['stateHash']])]);
    let same = 0, backward = 0, prev = end;
    order.forEach((s, i) => {
      if (back[2 + 2 * i] === forward.get(s)) same++;
      if (s < prev) backward++;
      prev = s;
    });
    check(same === steps.length, `${g.id}: hashes after moving to ${steps.length} steps in shuffled order equal the forward ones`,
      `${same}/${steps.length} equal, ${backward} of the moves backwards, order ${order.join(',')}`);

    // ---- the native run ----
    const hashFile = path.join(tmp, `${g.id}.hashes`), statsFile = path.join(tmp, `${g.id}.json`);
    const nargs = ['run', '--deterministic', '--engine', 'fast', '--hashes', hashFile, '--hash-every', String(every), '--stats', statsFile];
    for (const e of g.env ?? []) nargs.push('--env', e);
    nargs.push(path.basename(wasmPath), ...(g.args ?? []).slice(1));
    const nat = runNative(nargs, { cwd: path.dirname(wasmPath), input });
    const ns = JSON.parse(fs.readFileSync(statsFile, 'utf8'));
    const nh = readHashes(hashFile);
    const out = Buffer.from((await batch(page, [['runTo', end], ['output', 1]]))[1]);
    check(ns.steps === end && ns.state_hash === endHash, `${g.id}: native run, same input: steps and final state hash`,
      `browser ${end} ${endHash}, native ${ns.steps} ${ns.state_hash}`);
    check(Buffer.compare(out, nat.stdout) === 0, `${g.id}: native run: identical standard output`, `${out.length} bytes, native ${nat.stdout.length}`);
    const nsame = steps.filter((s) => nh.get(s) === forward.get(s)).length;
    check(nsame === steps.length, `${g.id}: native hashes at the same ${steps.length} steps`, `${nsame}/${steps.length} equal`);

    // ---- the exported recording, replayed with the shown command ----
    const recFile = path.join(tmp, `${g.id}.pnlog`), replayStats = path.join(tmp, `${g.id}-replay.json`);
    const cmd = await exportWithButton(page, recFile);
    const rec = fs.readFileSync(recFile);
    const rp = runNative(shownCommand(cmd, recFile, replayStats), { cwd: path.dirname(wasmPath) });
    const rs = JSON.parse(fs.readFileSync(replayStats, 'utf8'));
    check(rp.code === 0 && rs.steps === end && rs.state_hash === endHash, `${g.id}: shown command replays the exported recording`,
      `${cmd} -> ${rs.steps} ${rs.state_hash}`);

    // ---- who wrote this ----
    const target = g.kind === 'game' ? { addr: addrs[g.state.symbol] + 52, len: 4, what: 'clapper_x' }
      : g.kind === 'bars' ? { addr: addrs[g.bars.symbol] + 4 * 11, len: 4, what: `${g.bars.symbol}[11]` }
      : null;
    let ww = null;
    const at = Math.floor(end * 0.7);
    await page.evaluate((s) => window.pendulumPage.driver.goto(s), at);
    let tgt = target;
    if (!tgt) {
      // a byte the program itself changed between step 0 and here
      const heat = await call(page, 'heat', 0, at);
      const list = (heat?.heat ?? []).map(([p]) => p).filter((p) => p > 0);
      for (const pg of list.slice(0, 12)) {
        const [a, , b] = await batch(page, [['readMemory', pg * 4096, 4096], ['runTo', 0], ['readMemory', pg * 4096, 4096]]);
        await call(page, 'runTo', at);
        const i = a.findIndex((v, k) => v !== b[k]);
        if (i < 0) continue;
        const lw = await call(page, 'lastWrite', pg * 4096 + i, 1);
        await call(page, 'runTo', at);
        if (lw && !lw.by_host) { tgt = { addr: pg * 4096 + i, len: 1, what: `byte ${pg * 4096 + i}` }; break; }
      }
    }
    if (check(!!tgt, `${g.id}: found a byte the program wrote`, tgt ? tgt.what : '')) {
      const before = await call(page, 'readMemory', tgt.addr, tgt.len);
      ww = await page.evaluate(([a, l, w]) => window.pendulumPage.whoWrote(a, l, w), [tgt.addr, tgt.len, tgt.what]);
      const pin = await page.evaluate(() => window.pendulumPage.driver.state.step);
      if (check(!!ww && !ww.by_host && ww.step < at, `${g.id}: who wrote ${tgt.what}`, ww ? `${ww.where.name} ${ww.where.op} at step ${ww.step}, page at ${pin}` : 'nothing')) {
        const v = await batch(page, [['runTo', ww.step], ['state'], ['watch', tgt.addr, tgt.len], ['run', 1], ['watch', 0, 0], ['readMemory', tgt.addr, tgt.len]]);
        const loc = v[1].location, stop = v[3];
        check(loc.func === ww.where.func && loc.pc === ww.where.pc, `${g.id}: at step ${ww.step} the next instruction is the writer`, `${loc.name} pc ${loc.pc} ${loc.op}`);
        check(stop.reason?.stop === 'watchpoint' && stop.step === ww.step + 1, `${g.id}: a watchpoint on the address fires on that instruction`, `stop ${stop.reason?.stop} at ${stop.step}`);
        check(JSON.stringify(v[5]) === JSON.stringify(before), `${g.id}: the value written is the one held at step ${at}`);
        r.who_wrote = { what: tgt.what, at, step: ww.step, by: `${ww.where.name} ${ww.where.op}`, watchpoint_fired_at: stop.step };
      }
    }

    // ---- share link ----
    const linkStep = Math.floor(end * 0.4);
    await page.evaluate((s) => window.pendulumPage.driver.goto(s), linkStep);
    const linkHash = await call(page, 'stateHash');
    await page.click('#make-link');
    await page.waitForSelector('#share-link', { timeout: 30000 });
    const href = await page.getAttribute('#share-link', 'href');
    const p2 = await openPage(href, `${g.id} (link)`);
    await p2.waitForFunction((g2) => window.pendulumPage.page.guest?.id === g2, g.id);
    const s2 = await pageState(p2);
    const h2 = await call(p2, 'stateHash');
    check(s2.step === linkStep && h2 === linkHash, `${g.id}: shared link reopens at step ${linkStep}`, `${href.length} characters, step ${s2.step}, ${h2}`);
    await p2.close();

    // ---- the real controls (game only) ----
    if (g.kind === 'game') {
      await page.evaluate((s) => window.pendulumPage.driver.goto(s), end);
      await page.waitForFunction(() => window.pendulumPage.ready);
      await page.locator('#timeline').scrollIntoViewIfNeeded();
      const box = await page.locator('#timeline').boundingBox();
      const y = box.y + box.height * 0.55;
      await page.mouse.move(box.x + box.width * 0.9, y);
      await page.mouse.down();
      for (let i = 1; i <= 8; i++) { await page.mouse.move(box.x + box.width * (0.9 - i * 0.05), y); await page.waitForTimeout(30); }
      await page.mouse.up();
      await page.waitForTimeout(500);
      let st = await pageState(page);
      check(st.step < end * 0.75, `${g.id}: dragging the timeline back moves the program back`, `step ${st.step}`);
      await page.evaluate(() => document.activeElement?.blur());
      const i = st.frames.findIndex((s) => s >= st.step);
      await page.keyboard.press('ArrowLeft');
      await page.waitForTimeout(400);
      const a = await pageState(page);
      check(a.step < st.step && a.frames.includes(a.step), `${g.id}: ArrowLeft goes back one frame`, `${st.step} -> ${a.step} (frame ${i})`);
      await page.keyboard.press('Shift+ArrowLeft');
      await page.waitForTimeout(400);
      const b = await pageState(page);
      check(b.step === a.step - 1, `${g.id}: Shift+ArrowLeft goes back one instruction`, `${a.step} -> ${b.step}`);
      await page.keyboard.press('Space');
      await page.waitForTimeout(300);
      const c = await pageState(page);
      await page.keyboard.press('Space');
      await page.waitForTimeout(300);
      const d = await pageState(page);
      check(c.playing && !d.playing, `${g.id}: Space plays and pauses`);
      if (shots) await page.screenshot({ path: path.join(shots, `e2e-${g.id}-fallback-fonts.png`) });
    }

    r.steps = end;
    r.state_hash = endHash;
    r.native = { steps: ns.steps, state_hash: ns.state_hash, stdout_bytes: nat.stdout.length, stdout_sha256: sha256(nat.stdout) };
    r.input_bytes = input.length;
    r.hash_steps = steps;
    r.shuffled_order = order;
    r.replay_command = cmd;
    r.recording_bytes = rec.length;
    r.link_step = linkStep;
    results.push(r);
    await page.close();
  }

  // ---- a phone: the core interaction on the first screen ----
  // At 390 x 844 (a common phone), without scrolling: the game's screen, the
  // timeline under it, the "drag me backwards" hint (laid out whether or not
  // it is showing yet), and no sideways scrolling.
  if (!only || only === 'clapper') {
    const phoneSize = { width: 390, height: 844 };
    const phone = await browser.newContext({ viewport: phoneSize, isMobile: true, hasTouch: true, reducedMotion: 'reduce' });
    await phone.route(/fonts\.(googleapis|gstatic)\.com/, (route) =>
      route.fulfill({ status: 200, contentType: route.request().url().includes('googleapis') ? 'text/css' : 'font/woff2', body: '' }));
    const page = await phone.newPage();
    watchPage(page, 'phone');
    await page.goto(server.url);
    await page.waitForFunction(() => window.pendulumPage?.ready, null, { timeout: 120000 });
    const lay = await page.evaluate(() => {
      const box = (s) => { const r = document.querySelector(s).getBoundingClientRect(); return [Math.round(r.top), Math.round(r.bottom)]; };
      return { screen: box('#screen-wrap'), timeline: box('#timeline'), hint: box('#drag-hint'), play: box('#play'),
        scrollWidth: document.documentElement.scrollWidth, scrollY: window.scrollY };
    });
    const inside = ([top, bottom]) => top >= 0 && bottom > top && bottom <= phoneSize.height;
    check(lay.scrollY === 0 && inside(lay.screen) && inside(lay.timeline) && inside(lay.hint) && inside(lay.play),
      'phone 390x844: screen, timeline, drag hint and play button on the first screen', JSON.stringify(lay));
    check(lay.timeline[0] > lay.screen[1], 'phone 390x844: the timeline is under the game', JSON.stringify(lay));
    check(lay.scrollWidth <= phoneSize.width, 'phone 390x844: no sideways scrolling', `${lay.scrollWidth} px wide`);
    await page.close();
    await phone.close();
  }
} finally {
  await browser.close();
  await server.close();
  fs.rmSync(tmp, { recursive: true, force: true });
}

check(problems.length === 0, 'no console errors, page errors, failed requests or HTTP errors', problems.slice(0, 5).join(' | '));
console.log(`\n${checks} checks, ${failed} failed (seed ${seed})`);

if (reportPath) {
  const git = (...a) => { try { return execFileSync('git', a, { cwd: repo }).toString().trim(); } catch { return null; } };
  const report = {
    meta: {
      date: new Date().toISOString(),
      machine: process.arch,
      os: `${os.type()} ${os.release()}`,
      node: process.version,
      browser: `chromium ${browserVersion} (Playwright, headless)`,
      git_commit: git('rev-parse', 'HEAD'),
      git_dirty: (git('status', '--porcelain') ?? '') !== '',
      command: `node web/test/e2e.mjs ${process.argv.slice(2).map((a) => (path.isAbsolute(a) ? path.relative(repo, a).replace(/\\/g, '/') : a)).join(' ')}`.trim(),
      seed,
      note: 'Reduced-motion browser context, fonts answered locally with an empty stylesheet. The site is served under /pendulum/. Native runs use build/pendulum with --deterministic --engine fast. No timings are recorded.',
    },
    summary: { passed: failed === 0, checks, failed, guests: results.length, hashes_compared: results.reduce((n, r) => n + r.hash_steps.length * 2 + 2 + (r.mid_game ? 1 : 0), 0) },
    failures,
    guests: results,
  };
  fs.writeFileSync(path.resolve(repo, reportPath), JSON.stringify(report, null, 2) + '\n');
  console.log(`wrote ${reportPath}`);
}
process.exit(failed ? 1 : 0);
