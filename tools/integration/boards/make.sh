#!/bin/bash
set -e
export PATH=/usr/local/bin:/usr/bin:/bin
config=$(cd "$(dirname "$0")" && pwd)
cd "$HOME/embedded/buildroot"
arch=$1; shift
case "$arch" in arm32|arm64) ;; *) exit 2;; esac
out="$HOME/embedded/output-$arch"
if [ ! -e "$out/.config" ]; then
 mkdir -p "$out"
 sed "s|@LINUX_CONFIG@|$config/linux.config|" "$config/$arch.config" >"$out/pangu_defconfig"
 make O="$out" BR2_DEFCONFIG="$out/pangu_defconfig" defconfig
fi
make O="$out" "$@"
