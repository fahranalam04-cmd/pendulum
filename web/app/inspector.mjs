// The call stack, the selected frame's locals, and the instruction tape:
// the engine's own instructions around the current one, which slides up
// as the program steps forward and down as it steps back.
import { $, fmt } from './util.mjs';

const ROW = 21;

export class Inspector {
  constructor({ onFrame }) {
    this.stack = $('stack');
    this.locals = $('locals');
    this.localsOf = $('locals-of');
    this.depth = $('depth');
    this.tape = $('tape');
    this.list = $('tape-list');
    this.onFrame = onFrame;
    this.prevFrames = [];
    this.prevLocals = new Map();
    this.selected = 0;
    this.tapeKey = '';
    this.wrote = null;   // {func, pc}: the instruction "who wrote this" found
    this.stack.addEventListener('click', (e) => {
      const li = e.target.closest('li');
      if (li) this.onFrame(Number(li.dataset.i));
    });
  }

  setFrames(frames, selected) {
    if (!Array.isArray(frames)) return;
    this.selected = selected;
    const prevKey = this.prevFrames.map((f) => f.name);
    const frag = document.createDocumentFragment();
    frames.forEach((f, i) => {
      const li = document.createElement('li');
      li.dataset.i = String(i);
      if (i === selected) li.className = 'sel';
      // a frame that was not there before slides in
      const sameFromBottom = frames.length - i <= prevKey.length && prevKey[prevKey.length - (frames.length - i)] === f.name;
      if (!sameFromBottom) li.classList.add('enter');
      const fn = document.createElement('span');
      fn.className = 'fn';
      fn.textContent = f.name;
      const pc = document.createElement('span');
      pc.className = 'pc';
      pc.textContent = `+${f.pc}`;
      li.append(fn, pc);
      li.title = `${f.name}, instruction ${f.pc}${f.op ? ` (${f.op})` : ''}${f.offset !== undefined ? `, module offset ${f.offset}` : ''}`;
      frag.appendChild(li);
    });
    this.stack.replaceChildren(frag);
    this.depth.textContent = frames.length ? `${frames.length} deep` : 'ended';
    this.prevFrames = frames;
  }

  setLocals(locals, frameName) {
    if (!Array.isArray(locals)) return;
    this.localsOf.textContent = frameName ? `of ${frameName}` : '';
    const frag = document.createDocumentFragment();
    const now = new Map();
    for (const l of locals.slice(0, 40)) {
      const k = document.createElement('span');
      k.className = 'k';
      k.textContent = `${l.param ? 'param' : 'local'} ${l.index} ${l.v.type}`;
      const v = document.createElement('span');
      v.className = 'v';
      const shown = typeof l.v.value === 'number' ? fmt(l.v.value) : String(l.v.value);
      v.textContent = shown;
      const key = `${frameName}/${l.index}`;
      now.set(key, shown);
      if (this.prevLocals.has(key) && this.prevLocals.get(key) !== shown) v.classList.add('changed');
      frag.append(k, v);
    }
    if (!locals.length) {
      const k = document.createElement('span');
      k.className = 'k';
      k.textContent = 'none';
      frag.append(k);
    }
    this.prevLocals = now;
    this.locals.replaceChildren(frag);
  }

  /** @param code the cached window {from, code[]} of the current function, or undefined */
  setTape(location, code) {
    if (!location) {
      this.list.replaceChildren();
      return;
    }
    // While playing fast the cached window can trail the program by a call
    // or two; dim the old instructions until the new window arrives.
    const covered = !!code && location.pc >= code.from && location.pc < code.from + code.code.length;
    this.list.classList.toggle('stale', !covered);
    if (!covered) return;
    const key = `${location.func}:${code.from}:${code.code.length}`;
    if (key !== this.tapeKey) {
      this.tapeKey = key;
      const frag = document.createDocumentFragment();
      for (const ins of code.code) {
        const li = document.createElement('li');
        li.dataset.pc = String(ins.pc);
        const pc = document.createElement('span');
        pc.textContent = String(ins.pc);
        const op = document.createElement('span');
        op.className = 'op';
        op.textContent = ins.op + ' ';
        if (ins.arg) {
          const arg = document.createElement('span');
          arg.className = 'arg';
          arg.textContent = ins.arg;
          op.appendChild(arg);
        }
        li.append(pc, op);
        frag.appendChild(li);
      }
      this.list.replaceChildren(frag);
    }
    for (const li of this.list.children) {
      const pc = Number(li.dataset.pc);
      li.classList.toggle('cur', pc === location.pc);
      li.classList.toggle('wrote', !!this.wrote && this.wrote.func === location.func && this.wrote.pc === pc);
    }
    const lensTop = this.tape.querySelector('.tape-lens').offsetTop;
    const y = lensTop + 1 - (location.pc - code.from) * ROW;
    this.list.style.transform = `translateY(${y}px)`;
  }
}
