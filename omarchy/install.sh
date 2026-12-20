#!/usr/bin/env bash
# Install unified Qi under ~/.local (runtime in lib/qi, wrapper in bin/qi, desktop launcher).
set -euo pipefail

PREFIX="${PREFIX:-$HOME/.local}"
if [[ -z "$PREFIX" ]]; then
  echo "install: PREFIX must not be empty" >&2
  exit 1
fi
if [[ "$PREFIX" != /* ]]; then
  PREFIX="$PWD/$PREFIX"
fi
cntrl_bytes="$(LC_ALL=C printf '%s' "$PREFIX" | tr -dc '\000-\037\177' | wc -c)"
if (( cntrl_bytes > 0 )); then
  echo "install: refusing control characters in PREFIX" >&2
  exit 1
fi
while [[ "$PREFIX" != "/" && "$PREFIX" == */ ]]; do
  PREFIX="${PREFIX%/}"
done
if [[ "$PREFIX" == "/" ]]; then
  echo "install: refusing root directory as PREFIX" >&2
  exit 1
fi

here="$(CDPATH='' cd -- "$(dirname -- "$0")" && pwd -P)"
src="$here/build/Release"
dest="$PREFIX/lib/qi"

if [[ ! -x "$src/qi" || ! -f "$src/libqi_keyring.so" ]]; then
  echo "install: $src/qi or $src/libqi_keyring.so is missing. Build it first with: make build" >&2
  exit 1
fi

tmp_libcef=""
tmp_desktop=""
CLEANUP_DONE=0
cleanup() {
  local rc=$?
  if (( CLEANUP_DONE == 1 )); then
    return "$rc"
  fi
  CLEANUP_DONE=1
  set +e
  if [[ -n "${tmp_libcef:-}" ]]; then
    rm -f -- "$tmp_libcef"
  fi
  if [[ -n "${tmp_desktop:-}" ]]; then
    rm -f -- "$tmp_desktop"
  fi
  return "$rc"
}
on_signal() {
  local sig_rc="$1"
  trap - INT TERM HUP
  cleanup
  exit "$sig_rc"
}
trap cleanup EXIT
trap 'on_signal 130' INT
trap 'on_signal 143' TERM
trap 'on_signal 129' HUP

mkdir -p -- "$dest" "$PREFIX/bin" "$PREFIX/share/applications" "$PREFIX/share/icons/hicolor/scalable/apps"

# Sync runtime safely even while Qi is running (--remove-destination unlinks first
# so any running process keeps its mapped inodes intact until restart).
cp -a --remove-destination -- "$src/." "$dest/"
rm -f -- "$dest/qi-tests"
if [[ -f "$dest/libcef.so" && ! -L "$dest/libcef.so" ]]; then
  size="$(stat -c%s -- "$dest/libcef.so" 2>/dev/null || echo 0)"
  if [[ "$size" =~ ^[0-9]+$ ]] && (( size > 500000000 )); then
    tmp_libcef="$(mktemp -- "$dest/.libcef.so.stripped.XXXXXX")"
    strip --strip-unneeded -o "$tmp_libcef" -- "$dest/libcef.so"
    chmod --reference="$dest/libcef.so" -- "$tmp_libcef"
    mv -f -- "$tmp_libcef" "$dest/libcef.so"
    tmp_libcef=""
  fi
fi

# Link system Widevine CDM when installed (matches Arch /usr/lib/chromium/WidevineCdm).
if [[ -d "/opt/WidevineCdm/chromium" ]]; then
  ln -sfn -- /opt/WidevineCdm/chromium "$dest/WidevineCdm"
elif [[ -d "/usr/lib/chromium/WidevineCdm" ]]; then
  ln -sfn -- /usr/lib/chromium/WidevineCdm "$dest/WidevineCdm"
fi

install -m755 -- "$here/qi.sh" "$PREFIX/bin/qi"
# Keep convenience symlinks so old muscle memory / scripts keep working.
ln -sfn -- qi "$PREFIX/bin/qi-cef"
ln -sfn -- qi "$PREFIX/bin/omaweb"

install -Dm644 -- "$here/data/qi.svg" "$PREFIX/share/icons/hicolor/scalable/apps/qi.svg"

# Strict 2-pass Freedesktop Desktop Entry Exec= escaping (Pass 2 quoting + %%, then Pass 1 \).
exec_path="$PREFIX/bin/qi"
escaped=${exec_path//\\/\\\\}
escaped=${escaped//\"/\\\"}
escaped=${escaped//\$/\\\$}
escaped=${escaped//\`/\\\`}
escaped=${escaped//%/%%}
escaped=${escaped//\\/\\\\}

tmp_desktop="$(mktemp -- "$PREFIX/share/applications/.qi.desktop.XXXXXX")"
EXEC_LINE="Exec=\"${escaped}\" %U" awk '
  /^Exec=/ { print ENVIRON["EXEC_LINE"]; next }
  { print }
' "$here/data/qi.desktop" > "$tmp_desktop"
chmod 644 -- "$tmp_desktop"
mv -f -- "$tmp_desktop" "$PREFIX/share/applications/qi.desktop"
tmp_desktop=""

# Remove obsolete split launchers if present.
rm -f -- "$PREFIX/share/applications/qi-cef.desktop" "$PREFIX/share/applications/omaweb.desktop"
rm -rf -- "$PREFIX/lib/qi-cef"

if command -v update-desktop-database >/dev/null 2>&1; then
  update-desktop-database -- "$PREFIX/share/applications" || true
fi

echo "install: $PREFIX/bin/qi"
echo "install: $PREFIX/share/applications/qi.desktop"
