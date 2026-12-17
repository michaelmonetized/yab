#!/usr/bin/env bash
# Sandboxed test for qi.sh crash recovery, busy-profile guard, stale lock recovery,
# and partial-failure manifest retention. Never touches real user directories.
set -euo pipefail

REAL_QI="${1:-./build/Release/qi}"
REAL_QI="$(cd "$(dirname "$REAL_QI")" && pwd)/$(basename "$REAL_QI")"
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
QI_SH="$(cd "$SCRIPT_DIR/../.." && pwd)/qi.sh"

[ -x "$REAL_QI" ] || { echo "test_qi_sh: missing $REAL_QI" >&2; exit 1; }
[ -f "$QI_SH" ] || { echo "test_qi_sh: missing $QI_SH" >&2; exit 1; }

TMP="$(mktemp -d /tmp/qi-profile-test-XXXXXX)"
SLEEPER_PID=""
cleanup() {
  if [ -n "$SLEEPER_PID" ]; then
    kill -9 "$SLEEPER_PID" 2>/dev/null || true
    wait "$SLEEPER_PID" 2>/dev/null || true
  fi
  chmod -R u+w "$TMP" 2>/dev/null || true
  rm -rf "$TMP"
}
trap cleanup EXIT

export HOME="$TMP/home"
export XDG_CONFIG_HOME="$HOME/.config"
export XDG_DATA_HOME="$HOME/.local/share"
export XDG_STATE_HOME="$HOME/.local/state"
export XDG_CACHE_HOME="$HOME/.cache"
export XDG_RUNTIME_DIR="$TMP/run"
unset DBUS_SESSION_BUS_ADDRESS GNOME_KEYRING_CONTROL WAYLAND_DISPLAY DISPLAY
for v in $(env | awk -F= '/^QI_KEYRING_/ { print $1 }'); do unset "$v"; done

mkdir -p "$TMP/prefix/bin" "$TMP/prefix/lib/qi" "$XDG_STATE_HOME/qi/session-hold" "$XDG_RUNTIME_DIR"
chmod 700 "$XDG_RUNTIME_DIR"
cp "$QI_SH" "$TMP/prefix/bin/qi"
chmod +x "$TMP/prefix/bin/qi"

ME="$(hostname 2>/dev/null || uname -n)"

# Stub lib/qi/qi that delegates --apply-startup-prefs=* to the real qi binary,
# and simulates a SIGKILL crash while holding session files and prefs sidecars.
cat > "$TMP/prefix/lib/qi/qi" <<EOF
#!/bin/sh
for arg in "\$@"; do
  case "\$arg" in
    --apply-startup-prefs=*)
      exec "$REAL_QI" "\$@"
      ;;
  esac
done
udata="\$1"
prof="\$2"
state="\${XDG_STATE_HOME}/qi/session-hold"
mkdir -p "\$state" "\$udata/\$prof/.qi-session-hold"
mv "\$udata/\$prof/Sessions" "\$udata/\$prof/.qi-session-hold/Sessions"
mv "\$udata/\$prof/Current Session" "\$udata/\$prof/.qi-session-hold/Current Session"
printf '%s\t%s\n' "\$udata/\$prof/Sessions" "\$udata/\$prof/.qi-session-hold/Sessions" > "\$state/\$\$.manifest"
printf '%s\t%s\n' "\$udata/\$prof/Current Session" "\$udata/\$prof/.qi-session-hold/Current Session" >> "\$state/\$\$.manifest"
printf '%s\t1\t1\n' "\$udata/\$prof/Preferences" > "\$state/\$\$.prefs"
# Simulate Qi temporarily changing restore_on_startup to 5 before dying
printf '{"session":{"restore_on_startup":5}}\n' > "\$udata/\$prof/Preferences"
kill -9 \$\$
EOF
chmod +x "$TMP/prefix/lib/qi/qi"

fail() {
  echo "test_qi_sh: FAIL: $*" >&2
  exit 1
}

# 1. SIGKILL crash recovery (with space in "Profile 1")
ud1="$TMP/udata1"
mkdir -p "$ud1/Profile 1/Sessions"
echo "tabs" > "$ud1/Profile 1/Sessions/Tabs_1"
echo "cur" > "$ud1/Profile 1/Current Session"
printf '{"session":{"restore_on_startup":1}}\n' > "$ud1/Profile 1/Preferences"
set +e
"$TMP/prefix/bin/qi" "$ud1" "Profile 1"
rc=$?
set -e
[ "$rc" -eq 137 ] || fail "expected exit 137 on SIGKILL, got $rc"
[ -f "$ud1/Profile 1/Sessions/Tabs_1" ] || fail "Sessions not restored"
[ -f "$ud1/Profile 1/Current Session" ] || fail "Current Session not restored"
[ ! -d "$ud1/Profile 1/.qi-session-hold" ] || fail "empty .qi-session-hold not removed"
grep -q '"restore_on_startup":1' "$ud1/Profile 1/Preferences" || fail "Preferences not restored"
[ -z "$(ls -A "$XDG_STATE_HOME/qi/session-hold")" ] || fail "manifest/prefs not cleaned up"

# 2. Busy-profile guard (live SingletonLock refuses restore and preserves manifest/prefs)
ud2="$TMP/udata2"
mkdir -p "$ud2/Default/Sessions"
echo "tabs2" > "$ud2/Default/Sessions/Tabs_1"
echo "cur2" > "$ud2/Default/Current Session"
printf '{"session":{"restore_on_startup":1}}\n' > "$ud2/Default/Preferences"
sleep 60 &
SLEEPER_PID=$!
ln -s "${ME}-${SLEEPER_PID}" "$ud2/SingletonLock"
set +e
"$TMP/prefix/bin/qi" "$ud2" "Default" 2>/dev/null
rc=$?
set -e
[ "$rc" -eq 137 ] || fail "expected exit 137 in busy test, got $rc"
[ ! -e "$ud2/Default/Sessions" ] || fail "busy profile Sessions should stay held"
[ -f "$ud2/Default/.qi-session-hold/Sessions/Tabs_1" ] || fail "held file missing in busy test"
grep -q '"restore_on_startup":5' "$ud2/Default/Preferences" || fail "busy Preferences must not be rewritten"
[ "$(ls "$XDG_STATE_HOME/qi/session-hold"/*.manifest | wc -l)" -eq 1 ] || fail "manifest dropped while busy"
[ "$(ls "$XDG_STATE_HOME/qi/session-hold"/*.prefs | wc -l)" -eq 1 ] || fail "prefs dropped while busy"
rm -f "$XDG_STATE_HOME/qi/session-hold"/*
kill -9 "$SLEEPER_PID" 2>/dev/null || true
wait "$SLEEPER_PID" 2>/dev/null || true
SLEEPER_PID=""

# 3. Stale-PID SingletonLock DOES recover cleanly
ud3="$TMP/udata3"
mkdir -p "$ud3/Default/Sessions"
echo "tabs3" > "$ud3/Default/Sessions/Tabs_1"
echo "cur3" > "$ud3/Default/Current Session"
printf '{"session":{"restore_on_startup":1}}\n' > "$ud3/Default/Preferences"
sh -c 'exit 0' &
dead_pid=$!
wait "$dead_pid"
ln -s "${ME}-${dead_pid}" "$ud3/SingletonLock"
set +e
"$TMP/prefix/bin/qi" "$ud3" "Default"
rc=$?
set -e
[ "$rc" -eq 137 ] || fail "expected exit 137 in stale lock test, got $rc"
[ -f "$ud3/Default/Sessions/Tabs_1" ] || fail "stale lock did not restore Sessions"
grep -q '"restore_on_startup":1' "$ud3/Default/Preferences" || fail "stale lock did not restore Preferences"

# 4. Partial mv failure retains manifest and leaves held file intact
ud4="$TMP/udata4"
mkdir -p "$ud4/Default/.qi-session-hold"
echo "held" > "$ud4/Default/.qi-session-hold/Current Session"
cat > "$TMP/prefix/lib/qi/qi" <<EOF
#!/bin/sh
state="\${XDG_STATE_HOME}/qi/session-hold"
printf '%s\t%s\n' "$ud4/Default/Current Session" "$ud4/Default/.qi-session-hold/Current Session" > "\$state/\$\$.manifest"
chmod 500 "$ud4/Default"
kill -9 \$\$
EOF
chmod +x "$TMP/prefix/lib/qi/qi"
set +e
"$TMP/prefix/bin/qi" 2>/dev/null
rc=$?
set -e
chmod 700 "$ud4/Default"
[ "$rc" -eq 137 ] || fail "expected exit 137 in failure retention test, got $rc"
[ -f "$ud4/Default/.qi-session-hold/Current Session" ] || fail "held file lost on failed restore"
[ "$(ls "$XDG_STATE_HOME/qi/session-hold"/*.manifest | wc -l)" -eq 1 ] || fail "manifest deleted despite mv failure"

echo "test_qi_sh: OK (SIGKILL recovery, busy-profile guard, stale lock recovery, failure retention)"
