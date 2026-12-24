#!/usr/bin/env bash
# Linux Docker. Only the files below enter the ephemeral container.
set -euo pipefail
cd "$(dirname "$0")/../.."
tar -cf - CMakeLists.txt cmake include/pangu/{core,agent,services} \
  src/{core,agent,services} tests/{core,agent,services,integration} \
  examples/{core,agent,services} deps/yyjson deps/libuv/LICENSE \
  deps/utf8proc/LICENSE.md third-party/Pi-LICENSE |
docker run --rm -i ubuntu:24.04 sh -ec '
mkdir /src
cd /src
tar -xf -
export DEBIAN_FRONTEND=noninteractive
apt-get update
apt-get install -y --no-install-recommends gcc libc6-dev cmake make
for dep in c++ pkg-config; do
  if command -v "$dep"; then exit 1; fi
done
check() {
  dir="/build-$1"
  shift
  cmake -S . -B "$dir" -DCMAKE_DISABLE_FIND_PACKAGE_CURL=TRUE \
    -DCMAKE_DISABLE_FIND_PACKAGE_SQLite3=TRUE "$@"
  cmake --build "$dir" -j3
  ctest --test-dir "$dir" --no-tests=error --output-on-failure
}
check text -DPANGU_CORE_TEXT_ONLY=ON -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=TRUE
check core -DCMAKE_DISABLE_FIND_PACKAGE_PkgConfig=TRUE
apt-get install -y --no-install-recommends pkg-config libuv1-dev libutf8proc-dev
test -z "$(find /usr -name sqlite3.h -o -name "libsqlite3.*")"
check memory -DPANGU_BUILD_AGENT=ON -DPANGU_SERVICES_HOST_ONLY=ON \
  -DPANGU_AGENT_SQLITE=OFF -DPANGU_AGENT_PI_COMPACTION=OFF
'
