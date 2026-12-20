#!/bin/bash
# Called by the Apple acceptance workflow, or manually on an Apple Silicon Mac.
set -euo pipefail
root="$(cd "$(dirname "$0")/../.." && pwd)"
cd "$root"
mkdir -p "$root/build"
work="$(mktemp -d "$root/build/agent-ios.XXXXXXXX")"
fetch() {
  local repo="$1" ref="$2" dest="$3" sha="$4"
  mkdir "$dest"
  curl --fail --silent --show-error --location --retry 3 \
    "https://codeload.github.com/$repo/tar.gz/refs/tags/$ref" -o "$dest.tar.gz"
  echo "$sha  $dest.tar.gz" | shasum -a 256 -c -
  tar -xzf "$dest.tar.gz" -C "$dest" --strip-components=1
}
if [[ -z "${LIBUV_SRC:-}" ]]; then
  LIBUV_SRC="$work/libuv"
  fetch libuv/libuv v1.51.0 "$LIBUV_SRC" 27e55cf7083913bfb6826ca78cde9de7647cded648d35f24163f2d31bb9f51cd
fi
if [[ -z "${UTF8PROC_SRC:-}" ]]; then
  UTF8PROC_SRC="$work/utf8proc"
  fetch JuliaStrings/utf8proc v2.10.0 "$UTF8PROC_SRC" 6f4f1b639daa6dca9f80bc5db1233e9cbaa31a67790887106160b33ef743f136
fi

for sdk in iphoneos iphonesimulator; do
  dir="$work/$sdk"
  cmake -S src/agent -B "$dir" -G Xcode \
    -DCMAKE_SYSTEM_NAME=iOS -DCMAKE_OSX_SYSROOT="$sdk" \
    -DCMAKE_OSX_ARCHITECTURES=arm64 -DCMAKE_OSX_DEPLOYMENT_TARGET=16.0 \
    -DCMAKE_POLICY_VERSION_MINIMUM=3.5 -DBUILD_TESTING=OFF \
    -DPANGU_AGENT_EMBEDDED_ONLY=ON \
    -DPANGU_LIBUV_SOURCE="$LIBUV_SRC" -DPANGU_UTF8PROC_SOURCE="$UTF8PROC_SRC" \
    -DCMAKE_XCODE_ATTRIBUTE_CODE_SIGNING_ALLOWED=NO
  target=pangu_agent_embedded_check
  if [[ "$sdk" == iphonesimulator ]]; then target=PanGuSessionCheck; fi
  if ! cmake --build "$dir" --config Release --target "$target" --parallel 3 >"$dir/build.log" 2>&1; then
    grep -E 'error:|Undefined symbols|^ld:' "$dir/build.log" | head -40 || true
    tail -20 "$dir/build.log"
    exit 1
  fi
  for lib in pangu_agent pangu_agent_embedded_check; do
    xcrun lipo "$dir/Release-$sdk/lib$lib.a" -verify_arch arm64
  done
done
python3 tests/agent/ios_host.py "$work/iphonesimulator/Release-iphonesimulator/PanGuSessionCheck.app"
