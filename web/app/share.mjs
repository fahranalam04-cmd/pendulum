// Links to a moment: #g=<guest>&s=<step>[&r=<recording, deflated, base64url>].
// A program without input needs no recording: it runs the same every time.

export const MAX_LINK = 60_000;  // characters of fragment we are willing to make

async function pipe(bytes, stream) {
  const out = new Blob([bytes]).stream().pipeThrough(stream);
  return new Uint8Array(await new Response(out).arrayBuffer());
}

function b64url(bytes) {
  let s = '';
  for (let i = 0; i < bytes.length; i += 0x8000) s += String.fromCharCode(...bytes.subarray(i, i + 0x8000));
  return btoa(s).replace(/\+/g, '-').replace(/\//g, '_').replace(/=+$/, '');
}

function unb64url(text) {
  const s = atob(text.replace(/-/g, '+').replace(/_/g, '/'));
  const out = new Uint8Array(s.length);
  for (let i = 0; i < s.length; i++) out[i] = s.charCodeAt(i);
  return out;
}

export async function makeFragment(guestId, step, recording) {
  let frag = `g=${encodeURIComponent(guestId)}&s=${Math.round(step)}`;
  if (recording) frag += `&r=${b64url(await pipe(recording, new CompressionStream('deflate-raw')))}`;
  return frag;
}

/** {guest, step, recording?} from location.hash, or null. */
export async function readFragment(hash) {
  const p = new URLSearchParams(hash.replace(/^#/, ''));
  const guest = p.get('g');
  const step = Number(p.get('s'));
  if (!guest || !Number.isFinite(step)) return null;
  const r = p.get('r');
  return { guest, step, recording: r ? await pipe(unb64url(r), new DecompressionStream('deflate-raw')) : null };
}

export function download(bytes, name, type = 'application/octet-stream') {
  const url = URL.createObjectURL(new Blob([bytes], { type }));
  const a = document.createElement('a');
  a.href = url;
  a.download = name;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}
