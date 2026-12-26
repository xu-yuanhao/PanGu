#!/usr/bin/env bash
# Run from the project root, after preparing full.ext2 and the pinned references.
set -eu
case "$1" in
 arm32) t=armv7-unknown-linux-musleabihf; prefix=arm-linux; z=arm-linux-musleabihf; cpu=cortex_a9 ;;
 arm64) t=aarch64-unknown-linux-musl; prefix=aarch64-linux; z=aarch64-linux-musl; cpu=cortex_a53 ;;
 *) exit 2 ;;
esac
a=$1
base=$PWD/build/p1race
bin=$base/$a/bin
mkdir -p "$bin"
export PATH=$HOME/embedded/output-$a/host/bin:$HOME/.cargo/bin:$PATH
case "$2" in
 pangu)
    app=build/p1full/$a/app
    install=$base/$a/install
    cmake --build "$app" --target pangu_agent_cli -j2
    # Measure the installed product rather than the build-tree RUNPATH binary.
    cmake --install "$app" --prefix "$install" >/dev/null
    rm -f "$bin/pangu"
    "$prefix-strip" --strip-unneeded -o "$bin/pangu" "$install/bin/pangu_agent_cli"
    "$prefix-gcc" -std=c17 -Wall -Wextra -Werror -Os -s -DPANGU_GUEST_ACCOUNTING tools/integration/claw-observe.c -o "$bin/observer"
    "$prefix-gcc" -std=c17 -Wall -Wextra -Werror -Os -s -DPANGU_GUEST_ACCOUNTING -DPANGU_GUEST_RSS_STATUS tools/integration/claw-observe.c -o "$bin/observer-status"
    ;;
 nullclaw)
    test "$(git -C references/nullclaw rev-parse HEAD)" = 5f1cade05c19b6ecdfb9565ae3305e892e484da9
    test -z "$(git -C references/nullclaw status --porcelain)"
    test "$(zig version)" = 0.16.0
    cd build/claw
    zig build --build-file ../../references/nullclaw/build.zig --cache-dir "$PWD/cache" -p "$base/$a" -Doptimize=ReleaseSmall -Dtarget=$z -Dcpu=$cpu -j2
    ;;
 zeroclaw)
    test "$(git -C references/zeroclaw rev-parse HEAD)" = 405c81fac7239a808bf00ebbb6b06d4d6c5483bb
    test -z "$(git -C references/zeroclaw status --porcelain)"
    key=$(echo "$t"|tr - _)
    export CARGO_TARGET_DIR=$base/cargo CC_$key=$prefix-gcc CXX_$key=$prefix-g++ AR_$key=$prefix-ar CARGO_TARGET_${key^^}_LINKER=$prefix-gcc
    cd references/zeroclaw
    cargo build --release --locked --bin zeroclaw --target "$t" -j3
    cp "$base/cargo/$t/release/zeroclaw" "$bin/"
    ;;
 *) exit 2 ;;
esac
