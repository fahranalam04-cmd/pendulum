// Classes, closures, generators, destructuring, Map/Set, regular
// expressions, JSON, typed arrays, BigInt, sorting, number formatting.
class Shape { constructor(n) { this.n = n; } area() { return 0; } toString() { return `${this.n}:${this.area().toFixed(3)}`; } }
class Circle extends Shape { constructor(r) { super("circle"); this.r = r; } area() { return Math.PI * this.r ** 2; } }
class Rect extends Shape { constructor(w, h) { super("rect"); this.w = w; this.h = h; } area() { return this.w * this.h; } }
const shapes = [new Circle(1.5), new Rect(2, 3.25), new Circle(0.1)];
console.log(shapes.map(String).join(" | "));
console.log(shapes.sort((a, b) => a.area() - b.area()).map(s => s.n).join(","));

function* primes() { const seen = []; for (let n = 2; ; n++) { if (seen.every(p => n % p)) { seen.push(n); yield n; } } }
const first = []; for (const p of primes()) { if (first.push(p) === 25) break; }
console.log(first.join(" "));

const counter = (() => { let c = 0; return { inc: () => ++c, get: () => c }; })();
for (let i = 0; i < 1000; i++) counter.inc();
console.log(counter.get());

const text = "The quick brown fox jumps over the lazy dog. The dog sleeps; the fox runs.";
const freq = new Map();
for (const w of text.toLowerCase().match(/[a-z]+/g)) freq.set(w, (freq.get(w) || 0) + 1);
console.log([...freq].filter(([, n]) => n > 1).sort().map(([w, n]) => `${w}=${n}`).join(" "));
console.log(text.replace(/(\w+) (\w+)/g, "$2 $1").slice(0, 40));
console.log(JSON.stringify({ a: [1, 2.5, -0, 1e21, 1e-7], b: { c: null, d: "x\nyé" }, e: [true, false] }));
console.log(JSON.parse('{"k":[1,{"z":"\\u4e16\\u754c"}]}').k[1].z);

const f64 = new Float64Array([0.1, 0.2, 0.1 + 0.2, 1 / 3, Math.sqrt(2), Math.E ** 10, Number.MAX_SAFE_INTEGER, 5e-324]);
console.log(Array.from(f64).join(" "));
console.log(new Uint8Array(new Float32Array([1.1, -2.5]).buffer).join(","));
console.log((123.456).toFixed(2), (0.000001234).toExponential(3), (255).toString(16), (1e21).toString(), (0.1).toString(2).slice(0, 20));
console.log((2n ** 200n).toString(), (-(7n ** 30n) / 13n).toString(), BigInt.asUintN(64, -1n).toString());
console.log([3, 1, 10, 2].sort().join(","), [3, 1, 10, 2].sort((a, b) => a - b).join(","));
console.log(Math.sin(1), Math.cos(1), Math.atan2(1, 2), Math.log(10), Math.hypot(3, 4), Math.fround(5.5), Math.clz32(1));
let h = 0; for (let i = 0; i < 200000; i++) { h = (Math.imul(h, 31) + i) | 0; } console.log(h);
try { null.x; } catch (e) { console.log(e instanceof TypeError, e.constructor.name); }
