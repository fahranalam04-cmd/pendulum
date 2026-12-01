# Pinned external oracles

Everything Pendulum is measured against is pinned here. The machine-readable
copy that the scripts read is `pins.json` in this directory; the two must agree.

## WebAssembly spec test suite

Source: <https://github.com/WebAssembly/spec>, directory `test/core`, `.wast` files only.

| Tier | Tag | Commit | Files | Commands |
|---|---|---|---|---|
| A | `wg-2.0` | `fffc6e12fa454e475455a7b58d3b5dc343980c10` | 148 | 54,006 |
| B | `wg-3.0` | `9d36019973201a19f9c9ebb0f10828b2fe2374aa` | 258 | 65,199 |

A "command" is one entry of the `commands` array that `wasm-tools json-from-wast`
produces for a `.wast` script (a module definition, an assertion, an action or a
`register`). The per-type breakdown of both totals is in `pins.json`.

`scripts/fetch_spec.py` clones each tag shallowly with `core.autocrlf=false`
(some tests are about carriage returns, so the files must be byte-exact) and
refuses to continue if `HEAD` is not the commit above. `scripts/conformance.py`
re-derives the file and command counts, including the per-type counts, from its
own conversion on every run and stops if any differs from the pin.

## Converter

`wasm-tools json-from-wast`, wasm-tools 1.263.0. wabt's `wast2json` 1.0.42 was
not used because it cannot parse 23 of the 258 files in the `wg-3.0` suite.
On the 148 `wg-2.0` files both tools produce the same 54,006 commands.

Pendulum has no text-format parser (a stated non-goal). Commands that exist
only as text (`assert_malformed` with `module_type: "text"`) cannot be run and
are counted as the `text-format` skip category. A text command for which the
converter also emitted a binary (`binary_filename`) is run from that binary.
