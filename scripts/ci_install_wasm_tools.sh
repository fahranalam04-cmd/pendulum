#!/usr/bin/env bash
# Installs the pinned wasm-tools release for Linux x86-64 into $1 (default
# ./.tools) and verifies its checksum against conformance/pins.json.
# Prints the directory to add to PATH.
set -euo pipefail
here="$(cd "$(dirname "$0")/.." && pwd)"
dest="${1:-$here/.tools}"
url="$(python3 -c "import json;print(json.load(open('$here/conformance/pins.json'))['converter']['release_url_linux'])")"
sum="$(python3 -c "import json;print(json.load(open('$here/conformance/pins.json'))['converter']['release_sha256_linux'])")"
mkdir -p "$dest"
if [ ! -x "$dest/wasm-tools" ]; then
  curl -sSfL -o "$dest/wasm-tools.tar.gz" "$url"
  echo "$sum  $dest/wasm-tools.tar.gz" | sha256sum -c - >&2
  tar -xzf "$dest/wasm-tools.tar.gz" -C "$dest" --strip-components=1
  rm "$dest/wasm-tools.tar.gz"
fi
"$dest/wasm-tools" --version >&2
echo "$dest"
