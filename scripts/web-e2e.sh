#!/usr/bin/env bash
# The browser end-to-end check (web/test/e2e.mjs): assembles the site, then
# drives it in headless Chromium against the native tool.
#
#   scripts/web-e2e.sh [--report] [e2e.mjs options...]
#
# Needs: web/dist (scripts/build_web.sh), the guests (web/guests/build.py
# --sqlite), the native tool (README: cmake -S . -B build -G Ninja
# -DCMAKE_BUILD_TYPE=Release, cmake --build build), Node, and Playwright with
# Chromium outside the repository: PLAYWRIGHT_DIR (the directory holding
# node_modules/playwright, default $PENDULUM_DATA/playwright) and
# PLAYWRIGHT_BROWSERS_PATH (default $PLAYWRIGHT_DIR/ms-playwright); web/test/pw.mjs
# says how to install them. With --report it writes reports/web-e2e.json.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
cd "$here"
args=()
for a in "$@"; do
  if [ "$a" = "--report" ]; then args+=(--report reports/web-e2e.json); else args+=("$a"); fi
done
native=build/pendulum
[ -x build/pendulum.exe ] && native=build/pendulum.exe
if [ ! -x "$native" ]; then
  echo "no native tool at build/pendulum; build it first (see README: cmake -S . -B build ...)" >&2
  exit 2
fi
bash scripts/build_site.sh
node web/test/e2e.mjs --native "$native" "${args[@]}"
