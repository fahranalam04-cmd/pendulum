// Loads Playwright from outside the repository, so nothing is installed into
// it. PLAYWRIGHT_DIR is the directory holding node_modules/playwright; by
// default $PENDULUM_DATA/playwright ($PENDULUM_DATA defaults to ./.data, as
// for every harness). Browsers come from PLAYWRIGHT_BROWSERS_PATH, by default
// $PLAYWRIGHT_DIR/ms-playwright. To install there:
//
//   npm install --prefix "$PLAYWRIGHT_DIR" playwright
//   PLAYWRIGHT_BROWSERS_PATH="$PLAYWRIGHT_DIR/ms-playwright" \
//     npx --prefix "$PLAYWRIGHT_DIR" playwright install chromium
import fs from 'node:fs';
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const data = process.env.PENDULUM_DATA || path.resolve('.data');
const dir = process.env.PLAYWRIGHT_DIR || path.join(data, 'playwright');
process.env.PLAYWRIGHT_BROWSERS_PATH ||= path.join(dir, 'ms-playwright');

export async function playwright() {
  const entry = path.join(dir, 'node_modules', 'playwright', 'index.mjs');
  if (!fs.existsSync(entry)) {
    throw new Error(`Playwright not found at ${entry}: set PLAYWRIGHT_DIR, or install it there (see web/test/pw.mjs)`);
  }
  const mod = await import(pathToFileURL(entry).href);
  return mod.default ?? mod;
}
