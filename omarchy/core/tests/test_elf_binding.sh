#!/usr/bin/env bash
# Verifies libqi_keyring.so ELF symbol versioning and runtime binding against libcef.so.
# Runs fully sandboxed so qi --version never touches real user directories.
set -euo pipefail

RELEASE_DIR="${1:-./build/Release}"
QI_BIN="$RELEASE_DIR/qi"
SHIM_SO="$RELEASE_DIR/libqi_keyring.so"
CEF_SO="$RELEASE_DIR/libcef.so"

fail() {
  echo "test_elf_binding: FAIL: $*" >&2
  exit 1
}

[ -x "$QI_BIN" ] || fail "missing executable: $QI_BIN"
[ -f "$SHIM_SO" ] || fail "missing shared library: $SHIM_SO"
[ -f "$CEF_SO" ] || fail "missing shared library: $CEF_SO"

TMP="$(mktemp -d /tmp/qi-profile-test-elf-XXXXXX)"
cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT
mkdir -p "$TMP/home/.config" "$TMP/home/.local/share" "$TMP/home/.local/state" "$TMP/home/.cache" "$TMP/run"
chmod 700 "$TMP/run"

# 1. Verify DT_NEEDED order: libqi_keyring.so must precede libcef.so.
needed=$(readelf -d "$QI_BIN" | awk '/\(NEEDED\)/ { gsub(/[\[\]]/, "", $5); print $5 }')
shim_line=$(printf '%s\n' "$needed" | grep -nx 'libqi_keyring.so' | cut -d: -f1 || true)
cef_line=$(printf '%s\n' "$needed" | grep -nx 'libcef.so' | cut -d: -f1 || true)
[ -n "$shim_line" ] || fail "libqi_keyring.so missing from DT_NEEDED of $QI_BIN"
[ -n "$cef_line" ] || fail "libcef.so missing from DT_NEEDED of $QI_BIN"
[ "$shim_line" -lt "$cef_line" ] || fail "libqi_keyring.so ($shim_line) must precede libcef.so ($cef_line) in DT_NEEDED"

# 2. Verify exported versioned symbols on libqi_keyring.so.
exports=$(nm -D --with-symbol-versions "$SHIM_SO")
for sym in \
  'T qi_keyring_configure@@QI_KEYRING' \
  'T qi_keyring_is_active@@QI_KEYRING' \
  'T qi_keyring_set_thread_bypass@@QI_KEYRING' \
  'T dbus_connection_send@@LIBDBUS_1_3' \
  'T dbus_connection_send_with_reply@@LIBDBUS_1_3' \
  'T dbus_connection_send_with_reply_and_block@@LIBDBUS_1_3'; do
  printf '%s\n' "$exports" | grep -qF "$sym" || fail "missing symbol '$sym' in $SHIM_SO"
done

# 3. Verify libcef.so still imports dbus_connection_send* at LIBDBUS_1_3.
cef_imports=$(nm -D --with-symbol-versions "$CEF_SO" | grep -E 'U dbus_connection_send(_with_reply(_and_block)?)?@LIBDBUS_1_3' || true)
[ -n "$cef_imports" ] || fail "libcef.so no longer imports dbus_connection_send*@LIBDBUS_1_3; inspect CEF os_crypt changes"

# 4. Verify live glibc dynamic linker binds libcef.so's dbus_connection_send* calls
#    to libqi_keyring.so, and libqi_keyring.so binds to libdbus-1.so.3, while qi --version exits 0.
bindings_file="$TMP/bindings.log"
env -u LD_PRELOAD -u LD_LIBRARY_PATH -u DBUS_SESSION_BUS_ADDRESS \
  HOME="$TMP/home" \
  XDG_CONFIG_HOME="$TMP/home/.config" \
  XDG_DATA_HOME="$TMP/home/.local/share" \
  XDG_STATE_HOME="$TMP/home/.local/state" \
  XDG_CACHE_HOME="$TMP/home/.cache" \
  XDG_RUNTIME_DIR="$TMP/run" \
  LD_DEBUG=bindings "$QI_BIN" --version >"$TMP/version.out" 2>"$bindings_file"

grep -q '^qi ' "$TMP/version.out" || fail "qi --version produced unexpected output"
for sym in dbus_connection_send dbus_connection_send_with_reply dbus_connection_send_with_reply_and_block; do
  grep -E "binding file .*libcef\.so .* to .*libqi_keyring\.so.*: normal symbol \`${sym}'" "$bindings_file" >/dev/null \
    || fail "libcef.so did not bind ${sym} to libqi_keyring.so"
  grep -E "binding file .*libqi_keyring\.so .* to .*libdbus-1\.so\.3.*: normal symbol \`${sym}'" "$bindings_file" >/dev/null \
    || fail "libqi_keyring.so did not resolve real ${sym} from libdbus-1.so.3"
done

echo "test_elf_binding: OK (libcef.so -> libqi_keyring.so -> libdbus-1.so.3 verified for all 3 symbols)"
