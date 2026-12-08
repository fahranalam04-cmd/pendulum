// Takes the README's pictures of the page (docs/img/page-*.jpg) from the
// assembled site (scripts/build_site.sh), one headless Chromium at a time.
//
//   node web/test/screenshots.mjs [--site _site] [--out docs/img] [--only page-phone.jpg]
//
// The game plays itself on load, so the pictures differ a little from run
// to run; nothing in them is a measurement.
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';
import { serve } from './serve.mjs';
import { playwright } from './pw.mjs';

const repo = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', '..');
const arg = (name, dflt) => {
  const i = process.argv.indexOf(name);
  return i > 0 ? process.argv[i + 1] : dflt;
};
const site = path.resolve(repo, arg('--site', '_site'));
const out = path.resolve(repo, arg('--out', 'docs/img'));
const only = arg('--only', null);  // retake one picture, leave the others as they are
fs.mkdirSync(out, { recursive: true });

const server = await serve({ root: site, port: 0, base: '/pendulum/' });
const { chromium } = await playwright();
const browser = await chromium.launch();
const errors = [];

async function open({ width, height, scheme, guest }) {
  const page = await browser.newPage({ viewport: { width, height }, colorScheme: scheme, deviceScaleFactor: 1 });
  page.on('pageerror', (e) => errors.push(e.message));
  page.on('console', (m) => { if (m.type() === 'error') errors.push(m.text()); });
  await page.goto(server.url);
  await page.waitForFunction(() => window.pendulumPage?.ready, null, { timeout: 120000 });
  if (guest) {
    await page.click(`.guest-tab[data-id="${guest}"]`);
    await page.waitForFunction((g) => window.pendulumPage?.ready && window.pendulumPage.page.guest?.id === g, guest, { timeout: 120000 });
  }
  await page.evaluate(() => document.fonts.ready);
  return page;
}
async function shot(page, name, opts = {}) {
  if (only && name !== only) return;
  const file = path.join(out, name);
  await page.screenshot({ path: file, type: 'jpeg', quality: 86, ...opts });
  console.log(`${path.relative(repo, file).replace(/\\/g, '/')}: ${fs.statSync(file).size} bytes`);
}

try {
  // the first thing a visitor sees: the game playing itself
  let page = await open({ width: 1440, height: 900, scheme: 'dark' });
  await page.waitForTimeout(5000);
  await shot(page, 'page-desktop-dark.jpg');

  // mid-rewind: the timeline dragged backwards
  await page.evaluate(() => window.pendulumPage.pause());
  const box = await page.locator('#timeline').boundingBox();
  const y = box.y + box.height * 0.55;
  await page.mouse.move(box.x + box.width * 0.93, y);
  await page.mouse.down();
  for (let i = 0; i < 14; i++) { await page.mouse.move(box.x + box.width * (0.93 - i * 0.03), y); await page.waitForTimeout(45); }
  await page.waitForTimeout(150);
  await shot(page, 'page-rewind.jpg');
  await page.mouse.up();

  // who wrote this: the memory section after asking about the clapper's position
  await page.evaluate(async () => {
    const p = window.pendulumPage;
    const d = p.driver;
    await d.goto(Math.floor(d.end * 0.6));
    const addr = (await import('./app/wasm-meta.mjs')).exportedAddresses(new Uint8Array(await (await fetch(p.page.guest.wasm)).arrayBuffer())).game;
    await p.whoWrote(addr + 52, 4, 'clapper_x');
  });
  await page.waitForTimeout(800);
  await page.locator('#memory').scrollIntoViewIfNeeded();
  await page.waitForTimeout(600);
  await shot(page, 'page-memory.jpg', { clip: await page.locator('#memory').boundingBox() });
  await page.close();

  // the lesson in the light theme
  page = await open({ width: 1440, height: 900, scheme: 'light', guest: 'quicksort' });
  await page.waitForTimeout(2500);
  await page.evaluate(() => window.pendulumPage.pause());
  await page.waitForTimeout(400);
  await shot(page, 'page-desktop-light.jpg');
  await page.close();

  // a tablet with SQLite, and a phone with the game
  page = await open({ width: 820, height: 1180, scheme: 'dark', guest: 'sqlite' });
  await page.waitForTimeout(3000);
  await shot(page, 'page-tablet.jpg');
  await page.close();

  page = await open({ width: 390, height: 844, scheme: 'dark' });
  await page.waitForTimeout(4000);
  await shot(page, 'page-phone.jpg');
  await page.close();
} finally {
  await browser.close();
  await server.close();
}
if (errors.length) {
  console.error(`errors on the page:\n${errors.join('\n')}`);
  process.exit(1);
}
