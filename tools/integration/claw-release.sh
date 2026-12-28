#!/usr/bin/env bash
# Ubuntu 24.04 x86_64. Build from the PanGu root. No system install.
set -eu
test "$(uname -m)" = x86_64
b=$PWD/build/p1race
export PATH="$PWD/build/package/bin:$PATH"
test -d build/pi-full-diff
test "$(git -C build/libgit2-src rev-parse HEAD)" = 0060d9cf5666f015b1067129bd874c6cc4c9c7ac
git -C build/libgit2-src diff --quiet HEAD
# Use the same lazy OpenSSL 3 initialization as the Linux virtual boards.
# Keep the desktop source tree private and restore pristine inputs on reruns.
archive=$HOME/embedded/buildroot/dl/libcurl/curl-8.23.0.tar.xz
echo "8dadd7d2536a314f982ad05a651b713f426bf7d02cc2c76cffb9796f2218e6c5  $archive" | sha256sum -c -
mkdir -p "$b/curl-linux"
tar xf "$archive" --strip-components=1 -C "$b/curl-linux"
patch --batch --forward -d "$b/curl-linux" -p1 < tools/integration/boards/curl-linux-lazy-init.patch
mkdir -p "$b/dev"
(
  cd "$b/dev"
  for pkg in libnghttp2-dev libidn2-dev libpsl-dev libunistring-dev libkrb5-dev krb5-multidev comerr-dev libbrotli-dev libzstd-dev; do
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
# Keep the HTTP decoder private, independent of the Codex request encoder.
test -f "$lib/libzstd.a"
cmake -S "$b/curl-linux" -B "$b/net-linux" -DCMAKE_INSTALL_PREFIX="$b/prefix" -DCMAKE_PREFIX_PATH="$d" -DCMAKE_LIBRARY_PATH="$lib" -DCMAKE_BUILD_TYPE=Release -DCMAKE_C_FLAGS_RELEASE="-Oz -flto=2 -DNDEBUG -ffunction-sections -fdata-sections" \
  -U'_brotli_*' -DBROTLI_INCLUDE_DIR="$d/include" -DBROTLIDEC_LIBRARY="$lib/libbrotlidec.a" -DBROTLICOMMON_LIBRARY="$lib/libbrotlicommon.a" \
  -DLIBIDN2_INCLUDE_DIR="$d/include" -DLIBIDN2_LIBRARY="$lib/libidn2.a" \
  -DLIBPSL_INCLUDE_DIR="$d/include" -DLIBPSL_LIBRARY="$lib/libpsl.a;$lib/libidn2.a;$lib/libunistring.a" \
  -DZSTD_LIBRARY="$lib/libzstd.a" -DZSTD_INCLUDE_DIR="$d/include" \
  -DCMAKE_SHARED_LINKER_FLAGS="-L$lib -ztext -Wl,--gc-sections,--exclude-libs,libzstd.a:libpsl.a:libidn2.a:libunistring.a:libbrotlidec.a:libbrotlicommon.a,-z,defs,-z,pack-relative-relocs" \
  -DCURL_USE_OPENSSL=ON -DCURL_ENABLE_NTLM=ON -DCURL_USE_GSSAPI=ON -DCURL_USE_LIBPSL=ON -DUSE_LIBIDN2=ON -DUSE_NGHTTP2=ON -DCURL_BROTLI=ON -DCURL_ZSTD=ON -DCURL_USE_LIBSSH2=OFF -DBUILD_SHARED_LIBS=ON -DBUILD_STATIC_LIBS=OFF -DBUILD_TESTING=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DCURL_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt -DCURL_CA_PATH=/etc/ssl/certs
cmake --build "$b/net-linux" -j2
cmake --install "$b/net-linux" --strip
export LD_LIBRARY_PATH="$b/prefix/lib"
"$b/prefix/bin/curl" -V
"$b/prefix/bin/curl" -V | grep -F 'OpenSSL/3.'
python3 -B tools/integration/boards/curl_tls_probe.py native --curl "$b/prefix/bin/curl"
if readelf -d "$b/prefix/lib/libcurl.so.4" | grep -q 'NEEDED.*libzstd' ||
   nm -D --defined-only "$b/prefix/lib/libcurl.so.4" | grep -q ' ZSTD_'; then
  echo 'expected a private libcurl decoder' >&2
  exit 1
fi
# Preserve IDNA and the public suffix check, without exporting the private
# archives or pulling the complete shared Unicode library back into the ELF set.
if ldd "$b/prefix/lib/libcurl.so.4" | grep -Eq 'lib(idn2|psl|unistring|brotlidec|brotlicommon)\.' ||
   nm -D --defined-only "$b/prefix/lib/libcurl.so.4" | grep -Ev ' curl_| CURL_| curlx_' | grep -Eq ' [TDBR] '; then
  echo 'unexpected IDN dependency or exported archive symbol' >&2
  exit 1
fi
python3 -B tools/integration/check_idn.py "$b/prefix/bin/curl"
python3 -B tools/integration/boards/check_zstd.py native "$b/prefix/bin/curl"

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
cp "$b/gitinst/lib/pkgconfig/libgit2.pc" "$b/link/lib/pkgconfig/libgit2.pc"
export PKG_CONFIG_PATH="$b/link/lib/pkgconfig:$b/dev/usr/lib/x86_64-linux-gnu/pkgconfig:$dest/lib/pkgconfig:${PKG_CONFIG_PATH:-}"
export CMAKE_PREFIX_PATH="$dest"
cmake -S . -B "$b/app" -DPANGU_CLI_LLD=ON -UPANGU_CLI_SYMBOL_ORDER -DCMAKE_INSTALL_RPATH='$ORIGIN/../lib' -U'*PANGU_GIT2*' -DPANGU_PI_DIFF_DIR="$PWD/build/pi-full-diff" -DPANGU_SERVICES_PI_SOURCE_NODE_MODULES="$PWD/build/pi-full-diff/node_modules" -DCMAKE_BUILD_TYPE=Release -DCURL_NO_CURL_CMAKE=ON -DPANGU_BUILD_TUI=ON -DPANGU_BUILD_AGENT=ON -DPANGU_BUILD_SERVICES=ON -DPANGU_BUILD_PROFILES=ON -DPANGU_AGENT_SQLITE=ON -DPANGU_AGENT_SQLITE_LAZY=ON -DPANGU_SERVICES_CURL_LAZY=ON -DPANGU_SERVICES_CRYPTO_LAZY=ON -DPANGU_STATIC_SYSTEM_LIBS=ON -DPANGU_SERVICES_STATIC_ZSTD=ON -DBUILD_TESTING=ON -DCMAKE_C_FLAGS_RELEASE='-Oz -DNDEBUG -ffunction-sections -fdata-sections' -DCMAKE_EXE_LINKER_FLAGS="-static-libgcc -Wl,--as-needed -Wl,--gc-sections -Wl,-z,pack-relative-relocs"
# Train on a separate Markdown conversation. Force both links after WSL clock steps.
rm -f "$b/app/src/agent/pangu_agent_cli"
cmake --build "$b/app" --target pangu_agent_cli -j2
python3 -B tools/integration/boards/cli_layout.py "$b" "$dest/lib"
cmake -S . -B "$b/app" -DPANGU_CLI_SYMBOL_ORDER:FILEPATH="$b/cli.order"
rm -f "$b/app/src/agent/pangu_agent_cli"
cmake --build "$b/app" --target pangu_agent_cli -j2
python3 -B tools/integration/boards/cli_layout.py "$b" --verify
ldd "$b/app/src/agent/pangu_agent_cli"
LD_LIBRARY_PATH="$dest/lib" python3 tools/integration/check.py all --config Release --build-dir "$b/app" --parallel 2
# Install a relocatable CLI with its private HTTP transport and notices.
rm -rf "$b/installed"
cmake --install "$b/app" --prefix "$b/installed" --strip
install -Dm755 "$dest/lib/libcurl.so.4" "$b/installed/lib/libcurl.so.4"
install -Dm644 "$b/curl-linux/COPYING" "$b/installed/share/licenses/PanGu/curl"
install -Dm644 "$b/dev/usr/share/doc/libzstd-dev/copyright" "$b/installed/share/licenses/PanGu/zstd"
install -Dm644 build/libgit2-src/COPYING "$b/installed/share/licenses/PanGu/libgit2"
for pkg in libidn2-dev libunistring-dev libpsl-dev libbrotli-dev; do
  install -Dm644 "$b/dev/usr/share/doc/$pkg/copyright" "$b/installed/share/licenses/PanGu/$pkg"
done
for license in LGPL-3 GPL-3; do
  install -Dm644 "/usr/share/common-licenses/$license" "$b/installed/share/licenses/PanGu/$license"
done
if ldd "$b/installed/bin/pangu_agent_cli" | grep -F 'libcurl.so.4'; then
  echo 'lazy build must not load libcurl at process startup' >&2
  exit 1
fi
test -f "$b/installed/lib/libcurl.so.4"
python3 -B tools/integration/check_private_curl.py "$b/installed"
