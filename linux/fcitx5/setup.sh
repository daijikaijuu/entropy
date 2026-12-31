#!/bin/sh
# SPDX-License-Identifier: GPL-3.0-or-later
set -eu

src=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
build_addon() {
    if ! pkg-config --exists Fcitx5Core; then
        echo "Install the Fcitx5 development package (fcitx5-devel or libfcitx5core-dev) and pkg-config." >&2
        return 1
    fi
    c++ -std=c++20 -O2 -fPIC -shared -Wl,-z,defs "$src/entropy.cpp" \
        $(pkg-config --cflags --libs Fcitx5Core) -o "$1"
}

if [ "${1:-}" = build ]; then
    build_addon "$2"
    exit
fi

data=${XDG_DATA_HOME:-"$HOME/.local/share"}
case "$data" in
    /*) ;;
    *) echo "XDG_DATA_HOME must be absolute" >&2; exit 1 ;;
esac
addon="$data/fcitx5/addon/entropy-text-expander.conf"
dir="$data/entropy/fcitx5"
case "${1:-}" in
    uninstall)
        rm -f "$addon" "$dir/libentropy.so" "$dir/engine.py"
        exit 0 ;;
    install) ;;
    *) echo "Usage: setup.sh install|uninstall" >&2; exit 2 ;;
esac

for command in python3 fcitx5; do
    command -v "$command" >/dev/null || { echo "Install $command first." >&2; exit 1; }
done
mkdir -p "$dir" "$(dirname "$addon")"
tmp=$(mktemp -d "$dir/build.XXXXXXXX")
trap 'rm -rf "$tmp"' EXIT
if [ -s "$src/libentropy.so" ] && python3 -I -c 'import ctypes, sys; ctypes.CDLL(sys.argv[1])' "$src/libentropy.so"; then
    cp "$src/libentropy.so" "$tmp/libentropy.so"
else
    build_addon "$tmp/libentropy.so"
fi
cp "$src/../ibus/entropy-ibus-engine" "$tmp/engine.py"
cat > "$tmp/addon.conf" <<CONFIG
[Addon]
Name=Entropy Text Expander
Type=SharedLibrary
Library=$dir/libentropy
Category=Module
OnDemand=False

[Addon/Dependencies]
0=dbus
CONFIG
mv -f "$tmp/engine.py" "$dir/engine.py"
mv -f "$tmp/libentropy.so" "$dir/libentropy.so"
mv -f "$tmp/addon.conf" "$addon"
