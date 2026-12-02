#!/usr/bin/env bash
# Front-end check of every source file with a Clang that is not the host
# compiler. There is no host Clang on the development laptop, so this uses the
# Clang from wasi-sdk (or any clang++ given as $1) with -fsyntax-only. It does
# not replace the CI build: it uses libc++ and a 32-bit target, so it cannot
# see libstdc++ or LP64 problems. It does catch Clang-only diagnostics early.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
clang="${1:-${WASI_SDK_CLANG:-clang++}}"
status=0
cd "$here"
for f in src/*/*.cpp tools/*/*.cpp tests/*.cpp; do
  case "$f" in tools/fuzz/wasmtime_side.cpp) continue ;; esac  # needs the wasmtime C API headers
  out="$("$clang" --target=wasm32-wasip1 -std=c++20 -fsyntax-only -fexceptions -Wall -Wextra \
         -DPENDULUM_PLANTED_BUGS=1 -Isrc -Itests -Itools/spectest -Itools/fuzz "$f" 2>&1)"
  if [ -n "$out" ]; then
    echo "== $f"
    echo "$out"
    status=1
  fi
done
exit $status
