#!/usr/bin/env bash
# Ubuntu 24.04 x86_64. Build from the PanGu root. No system install.
set -eu
test "$(uname -m)" = x86_64
b=$PWD/build/p1race
export PATH="$PWD/build/package/bin:$PATH"
test -d build/pi-full-diff
test "$(git -C build/libgit2-src rev-parse HEAD)" = 0060d9cf5666f015b1067129bd874c6cc4c9c7ac
git -C build/libgit2-src diff --quiet HEAD
if [ ! -f build/p1full/curl-source/CMakeLists.txt ]; then
  mkdir -p build/p1full/curl-source
  archive=$HOME/embedded/buildroot/dl/libcurl/curl-8.23.0.tar.xz
  echo "8dadd7d2536a314f982ad05a651b713f426bf7d02cc2c76cffb9796f2218e6c5  $archive" | sha256sum -c -
  tar xf "$archive" --strip-components=1 -C build/p1full/curl-source
fi
mkdir -p "$b/dev"
(
  cd "$b/dev"
  for pkg in libnghttp2-dev libidn2-dev libpsl-dev libkrb5-dev krb5-multidev comerr-dev libbrotli-dev libzstd-dev; do
    if ! ls "$pkg"_*.deb >/dev/null 2>&1; then apt-get download "$pkg"; fi
  done
  for deb in *.deb; do dpkg-deb -x "$deb" .; done
)
(
set -eu
b=$PWD/build/p1race
d=$b/dev/usr
lib=$d/lib/x86_64-linux-gnu
for n in nghttp2 idn2 psl krb5 gssapi_krb5 k5crypto krb5support; do
 path=$(ls /usr/lib/x86_64-linux-gnu/lib$n.so.* |head -1)
 if [ -n "$path" ]; then ln -sfn "$path" "$lib/lib$n.so"; fi
done
for pc in "$lib"/pkgconfig/*.pc; do if [ -f "$pc" ] && [ ! -L "$pc" ]; then sed -i "s@^prefix=/usr@prefix=$d@;s@=/usr/include@=$d/include@" "$pc"; fi; done
export PATH="$d/bin:$PATH" PKG_CONFIG_PATH="$lib/pkgconfig"
export CFLAGS="-Os -g0 -I$d/include -I$d/include/mit-krb5" LDFLAGS="-L$lib"
cmake -S build/p1full/curl-source -B "$b/net2" -DCMAKE_INSTALL_PREFIX="$b/prefix" -DCMAKE_PREFIX_PATH="$d" -DCMAKE_LIBRARY_PATH="$lib" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS_RELEASE="-Os -DNDEBUG" -DCURL_USE_OPENSSL=ON -DCURL_ENABLE_NTLM=ON -DCURL_USE_GSSAPI=ON -DCURL_USE_LIBPSL=ON -DUSE_LIBIDN2=ON -DUSE_NGHTTP2=ON -DCURL_BROTLI=ON -DCURL_ZSTD=ON -DCURL_USE_LIBSSH2=OFF -DBUILD_SHARED_LIBS=ON -DBUILD_STATIC_LIBS=OFF -DBUILD_TESTING=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DCURL_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt -DCURL_CA_PATH=/etc/ssl/certs
cmake --build "$b/net2" -j2
cmake --install "$b/net2" --strip
LD_LIBRARY_PATH="$b/prefix/lib" "$b/prefix/bin/curl" -V

)
(
set -eu
b=$PWD/build/p1race
cmake -S build/libgit2-src -B "$b/git" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX="$b/gitinst" -DBUILD_SHARED_LIBS=OFF -DBUILD_CLI=OFF -DBUILD_TESTS=OFF -DUSE_HTTPS=OFF -DUSE_NTLMCLIENT=OFF -DUSE_SHA256=Builtin -DUSE_BUNDLED_ZLIB=ON -DCMAKE_C_FLAGS_RELEASE="-Os -DNDEBUG -ffunction-sections -fdata-sections -fPIC"
cmake --build "$b/git" -j2
cmake --install "$b/git"

)
set -eu
unset LD_LIBRARY_PATH
b=$PWD/build/p1race
dest=$b/prefix
mkdir -p "$b/link/lib/pkgconfig"
ln -sfn "$(c++ -print-file-name=libstdc++.a)" "$b/link/lib/libstdc++.a"
cp "$b/gitinst/lib/pkgconfig/libgit2.pc" "$b/link/lib/pkgconfig/libgit2.pc"
export PKG_CONFIG_PATH="$b/link/lib/pkgconfig:$b/dev/usr/lib/x86_64-linux-gnu/pkgconfig:$dest/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
export CMAKE_PREFIX_PATH="$dest"
cmake -S . -B "$b/app" -DCMAKE_INSTALL_RPATH='$ORIGIN/../lib' -U'*PANGU_GIT2*' -DPANGU_PI_DIFF_DIR="$PWD/build/pi-full-diff" -DPANGU_SERVICES_PI_SOURCE_NODE_MODULES="$PWD/build/pi-full-diff/node_modules" -DCMAKE_BUILD_TYPE=Release -DCURL_NO_CURL_CMAKE=ON -DPANGU_BUILD_TUI=ON -DPANGU_BUILD_AGENT=ON -DPANGU_BUILD_SERVICES=ON -DPANGU_BUILD_PROFILES=ON -DPANGU_AGENT_SQLITE=ON -DPANGU_AGENT_SQLITE_LAZY=ON -DPANGU_SERVICES_CURL_LAZY=ON -DPANGU_SERVICES_CRYPTO_LAZY=ON -DPANGU_STATIC_SYSTEM_LIBS=ON -DBUILD_TESTING=ON -DCMAKE_C_FLAGS_RELEASE='-Os -DNDEBUG -ffunction-sections -fdata-sections' -DCMAKE_CXX_FLAGS_RELEASE='-Os -DNDEBUG -ffunction-sections -fdata-sections' -DCMAKE_EXE_LINKER_FLAGS="-static-libgcc -Wl,--as-needed -L$b/link/lib -Wl,--gc-sections -Wl,-z,pack-relative-relocs"
cmake --build "$b/app" --target pangu_agent_cli -j2
ldd "$b/app/src/agent/pangu_agent_cli"
python3 tools/integration/check.py all --config Release --build-dir "$b/app" --parallel 2
# Install a relocatable CLI with its private HTTP transport and notices.
rm -rf "$b/installed"
cmake --install "$b/app" --prefix "$b/installed" --strip
install -Dm755 "$dest/lib/libcurl.so.4" "$b/installed/lib/libcurl.so.4"
install -Dm644 build/p1full/curl-source/COPYING "$b/installed/share/licenses/PanGu/curl"
install -Dm644 build/libgit2-src/COPYING "$b/installed/share/licenses/PanGu/libgit2"
if ldd "$b/installed/bin/pangu_agent_cli" | grep -F 'libcurl.so.4'; then
  echo 'lazy build must not load libcurl at process startup' >&2
  exit 1
fi
test -f "$b/installed/lib/libcurl.so.4"
