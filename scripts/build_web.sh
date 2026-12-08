#!/usr/bin/env bash
# Builds the engine for the browser (web/API.md) and, with --tools, the
# command-line tools and unit tests as WebAssembly for Node.
#
#   scripts/build_web.sh [--tools] [--tail-call] [--build-dir DIR] [--jobs N]
#
# Needs an activated Emscripten SDK: emcmake and emcc on PATH (source
# emsdk_env.sh first). Built and tested with Emscripten 7.0.1 only; see
# docs/DESIGN.md section 11 for the flags and why.
#
# Output: web/dist/pendulum-web.mjs and pendulum-web.wasm, which
# web/pendulum-worker.mjs and web/test/node_check.mjs load. With --tools
# also DIR/pendulum.js, pendulum-spectest.js, pendulum-tests.js, ..., which
# run under node (node DIR/pendulum.js run program.wasm).
set -euo pipefail
# (pwd -W: under Git Bash, native CMake needs D:/... rather than /d/...)
here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && (pwd -W 2>/dev/null || pwd))"
build="$here/build-web"
jobs=4
targets=(pendulum-web)
tail_call=OFF
while [ $# -gt 0 ]; do
  case "$1" in
    --tools) targets+=(pendulum-cli pendulum-spectest pendulum-tests); shift ;;
    --tail-call) tail_call=ON; shift ;;
    --build-dir) build="$2"; shift 2 ;;
    --jobs) jobs="$2"; shift 2 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
command -v emcmake >/dev/null || { echo "emcmake not found: activate the Emscripten SDK (emsdk_env.sh)" >&2; exit 1; }

emcmake cmake -S "$here" -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release -DPENDULUM_WASM_TAIL_CALL="$tail_call" >/dev/null
cmake --build "$build" --target "${targets[@]}" -j "$jobs"
mkdir -p "$here/web/dist"
cp "$build/web/pendulum-web.mjs" "$build/web/pendulum-web.wasm" "$here/web/dist/"
echo "web/dist: $(ls "$here/web/dist" | tr '\n' ' ')"
