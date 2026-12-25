#!/usr/bin/env bash
# Run from the repository root after preparing the minimal Buildroot guest.
case "$1" in arm32|arm64) ;; *) echo "expected arm32 or arm64" >&2; exit 2;; esac
set -eu
root=$PWD
arch=$1
out=$HOME/embedded/output-$arch
base=$root/build/p1full
b=$base/$arch
sys=$b/sysroot
mkdir -p "$b"
if [ ! -d "$sys" ]; then cp -a "$(readlink -f "$out/staging")" "$sys"; fi
export PATH="$out/host/bin:/usr/bin:/bin"
if [ "$arch" = arm32 ]; then triple=arm-linux; target=linux-armv4; else triple=aarch64-linux; target=linux-aarch64; fi
export PKG_CONFIG_SYSROOT_DIR=$sys PKG_CONFIG_LIBDIR=$sys/usr/lib/pkgconfig
export CC="$triple-gcc --sysroot=$sys" CXX="$triple-g++ --sysroot=$sys"
export CFLAGS="-Os -g0 -D_FILE_OFFSET_BITS=64"
flags=(-DCMAKE_TOOLCHAIN_FILE="$out/host/share/buildroot/toolchainfile.cmake" -DCMAKE_SYSROOT="$sys" -DCMAKE_FIND_ROOT_PATH="$sys" -DCMAKE_BUILD_TYPE=Release -DCMAKE_INSTALL_PREFIX=/usr -DBUILD_TESTING=OFF)

# This pinned ARM64 musl guest supports packed relative relocations.
relr_flags=""
if [ "$arch" = arm64 ]; then
  mkdir -p "$b/relr"
  ln -sfn "$(command -v ld.lld)" "$b/relr/ld.lld"
  relr_flags="-B$b/relr/ -fuse-ld=lld -Wl,-z,pack-relative-relocs"
  flags+=("-DCMAKE_SHARED_LINKER_FLAGS=-ztext $relr_flags")
fi

if [ "${2:-}" != "--repack" ]; then
  if [ ! -e "$root/build/libgit2-src/.git" ]; then
    git clone --depth 1 -b v1.9.1 https://github.com/libgit2/libgit2.git "$root/build/libgit2-src"
  fi
  test "$(git -C "$root/build/libgit2-src" rev-parse HEAD)" = 0060d9cf5666f015b1067129bd874c6cc4c9c7ac
  git -C "$root/build/libgit2-src" diff --quiet HEAD
  (
    flock 9
    python3 tools/integration/boards/full_deps.py
    for package in libcurl libopenssl; do
      pkg="$HOME/embedded/buildroot/package/$package/$package.hash"
      dest="$HOME/embedded/buildroot/dl/$package"
      mkdir -p "$dest"
      read -r sha archive < <(awk '$1=="sha256" && $3 ~ /^(curl-8.23.0.tar.xz|openssl-3.5.10.tar.gz)$/ {print $2, $3}' "$pkg")
      if [ ! -f "$dest/$archive" ]; then
        curl -fsSL "https://sources.buildroot.net/$package/$archive" -o "$dest/$archive"
      fi
      (cd "$dest"; printf '%s  %s\n' "$sha" "$archive" | sha256sum --check)
    done
    rm -rf "$base/curl-embedded-source"
    mkdir -p "$base/curl-embedded-source"
    tar xf "$HOME/embedded/buildroot/dl/libcurl/curl-8.23.0.tar.xz" -C "$base/curl-embedded-source" --strip-components=1
    patch -d "$base/curl-embedded-source" -p1 < tools/integration/boards/curl-linux-lazy-init.patch
  ) 9>"$base/sources.lock"
(
mkdir -p "$b/ssl"
cd "$b/ssl"
tar xf "$HOME"/embedded/buildroot/dl/libopenssl/openssl-3.5.10.tar.gz --strip-components=1
unset CC CXX
./Configure "$target" --prefix=/usr --openssldir=/etc/ssl --libdir=lib --cross-compile-prefix="$triple-" shared no-tests --sysroot="$sys"
# The pinned ARM64 musl 1.2.5 guest accepts DT_RELR. GNU ld in this
# cross toolchain ignores pack-relative-relocs, so use LLD for the link.
ssl_link=()
if [ -n "$relr_flags" ]; then ssl_link=("LDFLAGS=$relr_flags"); fi
make -j3 "${ssl_link[@]}" build_libs
make -j3 "${ssl_link[@]}" DESTDIR="$sys" install_dev
)
build() {
 name=$1; src=$2; shift 2
 cmake -S "$src" -B "$b/$name" "${flags[@]}" -DBUILD_SHARED_LIBS=ON "$@"
 cmake --build "$b/$name" -j2
 DESTDIR="$sys" cmake --install "$b/$name"
}
if [ ! -e "$sys/usr/lib/pkgconfig/yaml-0.1.pc" ]; then
 (mkdir -p "$b/yauto"; cd "$b/yauto"; "$base/libyaml/configure" --host="$triple" --prefix=/usr --disable-static; make -j2; make DESTDIR="$sys" install)
fi
if [ ! -e "$sys/usr/include/expat.h" ]; then build expat "$base/expat" -DEXPAT_BUILD_EXAMPLES=OFF -DEXPAT_BUILD_TESTS=OFF -DEXPAT_BUILD_TOOLS=OFF -DEXPAT_BUILD_DOCS=OFF; fi
if [ ! -e "$sys/usr/include/zstd.h" ]; then build zstd "$base/zstd/build/cmake" -DZSTD_BUILD_STATIC=OFF -DZSTD_BUILD_SHARED=ON -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_TESTS=OFF; fi
build git "$root/build/libgit2-src" -DBUILD_TESTS=OFF -DBUILD_CLI=OFF -DUSE_SSH=OFF -DUSE_HTTPS=OpenSSL -DUSE_BUNDLED_ZLIB=ON -DREGEX_BACKEND=regcomp -DUSE_NTLMCLIENT=ON
# PanGu constrains transfers to HTTP(S) and WebSocket. Protocols unreachable
# through the product remain out of the embedded libcurl attack surface and
# runtime closure; HTTP authentication, proxying, HSTS, alt-svc and MIME stay enabled.
curl_protocol_flags=(
  -DCURL_DISABLE_DICT=ON -DCURL_DISABLE_FILE=ON -DCURL_DISABLE_FTP=ON
  -DCURL_DISABLE_GOPHER=ON -DCURL_DISABLE_IMAP=ON -DCURL_DISABLE_IPFS=ON
  -DCURL_DISABLE_LDAP=ON -DCURL_DISABLE_MQTT=ON -DCURL_DISABLE_POP3=ON
  -DCURL_DISABLE_RTSP=ON -DCURL_DISABLE_SMTP=ON -DCURL_DISABLE_TELNET=ON
  -DCURL_DISABLE_TFTP=ON
)
cmake -S "$base/curl-embedded-source" -B "$b/tls" "${flags[@]}" "${curl_protocol_flags[@]}" -DCURL_USE_OPENSSL=ON -DCURL_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt -DCURL_CA_PATH=none -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DCURL_ZSTD=ON -DBUILD_CURL_EXE=ON -DBUILD_SHARED_LIBS=ON -DBUILD_STATIC_LIBS=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF
cmake --build "$b/tls" -j2
DESTDIR="$sys" cmake --install "$b/tls"
fi

# The ARM performance image follows the x86 static-release policy for small
# system libraries. Build position-independent archives in addition to the
# shared sysroot libraries; only objects referenced by the product enter the
# executable. Unused shared copies stay out of the measured runtime closure.
static_cflags='-Os -g0 -DNDEBUG -fPIC -ffunction-sections -fdata-sections'
if [ ! -e "$sys/usr/lib/libuv.a" ]; then
  rm -rf "$b/uv-static-src" "$b/uv-static"
  mkdir -p "$b/uv-static-src" "$b/uv-static"
  tar xf "$HOME/embedded/buildroot/dl/libuv/libuv-v1.51.0-dist.tar.gz" -C "$b/uv-static-src" --strip-components=1
  (cd "$b/uv-static" && "$b/uv-static-src/configure" --host="$triple" --prefix=/usr --enable-static --disable-shared CFLAGS="$static_cflags" && make -j2 libuv.la)
  cp "$b/uv-static/.libs/libuv.a" "$sys/usr/lib/libuv.a"
fi
if [ ! -e "$sys/usr/lib/libutf8proc.a" ]; then
  rm -rf "$b/utf8proc-static-src" "$b/utf8proc-static"
  mkdir -p "$b/utf8proc-static-src"
  tar xf "$HOME/embedded/buildroot/dl/utf8proc/utf8proc-2.9.0.tar.gz" -C "$b/utf8proc-static-src" --strip-components=1
  cmake -S "$b/utf8proc-static-src" -B "$b/utf8proc-static" "${flags[@]}" -DBUILD_SHARED_LIBS=OFF -DCMAKE_C_FLAGS_RELEASE="$static_cflags"
  cmake --build "$b/utf8proc-static" -j2
  cp "$b/utf8proc-static/libutf8proc.a" "$sys/usr/lib/libutf8proc.a"
fi
if [ ! -e "$sys/usr/lib/libyaml.a" ]; then
  rm -rf "$b/yaml-static"
  mkdir -p "$b/yaml-static"
  (cd "$b/yaml-static" && "$base/libyaml/configure" --host="$triple" --prefix=/usr --enable-static --disable-shared CFLAGS="$static_cflags" && make -j2)
  cp "$b/yaml-static/src/.libs/libyaml.a" "$sys/usr/lib/libyaml.a"
fi
if [ ! -e "$sys/usr/lib/libexpat.a" ]; then
  cmake -S "$base/expat" -B "$b/expat-static" "${flags[@]}" -DBUILD_SHARED_LIBS=OFF -DEXPAT_SHARED_LIBS=OFF -DEXPAT_BUILD_EXAMPLES=OFF -DEXPAT_BUILD_TESTS=OFF -DEXPAT_BUILD_TOOLS=OFF -DEXPAT_BUILD_DOCS=OFF -DCMAKE_C_FLAGS_RELEASE="$static_cflags"
  cmake --build "$b/expat-static" -j2
  cp "$b/expat-static/libexpat.a" "$sys/usr/lib/libexpat.a"
fi

# Use the GCC driver's static C++/GCC runtime selection. Adding the archives
# as explicit paths makes CMake emit libgcc_s as a separate shared dependency.
exe_flags="-static-libstdc++ -static-libgcc -Wl,--gc-sections"
exe_flags+=" $relr_flags"
cmake -S . -B "$b/app" "${flags[@]}" -DCMAKE_C_FLAGS_RELEASE="-Os -DNDEBUG -ffunction-sections -fdata-sections" -DCMAKE_CXX_FLAGS_RELEASE="-Os -DNDEBUG -ffunction-sections -fdata-sections" -DCMAKE_EXE_LINKER_FLAGS="$exe_flags" -DPANGU_BUILD_TUI=ON -DPANGU_BUILD_PROFILES=ON -DPANGU_BUILD_AGENT=ON -DPANGU_BUILD_SERVICES=ON -DPANGU_AGENT_SQLITE=ON -DPANGU_AGENT_SQLITE_LAZY=ON -DPANGU_SERVICES_CURL_LAZY=ON -DPANGU_SERVICES_CRYPTO_LAZY=ON -DPANGU_SERVICES_LAZY_GIT2=ON -DPANGU_STATIC_SYSTEM_LIBS=ON
cmake --build "$b/app" --target pangu_agent_budget pangu_agent_profile pangu_agent_cli -j3
"$triple-gcc" -O2 -Wall -Wextra -Werror tools/integration/boards/measure.c -o "$b/measure"
PATH=/usr/sbin:$PATH python3 tools/integration/boards/full_image.py "$arch"
