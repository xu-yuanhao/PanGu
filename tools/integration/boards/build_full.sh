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
export CC="$triple-gcc --sysroot=$sys"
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
unset CC
./Configure "$target" --prefix=/usr --openssldir=/etc/ssl --libdir=lib --cross-compile-prefix="$triple-" shared no-tests --sysroot="$sys"
# The pinned ARM64 musl 1.2.5 guest accepts DT_RELR. GNU ld in this
# cross toolchain ignores pack-relative-relocs, so use LLD for the link.
ssl_link=()
# The pinned musl loader uses GNU hash. Keep versioned exports intact,
# but avoid shipping a second lookup table for the same OpenSSL symbols.
if [ -n "$relr_flags" ]; then ssl_link=("LDFLAGS=$relr_flags,--hash-style=gnu"); fi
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
# Keep the decoder inside the lazy HTTP provider. Only used archive sections
# are retained. Do not export Zstd symbols to the host or other plugins.
cmake -S "$base/zstd/build/cmake" -B "$b/zstd-static" "${flags[@]}" \
  -DCMAKE_POSITION_INDEPENDENT_CODE=ON -DZSTD_BUILD_STATIC=ON -DZSTD_BUILD_SHARED=OFF \
  -DZSTD_BUILD_PROGRAMS=OFF -DZSTD_BUILD_TESTS=OFF \
  -DCMAKE_C_FLAGS_RELEASE="-Os -DNDEBUG -ffunction-sections -fdata-sections"
cmake --build "$b/zstd-static" --target libzstd_static -j3
DESTDIR="$sys" cmake --install "$b/zstd-static"
curl_flags=("-DZSTD_LIBRARY=$b/zstd-static/lib/libzstd.a" "-DZSTD_INCLUDE_DIR=$base/zstd/lib"
        "-DCMAKE_SHARED_LINKER_FLAGS=-ztext $relr_flags -Wl,--gc-sections,--exclude-libs,libzstd.a")
cmake -S "$base/curl-embedded-source" -B "$b/tls-embedded" "${flags[@]}" "${curl_flags[@]}" "${curl_protocol_flags[@]}" -DCURL_USE_OPENSSL=ON -DCURL_CA_BUNDLE=/etc/ssl/certs/ca-certificates.crt -DCURL_CA_PATH=none -DCURL_USE_LIBPSL=OFF -DCURL_USE_LIBSSH2=OFF -DCURL_ZSTD=ON -DBUILD_CURL_EXE=ON -DBUILD_SHARED_LIBS=ON -DBUILD_STATIC_LIBS=OFF -DBUILD_LIBCURL_DOCS=OFF -DBUILD_MISC_DOCS=OFF -DENABLE_CURL_MANUAL=OFF
cmake --build "$b/tls-embedded" -j2
DESTDIR="$sys" cmake --install "$b/tls-embedded"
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

# Schema needs only the UTF-enabled 8-bit C library. Also provision it
# when repacking a sysroot built before the C17 validator migration.
if [ ! -f "$sys/usr/lib/libpcre2-8.a" ]; then
  if [ ! -f "$base/pcre2/CMakeLists.txt" ]; then
    ( flock 9; python3 tools/integration/boards/full_deps.py pcre2 ) 9>"$base/sources.lock"
  fi
  cmake -S "$base/pcre2" -B "$b/pcre2" "${flags[@]}" -DBUILD_SHARED_LIBS=OFF -DPCRE2_BUILD_PCRE2GREP=OFF -DPCRE2_BUILD_TESTS=OFF -DPCRE2_SUPPORT_UNICODE=ON -DCMAKE_C_FLAGS_RELEASE="-Os -DNDEBUG -ffunction-sections -fdata-sections"
  cmake --build "$b/pcre2" -j2
  DESTDIR="$sys" cmake --install "$b/pcre2"
fi
exe_flags="-static-libgcc -Wl,--gc-sections"
app_flags="-Os -DNDEBUG -ffunction-sections -fdata-sections"
if [ "$arch" = arm32 ]; then
  # Cortex-A9 supports Thumb-2 and interworking with the ARM system archives.
  # Keep the existing shared providers and SDK ABI. Pack PIE relocations
  # only for this pinned musl build with its 4 KiB kernel pages.
  mkdir -p "$b/relr"
  ln -sfn "$(command -v ld.lld)" "$b/relr/ld.lld"
  relr_flags="-B$b/relr/ -fuse-ld=lld -Wl,-z,pack-relative-relocs,-z,max-page-size=4096"
  app_flags+=" -mthumb"
fi
exe_flags+=" $relr_flags"
cmake -S . -B "$b/app" -UPANGU_CLI_SYMBOL_ORDER "${flags[@]}" -DCMAKE_C_FLAGS_RELEASE="$app_flags" -DCMAKE_EXE_LINKER_FLAGS="$exe_flags" -DPANGU_BUILD_TUI=ON -DPANGU_BUILD_PROFILES=ON -DPANGU_BUILD_AGENT=ON -DPANGU_BUILD_SERVICES=ON -DPANGU_AGENT_SQLITE=ON -DPANGU_AGENT_SQLITE_LAZY=ON -DPANGU_SERVICES_CURL_LAZY=ON -DPANGU_SERVICES_CRYPTO_LAZY=ON -DPANGU_SERVICES_LAZY_GIT2=ON -DPANGU_STATIC_SYSTEM_LIBS=ON -DPANGU_SERVICES_STATIC_ZSTD=ON
# WSL clock steps can make a previous link newer than link.txt and cli.order.
# Reuse object files but force both links even when mtimes run backwards.
rm -f "$b/app/src/agent/pangu_agent_cli"
cmake --build "$b/app" --target pangu_agent_budget pangu_agent_profile pangu_agent_cli -j3
# Profile an independent two-turn local chat using the unstripped PIE.
# Always start from the ordinary link, including incremental repacks.
python3 -B tools/integration/boards/cli_layout.py "$b"
cmake -S . -B "$b/app" -DPANGU_CLI_SYMBOL_ORDER:FILEPATH="$b/cli.order"
rm -f "$b/app/src/agent/pangu_agent_cli"
cmake --build "$b/app" --target pangu_agent_cli -j3
"$triple-gcc" -O2 -Wall -Wextra -Werror tools/integration/boards/measure.c -o "$b/measure"
PATH=/usr/sbin:$PATH python3 tools/integration/boards/full_image.py "$arch"
