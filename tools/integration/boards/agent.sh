#!/bin/bash
set -eu
cd "$(dirname "$0")/../../.."
arch=$1
out="$HOME/embedded/output-$arch"
export PATH="$out/host/bin:/usr/bin:/bin"
export PKG_CONFIG_SYSROOT_DIR="$(readlink -f "$out/staging")"
export PKG_CONFIG_LIBDIR="$PKG_CONFIG_SYSROOT_DIR/usr/lib/pkgconfig"
dest=build/p1delta/$arch
cmake -S . -B "$dest" -DCMAKE_TOOLCHAIN_FILE="$out/host/share/buildroot/toolchainfile.cmake" \
  -DCMAKE_BUILD_TYPE=Release -DBUILD_TESTING=OFF -DPANGU_BUILD_AGENT=ON \
  -DPANGU_SERVICES_HOST_ONLY=ON -DPANGU_BUILD_PROFILES=ON
cmake --build "$dest" --target pangu_agent_profile pangu_agent_cli -j2
install "$dest/src/agent/pangu_agent_cli" "$out/target/usr/bin/pangu"
install "$dest/pangu_agent_profile" "$out/target/usr/bin/board-agent"
bash tools/integration/boards/make.sh "$arch"
