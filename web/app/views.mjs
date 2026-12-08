// What each guest shows, drawn from bytes read out of its memory (or its
// captured output) at the current step.
import { css, isDark, field, fmt } from './util.mjs';
import { withAlpha } from './timeline.mjs';

// ---- the game: an 8-bit indexed framebuffer, coloured by the page ----

function hexRgb(c) {
  const m = c.trim().match(/^#([0-9a-f]{6})$/i);
  if (!m) return [255, 255, 255];
  const n = parseInt(m[1], 16);
  return [(n >> 16) & 255, (n >> 8) & 255, n & 255];
}

export class GameView {
  constructor(canvas, guest, onPick) {
    this.c = canvas;
    this.w = guest.screen.width;
    this.h = guest.screen.height;
    canvas.width = this.w;
    canvas.height = this.h;
    this.ctx = canvas.getContext('2d');
    this.img = this.ctx.createImageData(this.w, this.h);
    this.last = null;
    this.palette();
    this.onClick = (e) => {
      const r = canvas.getBoundingClientRect();
      const x = Math.floor(((e.clientX - r.left) / r.width) * this.w);
      const y = Math.floor(((e.clientY - r.top) / r.height) * this.h);
      if (x >= 0 && y >= 0 && x < this.w && y < this.h) onPick(x, y);
    };
    canvas.addEventListener('click', this.onClick);
  }

  destroy() { this.c.removeEventListener('click', this.onClick); }

  /** index -> RGBA, from the theme: trail in lume, the works in brass. */
  palette() {
    const dark = isDark();
    const lume = hexRgb(css('lume'));
    const brass = hexRgb(css('brass'));
    const brassHi = hexRgb(css('brass-hi'));
    const ink = hexRgb(css('ink'));
    const p = new Array(16).fill([0, 0, 0, 0]);
    for (let i = 1; i <= 7; i++) p[i] = [...lume, Math.round(255 * (0.06 + 0.11 * i) * (dark ? 1 : 0.9))];
    p[8] = [...(dark ? brassHi : ink), 230];         // cord
    p[9] = [...brass, 255];                          // carriage
    p[10] = dark ? [255, 241, 201, 255] : [...ink, 255];  // clapper
    p[11] = [...brass, 255];                         // bell
    p[12] = [...lume, 255];                          // ringing
    p[13] = [...ink, 255];                           // digits
    p[14] = [...brass, 150];                         // rail
    p[15] = dark ? [255, 255, 255, 255] : [...hexRgb(css('rewind')), 255];  // spark
    this.pal = p;
    if (this.last) this.draw(this.last);
  }

  draw(bytes) {
    this.last = bytes;
    const d = this.img.data;
    const p = this.pal;
    for (let i = 0, j = 0; i < bytes.length; i++, j += 4) {
      const c = p[bytes[i] & 15];
      d[j] = c[0]; d[j + 1] = c[1]; d[j + 2] = c[2]; d[j + 3] = c[3];
    }
    this.ctx.putImageData(this.img, 0, 0);
  }
}

// ---- quicksort: the array as brass rods ----

export class BarsView {
  constructor(canvas, guest, onPick) {
    this.c = canvas;
    this.n = guest.bars.count;
    this.ctx = canvas.getContext('2d');
    this.values = new Int32Array(this.n);
    this.prev = null;
    this.glow = new Float32Array(this.n);
    this.focus = null;   // {kind: 'swap'|'range', a, b}
    this.reversing = false;
    this.resize();
    this.ro = new ResizeObserver(() => this.resize());
    this.ro.observe(canvas);
    this.onClick = (e) => {
      const r = canvas.getBoundingClientRect();
      const i = Math.floor(((e.clientX - r.left) / r.width - this.margin / this.w) / ((1 - (2 * this.margin) / this.w) / this.n));
      if (i >= 0 && i < this.n) onPick(i);
    };
    canvas.addEventListener('click', this.onClick);
    this.raf = requestAnimationFrame(() => this.loop());
  }

  destroy() {
    this.c.removeEventListener('click', this.onClick);
    this.ro.disconnect();
    cancelAnimationFrame(this.raf);
  }

  resize() {
    const r = this.c.getBoundingClientRect();
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    this.w = Math.max(200, r.width);
    this.h = Math.max(120, r.height);
    this.margin = Math.round(this.w * 0.05);
    this.c.width = Math.round(this.w * dpr);
    this.c.height = Math.round(this.h * dpr);
    this.ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    this.dirty = true;
  }

  set(bytes, frames, locals, reversing) {
    const v = new Int32Array(bytes.buffer.slice(bytes.byteOffset, bytes.byteOffset + this.n * 4));
    if (this.prev) for (let i = 0; i < this.n; i++) if (v[i] !== this.prev[i]) this.glow[i] = 1;
    this.prev = v;
    this.values = v;
    this.reversing = reversing;
    this.focus = null;
    const top = frames?.[0];
    if (top && Array.isArray(locals) && locals.length >= 2) {
      const a = Number(locals[0].v.value), b = Number(locals[1].v.value);
      if (top.name === 'swap') this.focus = { kind: 'swap', a, b };
      else if (top.name === 'partition' || top.name === 'quicksort') this.focus = { kind: 'range', a, b };
    }
    this.dirty = true;
  }

  loop() {
    let fading = false;
    for (let i = 0; i < this.n; i++) if (this.glow[i] > 0) { this.glow[i] = Math.max(0, this.glow[i] - 0.03); fading = true; }
    if (this.dirty || fading) this.draw();
    this.raf = requestAnimationFrame(() => this.loop());
  }

  draw() {
    this.dirty = false;
    const { ctx, w, h, n, margin } = this;
    ctx.clearRect(0, 0, w, h);
    const inner = w - 2 * margin;
    const bw = inner / n;
    const base = h - 34;
    const top = Math.round(h * 0.37); // the printed lines sit above the bars
    const max = 33;
    const brass = css('brass'), hi = css('brass-hi'), flow = this.reversing ? css('rewind') : css('lume');
    const dim = css('dim');
    if (this.focus?.kind === 'range') {
      const x0 = margin + this.focus.a * bw, x1 = margin + (this.focus.b + 1) * bw;
      ctx.fillStyle = withAlpha(flow, 0.1);
      ctx.fillRect(x0, top - 8, x1 - x0, base - top + 8);
      ctx.strokeStyle = withAlpha(flow, 0.7);
      ctx.setLineDash([4, 4]);
      ctx.strokeRect(x0 + 0.5, top - 7.5, x1 - x0 - 1, base - top + 8);
      ctx.setLineDash([]);
    }
    ctx.font = `600 ${Math.max(9, Math.min(12, bw * 0.45))}px ${css('font-mono')}`;
    ctx.textAlign = 'center';
    for (let i = 0; i < n; i++) {
      const v = this.values[i];
      const bh = (Math.max(0, v) / max) * (base - top);
      const x = margin + i * bw + bw * 0.16;
      const width = bw * 0.68;
      const g = ctx.createLinearGradient(x, 0, x + width, 0);
      g.addColorStop(0, brass);
      g.addColorStop(0.45, hi);
      g.addColorStop(1, brass);
      ctx.fillStyle = g;
      ctx.fillRect(x, base - bh, width, bh);
      const focusThis = this.focus?.kind === 'swap' && (i === this.focus.a || i === this.focus.b);
      if (this.glow[i] > 0 || focusThis) {
        ctx.shadowColor = flow;
        ctx.shadowBlur = 16 * Math.max(this.glow[i], focusThis ? 0.8 : 0);
        ctx.fillStyle = withAlpha(flow, 0.25 + 0.6 * Math.max(this.glow[i], focusThis ? 0.7 : 0));
        ctx.fillRect(x, base - bh, width, bh);
        ctx.shadowBlur = 0;
      }
      ctx.beginPath();
      ctx.arc(x + width / 2, base - bh, width / 2, Math.PI, 0);
      ctx.fillStyle = focusThis ? flow : hi;
      ctx.fill();
      ctx.fillStyle = dim;
      ctx.fillText(String(v), x + width / 2, base + 16);
    }
    ctx.strokeStyle = withAlpha(brass, 0.6);
    ctx.beginPath();
    ctx.moveTo(margin, base + 0.5);
    ctx.lineTo(w - margin, base + 0.5);
    ctx.stroke();
  }
}

// ---- a program that prints: its standard output as of this step ----

export class ConsoleView {
  constructor(el, guest, onJump) {
    this.el = el;
    this.guest = guest;
    this.onJump = onJump;
    this.text = '';
    this.lineSteps = new Map();  // line text -> step at which it was written
    this.onClick = (e) => {
      const ln = e.target.closest('.ln.echo');
      if (ln && this.lineSteps.has(ln.dataset.key)) this.onJump(this.lineSteps.get(ln.dataset.key));
    };
    el.addEventListener('click', this.onClick);
  }

  destroy() { this.el.removeEventListener('click', this.onClick); this.el.textContent = ''; }

  /** From the whole run's output and its write stamps: the step at which each echoed line was written. */
  index(fullBytes, marks) {
    this.lineSteps.clear();
    const dec = new TextDecoder();
    let offset = 0;
    for (const [step, len] of marks) {
      const chunk = dec.decode(fullBytes.subarray(offset, offset + len));
      offset += len;
      for (const line of chunk.split('\n')) if (this.isEcho(line)) this.lineSteps.set(line, step);
    }
  }

  isEcho(line) { return /^(create|insert|select|update|delete|drop|with|pragma|begin|commit)\b/i.test(line.trim()); }

  set(text) {
    if (text === this.text) return;
    const grew = text.startsWith(this.text);
    const oldLines = this.text ? this.text.split('\n').length : 0;
    this.text = text;
    const lines = text.split('\n');
    if (lines[lines.length - 1] === '') lines.pop();
    const frag = document.createDocumentFragment();
    lines.forEach((line, i) => {
      const span = document.createElement('span');
      span.className = 'ln' + (this.isEcho(line) ? ' echo' : '') + (grew && i >= oldLines - 1 ? ' new' : '');
      span.dataset.key = line;
      span.textContent = line || ' ';
      if (this.isEcho(line)) span.title = 'Jump to the moment this line was printed';
      frag.appendChild(span);
    });
    const caret = document.createElement('span');
    caret.className = 'caret';
    frag.appendChild(caret);
    this.el.replaceChildren(frag);
    this.el.scrollTop = this.el.scrollHeight;
  }

  /** Timeline labels: the echoed statement written at each mark. */
  labels(marks) {
    const out = [];
    for (const [line, step] of this.lineSteps) out.push([step, line.replace(/\s+/g, ' ').slice(0, 40)]);
    for (const [step] of marks) if (!out.some(([s]) => s === step)) out.push([step, '']);
    return out.sort((a, b) => a[0] - b[0]);
  }
}

export function describeGameField(bytes, f) {
  return field(bytes, f.offset, f.type);
}
export { fmt };
