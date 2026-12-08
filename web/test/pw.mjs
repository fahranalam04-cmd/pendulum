// Loads Playwright from outside the repository: PLAYWRIGHT_DIR (the
// directory holding node_modules/playwright), by default the copy installed
// for the sister project under D:\tools; browsers from
// PLAYWRIGHT_BROWSERS_PATH. Nothing is installed into this repository.
import path from 'node:path';
import { pathToFileURL } from 'node:url';

const dir = process.env.PLAYWRIGHT_DIR ?? 'D:/tools/heartwood-data/node/playwright';
process.env.PLAYWRIGHT_BROWSERS_PATH ??= 'D:/tools/heartwood-data/ms-playwright';

export async function playwright() {
  const mod = await import(pathToFileURL(path.join(dir, 'node_modules', 'playwright', 'index.mjs')).href);
  return mod.default ?? mod;
}
