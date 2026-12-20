#!/usr/bin/env bash
# Linux SDK host. Build a disposable debug APK without touching any device.
set -euo pipefail
root=$(cd "$(dirname "$0")/../../.." && pwd)
cd "$root"
src="$root/tests/integration/android-host"
sdk=${ANDROID_HOME:-$HOME/Android/Sdk}
ndk=${ANDROID_NDK_HOME:-$sdk/ndk/28.2.13676358}
bt="$sdk/build-tools/${BUILD_TOOLS:-36.0.0}"
platform="$sdk/platforms/android-${COMPILE_SDK:-36}/android.jar"
deps=${ANDROID_DEPS:-$root/build/android-deps}
build="$root/build/c06-android-host"
cmake -S src/agent -B "$build" -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_ANDROID_NDK="$ndk" -DCMAKE_TOOLCHAIN_FILE="$root/cmake/toolchains/android-arm64.cmake" \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DPANGU_AGENT_EMBEDDED_ONLY=ON -DBUILD_TESTING=OFF \
  -DPANGU_LIBUV_SOURCE="$deps/uv" -DPANGU_UTF8PROC_SOURCE="$deps/utf8proc" \
  -DSQLite3_INCLUDE_DIR="$deps/prefix/include" -DSQLite3_LIBRARY="$deps/prefix/lib/libsqlite3.a"
cmake --build "$build" --target pangu_agent_embedded_check --parallel 3
work=$(mktemp -d "$build/package.XXXXXXXX")
trap 'rm -f "$work/test.p12"' EXIT
cd "$work"
mkdir -p lib/arm64-v8a classes
"$ndk/toolchains/llvm/prebuilt/linux-x86_64/bin/aarch64-linux-android26-clang" \
  -std=c17 -O2 -Wall -Wextra -Werror -fPIC -shared -Wl,--no-undefined,-z,max-page-size=16384 \
  -I"$root/include" -I"$root/examples/agent" "$src/session.c" \
  "$build/libpangu_agent_embedded_check.a" "$build/libpangu_agent.a" "$build/core/libpangu_core.a" \
  "$deps/prefix/lib/libsqlite3.a" "$build/libuv/libuv.a" "$build/utf8proc/libutf8proc.a" \
  -latomic -lm -ldl -o lib/arm64-v8a/libsessioncheck.so
javac -encoding UTF-8 --release 8 -classpath "$platform" -d classes "$src/SessionCheck.java"
"$bt/d8" --lib "$platform" --min-api 26 --output . classes/org/pangu/coreacceptance/*.class
"$bt/aapt2" link -I "$platform" --manifest "$src/AndroidManifest.xml" -o base.apk
python3 - "$root" "$deps" <<'PY'
from pathlib import Path
import sys
from zipfile import ZipFile, ZIP_DEFLATED
root, deps = map(Path, sys.argv[1:])
with ZipFile("base.apk", "a", ZIP_DEFLATED) as apk:
    apk.write("classes.dex")
    apk.write("lib/arm64-v8a/libsessioncheck.so")
    for name, path in {
        "Pi": root / "third-party/Pi-LICENSE",
        "yyjson": root / "deps/yyjson/LICENSE",
        "SQLite": root / "deps/sqlite/LICENSE",
        "libuv": deps / "uv/LICENSE",
        "libuv-extra": deps / "uv/LICENSE-extra",
        "utf8proc": deps / "utf8proc/LICENSE.md",
    }.items():
        apk.write(path, "assets/licenses/" + name + ".txt")
PY
"$bt/zipalign" 4 base.apk aligned.apk
export SIGN_PASS=$(python3 -c 'import secrets;print(secrets.token_hex(24))')
keytool -genkeypair -alias test -keystore test.p12 -storepass:env SIGN_PASS \
  -dname "CN=PanGu temporary test" -keyalg RSA -keysize 2048 -validity 2
"$bt/apksigner" sign --ks test.p12 --ks-pass env:SIGN_PASS --out test.apk aligned.apk
"$bt/apksigner" verify test.apk
cp test.apk "$build/sessioncheck.apk"
echo "$build/sessioncheck.apk"
