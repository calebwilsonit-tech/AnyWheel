#!/usr/bin/env bash
# Builds AnyWheel for Linux and installs it for the current user (no root needed):
#   ~/.local/bin/AnyWheel, an app-menu entry and its icon.
# Needs: g++ (C++17), pkg-config, and the gtk4, libevdev and libcurl development files.
#   Arch/CachyOS: sudo pacman -S --needed gtk4 libevdev curl pkgconf base-devel
#   Debian/Ubuntu: sudo apt install g++ pkg-config libgtk-4-dev libevdev-dev libcurl4-openssl-dev
# Usage: linux/install.sh [--build-only] [--uninstall]
set -euo pipefail
here="$(cd "$(dirname "$0")" && pwd)"; repo="$(dirname "$here")"
bin="$HOME/.local/bin/AnyWheel"
desk="${XDG_DATA_HOME:-$HOME/.local/share}/applications/anywheel.desktop"
icon="${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor/512x512/apps/anywheel.png"

if [[ "${1:-}" == "--uninstall" ]]; then
  rm -f "$bin" "$desk" "$icon"; echo "AnyWheel removed (settings stay in ~/.config/AnyWheel)"; exit 0
fi

out="$here/build"; gen="$out/gen"; mkdir -p "$gen"
for p in gtk4 libevdev libcurl; do
  pkg-config --exists "$p" || { echo "missing development files for $p (see the top of this script)"; exit 1; }
done

ver="$(tr -d '[:space:]' < "$repo/VERSION")"
printf '#pragma once\n#define AW_VERSION "%s"\n' "$ver" > "$gen/version.h"
embed() {   # file symbol output.cpp
  python3 - "$1" "$2" "$3" <<'PY'
import sys
data = open(sys.argv[1], 'rb').read(); sym = sys.argv[2]
body = ','.join(str(b) for b in data)
open(sys.argv[3], 'w').write(f"extern const unsigned char {sym}[] = {{{body},0}};\nextern const unsigned int {sym}_len = {len(data)};\n")
PY
}
embed "$repo/web/index.html" aw_index_html "$gen/index_html.cpp"
embed "$repo/windows/res/AnyWheel.png" aw_logo_png "$gen/logo_png.cpp"

echo "Building AnyWheel $ver"
# shellcheck disable=SC2046
g++ -std=c++17 -O2 -Wall -Wno-unused-function -Wno-missing-field-initializers \
    -I"$gen" -I"$repo/windows/src" "$here/src/main.cpp" "$gen/index_html.cpp" "$gen/logo_png.cpp" \
    $(pkg-config --cflags --libs gtk4 libevdev libcurl) -pthread -o "$out/AnyWheel"
echo "built $out/AnyWheel"
[[ "${1:-}" == "--build-only" ]] && exit 0

mkdir -p "$(dirname "$bin")" "$(dirname "$desk")" "$(dirname "$icon")"
install -m 755 "$out/AnyWheel" "$bin"
install -m 644 "$repo/windows/res/AnyWheel.png" "$icon"
cat > "$desk" <<EOF
[Desktop Entry]
Type=Application
Name=AnyWheel
GenericName=Wheel bridge
Comment=Make your PXN wheel work properly in Forza Horizon 6
Exec=$bin
Icon=anywheel
Terminal=false
Categories=Game;
Keywords=wheel;forza;pxn;force feedback;
StartupWMClass=io.github.calebwilsonit_tech.AnyWheel
EOF
command -v update-desktop-database >/dev/null && update-desktop-database "$(dirname "$desk")" || true
command -v gtk-update-icon-cache >/dev/null && gtk-update-icon-cache -q -t "${XDG_DATA_HOME:-$HOME/.local/share}/icons/hicolor" || true

if [[ ! -w /dev/uinput ]]; then
  echo
  echo "One more step: the virtual wheel needs the uinput module. Run once:"
  echo "  sudo modprobe uinput && echo uinput | sudo tee /etc/modules-load.d/uinput.conf"
fi
echo "Installed: AnyWheel is in your app menu ($bin)"
