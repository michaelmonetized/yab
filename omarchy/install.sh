#!/bin/bash
# Install unified Qi under ~/.local (runtime in lib/qi, wrapper in bin/qi, desktop launcher).
set -euo pipefail

PREFIX="${PREFIX:-$HOME/.local}"
here=$(CDPATH= cd -- "$(dirname "$0")" && pwd)
src="$here/build/Release"
dest="$PREFIX/lib/qi"

if [ ! -x "$src/qi" ] || [ ! -f "$src/libqi_keyring.so" ]; then
  echo "install: $src/qi or $src/libqi_keyring.so is missing. Build it first with: make build" >&2
  exit 1
fi

mkdir -p "$dest" "$PREFIX/bin" "$PREFIX/share/applications" "$PREFIX/share/icons/hicolor/scalable/apps"

# Sync runtime safely even while Qi is running (--remove-destination unlinks first
# so any running process keeps its mapped inodes intact until restart).
cp -a --remove-destination "$src/." "$dest/"
rm -f "$dest/qi-tests"
if [ -f "$dest/libcef.so" ]; then
  size=$(stat -c%s "$dest/libcef.so" 2>/dev/null || echo 0)
  if [ "$size" -gt 500000000 ]; then
    strip --strip-unneeded -o "$dest/libcef.so.stripped" "$dest/libcef.so"
    mv -f "$dest/libcef.so.stripped" "$dest/libcef.so"
  fi
fi

# Link system Widevine CDM when installed (matches Arch /usr/lib/chromium/WidevineCdm).
if [ -d "/opt/WidevineCdm/chromium" ]; then
  ln -sfn /opt/WidevineCdm/chromium "$dest/WidevineCdm"
elif [ -d "/usr/lib/chromium/WidevineCdm" ]; then
  ln -sfn /usr/lib/chromium/WidevineCdm "$dest/WidevineCdm"
fi

install -m755 "$here/qi.sh" "$PREFIX/bin/qi"
# Keep convenience symlinks so old muscle memory / scripts keep working.
ln -sfn qi "$PREFIX/bin/qi-cef"
ln -sfn qi "$PREFIX/bin/omaweb"

install -Dm644 "$here/data/qi.svg" "$PREFIX/share/icons/hicolor/scalable/apps/qi.svg"

exec_path="$PREFIX/bin/qi"
escaped=${exec_path//\\/\\\\}
escaped=${escaped//\"/\\\"}
awk -v exec="$escaped" '
  /^Exec=/ { print "Exec=\"" exec "\" %U"; next }
  { print }
' "$here/data/qi.desktop" > "$PREFIX/share/applications/qi.desktop"
chmod 644 "$PREFIX/share/applications/qi.desktop"

# Remove obsolete split launchers if present.
rm -f "$PREFIX/share/applications/qi-cef.desktop" "$PREFIX/share/applications/omaweb.desktop"
rm -rf "$PREFIX/lib/qi-cef"

if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database "$PREFIX/share/applications" || true
fi

echo "install: $PREFIX/bin/qi"
echo "install: $PREFIX/share/applications/qi.desktop"
