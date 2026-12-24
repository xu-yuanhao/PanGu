#!/usr/bin/env bash
# Run from the repository root after the installed agent consumer suite.
set -euo pipefail
sdk=${1:-build/p0dynamic/installed-agent-consumer}
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
cp "$sdk/prefix/bin/pangu_agent_cli" "$tmp/cli"
cp "$sdk/build/libnative_storage.so" "$tmp/store.so"
ldd "$tmp/cli" "$tmp/store.so" >"$tmp/deps"
if grep -q 'not found' "$tmp/deps"; then exit 1; fi
awk '/=> \// {print $3} /^\s*\/.*ld-linux/ {print $1}' "$tmp/deps" | sort -u |
while read -r lib; do cp -L --parents "$lib" "$tmp/"; done
cp tools/integration/storage-vm.py "$tmp/"
docker run --rm --network none -v "$tmp:/input:ro" pangu-p0vm python3 /input/storage-vm.py
