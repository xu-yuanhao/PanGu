#!/usr/bin/env bash
# From the PanGu root, with Zig 0.16.0 and Cargo on PATH.
set -eu
base="$PWD/build/claw"
mkdir -p "$base"
test "$(zig version)" = 0.16.0
clone_locked() {
  local dst="references/$1"
  if [[ ! -e "$dst" ]]; then
    git init -q "$dst"
    git -C "$dst" remote add origin "https://github.com/$2/$1.git"
    git -C "$dst" fetch --depth 1 origin "$3"
    git -C "$dst" checkout --detach FETCH_HEAD
  fi
  test "$(git -C "$dst" rev-parse HEAD)" = "$3"
  test -z "$(git -C "$dst" status --porcelain)"
}
clone_locked nullclaw nullclaw 5f1cade05c19b6ecdfb9565ae3305e892e484da9
clone_locked zeroclaw zeroclaw-labs 405c81fac7239a808bf00ebbb6b06d4d6c5483bb
gcc -std=c17 -O2 -Wall -Wextra -Werror tools/integration/claw-observe.c -o "$base/observer"
(
  cd "$base"
  zig build --build-file ../../references/nullclaw/build.zig --cache-dir "$base/cache" \
    -p "$base/install" -Doptimize=ReleaseSmall -j3
)
(
  cd references/zeroclaw
  CARGO_TARGET_DIR="$base/target" cargo build --locked --release --bin zeroclaw -j4
)
