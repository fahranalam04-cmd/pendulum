// Benchmark workload for QuickJS: objects, closures, strings, sorting and
// typed arrays, with no I/O and no clock. Prints checksums.
function fib(n) { return n < 2 ? n : fib(n - 1) + fib(n - 2); }
console.log(fib(27));
let seed = 12345;
function rnd() { seed = (Math.imul(seed, 1103515245) + 12345) & 0x7fffffff; return seed; }
const words = [];
for (let i = 0; i < 120000; i++) words.push("w" + (rnd() % 5000).toString(16));
const freq = new Map();
for (const w of words) freq.set(w, (freq.get(w) || 0) + 1);
const top = [...freq].sort((a, b) => b[1] - a[1] || (a[0] < b[0] ? -1 : 1)).slice(0, 5);
console.log(freq.size, JSON.stringify(top));
const a = new Float64Array(200000);
for (let i = 0; i < a.length; i++) a[i] = Math.sin(i) * Math.sqrt(i + 1);
a.sort();
console.log(a[1000].toFixed(6), a[199000].toFixed(6));
let h = 0;
for (let i = 0; i < 2000000; i++) h = (Math.imul(h, 31) + i) | 0;
console.log(h);
class P { constructor(x, y) { this.x = x; this.y = y; } add(o) { return new P(this.x + o.x, this.y + o.y); } }
let p = new P(0, 0);
for (let i = 0; i < 300000; i++) p = p.add(new P(i & 7, 1));
console.log(p.x, p.y, words.slice(0, 2000).join("").length);
