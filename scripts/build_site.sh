#!/usr/bin/env bash
# Assembles the site GitHub Pages serves (https://<user>.github.io/pendulum/)
# into _site/: the page (web/index.html, web/app/), the engine
# (web/dist/, built by scripts/build_web.sh), its Worker and client, the
# guests, and the plain test page (web/lab/). Every path in the site is
# relative, so it works under any subpath.
#
#   bash scripts/build_site.sh [--out DIR]
#
# Needs web/dist/pendulum-web.{mjs,wasm} and web/guests/sqlite/sqlite3.wasm
# (python web/guests/build.py --sqlite); the two small guests are committed.
set -euo pipefail
here="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
out="$here/_site"
while [ $# -gt 0 ]; do
  case "$1" in
    --out) out="$2"; shift 2 ;;
    *) echo "unknown option $1" >&2; exit 2 ;;
  esac
done
for f in web/dist/pendulum-web.mjs web/dist/pendulum-web.wasm web/guests/sqlite/sqlite3.wasm \
         web/guests/clapper/clapper.wasm web/guests/quicksort/quicksort.wasm; do
  [ -f "$here/$f" ] || { echo "missing $f (see the header of this script)" >&2; exit 1; }
done
py="$(command -v python3 || command -v python)"
"$py" "$here/scripts/site_facts.py" --check

rm -rf "$out"
mkdir -p "$out/dist" "$out/app" "$out/lab" "$out/guests/clapper" "$out/guests/quicksort" "$out/guests/sqlite"
cp "$here/web/index.html" "$out/"
cp "$here/web/engine.mjs" "$here/web/pendulum-worker.mjs" "$here/web/pendulum-client.mjs" "$out/"
cp "$here/web/dist/pendulum-web.mjs" "$here/web/dist/pendulum-web.wasm" "$out/dist/"
cp "$here"/web/app/*.mjs "$here"/web/app/*.css "$here"/web/app/*.json "$here"/web/app/*.svg "$out/app/"
cp "$here"/web/lab/* "$out/lab/"
cp "$here/web/guests/guests.json" "$out/guests/"
for g in clapper quicksort; do
  cp "$here/web/guests/$g/$g.wasm" "$here/web/guests/$g/$g.c" "$out/guests/$g/"
done
cp "$here/web/guests/sqlite/sqlite3.wasm" "$out/guests/sqlite/"
touch "$out/.nojekyll"
echo "_site: $(find "$out" -type f | wc -l) files, $(du -sk "$out" | cut -f1) KiB"
