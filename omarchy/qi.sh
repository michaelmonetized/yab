#!/bin/sh
# Qi launcher wrapper.
# Drops AppImage library overrides, binds Wayland app_id cleanly, and guarantees
# Chromium session-hold recovery even if the browser crashes unexpectedly.
unset LD_LIBRARY_PATH APPDIR APPIMAGE OWD
export CHROME_DESKTOP=qi.desktop

root=$(CDPATH= cd -- "$(dirname "$0")/../lib/qi" && pwd)

"$root/qi" "$@" &
child=$!
wait "$child"
rc=$?

state="${XDG_STATE_HOME:-$HOME/.local/state}/qi/session-hold"

profile_busy() {
  dir=$1
  lock=$dir/SingletonLock
  [ -L "$lock" ] || return 1
  target=$(readlink "$lock" 2>/dev/null) || return 1
  host=${target%-*}
  pid=${target##*-}
  me=$(hostname 2>/dev/null || uname -n)
  [ "$host" = "$me" ] || return 1
  case $pid in
    ''|*[!0-9]*) return 1 ;;
  esac
  [ "$pid" = "$$" ] && return 1
  kill -0 "$pid" 2>/dev/null
}

manifest="$state/$child.manifest"
if [ -f "$manifest" ]; then
  tab=$(printf '\t')
  busy_root=
  while IFS= read -r line || [ -n "$line" ]; do
    dest=${line%%"$tab"*}
    [ -n "$dest" ] || continue
    udata=$(dirname "$(dirname "$dest")")
    if profile_busy "$udata"; then
      busy_root=$udata
      break
    fi
  done < "$manifest"
  if [ -n "$busy_root" ]; then
    echo "qi: leaving session files aside because another browser has $busy_root" >&2
  else
    restore_ok=1
    while IFS= read -r line || [ -n "$line" ]; do
      dest=${line%%"$tab"*}
      src=${line#*"$tab"}
      [ -n "$dest" ] && [ -n "$src" ] && [ -e "$src" ] || continue
      rm -rf "$dest"
      if mv "$src" "$dest"; then
        hold_dir=$(dirname "$src")
        rmdir "$hold_dir" 2>/dev/null || true
      else
        restore_ok=0
        echo "qi: couldn't put back $dest" >&2
      fi
    done < "$manifest"
    if [ "$restore_ok" -eq 1 ]; then
      rm -f "$manifest"
    fi
  fi
fi

prefs="$state/$child.prefs"
if [ -f "$prefs" ]; then
  "$root/qi" --apply-startup-prefs="$prefs" ||
    echo "qi: couldn't restore the startup setting" >&2
fi
exit "$rc"
