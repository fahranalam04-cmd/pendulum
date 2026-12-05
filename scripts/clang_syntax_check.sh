#!/usr/bin/env bash
# Front-end check of every source file with a Clang that is not the host
# compiler, in two passes. Run it before handing a commit to CI.
#
# There is no host Clang on the development laptop (Windows, GCC), so this
# uses the Clang from wasi-sdk (or any clang++ given as $1) with
# -fsyntax-only.
#
#   pass 1  wasm32: catches Clang-only diagnostics.
#   pass 2  wasm64 with PENDULUM_LP64_TYPE_CHECK: `long` is 64 bits and
#           u64/i64 are `unsigned long`/`long`, as on Linux. This is the
#           pass that sees a `ull` literal mixed with a u64 where a type is
#           deduced, which Windows cannot see and which has broken the Linux
#           CI build twice.
#
# It does not replace the CI build: it uses libc++, not libstdc++.
set -u
here="$(cd "$(dirname "$0")/.." && pwd)"
clang="${1:-${WASI_SDK_CLANG:-clang++}}"
status=0
cd "$here"

# The wasm64 pass borrows the wasm32 headers: wasi-sdk ships none for wasm64,
# and for a syntax check the declarations are all that is needed.
sysroot="$(dirname "$(dirname "$clang")")/share/wasi-sysroot/include/wasm32-wasip1"
lp64=()
if [ -f "$sysroot/eh/c++/v1/cstdint" ]; then
  lp64=(--target=wasm64-wasip1 -nostdinc++ -isystem "$sysroot/eh/c++/v1" -isystem "$sysroot" -DPENDULUM_LP64_TYPE_CHECK=1)
else
  echo "warning: no wasi-sdk sysroot next to $clang; the LP64 pass is skipped" >&2
fi

check() {  # check <label> <file> <flags...>
  local label="$1" f="$2"
  shift 2
  local out
  out="$("$clang" "$@" -std=c++20 -fsyntax-only -fexceptions -Wall -Wextra \
         -DPENDULUM_PLANTED_BUGS=1 -Isrc -Itests -Itools/spectest -Itools/fuzz "$f" 2>&1)"
  if [ -n "$out" ]; then
    echo "== $f ($label)"
    echo "$out"
    status=1
  fi
}

for f in src/*/*.cpp tools/*/*.cpp tests/*.cpp; do
  case "$f" in tools/fuzz/wasmtime_side.cpp) continue ;; esac  # needs the wasmtime C API headers
  check wasm32 "$f" --target=wasm32-wasip1
  if [ ${#lp64[@]} -gt 0 ]; then check "LP64 types" "$f" "${lp64[@]}"; fi
done
exit $status
