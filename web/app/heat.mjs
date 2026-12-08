// Memory as a living texture: one cell per 4 KiB page, brass where the page
// has been written by this step, glowing where it was written in the last
// few checkpoint intervals (lume going forward, vermilion going back), and
// a zoom to the bytes of one page, where changed bytes flare and fade.
import { css, fmt, hex, reducedMotion } from './util.mjs';
import { withAlpha } from './timeline.mjs';

export class HeatMap {
  constructor(canvas, info, { onPage }) {
    this.c = canvas;
    this.info = info;
    this.onPage = onPage;
    this.ctx = canvas.getContext('2d');
    this.pages = 0;
    this.ever = new Map();
    this.recent = new Map();
    this.glow = new Float32Array(0);
    this.labels = [];      // {name, from, to} in bytes
    this.selected = null;
    this.hover = null;
    this.reversing = false;
    this.meta = null;
    new ResizeObserver(() => this.layout()).observe(canvas);
    canvas.addEventListener('mousemove', (e) => { this.hover = this.pageAt(e); this.dirty = true; this.describe(); });
    canvas.addEventListener('mouseleave', () => { this.hover = null; this.dirty = true; this.describe(); });
    canvas.addEventListener('click', (e) => { const p = this.pageAt(e); if (p != null) this.onPage(p); });
    const loop = () => {
      let fading = false;
      const k = reducedMotion() ? 1 : 0.035;
      for (let i = 0; i < this.glow.length; i++) if (this.glow[i] > 0) { this.glow[i] = Math.max(0, this.glow[i] - k); fading = true; }
      if (this.dirty || fading) this.draw();
      requestAnimationFrame(loop);
    };
    requestAnimationFrame(loop);
  }

  reset(labels) {
    this.labels = labels;
    this.pages = 0;
    this.ever.clear();
    this.recent.clear();
    this.selected = null;
    this.dirty = true;
  }

  set(heatAll, heatRecent, reversing, recentFrom, step) {
    if (!heatAll || heatAll.error) return;
    if (heatAll.pages !== this.pages) {
      this.pages = heatAll.pages;
      const g = new Float32Array(this.pages);
      g.set(this.glow.subarray(0, Math.min(this.glow.length, this.pages)));
      this.glow = g;
      this.layout();
    }
    this.ever = new Map(heatAll.heat);
    this.recent = new Map(heatRecent?.heat ?? []);
    for (const [p] of this.recent) if (p < this.glow.length) this.glow[p] = 1;
    this.reversing = reversing;
    this.meta = { resolution: heatAll.resolution, intervals: heatAll.intervals, step, recentFrom };
    this.dirty = true;
    this.describe();
  }

  layout() {
    const r = this.c.getBoundingClientRect();
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    const w = Math.max(160, r.width);
    const n = Math.max(1, this.pages);
    // wide and short: about 2.6 columns per row, cells at least 6 px
    let cols = Math.max(4, Math.ceil(Math.sqrt(n * 2.6)));
    cols = Math.min(cols, Math.floor(w / 6));
    const cell = w / cols;
    const rows = Math.ceil(n / cols);
    this.cols = cols;
    this.cell = cell;
    this.w = w;
    this.h = Math.max(cell * rows, 40);
    this.c.style.height = `${this.h}px`;
    this.c.width = Math.round(w * dpr);
    this.c.height = Math.round(this.h * dpr);
    this.ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    this.dirty = true;
  }

  pageAt(e) {
    const r = this.c.getBoundingClientRect();
    const col = Math.floor((e.clientX - r.left) / this.cell);
    const row = Math.floor((e.clientY - r.top) / this.cell);
    const p = row * this.cols + col;
    return col >= 0 && col < this.cols && p >= 0 && p < this.pages ? p : null;
  }

  labelOf(page) {
    const a = page * 4096, b = a + 4096;
    return this.labels.filter((l) => l.from < b && l.to > a).map((l) => l.name);
  }

  describe() {
    if (!this.meta) return;
    const m = this.meta;
    const written = this.ever.size;
    let text = `${fmt(written)} of ${fmt(this.pages)} pages written by step ${fmt(m.step)}; ${fmt(this.recent.size)} since step ${fmt(m.recentFrom)}. ` +
      `Resolution: the checkpoint interval, ${fmt(m.resolution)} steps.`;
    if (this.hover != null) {
      const l = this.labelOf(this.hover);
      text = `page ${this.hover} · ${hex(this.hover * 4096, 6)}–${hex(this.hover * 4096 + 4095, 6)}` +
        (l.length ? ` · ${l.join(', ')}` : '') + ` · written in ${this.ever.get(this.hover) ?? 0} interval(s)`;
    }
    this.info.textContent = text;
  }

  draw() {
    this.dirty = false;
    const { ctx, cols, cell, w, h } = this;
    ctx.clearRect(0, 0, w, h);
    const brass = css('brass'), flow = this.reversing ? css('rewind') : css('lume');
    const edge = css('edge'), ink = css('ink');
    const maxEver = Math.max(1, ...this.ever.values());
    const gap = cell > 10 ? 2 : 1;
    for (let p = 0; p < this.pages; p++) {
      const x = (p % cols) * cell, y = Math.floor(p / cols) * cell;
      const e = this.ever.get(p) ?? 0;
      ctx.fillStyle = e ? withAlpha(brass, 0.22 + 0.6 * Math.log1p(e) / Math.log1p(maxEver)) : withAlpha(edge, 0.55);
      ctx.fillRect(x + gap / 2, y + gap / 2, cell - gap, cell - gap);
      const g = this.glow[p];
      if (g > 0) {
        ctx.fillStyle = withAlpha(flow, 0.25 + 0.75 * g);
        ctx.shadowColor = flow;
        ctx.shadowBlur = 10 * g;
        ctx.fillRect(x + gap / 2, y + gap / 2, cell - gap, cell - gap);
        ctx.shadowBlur = 0;
      }
    }
    // named regions: outlined, labelled once
    ctx.font = `600 10px ${css('font-mono')}`;
    ctx.textBaseline = 'top';
    for (const l of this.labels) {
      const p0 = Math.floor(l.from / 4096), p1 = Math.floor((l.to - 1) / 4096);
      ctx.strokeStyle = ink;
      ctx.lineWidth = 1.5;
      for (let p = p0; p <= p1 && p < this.pages; p++) {
        const x = (p % cols) * cell, y = Math.floor(p / cols) * cell;
        ctx.strokeRect(x + 1, y + 1, cell - 2, cell - 2);
      }
      if (p0 < this.pages) {
        const x = (p0 % cols) * cell, y = Math.floor(p0 / cols) * cell;
        const tw = ctx.measureText(l.name).width + 8;
        ctx.fillStyle = ink;
        ctx.fillRect(x + 1, y + 1, tw, 13);
        ctx.fillStyle = css('panel');
        ctx.fillText(l.name, x + 5, y + 2.5);
      }
    }
    for (const p of [this.selected, this.hover]) {
      if (p == null || p >= this.pages) continue;
      const x = (p % cols) * cell, y = Math.floor(p / cols) * cell;
      ctx.strokeStyle = flow;
      ctx.lineWidth = 2;
      ctx.strokeRect(x + 1, y + 1, cell - 2, cell - 2);
    }
    ctx.lineWidth = 1;
  }
}

/** The bytes of one page as a 64 x 64 grid. */
export class ByteView {
  constructor(canvas, info, { onByte }) {
    this.c = canvas;
    this.info = info;
    this.ctx = canvas.getContext('2d');
    this.page = null;
    this.bytes = null;
    this.glow = new Float32Array(4096);
    this.reversing = false;
    this.mark = null;
    canvas.addEventListener('click', (e) => {
      const i = this.indexAt(e);
      if (i != null && this.page != null) onByte(this.page * 4096 + i);
    });
    canvas.addEventListener('mousemove', (e) => {
      const i = this.indexAt(e);
      if (i == null || !this.bytes || this.page == null) return;
      this.info.textContent = `${hex(this.page * 4096 + i, 6)} = ${this.bytes[i]} (${hex(this.bytes[i], 2)}) · click: who wrote this byte?`;
    });
    const loop = () => {
      let fading = false;
      const k = reducedMotion() ? 1 : 0.04;
      for (let i = 0; i < 4096; i++) if (this.glow[i] > 0) { this.glow[i] = Math.max(0, this.glow[i] - k); fading = true; }
      if (this.dirty || fading) this.draw();
      requestAnimationFrame(loop);
    };
    requestAnimationFrame(loop);
  }

  indexAt(e) {
    const r = this.c.getBoundingClientRect();
    const x = Math.floor(((e.clientX - r.left) / r.width) * 64), y = Math.floor(((e.clientY - r.top) / r.height) * 64);
    return x >= 0 && y >= 0 && x < 64 && y < 64 ? y * 64 + x : null;
  }

  show(page) {
    this.page = page;
    this.bytes = null;
    this.glow.fill(0);
    this.mark = null;
    this.dirty = true;
  }

  set(bytes, reversing) {
    if (!bytes || this.page == null) return;
    const u8 = bytes instanceof Uint8Array ? bytes : new Uint8Array(bytes);
    if (this.bytes) for (let i = 0; i < 4096; i++) if (u8[i] !== this.bytes[i]) this.glow[i] = 1;
    this.bytes = u8;
    this.reversing = reversing;
    this.dirty = true;
  }

  draw() {
    this.dirty = false;
    const { ctx } = this;
    const W = this.c.width, cs = W / 64;
    ctx.clearRect(0, 0, W, W);
    if (!this.bytes) return;
    const ink = css('ink'), brass = css('brass'), flow = this.reversing ? css('rewind') : css('lume');
    for (let i = 0; i < 4096; i++) {
      const v = this.bytes[i];
      const x = (i % 64) * cs, y = Math.floor(i / 64) * cs;
      if (v) {
        ctx.fillStyle = withAlpha(v < 16 ? brass : ink, v < 16 ? 0.35 + v / 30 : 0.25 + (v / 255) * 0.65);
        ctx.fillRect(x + 0.5, y + 0.5, cs - 1, cs - 1);
      }
      if (this.glow[i] > 0) {
        ctx.fillStyle = withAlpha(flow, this.glow[i]);
        ctx.fillRect(x, y, cs, cs);
      }
    }
    if (this.mark != null) {
      const x = (this.mark % 64) * cs, y = Math.floor(this.mark / 64) * cs;
      ctx.strokeStyle = css('rewind');
      ctx.lineWidth = 2;
      ctx.strokeRect(x - 1, y - 1, cs + 2, cs + 2);
      ctx.lineWidth = 1;
    }
  }
}
