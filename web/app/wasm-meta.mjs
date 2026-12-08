// Reads the addresses a guest exports as globals (-Wl,--export=SYMBOL makes
// wasm-ld export a data symbol as an immutable i32 global holding its
// address). Only the type, import, global and export sections are read.

function reader(bytes) {
  let at = 0;
  const r = {
    get at() { return at; },
    set at(v) { at = v; },
    byte: () => bytes[at++],
    u32() {
      let result = 0, shift = 0, b;
      do {
        b = bytes[at++];
        result |= (b & 0x7f) << shift;
        shift += 7;
      } while (b & 0x80);
      return result >>> 0;
    },
    s32() {
      let result = 0, shift = 0, b;
      do {
        b = bytes[at++];
        result |= (b & 0x7f) << shift;
        shift += 7;
      } while (b & 0x80);
      if (shift < 32 && (b & 0x40)) result |= -1 << shift;
      return result | 0;
    },
    name() {
      const n = r.u32();
      const s = new TextDecoder().decode(bytes.subarray(at, at + n));
      at += n;
      return s;
    },
  };
  return r;
}

/** {name: address} for every exported i32 global with a constant initialiser. */
export function exportedAddresses(wasm) {
  const bytes = wasm instanceof Uint8Array ? wasm : new Uint8Array(wasm);
  const r = reader(bytes);
  r.at = 8;
  let importedGlobals = 0;
  const globals = [];
  const exports = [];
  while (r.at < bytes.length) {
    const id = r.byte();
    const size = r.u32();
    const end = r.at + size;
    if (id === 2) {  // imports: count the imported globals, which come first in the index space
      for (let n = r.u32(); n > 0; n--) {
        r.name(); r.name();
        const kind = r.byte();
        if (kind === 0) r.u32();
        else if (kind === 1) { r.byte(); const f = r.byte(); r.u32(); if (f & 1) r.u32(); }
        else if (kind === 2) { const f = r.byte(); r.u32(); if (f & 1) r.u32(); }
        else if (kind === 3) { r.byte(); r.byte(); importedGlobals++; }
        else if (kind === 4) { r.byte(); r.u32(); }
      }
    } else if (id === 6) {  // globals: type, mutability, init expression
      for (let n = r.u32(); n > 0; n--) {
        const type = r.byte();
        r.byte();
        const op = r.byte();
        let value = null;
        if (type === 0x7f && op === 0x41) value = r.s32() >>> 0;
        // skip to the end of the init expression
        while (bytes[r.at] !== 0x0b) r.at++;
        r.at++;
        globals.push(value);
      }
    } else if (id === 7) {
      for (let n = r.u32(); n > 0; n--) {
        const name = r.name();
        const kind = r.byte();
        const index = r.u32();
        exports.push({ name, kind, index });
      }
    }
    r.at = end;
  }
  const out = {};
  for (const e of exports)
    if (e.kind === 3 && e.index >= importedGlobals) {
      const v = globals[e.index - importedGlobals];
      if (v !== null && v !== undefined) out[e.name] = v;
    }
  return out;
}
