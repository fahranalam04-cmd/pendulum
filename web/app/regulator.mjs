// The regulator: the step counter as a clock's works. The pendulum's phase
// is the step count (one swing every `period` steps), so dragging time back
// swings it back; the escape wheel advances one tooth per checkpoint
// interval. The drawn angle follows the true one with a little inertia.
import { $, fmt, reducedMotion } from './util.mjs';

const TEETH = 15;

export class Regulator {
  constructor() {
    this.pend = $('pendulum');
    this.wheel = $('escape-wheel');
    this.readout = $('step-readout');
    this.sub = $('step-sub');
    this.bobText = $('bob-text');
    this.mode = $('mode');
    this.modeText = $('mode-text');
    this.target = 0;
    this.shown = 0;
    this.wheelTarget = 0;
    this.wheelShown = 0;
    this.buildWheel();
    const loop = () => {
      const k = reducedMotion() ? 1 : 0.28;
      this.shown += (this.target - this.shown) * k;
      this.wheelShown += (this.wheelTarget - this.wheelShown) * k;
      this.pend.setAttribute('transform', `rotate(${this.shown.toFixed(2)} 100 70)`);
      this.wheel.setAttribute('transform', `rotate(${this.wheelShown.toFixed(2)})`);
      requestAnimationFrame(loop);
    };
    requestAnimationFrame(loop);
  }

  buildWheel() {
    const ns = 'http://www.w3.org/2000/svg';
    let d = '';
    for (let i = 0; i < TEETH; i++) {
      const a0 = (i / TEETH) * Math.PI * 2;
      const a1 = a0 + (Math.PI * 2) / TEETH * 0.62;
      const a2 = a0 + (Math.PI * 2) / TEETH;
      const p = (a, r) => `${(Math.cos(a) * r).toFixed(2)} ${(Math.sin(a) * r).toFixed(2)}`;
      d += `${i ? 'L' : 'M'}${p(a0, 24)} L${p(a1, 33)} L${p(a1 + 0.06, 24)} L${p(a2, 24)} `;
    }
    const path = document.createElementNS(ns, 'path');
    path.setAttribute('d', d + 'Z');
    this.wheel.appendChild(path);
    const rim = document.createElementNS(ns, 'circle');
    rim.setAttribute('r', '17');
    this.wheel.appendChild(rim);
    for (let i = 0; i < 4; i++) {
      const l = document.createElementNS(ns, 'line');
      const a = (i / 4) * Math.PI * 2;
      l.setAttribute('x1', '0'); l.setAttribute('y1', '0');
      l.setAttribute('x2', (Math.cos(a) * 17).toFixed(2)); l.setAttribute('y2', (Math.sin(a) * 17).toFixed(2));
      this.wheel.appendChild(l);
    }
  }

  /**
   * @param step     where the program is
   * @param end      the present
   * @param period   steps per full swing
   * @param interval steps per checkpoint interval (one tooth)
   */
  set(step, end, period, interval) {
    const phase = (step / period) * Math.PI * 2;
    const amp = reducedMotion() ? 0 : 13;
    this.target = amp * Math.sin(phase);
    this.wheelTarget = (step / interval) * (360 / TEETH);
    this.readout.textContent = fmt(step);
    this.sub.textContent = `of ${fmt(end)}`;
  }

  setMode(mode, text, bob) {
    this.mode.dataset.mode = mode;
    this.modeText.textContent = text;
    this.mode.classList.toggle('long', text.length > 16); // longer labels ("finished at step ...") may wrap
    this.bobText.textContent = bob;
  }
}
