// Small shared helpers.
const root = document.documentElement;
let styleCache = null;

/** A CSS custom property of the page (the theme's colours and fonts). */
export function css(name) {
  if (!styleCache) styleCache = getComputedStyle(root);
  return styleCache.getPropertyValue(`--${name}`).trim();
}
export function invalidateCss() { styleCache = null; }

const motion = window.matchMedia('(prefers-reduced-motion: reduce)');
export const reducedMotion = () => motion.matches;

const nf = new Intl.NumberFormat('en-US');
export const fmt = (n) => nf.format(Math.round(n));
export const $ = (id) => document.getElementById(id);

export function hex(n, width = 0) {
  return '0x' + n.toString(16).padStart(width, '0');
}

/** The current theme: what the toggle set, else the system's. */
export function isDark() {
  const t = root.dataset.theme;
  if (t) return t === 'dark';
  return window.matchMedia('(prefers-color-scheme: dark)').matches;
}

/** Reads a field of a little-endian struct copied out of the program's memory. */
export function field(bytes, offset, type) {
  const dv = new DataView(bytes.buffer, bytes.byteOffset, bytes.byteLength);
  switch (type) {
    case 'u32': return dv.getUint32(offset, true);
    case 'i32': return dv.getInt32(offset, true);
    case 'f32': return dv.getFloat32(offset, true);
    case 'u8': return dv.getUint8(offset);
    default: return 0;
  }
}
export const typeSize = (type) => (type === 'u8' ? 1 : 4);

export function showValue(v, type) {
  if (type === 'f32') return Number.isFinite(v) ? v.toFixed(2) : String(v);
  return fmt(v);
}
