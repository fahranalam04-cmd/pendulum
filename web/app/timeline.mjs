// The timeline: steps along the axis, checkpoints as escapement teeth,
// frames and output writes as ticks, the recorded future hatched, and a
// pendulum-bob handle. While the engine catches up with a drag, a ghost
// handle shows where the pointer is and the solid one where the program is.
import { css, fmt, reducedMotion } from './util.mjs';

export class Timeline {
  constructor(canvas, { onSeek, onDragStart, onDragEnd }) {
    this.c = canvas;
    this.ctx = canvas.getContext('2d');
    this.onSeek = onSeek;
    this.onDragStart = onDragStart;
    this.onDragEnd = onDragEnd;
    this.end = 0;
    this.step = 0;
    this.target = null;
    this.checkpoints = [];
    this.frames = [];
    this.marks = [];      // [step, label]
    this.pin = null;      // {step, label}: where "who wrote this" landed
    this.ghostFuture = null;  // {from, to, t0}: the future a fork just dropped
    this.live = false;
    this.reversing = false;
    this.zoom = null;     // [v0, v1] or null for the whole run
    this.dragging = false;
    this.dirty = true;
    this.colors = {};
    this.readColors();
    this.bind();
    new ResizeObserver(() => { this.resize(); }).observe(canvas);
    this.resize();
    const loop = () => {
      if (this.dirty || this.ghostFuture || this.pin?.fresh) this.draw();
      requestAnimationFrame(loop);
    };
    requestAnimationFrame(loop);
  }

  readColors() {
    for (const k of ['ink', 'ink-2', 'dim', 'brass', 'brass-hi', 'brass-lo', 'lume', 'rewind', 'panel', 'panel-2', 'edge', 'edge-strong', 'bg-deep'])
      this.colors[k] = css(k);
    this.dirty = true;
  }

  resize() {
    const r = this.c.getBoundingClientRect();
    const dpr = Math.min(window.devicePixelRatio || 1, 2);
    this.w = Math.max(100, r.width);
    this.h = Math.max(60, r.height);
    this.c.width = Math.round(this.w * dpr);
    this.c.height = Math.round(this.h * dpr);
    this.ctx.setTransform(dpr, 0, 0, dpr, 0, 0);
    this.dirty = true;
  }

  set(fields) {
    Object.assign(this, fields);
    this.c.setAttribute('aria-valuemax', String(this.end));
    this.c.setAttribute('aria-valuenow', String(this.step));
    this.c.setAttribute('aria-valuetext', `step ${fmt(this.step)} of ${fmt(this.end)}`);
    this.dirty = true;
  }

  get pad() { return 22; }
  range() {
    if (this.zoom) return this.zoom;
    const span = this.live ? Math.max(this.end * 1.04, this.end + 1) : Math.max(this.end, 1);
    return [0, span];
  }
  x(step) {
    const [a, b] = this.range();
    return this.pad + ((step - a) / (b - a)) * (this.w - 2 * this.pad);
  }
  stepAt(x) {
    const [a, b] = this.range();
    const s = a + ((x - this.pad) / (this.w - 2 * this.pad)) * (b - a);
    return Math.max(0, Math.min(this.end, s));
  }
  handleX() { return this.x(this.step); }

  bind() {
    const c = this.c;
    let lastSent = -1;
    const at = (e) => {
      const r = c.getBoundingClientRect();
      return this.stepAt(e.clientX - r.left);
    };
    c.addEventListener('pointerdown', (e) => {
      if (e.button !== 0) return;
      c.setPointerCapture(e.pointerId);
      this.dragging = true;
      c.classList.add('dragging');
      this.onDragStart?.();
      const s = at(e);
      this.target = s;
      lastSent = s;
      this.onSeek(s, { fine: e.shiftKey, final: false });
      this.dirty = true;
    });
    c.addEventListener('pointermove', (e) => {
      if (!this.dragging) {
        const r = c.getBoundingClientRect();
        this.hoverX = e.clientX - r.left;
        this.dirty = true;
        return;
      }
      const s = at(e);
      this.target = s;
      if (s !== lastSent) {
        lastSent = s;
        this.onSeek(s, { fine: e.shiftKey, final: false });
      }
      this.dirty = true;
    });
    const up = (e) => {
      if (!this.dragging) return;
      this.dragging = false;
      c.classList.remove('dragging');
      const s = at(e);
      this.onSeek(s, { fine: e.shiftKey, final: true });
      this.onDragEnd?.();
      this.dirty = true;
    };
    c.addEventListener('pointerup', up);
    c.addEventListener('pointercancel', up);
    c.addEventListener('pointerleave', () => { this.hoverX = null; this.dirty = true; });
    c.addEventListener('wheel', (e) => {
      if (!this.end) return;
      e.preventDefault();
      const r = c.getBoundingClientRect();
      const [a, b] = this.range();
      const anchor = this.stepAt(e.clientX - r.left);
      if (e.shiftKey || Math.abs(e.deltaX) > Math.abs(e.deltaY)) {
        const d = ((e.deltaX || e.deltaY) / this.w) * (b - a);
        this.setZoom(a + d, b + d);
      } else {
        const k = Math.exp(e.deltaY * 0.0015);
        this.setZoom(anchor - (anchor - a) * k, anchor + (b - anchor) * k);
      }
    }, { passive: false });
    c.addEventListener('dblclick', () => { this.zoom = null; this.dirty = true; });
  }

  setZoom(a, b) {
    const span = b - a;
    const full = Math.max(this.end, 1);
    if (span >= full * 0.98) { this.zoom = null; this.dirty = true; return; }
    const min = 40;
    if (span < min) { const m = (a + b) / 2; a = m - min / 2; b = m + min / 2; }
    if (a < 0) { b -= a; a = 0; }
    if (b > full) { a -= b - full; b = full; }
    this.zoom = [Math.max(0, a), b];
    this.dirty = true;
  }

  draw() {
    this.dirty = false;
    const { ctx, w, h } = this;
    const col = this.colors;
    ctx.clearRect(0, 0, w, h);
    const top = 18, bot = h - 22, mid = (top + bot) / 2;
    const flow = this.reversing ? col.rewind : col.lume;

    // the track, engraved
    ctx.fillStyle = col['panel-2'];
    roundRect(ctx, 4, top - 6, w - 8, bot - top + 12, 10);
    ctx.fill();
    ctx.strokeStyle = col.edge;
    ctx.lineWidth = 1;
    ctx.stroke();
    const [a, b] = this.range();
    const span = b - a;
    // ruler: a tick every "nice" step
    const nice = niceStep(span / Math.max(4, w / 90));
    ctx.fillStyle = col.dim;
    ctx.font = `500 10px ${css('font-mono') || 'monospace'}`;
    ctx.textAlign = 'center';
    ctx.strokeStyle = col['edge-strong'];
    for (let s = Math.ceil(a / nice) * nice; s <= b; s += nice) {
      const x = this.x(s);
      if (x < this.pad - 1 || x > w - this.pad + 1) continue;
      ctx.beginPath();
      ctx.moveTo(x + 0.5, bot - 6);
      ctx.lineTo(x + 0.5, bot + 6);
      ctx.stroke();
      ctx.fillText(short(s), x, h - 5);
    }

    const x0 = this.x(0), xe = this.x(this.end), xs = this.x(this.step);
    // the recorded future: hatched
    if (xe > xs + 1) {
      ctx.save();
      ctx.beginPath();
      ctx.rect(xs, mid - 9, xe - xs, 18);
      ctx.clip();
      ctx.fillStyle = withAlpha(col.brass, 0.12);
      ctx.fillRect(xs, mid - 9, xe - xs, 18);
      ctx.strokeStyle = withAlpha(col.brass, 0.45);
      ctx.lineWidth = 1;
      for (let x = xs - 20 + ((performance.now() / (reducedMotion() ? 1e9 : 60)) % 8); x < xe + 20; x += 8) {
        ctx.beginPath();
        ctx.moveTo(x, mid + 9);
        ctx.lineTo(x + 12, mid - 9);
        ctx.stroke();
      }
      ctx.restore();
      if (!reducedMotion()) this.dirty = true;
    }
    // the past: filled
    if (xs > x0) {
      const g = ctx.createLinearGradient(x0, 0, xs, 0);
      g.addColorStop(0, withAlpha(flow, 0.12));
      g.addColorStop(1, withAlpha(flow, 0.55));
      ctx.fillStyle = g;
      roundRect(ctx, x0, mid - 5, xs - x0, 10, 5);
      ctx.fill();
    }
    // the ghost of a future a fork just dropped: it falls away and fades
    if (this.ghostFuture) {
      const t = (performance.now() - this.ghostFuture.t0) / 1100;
      if (t >= 1) this.ghostFuture = null;
      else {
        const gx0 = this.x(this.ghostFuture.from), gx1 = this.x(this.ghostFuture.to);
        ctx.save();
        ctx.globalAlpha = 1 - t;
        ctx.fillStyle = col.rewind;
        ctx.translate(0, t * t * 30);
        ctx.setLineDash([4, 4]);
        ctx.strokeStyle = col.rewind;
        ctx.strokeRect(gx0, mid - 9, gx1 - gx0, 18);
        ctx.globalAlpha = (1 - t) * 0.25;
        ctx.fillRect(gx0, mid - 9, gx1 - gx0, 18);
        ctx.restore();
      }
    }
    // checkpoints: escapement teeth along the top edge
    ctx.fillStyle = col.brass;
    let lastX = -10;
    for (const [s, pinned] of this.checkpoints) {
      const x = this.x(s);
      if (x < this.pad - 2 || x > w - this.pad + 2 || x - lastX < 3) continue;
      lastX = x;
      ctx.beginPath();
      ctx.moveTo(x - 3, top - 6);
      ctx.lineTo(x + 2, top - 6);
      ctx.lineTo(x - 1, top + 1);
      ctx.closePath();
      ctx.fillStyle = pinned ? col.rewind : col.brass;
      ctx.fill();
    }
    // frames: fine ticks when there is room for them
    if (this.frames.length > 1) {
      const per = (this.x(this.frames[this.frames.length - 1]) - this.x(this.frames[0])) / this.frames.length;
      if (per >= 4) {
        ctx.strokeStyle = withAlpha(col.dim, 0.6);
        for (const s of this.frames) {
          const x = this.x(s);
          if (x < this.pad || x > w - this.pad) continue;
          ctx.beginPath();
          ctx.moveTo(x + 0.5, mid + 10);
          ctx.lineTo(x + 0.5, mid + 14);
          ctx.stroke();
        }
      }
    }
    // output writes: diamonds, labelled when there is room
    ctx.textAlign = 'left';
    let labelEnd = -1;
    for (const [s, label] of this.marks) {
      const x = this.x(s);
      if (x < this.pad - 2 || x > w - this.pad + 2) continue;
      const past = s < this.step;
      ctx.fillStyle = past ? flow : col.dim;
      ctx.beginPath();
      ctx.moveTo(x, mid + 9);
      ctx.lineTo(x + 4, mid + 13);
      ctx.lineTo(x, mid + 17);
      ctx.lineTo(x - 4, mid + 13);
      ctx.closePath();
      ctx.fill();
      if (label && x > labelEnd + 6) {
        ctx.fillStyle = past ? col['ink-2'] : col.dim;
        ctx.font = `500 10px ${css('font-mono') || 'monospace'}`;
        const text = label.length > 22 ? label.slice(0, 21) + '…' : label;
        ctx.fillText(text, x + 6, top + 4);
        labelEnd = x + 6 + ctx.measureText(text).width;
      }
    }
    // the pin where "who wrote this" landed
    if (this.pin) {
      const x = this.x(this.pin.step);
      ctx.strokeStyle = col.rewind;
      ctx.lineWidth = 2;
      ctx.beginPath();
      ctx.moveTo(x, top - 8);
      ctx.lineTo(x, bot + 4);
      ctx.stroke();
      ctx.fillStyle = col.rewind;
      ctx.beginPath();
      ctx.arc(x, top - 8, 4, 0, Math.PI * 2);
      ctx.fill();
      ctx.lineWidth = 1;
      if (this.pin.fresh) {
        const t = (performance.now() - this.pin.t0) / 900;
        if (t > 1) this.pin.fresh = false;
        else {
          ctx.strokeStyle = withAlpha(col.rewind, 1 - t);
          ctx.beginPath();
          ctx.arc(x, mid, 6 + t * 30, 0, Math.PI * 2);
          ctx.stroke();
        }
      }
    }
    // the end of what is recorded
    if (this.end > 0) {
      ctx.strokeStyle = this.live ? col.lume : col['brass-lo'];
      ctx.lineWidth = 2;
      ctx.beginPath();
      ctx.moveTo(xe, mid - 12);
      ctx.lineTo(xe, mid + 12);
      ctx.stroke();
      ctx.lineWidth = 1;
    }
    // hover readout
    if (this.hoverX != null && !this.dragging && this.end) {
      const s = this.stepAt(this.hoverX);
      ctx.fillStyle = col.dim;
      ctx.textAlign = 'center';
      ctx.font = `500 10px ${css('font-mono') || 'monospace'}`;
      ctx.fillText(fmt(Math.round(s)), Math.max(30, Math.min(w - 30, this.hoverX)), 10);
    }
    // the ghost handle (where the pointer is) and the bob (where the program is)
    if (this.target != null && Math.abs(this.x(this.target) - xs) > 2) {
      const gx = this.x(this.target);
      ctx.strokeStyle = withAlpha(col['ink-2'], 0.6);
      ctx.setLineDash([3, 3]);
      ctx.beginPath();
      ctx.arc(gx, mid, 11, 0, Math.PI * 2);
      ctx.stroke();
      ctx.setLineDash([]);
    }
    if (this.end > 0) this.drawBob(xs, mid, top, bot, flow);
  }

  drawBob(x, y, top, bot, flow) {
    const { ctx } = this;
    const col = this.colors;
    ctx.strokeStyle = col.brass;
    ctx.lineWidth = 2;
    ctx.beginPath();
    ctx.moveTo(x, top - 10);
    ctx.lineTo(x, y - 10);
    ctx.stroke();
    ctx.lineWidth = 1;
    const r = this.dragging ? 13 : 11;
    const g = ctx.createRadialGradient(x - r * 0.35, y - r * 0.4, 1, x, y, r);
    g.addColorStop(0, '#fff3c9');
    g.addColorStop(0.55, '#cf9f3c');
    g.addColorStop(1, '#6a4a0c');
    ctx.fillStyle = g;
    ctx.shadowColor = flow;
    ctx.shadowBlur = this.dragging ? 18 : 10;
    ctx.beginPath();
    ctx.arc(x, y, r, 0, Math.PI * 2);
    ctx.fill();
    ctx.shadowBlur = 0;
    ctx.strokeStyle = flow;
    ctx.lineWidth = 2;
    ctx.beginPath();
    ctx.arc(x, y, r + 3, 0, Math.PI * 2);
    ctx.stroke();
    ctx.lineWidth = 1;
  }
}

function roundRect(ctx, x, y, w, h, r) {
  ctx.beginPath();
  if (ctx.roundRect) ctx.roundRect(x, y, Math.max(0, w), h, Math.min(r, Math.abs(w) / 2, h / 2));
  else ctx.rect(x, y, w, h);
}

function niceStep(raw) {
  const p = Math.pow(10, Math.floor(Math.log10(Math.max(raw, 1))));
  for (const m of [1, 2, 5, 10]) if (m * p >= raw) return m * p;
  return 10 * p;
}

function short(n) {
  if (n >= 1e9) return (n / 1e9).toFixed(n % 1e9 ? 1 : 0) + 'G';
  if (n >= 1e6) return (n / 1e6).toFixed(n % 1e6 ? 1 : 0) + 'M';
  if (n >= 1e3) return (n / 1e3).toFixed(n % 1e3 ? 1 : 0) + 'k';
  return String(n);
}

export function withAlpha(color, a) {
  const c = color.trim();
  if (c.startsWith('#') && (c.length === 7 || c.length === 4)) {
    const hex = c.length === 4 ? c.slice(1).split('').map((d) => d + d).join('') : c.slice(1);
    const n = parseInt(hex, 16);
    return `rgba(${(n >> 16) & 255}, ${(n >> 8) & 255}, ${n & 255}, ${a})`;
  }
  return c;
}
