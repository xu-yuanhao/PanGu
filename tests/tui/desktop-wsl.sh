#!/bin/bash
# Private WSLg test session. Keep all overrides local to the launched processes.
set -eu
cd "$(dirname "$0")/../.."
base="$PWD/build/kitty-u07"
if [ "$#" -eq 0 ]; then
    exec dbus-run-session -- bash tests/tui/desktop-wsl.sh private
fi
if [ "$1" = activate ]; then
    # This runs inside Kitty. A running daemon alone does not imply that a
    # focused IBus client exists, and Ctrl+Space can be intercepted by Windows.
    for _ in {1..100}; do
        if fcitx5-remote -s pinyin && [ "$(fcitx5-remote -n)" = pinyin ]; then
            echo "Focused client: pinyin" >>"$base/desktop-ime.log"
            printf '\033]2;PanGu - Pinyin ready\007'
            exec python3 "$PWD/tests/tui/desktop.py" "$PWD/build/product" --input-only
        fi
        sleep .15
    done
    echo 'No focused Pinyin client. Check build/kitty-u07/desktop-ime.log.' >&2
    exit 1
fi
k="$base/root/usr"
i="$base/ime/root/usr"
for f in "$k/bin/kitty" "$k/bin/proot" "$i/bin/fcitx5" "$i/share/libime/sc.dict" /mnt/c/Windows/Fonts/msyh.ttc; do
    if [ ! -f "$f" ]; then echo "Missing local WSL fixture: $f" >&2; exit 1; fi
done
export PATH="$k/bin:$i/bin:$PATH"
export LD_LIBRARY_PATH="$k/lib/x86_64-linux-gnu:$i/lib/x86_64-linux-gnu:$PWD/build/libgit2-prefix/lib"
export LIBGL_ALWAYS_SOFTWARE=1 GLFW_IM_MODULE=ibus
unset WAYLAND_DISPLAY IBUS_ADDRESS
# Never accept an address file left by an earlier private bus.
session=$(mktemp -d "$base/ime/session.XXXXXX")
export XDG_CONFIG_HOME="$session/config" XDG_DATA_HOME="$session/data"
export XDG_DATA_DIRS="$i/share:/usr/share" FCITX_ADDON_DIRS="$i/lib/x86_64-linux-gnu/fcitx5"
export LIBIME_MODEL_DIRS="$i/lib/x86_64-linux-gnu/libime"
mkdir -p "$XDG_CONFIG_HOME/fcitx5" "$base/fonts"
ln -sfn /mnt/c/Windows/Fonts/msyh.ttc "$base/fonts/msyh.ttc"
export FONTCONFIG_FILE="$base/fonts.conf"
cat >"$FONTCONFIG_FILE" <<EOF
<?xml version="1.0"?>
<fontconfig><include>/etc/fonts/fonts.conf</include><dir>$base/fonts</dir></fontconfig>
EOF
cat >"$XDG_CONFIG_HOME/fcitx5/profile" <<'EOF'
[Groups/0]
Name=U07
Default Layout=us
DefaultIM=pinyin
[Groups/0/Items/0]
Name=keyboard-us
Layout=
[Groups/0/Items/1]
Name=pinyin
Layout=
[GroupOrder]
0=U07
EOF
: >"$base/desktop-ime.log"
proot -b "$i/share/libime:/usr/share/libime" fcitx5 -D \
    --disable=wayland,waylandim,clipboard,notificationitem,notifications,xim >>"$base/desktop-ime.log" 2>&1 &
pid=$!
finish() {
    fcitx5-remote -e >/dev/null 2>&1 || true
    wait "$pid" || true
    python3 -c 'import shutil,sys; shutil.rmtree(sys.argv[1])' "$session"
}
trap finish EXIT
bus="$XDG_CONFIG_HOME/ibus/bus/$(cat /etc/machine-id)-unix-${DISPLAY#:}"
export IBUS_ADDRESS="$(dirname "$bus")/$(basename "$bus" | cut -d. -f1)"
bus="$IBUS_ADDRESS"
for _ in {1..160}; do
    if grep -qs "^IBUS_ADDRESS=unix:" "$bus" && fcitx5-remote -c >/dev/null 2>&1; then break; fi
    sleep .1
done
if ! grep -qs "^IBUS_ADDRESS=unix:" "$bus" || ! fcitx5-remote -c; then echo "Fcitx startup failed. See $base/desktop-ime.log" >&2; exit 1; fi
kitty -c NONE -o linux_display_server=x11 -o clipboard_control=write-clipboard \
    -o 'symbol_map=U+3400-U+9FFF Microsoft YaHei' \
    bash "$PWD/tests/tui/desktop-wsl.sh" activate
