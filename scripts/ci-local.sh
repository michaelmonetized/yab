#!/usr/bin/env bash
# Local CI verification suite for Qi (michaelmonetized/yab, omarchy/).
# Headless, OOM-safe (5 GB RAM / zram), R2 fail-closed (zero GitHub Actions,
# zero CEF network downloads, zero ~/.local/lib/qi mutations).
#
# Recommended invocation (handles /tmp/fleet-ci-heavy.lock, RAM/swap guard,
# cgroup v2 ceiling, and logging):
#   FLEET_CI_STRICT=1 ~/Projects/fleet-ci/run-ci.sh --no-pull ~/Projects/yab
#
# Standalone invocation should serialize heavy C++ builds externally (do NOT
# self-lock inside this script, or run-ci.sh would deadlock):
#   flock -o -w 600 /tmp/fleet-ci-heavy.lock nice -n 10 bash scripts/ci-local.sh
# Scrub any inherited exported shell functions (BASH_FUNC_*) and hostile shell
# options BEFORE enabling strict mode or invoking builtins/binaries so callers
# cannot shadow set, unset, builtin, command, compgen, read, true, :, shopt,
# export, exec, break, env, find, bash, sh, git, python3, bun, node, cmake,
# make, c++, pkg-config, readelf, nm, jq, or gitleaks — even under simultaneous
# shadowing, TMOUT, hostile SHELLOPTS/BASHOPTS, or POSIXLY_CORRECT smuggling.
POSIXLY_CORRECT=1
unset -f -- unset builtin command compgen read set true : shopt export exec break 2>/dev/null || :
set +o posix +o errexit +o nounset +o pipefail +o allexport +o noclobber +o noglob +o keyword +o xtrace +o verbose +o monitor +o errtrace +o functrace +o physical +o histexpand
builtin export -n -- SHELLOPTS BASHOPTS 2>/dev/null || builtin true
builtin unset -v -- POSIXLY_CORRECT TMOUT BASH_COMPAT PS4 GLOBIGNORE FUNCNEST EXECIGNORE _fleet_ci_fd0 _fleet_ci_fd1 _fleet_ci_fd2 _fleet_ci_fd2_closed _fleet_ci_fn _fleet_ci_env _fleet_ci_env_bin
builtin shopt -u inherit_errexit nocasematch nocaseglob nullglob failglob dotglob extglob globstar localvar_inherit localvar_unset lastpipe xpg_echo expand_aliases execfail extdebug cdable_vars assoc_expand_once array_expand_once varredir_close bash_source_fullpath compat31 compat32 compat40 compat41 compat42 compat43 compat44 2>/dev/null || builtin true
# Track whether FD 2 started closed (or Bash 5.3 opened the script file O_RDONLY
# onto a closed FD 2) so BASH_XTRACEFD restore and procsub teardown never leave
# an O_RDONLY script or pipe descriptor attached to FD 2.
_fleet_ci_fd2_closed=0
if ! { builtin true 9>&2; }; then
  _fleet_ci_fd2_closed=1
elif [[ -r /proc/self/fdinfo/2 ]]; then
  while IFS=$' \t' builtin read -r _fleet_ci_fn _fleet_ci_env _fleet_ci_env_bin; do
    if [[ "$_fleet_ci_fn" == "flags:" ]]; then
      case "$_fleet_ci_env" in
        ''|*[!0-7]*) ;;
        *) if (( (8#"$_fleet_ci_env" & 3) == 0 )); then _fleet_ci_fd2_closed=1; fi ;;
      esac
      builtin break
    fi
  done < /proc/self/fdinfo/2
  builtin unset -v -- _fleet_ci_fn _fleet_ci_env _fleet_ci_env_bin
fi
# Bash 5.3 closes the descriptor named by BASH_XTRACEFD when unset; preserve
# any open standard FDs (0/1/2) via plain `exec` (never `builtin exec`, which
# does not persist {var} redirections) and leave closed FDs closed.
if [[ -n "${BASH_XTRACEFD+x}" ]]; then
  _fleet_ci_fd0="" _fleet_ci_fd1="" _fleet_ci_fd2=""
  if { builtin true 9<&0; } 2>/dev/null; then exec {_fleet_ci_fd0}<&0; fi
  if { builtin true 9>&1; } 2>/dev/null; then exec {_fleet_ci_fd1}>&1; fi
  if (( _fleet_ci_fd2_closed == 0 )) && { builtin true 9>&2; }; then exec {_fleet_ci_fd2}>&2; fi
  builtin unset -v -- BASH_XTRACEFD
  if [[ -n "$_fleet_ci_fd0" ]]; then exec 0<&"$_fleet_ci_fd0" {_fleet_ci_fd0}<&-; fi
  if [[ -n "$_fleet_ci_fd1" ]]; then exec 1>&"$_fleet_ci_fd1" {_fleet_ci_fd1}>&-; fi
  if [[ -n "$_fleet_ci_fd2" ]]; then exec 2>&"$_fleet_ci_fd2" {_fleet_ci_fd2}>&-; fi
  builtin unset -v -- _fleet_ci_fd0 _fleet_ci_fd1 _fleet_ci_fd2
fi
while IFS= builtin read -r _fleet_ci_fn; do
  if [[ -n "$_fleet_ci_fn" ]]; then
    builtin unset -f -- "$_fleet_ci_fn"
  fi
done < <(builtin compgen -A function || builtin true)
builtin wait "$!" 2>/dev/null || builtin true
builtin unset -v -- _fleet_ci_fn
builtin export -n -- IFS 2>/dev/null || builtin true
IFS=$' \t\n'
builtin set -euo pipefail
_fleet_ci_env_bin=""
if [[ -f /usr/bin/env && -x /usr/bin/env ]]; then
  _fleet_ci_env_bin="/usr/bin/env"
elif [[ -f /bin/env && -x /bin/env ]]; then
  _fleet_ci_env_bin="/bin/env"
else
  _fleet_ci_env_bin="$(builtin type -P -- env 2>/dev/null || builtin true)"
  if [[ -z "$_fleet_ci_env_bin" || "$_fleet_ci_env_bin" != /* || ! -f "$_fleet_ci_env_bin" || ! -x "$_fleet_ci_env_bin" ]]; then
    builtin printf 'ERROR [ci-local]: required env binary not found for residual BASH_FUNC_* check\n' >&2 || builtin true
    builtin exit 1
  fi
fi
while IFS= builtin read -r -d '' _fleet_ci_env || [[ -n "$_fleet_ci_env" ]]; do
  if [[ "${_fleet_ci_env%%=*}" == BASH_FUNC_* ]]; then
    builtin printf 'ERROR [ci-local]: refusing residual BASH_FUNC_* environment variable: %s\n' "${_fleet_ci_env%%=*}" >&2 || builtin true
    builtin exit 1
  fi
done < <("$_fleet_ci_env_bin" -0)
builtin wait "$!"
if (( _fleet_ci_fd2_closed == 1 )); then
  exec 2>&-
fi
builtin unset -v -- _fleet_ci_env _fleet_ci_env_bin _fleet_ci_fn _fleet_ci_fd2_closed

# Capture optional job override before sanitizing ambient environment.
# Clear any caller-exported attribute first so it never leaks to child processes.
builtin unset -v -- RAW_CMAKE_JOBS
RAW_CMAKE_JOBS="${FLEET_CI_CMAKE_JOBS:-${CMAKE_BUILD_PARALLEL_LEVEL:-}}"

builtin unset -v -- CDPATH BASH_ENV ENV GLOBIGNORE FUNCNEST EXECIGNORE BASH_COMPAT \
  TAR_OPTIONS UNZIP UNZIPOPT GZIP BZIP BZIP2 XZ_OPT XZ_DEFAULTS \
  DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS \
  HYPRLAND_INSTANCE_SIGNATURE SWAYSOCK \
  LD_LIBRARY_PATH LD_PRELOAD APPDIR APPIMAGE OWD \
  GNOME_KEYRING_CONTROL XDG_CURRENT_DESKTOP XDG_SESSION_TYPE DESKTOP_SESSION \
  MISE_DATA_DIR MAKEFLAGS GNUMAKEFLAGS MFLAGS NINJA_STATUS \
  CC CXX CPP CFLAGS CXXFLAGS CPPFLAGS LDFLAGS LD AR NM RANLIB STRIP \
  CPATH C_INCLUDE_PATH CPLUS_INCLUDE_PATH LIBRARY_PATH \
  PKG_CONFIG \
  PREFIX NPROC TMP TEMP CI_TMPDIR CI_WORK BASE_TMP BASE_TMPDIR CLEANUP_DONE EMPTY_IGNORE \
  IN_GIT_REPO UPSTREAM_BASE UI_EXPECTED_FILES \
  CLI_STRICT STRICT env_strict \
  SCRIPT_SOURCE INVOKED_SCRIPT SCRIPT_PARENT INVOKED_PARENT \
  SCRIPT_DIR INVOKED_DIR SCRIPT_REPO_PARENT SCRIPT_REPO_DIR \
  SCRIPT_CANON INVOKED_CANON CMAKE_LISTS_CANON \
  CANON_HOME REAL_HOME REPO_DIR OMARCHY_CANON SCRIPTS_CANON \
  use_caller_tmp tmp_canon tmp_fs cache_dir cache_canon old_umask \
  _mk_dir _mk_rc _mk_canon _py_rc _active_repo stages_run \
  MEM_TOTAL_KB MEM_AVAIL_MB SWAP_FREE_MB CPU_COUNT MAX_JOBS BUILD_JOBS \
  READLINK_BIN PYTHON3_BIN ENV_BIN FIND_BIN MKTEMP_BIN DIRNAME_BIN STAT_BIN \
  GIT_BIN GITLEAKS_BIN BASH_BIN SH_BIN CMAKE_BIN MAKE_BIN CXX_BIN PKG_CONFIG_BIN \
  BUN_BIN NODE_BIN READELF_BIN NM_BIN JQ_BIN GREP_BIN WC_BIN NPROC_BIN \
  _fleet_ci_fd0 _fleet_ci_fd1 _fleet_ci_fd2 _fleet_ci_fd2_closed \
  _fleet_ci_fn _fleet_ci_env _fleet_ci_env_bin \
  _yab_ci_fd0 _yab_ci_fd1 _yab_ci_fd2 _yab_ci_fd2_closed \
  _yab_ci_fn _yab_ci_env _yab_ci_env_bin

# Dynamically scrub ambient GIT_*, GITLEAKS_*, PYTHON*, NODE_*, BUN_*, NPM_*,
# npm_*, CMAKE_*, CTEST_*, CCACHE_*, PKG_CONFIG_*, QI_*, and OMAWEB_* overrides
# so builds, tests, and secret scans never inherit host state.
for _ci_var in \
  "${!GIT_@}" "${!GITLEAKS_@}" "${!PYTHON@}" \
  "${!NODE_@}" "${!BUN_@}" "${!NPM_@}" "${!npm_@}" \
  "${!CMAKE_@}" "${!CTEST_@}" "${!CCACHE_@}" "${!PKG_CONFIG_@}" \
  "${!QI_@}" "${!OMAWEB_@}"; do
  builtin unset -v -- "$_ci_var"
done
builtin unset -v -- _ci_var

export PYTHONDONTWRITEBYTECODE=1

usage() {
  cat <<'USAGE'
Usage: scripts/ci-local.sh [options]

Run Qi's headless, OOM-safe, R2 fail-closed local CI verification suite:
  0. Fail-fast gitleaks override preflight & git/upstream-base verification
  1. Shell & WebUI build script syntax checks (bash -n, sh -n, node --check)
  2. WebUI TypeScript bundle build check (bun run omarchy/ui/build.mjs)
  3. Hermetic offline WebUI unit, security & bundle suite (bun test omarchy/ui/tests)
  4. Bounded incremental C++ build (qi-tests then qi; reuses warm omarchy/build,
     never runs fetch-cef.sh or make install) + ui/dist sync
  5. Omarchy unit, ELF D-Bus binding, qi.sh crash-recovery, and R2 ci-local suites
  6. Hermetic headless qi CLI E2E checks (--version, --theme, --list-profiles, --list-acps)
  7. Fail-closed R2 gitleaks secret scan (all fork history since pinned upstream import,
     staged changes, and O_NOFOLLOW-staged omarchy/+scripts/+working-tree files)

Options:
  --strict        Enforce strict mode (default behavior; kept for fleet uniformity)
  -h, --help      Show this help and exit

Environment overrides (pass through fleet-ci/run-ci.sh):
  FLEET_CI_REPO_DIR       Override target repository root (non-symlink)
  FLEET_CI_STRICT=1       Equivalent to --strict (0|1)
  FLEET_CI_CMAKE_JOBS     Requested parallel build jobs (clamped to <=2 on <=8 GiB hosts)
USAGE
}

die() {
  printf 'ERROR [ci-local]: %s\n' "$*" >&2 || true
  exit 1
}

die_usage() {
  printf 'ERROR [ci-local]: %s\n' "$*" >&2 || true
  exit 2
}

parse_bool_env() {
  local name="$1" raw="${2:-}" default_val="$3" out_var="$4"
  case "$raw" in
    "") printf -v "$out_var" '%s' "$default_val" ;;
    0) printf -v "$out_var" '%s' "0" ;;
    1) printf -v "$out_var" '%s' "1" ;;
    *) die "$name must be 0 or 1 (got '$raw')" ;;
  esac
}

normalize_safe_home() {
  local out_var="$1" h="${HOME:-}"
  while [[ "$h" == *"//"* ]]; do
    h="${h//\/\//\/}"
  done
  while [[ "$h" != "/" && "$h" == */ ]]; do
    h="${h%/}"
  done
  if [[ -n "$h" \
    && "$h" == /* \
    && "$h" != "/" \
    && "$h" != *:* \
    && "$h" != *$'\n'* \
    && "$h" != *$'\r'* \
    && "${h}/" != *"/./"* \
    && "${h}/" != *"/../"* \
    && ! -L "$h" \
    && -d "$h" ]]; then
    printf -v "$out_var" '%s' "$h"
    return 0
  fi
  return 1
}

bootstrap_path() {
  local new_path="" entry entry_norm rest home_clean=""
  local caller_valid=0
  local -a preferred=()
  local -a deferred_shims=()
  local -a home_deferred_shims=()
  if normalize_safe_home home_clean; then
    preferred=(
      "$home_clean/.local/bin"
      "$home_clean/.bun/bin"
      "$home_clean/.cargo/bin"
      "$home_clean/.local/share/pnpm"
    )
    for entry in \
      "$home_clean/.vite-plus/bin" \
      "$home_clean/.local/share/mise/shims" \
      "$home_clean/.asdf/shims"; do
      if [[ -d "$entry" ]]; then
        home_deferred_shims+=("$entry")
      fi
    done
  fi
  for entry in "${preferred[@]+"${preferred[@]}"}"; do
    if [[ -d "$entry" ]]; then
      case ":${new_path}:" in
        *":$entry:"*) ;;
        *) new_path="${new_path:+$new_path:}$entry" ;;
      esac
    fi
  done
  rest="${PATH:-}"
  if [[ -n "$rest" ]]; then
    rest="${rest}:"
    while [[ -n "$rest" ]]; do
      entry="${rest%%:*}"
      rest="${rest#*:}"
      # Drop empty, relative/CWD, CR/LF, root, or '/.'/'/..' entries so tools
      # never resolve from CWD or tainted PATH segments.
      [[ -n "$entry" && "$entry" == /* && "$entry" != *$'\n'* && "$entry" != *$'\r'* ]] || continue
      entry_norm="$entry"
      while [[ "$entry_norm" == *"//"* ]]; do
        entry_norm="${entry_norm//\/\//\/}"
      done
      while [[ "$entry_norm" != "/" && "$entry_norm" == */ ]]; do
        entry_norm="${entry_norm%/}"
      done
      [[ "$entry_norm" != "/" \
        && "${entry_norm}/" != *"/./"* \
        && "${entry_norm}/" != *"/../"* ]] || continue
      caller_valid=1
      case "$entry_norm" in
        */mise/shims|*/.asdf/shims|*/asdf/shims|*/.vite-plus/bin)
          deferred_shims+=("$entry_norm")
          continue
          ;;
      esac
      case ":${new_path}:" in
        *":$entry_norm:"*) ;;
        *) new_path="${new_path:+$new_path:}$entry_norm" ;;
      esac
    done
  fi
  # Only fall back to /usr/bin:/bin when caller supplied zero valid absolute PATH
  # entries, preserving explicit allowlist PATHs while preventing PATH="" (CWD)
  # or missing core tools (e.g. cat in --help). Append before deferred shims.
  if (( caller_valid == 0 )); then
    for entry in /usr/bin /bin; do
      case ":${new_path}:" in
        *":$entry:"*) ;;
        *) new_path="${new_path:+$new_path:}$entry" ;;
      esac
    done
  fi
  for entry in "${deferred_shims[@]+"${deferred_shims[@]}"}" "${home_deferred_shims[@]+"${home_deferred_shims[@]}"}"; do
    case ":${new_path}:" in
      *":$entry:"*) ;;
      *) new_path="${new_path:+$new_path:}$entry" ;;
    esac
  done
  export PATH="$new_path"
}

# Resolve an executable regular file (or symlink to one) on PATH using pure Bash.
# Rejects relative paths, CR/LF, root, '.'/'..' segments, non-executable files,
# directories, and FIFOs (without opening/hanging on FIFOs), skipping invalid
# leading entries to locate a valid executable later on PATH.
resolve_exec() {
  local name="$1" rest="${PATH:-}" d d_norm cand
  [[ -n "$name" && "$name" != */* && -n "$rest" ]] || return 1
  rest="${rest}:"
  while [[ -n "$rest" ]]; do
    d="${rest%%:*}"
    rest="${rest#*:}"
    [[ -n "$d" && "$d" == /* && "$d" != *$'\n'* && "$d" != *$'\r'* ]] || continue
    d_norm="$d"
    while [[ "$d_norm" == *"//"* ]]; do
      d_norm="${d_norm//\/\//\/}"
    done
    while [[ "$d_norm" != "/" && "$d_norm" == */ ]]; do
      d_norm="${d_norm%/}"
    done
    [[ "$d_norm" != "/" \
      && "${d_norm}/" != *"/./"* \
      && "${d_norm}/" != *"/../"* ]] || continue
    cand="$d_norm/$name"
    if [[ -f "$cand" && -x "$cand" ]]; then
      printf '%s' "$cand"
      return 0
    fi
  done
  return 1
}

READLINK_BIN=""
_init_readlink_bin() {
  READLINK_BIN=""
  if [[ -f /usr/bin/readlink && -x /usr/bin/readlink ]]; then
    READLINK_BIN="/usr/bin/readlink"
    return 0
  elif [[ -f /bin/readlink && -x /bin/readlink ]]; then
    READLINK_BIN="/bin/readlink"
    return 0
  fi
  local rest="${PATH:-}" d d_norm cand
  [[ -n "$rest" ]] || return 0
  rest="${rest}:"
  while [[ -n "$rest" ]]; do
    d="${rest%%:*}"
    rest="${rest#*:}"
    [[ -n "$d" && "$d" == /* && "$d" != *$'\n'* && "$d" != *$'\r'* ]] || continue
    d_norm="$d"
    while [[ "$d_norm" == *"//"* ]]; do
      d_norm="${d_norm//\/\//\/}"
    done
    while [[ "$d_norm" != "/" && "$d_norm" == */ ]]; do
      d_norm="${d_norm%/}"
    done
    [[ "$d_norm" != "/" \
      && "${d_norm}/" != *"/./"* \
      && "${d_norm}/" != *"/../"* ]] || continue
    case "$d_norm" in
      */mise/shims|*/.asdf/shims|*/asdf/shims|*/.vite-plus/bin) continue ;;
    esac
    cand="$d_norm/readlink"
    if [[ -f "$cand" && -x "$cand" && ! -L "$cand" ]]; then
      READLINK_BIN="$cand"
      return 0
    fi
  done
  return 0
}

is_valid_nonshim_bin() {
  local p="$1" p_norm="" resolved=""
  [[ -n "$p" && "$p" == /* && "$p" != *$'\n'* && "$p" != *$'\r'* && -f "$p" && -x "$p" ]] || return 1
  p_norm="$p"
  while [[ "$p_norm" == *"//"* ]]; do
    p_norm="${p_norm//\/\//\/}"
  done
  [[ "${p_norm}/" != *"/./"* && "${p_norm}/" != *"/../"* ]] || return 1
  case "$p_norm" in
    */mise/shims/*|*/.asdf/shims/*|*/asdf/shims/*|*/.vite-plus/bin/*) return 1 ;;
  esac
  if [[ -n "$READLINK_BIN" ]]; then
    resolved="$("$READLINK_BIN" -f -- "$p" 2>/dev/null || true)"
    [[ -n "$resolved" && "$resolved" == /* && "$resolved" != *$'\n'* && "$resolved" != *$'\r'* && -f "$resolved" && -x "$resolved" ]] || return 1
    case "$resolved" in
      */mise/shims/*|*/.asdf/shims/*|*/asdf/shims/*|*/.vite-plus/bin/*) return 1 ;;
    esac
    case "${resolved##*/}" in
      mise|asdf|vp) return 1 ;;
    esac
  else
    [[ ! -L "$p" ]] || return 1
  fi
  return 0
}

resolve_nonshim() {
  local name="$1" rest="${PATH:-}" d d_norm cand
  [[ -n "$name" && "$name" != */* && -n "$rest" ]] || return 1
  rest="${rest}:"
  while [[ -n "$rest" ]]; do
    d="${rest%%:*}"
    rest="${rest#*:}"
    [[ -n "$d" && "$d" == /* && "$d" != *$'\n'* && "$d" != *$'\r'* ]] || continue
    d_norm="$d"
    while [[ "$d_norm" == *"//"* ]]; do
      d_norm="${d_norm//\/\//\/}"
    done
    while [[ "$d_norm" != "/" && "$d_norm" == */ ]]; do
      d_norm="${d_norm%/}"
    done
    [[ "$d_norm" != "/" \
      && "${d_norm}/" != *"/./"* \
      && "${d_norm}/" != *"/../"* ]] || continue
    case "$d_norm" in
      */mise/shims|*/.asdf/shims|*/asdf/shims|*/.vite-plus/bin) continue ;;
    esac
    cand="$d_norm/$name"
    if is_valid_nonshim_bin "$cand"; then
      printf '%s' "$cand"
      return 0
    fi
  done
  return 1
}

resolve_python3() {
  PYTHON3_BIN="$(resolve_nonshim python3)" \
    || die "Required non-shim tool not found on PATH: python3"
}

resolve_gitleaks() {
  resolve_nonshim gitleaks
}

mem_field_kb() {
  local key="$1" k="" v="" _rest=""
  if [[ -r /proc/meminfo ]]; then
    while IFS=$' \t' read -r k v _rest || [[ -n "$k" ]]; do
      if [[ "$k" == "${key}:" && "$v" =~ ^[0-9]+$ ]]; then
        printf '%d\n' "$((10#$v))"
        return 0
      fi
    done < /proc/meminfo
  fi
  printf '0\n'
}

# Sanitize PATH (drop relative/CWD/CR/LF entries, defer shims, guard colon/CR/LF/
# dot/'//'/symlink HOME) before invoking any external binary such as cat (in usage).
bootstrap_path

# Parse CLI args before validating ambient env vars so --help always exits 0.
CLI_STRICT=0
while (( $# > 0 )); do
  case "$1" in
    --strict) CLI_STRICT=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) die_usage "Unknown option: $1 (use --help for usage)" ;;
  esac
done

env_strict=0
parse_bool_env "FLEET_CI_STRICT" "${FLEET_CI_STRICT:-}" 0 env_strict
STRICT=0
if (( CLI_STRICT == 1 || env_strict == 1 )); then
  STRICT=1
fi

if [[ -n "$RAW_CMAKE_JOBS" ]]; then
  [[ "$RAW_CMAKE_JOBS" =~ ^[1-9][0-9]*$ ]] \
    || die "FLEET_CI_CMAKE_JOBS / CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer (got '$RAW_CMAKE_JOBS')"
fi

# Unified cleanup traps initialized before creating any temporary directories.
# NEVER delete caller's TMPDIR (fleet-ci/run-ci.sh stores output.fifo and
# watchdog.triggered inside caller TMPDIR).
CI_TMPDIR=""
CI_WORK=""
BASE_TMPDIR=""
CLEANUP_DONE=0
FIND_BIN=""
safe_rm_dir() {
  local d="$1"
  if [[ -n "$d" && "$d" == /* && "$d" != "/" && ! -L "$d" && -d "$d" ]]; then
    "${FIND_BIN:-/usr/bin/find}" "$d" -type d ! -perm -u+rwx -exec chmod u+rwx -- {} + 2>/dev/null || true
    rm -rf -- "$d"
  fi
}
cleanup() {
  local rc=$?
  trap '' INT TERM HUP
  set +e
  if (( CLEANUP_DONE == 1 )); then
    return "$rc"
  fi
  CLEANUP_DONE=1
  safe_rm_dir "${CI_WORK:-}"
  safe_rm_dir "${CI_TMPDIR:-}"
  return "$rc"
}
on_signal() {
  local sig_rc="$1"
  trap '' INT TERM HUP
  set +e
  cleanup
  exit "$sig_rc"
}
trap cleanup EXIT
trap 'on_signal 130' INT
trap 'on_signal 143' TERM
trap 'on_signal 129' HUP

PYTHON3_BIN=""
ENV_BIN=""
MKTEMP_BIN=""
DIRNAME_BIN=""
STAT_BIN=""
GIT_BIN=""
GITLEAKS_BIN=""
BASH_BIN=""
SH_BIN=""
CMAKE_BIN=""
MAKE_BIN=""
CXX_BIN=""
PKG_CONFIG_BIN=""
BUN_BIN=""
NODE_BIN=""
READELF_BIN=""
NM_BIN=""
JQ_BIN=""
GREP_BIN=""
WC_BIN=""
NPROC_BIN=""

_init_readlink_bin
resolve_python3

if [[ -f /usr/bin/env && -x /usr/bin/env ]]; then
  ENV_BIN="/usr/bin/env"
elif [[ -f /bin/env && -x /bin/env ]]; then
  ENV_BIN="/bin/env"
elif ENV_BIN="$(resolve_nonshim env)"; then
  :
else
  die "Required tool not found on PATH: env"
fi

FIND_BIN="$(resolve_nonshim find)" || die "Required tool not found on PATH: find"
MKTEMP_BIN="$(resolve_nonshim mktemp)" || die "Required tool not found on PATH: mktemp"
DIRNAME_BIN="$(resolve_nonshim dirname)" || die "Required tool not found on PATH: dirname"
STAT_BIN="$(resolve_nonshim stat || true)"

# Validate regular non-symlink file paths via Python (trailing-slash, dot/dotdot
# symlink-traversal, and newline safe; uses direct os.write(2, ...) +
# warnings.showwarning direct-FD-2 hook so Bash 5.3 $(...) O_RDONLY FD 2 or
# broken-pipe stderr never triggers CPython exit 120).
validate_file_py() {
  local raw="$1" label="$2"
  "$PYTHON3_BIN" -I -B - "$raw" "$label" <<'PY'
import os
import stat
import sys
import warnings


def err_write(msg):
    try:
        view = memoryview(msg.encode("utf-8", "replace"))
        while view:
            n = os.write(2, view)
            if n <= 0:
                break
            view = view[n:]
    except OSError:
        pass


_orig_showwarning = warnings.showwarning


def _showwarning(message, category, filename, lineno, file=None, line=None):
    if file is None:
        err_write(warnings.formatwarning(message, category, filename, lineno, line))
    else:
        _orig_showwarning(message, category, filename, lineno, file=file, line=line)


warnings.showwarning = _showwarning


def fail(msg):
    err_write(f"ERROR [ci-local]: {msg}\n")
    sys.exit(1)


raw, label = sys.argv[1], sys.argv[2]
if not raw:
    fail(f"{label} is empty")
if "\n" in raw or "\r" in raw:
    fail(f"refusing newline in {label}")
if raw.endswith("/"):
    fail(f"refusing trailing slash in file {label}: {raw}")
parts = [p for p in raw.split("/") if p]
if os.path.isabs(raw):
    if "." in parts:
        fail(f"refusing '.' component in {label}: {raw}")
    if ".." in parts:
        fail(f"refusing '..' component in {label}: {raw}")
else:
    check_dot = parts[1:] if parts and parts[0] == "." else parts
    if "." in check_dot:
        fail(f"refusing '.' component in {label}: {raw}")
    seen_non_dotdot = False
    for part in check_dot:
        if part == "..":
            if seen_non_dotdot:
                fail(f"refusing '..' component in {label}: {raw}")
        else:
            seen_non_dotdot = True
try:
    st = os.lstat(raw)
except OSError as exc:
    fail(f"missing or inaccessible {label}: {raw} ({exc})")
if stat.S_ISLNK(st.st_mode):
    fail(f"refusing symlinked {label}: {raw}")
if not stat.S_ISREG(st.st_mode):
    fail(f"{label} is not a regular file: {raw}")
try:
    canon = os.path.realpath(raw, strict=True)
except OSError as exc:
    fail(f"failed to canonicalize {label}: {raw} ({exc})")
if "\n" in canon or "\r" in canon or canon == "/":
    fail(f"refusing invalid canonical {label}")
sys.stdout.write(canon)
PY
}

# Validate directory paths via Python (trailing-slash, lstat('/sym/.'), '..'
# symlink-traversal, newline, writability, and ancestor-symlink safe; uses direct
# os.write(2, ...) + warnings.showwarning direct-FD-2 hook so Bash 5.3 $(...)
# O_RDONLY FD 2 or broken-pipe stderr never triggers CPython exit 120).
# mode=tmpdir: absolute, non-'/', no '.'/'..', zero symlink components anywhere, writable existing dir.
# mode=absdir: absolute, non-'/', no '.'/'..', non-symlink existing dir, canonical != '/'.
# mode=dir:    non-empty, non-'/', no '.' or non-leading '..' symlink bypass, target non-symlink existing dir, canonical != '/'.
validate_dir_py() {
  local mode="$1" raw="$2" label="$3"
  "$PYTHON3_BIN" -I -B - "$mode" "$raw" "$label" <<'PY'
import os
import stat
import sys
import warnings


def err_write(msg):
    try:
        view = memoryview(msg.encode("utf-8", "replace"))
        while view:
            n = os.write(2, view)
            if n <= 0:
                break
            view = view[n:]
    except OSError:
        pass


_orig_showwarning = warnings.showwarning


def _showwarning(message, category, filename, lineno, file=None, line=None):
    if file is None:
        err_write(warnings.formatwarning(message, category, filename, lineno, line))
    else:
        _orig_showwarning(message, category, filename, lineno, file=file, line=line)


warnings.showwarning = _showwarning


def fail(msg):
    err_write(f"ERROR [ci-local]: {msg}\n")
    sys.exit(1)


mode, raw, label = sys.argv[1], sys.argv[2], sys.argv[3]
if not raw:
    fail(f"{label} is empty")
if "\n" in raw or "\r" in raw:
    fail(f"refusing newline in {label}")

trimmed = raw.rstrip("/") or "/"
if trimmed == "/":
    fail(f"refusing root directory as {label}")

if mode == "tmpdir":
    if not os.path.isabs(trimmed):
        fail(f"{label} must be an absolute path: {raw}")
    parts = [p for p in trimmed.split("/") if p]
    if "." in parts:
        fail(f"refusing '.' component in {label}: {raw}")
    if ".." in parts:
        fail(f"refusing '..' component in {label}: {raw}")
    cur = ""
    st = None
    for part in parts:
        cur = f"{cur}/{part}"
        try:
            st = os.lstat(cur)
        except OSError as exc:
            fail(f"{label} path inaccessible ({cur}): {exc}")
        if stat.S_ISLNK(st.st_mode):
            fail(f"refusing symlinked {label} or symlink component: {raw} ({cur})")
    if st is None or not stat.S_ISDIR(st.st_mode):
        fail(f"{label} is not a directory: {raw}")
    try:
        canon = os.path.realpath(trimmed, strict=True)
    except OSError as exc:
        fail(f"failed to canonicalize {label}: {raw} ({exc})")
    norm = os.path.normpath(trimmed)
    if "\n" in canon or "\r" in canon:
        fail(f"refusing newline in canonical {label}")
    if canon != norm or canon == "/":
        fail(f"refusing {label} resolving through symlink or root: {raw} -> {canon}")
    if not os.access(canon, os.R_OK | os.W_OK | os.X_OK):
        fail(f"{label} is not readable/writable/searchable: {raw}")
    sys.stdout.write(canon)
elif mode in ("absdir", "dir"):
    parts = [p for p in trimmed.split("/") if p]
    if mode == "absdir":
        if not os.path.isabs(trimmed):
            fail(f"{label} must be an absolute path: {raw}")
        if "." in parts:
            fail(f"refusing '.' component in {label}: {raw}")
        if ".." in parts:
            fail(f"refusing '..' component in {label}: {raw}")
    else:
        if os.path.isabs(trimmed):
            if "." in parts:
                fail(f"refusing '.' component in {label}: {raw}")
            if ".." in parts:
                fail(f"refusing '..' component in {label}: {raw}")
        elif trimmed != ".":
            check_parts = parts[1:] if parts and parts[0] == "." else parts
            if "." in check_parts:
                fail(f"refusing '.' component in {label}: {raw}")
            seen_non_dotdot = False
            for part in check_parts:
                if part == "..":
                    if seen_non_dotdot:
                        fail(f"refusing '..' component in {label}: {raw}")
                else:
                    seen_non_dotdot = True
    try:
        st = os.lstat(trimmed)
    except OSError as exc:
        fail(f"{label} does not exist: {raw} ({exc})")
    if stat.S_ISLNK(st.st_mode):
        fail(f"refusing symlink {label}: {raw}")
    if not stat.S_ISDIR(st.st_mode):
        fail(f"{label} is not a directory: {raw}")
    try:
        canon = os.path.realpath(trimmed, strict=True)
    except OSError as exc:
        fail(f"failed to canonicalize {label}: {raw} ({exc})")
    if "\n" in canon or "\r" in canon:
        fail(f"refusing newline in canonical {label}")
    if canon == "/":
        fail(f"refusing root directory as {label}")
    sys.stdout.write(canon)
else:
    fail(f"unknown validation mode: {mode}")
PY
}

# Guard against symlinked script or parent directory (including Bash 5.3
# BASHOPTS=bash_source_fullpath, which pre-dereferences BASH_SOURCE[0] while $0
# retains the un-dereferenced invoked path).
SCRIPT_SOURCE="${BASH_SOURCE[0]:-}"
_py_rc=0
SCRIPT_CANON="$(validate_file_py "$SCRIPT_SOURCE" "script path")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"
SCRIPT_PARENT="$("$DIRNAME_BIN" -- "$SCRIPT_SOURCE")"
_py_rc=0
SCRIPT_DIR="$(validate_dir_py dir "$SCRIPT_PARENT" "script directory")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"

INVOKED_SCRIPT="${0:-}"
_py_rc=0
INVOKED_CANON="$(validate_file_py "$INVOKED_SCRIPT" "invoked script path")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"
INVOKED_PARENT="$("$DIRNAME_BIN" -- "$INVOKED_SCRIPT")"
_py_rc=0
INVOKED_DIR="$(validate_dir_py dir "$INVOKED_PARENT" "invoked script directory")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"
[[ "$INVOKED_DIR" == "$SCRIPT_DIR" ]] \
  || die "Invoked script directory ($INVOKED_DIR) does not match script directory ($SCRIPT_DIR)"
[[ "$INVOKED_CANON" == "$SCRIPT_CANON" ]] \
  || die "Invoked script ($INVOKED_CANON) does not match script path ($SCRIPT_CANON)"

SCRIPT_REPO_PARENT="$("$DIRNAME_BIN" -- "$SCRIPT_DIR")"
_py_rc=0
SCRIPT_REPO_DIR="$(validate_dir_py dir "$SCRIPT_REPO_PARENT" "script repository directory")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"

if [[ -n "${FLEET_CI_REPO_DIR:-}" ]]; then
  _py_rc=0
  REPO_DIR="$(validate_dir_py dir "$FLEET_CI_REPO_DIR" "FLEET_CI_REPO_DIR")" || _py_rc=$?
  (( _py_rc == 0 )) || exit "$_py_rc"
else
  REPO_DIR="$SCRIPT_REPO_DIR"
fi

_active_repo="${_YAB_CI_ACTIVE_REPO:-}"
while [[ "$_active_repo" == *"//"* ]]; do
  _active_repo="${_active_repo//\/\//\/}"
done
while [[ "$_active_repo" != "/" && "$_active_repo" == */ ]]; do
  _active_repo="${_active_repo%/}"
done
if [[ -n "$_active_repo" && "$_active_repo" == "$REPO_DIR" ]]; then
  die "Refusing nested recursive invocation on $REPO_DIR"
fi
builtin unset -v -- _active_repo
export _YAB_CI_ACTIVE_REPO="$REPO_DIR"

_py_rc=0
CANON_HOME="$(validate_dir_py absdir "${HOME:-}" "HOME")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"
REAL_HOME="$CANON_HOME"

# Validate caller TMPDIR BEFORE changing directory. Fail closed on invalid,
# symlinked, ancestor-symlinked, relative, '.'/'..', '/', unwritable, or in-repo TMPDIR.
# Adopt caller TMPDIR directly (without deleting it on exit) only when it is
# disk-backed inside canonical $HOME; otherwise upgrade cleanly to a private
# 0700 dir under $CANON_HOME/.cache to stay off RAM-backed /tmp tmpfs.
use_caller_tmp=0
BASE_TMPDIR=""
if [[ -n "${TMPDIR:-}" ]]; then
  _py_rc=0
  tmp_canon="$(validate_dir_py tmpdir "$TMPDIR" "TMPDIR")" || _py_rc=$?
  (( _py_rc == 0 )) || exit "$_py_rc"
  if [[ "$tmp_canon" == "$REPO_DIR" || "$tmp_canon" == "$REPO_DIR/"* ]]; then
    die "Refusing TMPDIR inside repository directory: $tmp_canon (repo: $REPO_DIR)"
  fi
  if [[ "$tmp_canon" == "$CANON_HOME/"* ]]; then
    tmp_fs=""
    if [[ -n "$STAT_BIN" ]]; then
      tmp_fs="$(LC_ALL=C "$STAT_BIN" -f -c '%T' -- "$tmp_canon" 2>/dev/null || true)"
    fi
    if [[ -n "$tmp_fs" && "$tmp_fs" != "tmpfs" && "$tmp_fs" != "ramfs" ]]; then
      BASE_TMPDIR="$tmp_canon"
      use_caller_tmp=1
    fi
  fi
fi
if (( use_caller_tmp == 0 )); then
  cache_dir="$CANON_HOME/.cache"
  if [[ "$cache_dir" == "$REPO_DIR" || "$cache_dir" == "$REPO_DIR/"* ]]; then
    die "Refusing cache directory inside repository directory: $cache_dir"
  fi
  [[ ! -L "$cache_dir" ]] || die "Refusing symlinked cache directory: $cache_dir"
  if [[ -e "$cache_dir" && ! -d "$cache_dir" ]]; then
    die "Cache path exists and is not a directory: $cache_dir"
  fi
  mkdir -p -- "$cache_dir"
  _py_rc=0
  cache_canon="$(validate_dir_py tmpdir "$cache_dir" "cache directory")" || _py_rc=$?
  (( _py_rc == 0 )) || exit "$_py_rc"
  if [[ "$cache_canon" == "$REPO_DIR" || "$cache_canon" == "$REPO_DIR/"* ]]; then
    die "Refusing cache directory inside repository directory: $cache_canon"
  fi
  old_umask="$(umask)"
  umask 077
  _mk_rc=0
  _mk_dir="$("$MKTEMP_BIN" -d -- "$cache_canon/yab-ci.XXXXXX")" || _mk_rc=$?
  umask "$old_umask"
  if (( _mk_rc != 0 )) \
    || [[ -z "$_mk_dir" \
    || "$_mk_dir" == *$'\n'* \
    || "$_mk_dir" == *$'\r'* \
    || "$_mk_dir" != "$cache_canon/yab-ci."?* \
    || "${_mk_dir#"$cache_canon/"}" == */* \
    || "$_mk_dir" == "/" \
    || ! -d "$_mk_dir" \
    || -L "$_mk_dir" ]]; then
    die "Failed to create private temporary directory"
  fi
  _py_rc=0
  _mk_canon="$(validate_dir_py tmpdir "$_mk_dir" "temporary directory")" || _py_rc=$?
  (( _py_rc == 0 )) || exit "$_py_rc"
  [[ "$_mk_canon" == "$_mk_dir" ]] || die "Failed to validate private temporary directory: $_mk_dir"
  if [[ "$_mk_dir" == "$REPO_DIR" || "$_mk_dir" == "$REPO_DIR/"* || "$REPO_DIR" == "$_mk_dir/"* ]]; then
    die "Refusing TMPDIR overlapping repository directory: $_mk_dir (repo: $REPO_DIR)"
  fi
  CI_TMPDIR="$_mk_dir"
  builtin unset -v -- _mk_dir _mk_rc _mk_canon _py_rc
  BASE_TMPDIR="$CI_TMPDIR"
fi
if [[ "$BASE_TMPDIR" == "$REPO_DIR" || "$BASE_TMPDIR" == "$REPO_DIR/"* ]]; then
  die "Refusing TMPDIR inside repository directory: $BASE_TMPDIR (repo: $REPO_DIR)"
fi

old_umask="$(umask)"
umask 077
_mk_rc=0
_mk_dir="$("$MKTEMP_BIN" -d -- "$BASE_TMPDIR/yab-work.XXXXXX")" || _mk_rc=$?
if (( _mk_rc != 0 )) \
  || [[ -z "$_mk_dir" \
  || "$_mk_dir" == *$'\n'* \
  || "$_mk_dir" == *$'\r'* \
  || "$_mk_dir" != "$BASE_TMPDIR/yab-work."?* \
  || "${_mk_dir#"$BASE_TMPDIR/"}" == */* \
  || "$_mk_dir" == "/" \
  || ! -d "$_mk_dir" \
  || -L "$_mk_dir" ]]; then
  umask "$old_umask"
  die "Failed to create private CI work directory"
fi
_py_rc=0
_mk_canon="$(validate_dir_py tmpdir "$_mk_dir" "CI work directory")" || _py_rc=$?
if (( _py_rc != 0 )); then
  umask "$old_umask"
  exit "$_py_rc"
fi
if [[ "$_mk_canon" != "$_mk_dir" ]]; then
  umask "$old_umask"
  die "Failed to validate private CI work directory: $_mk_dir"
fi
if [[ "$_mk_dir" == "$REPO_DIR" || "$_mk_dir" == "$REPO_DIR/"* || "$REPO_DIR" == "$_mk_dir/"* ]]; then
  umask "$old_umask"
  die "Refusing CI work directory overlapping repository directory: $_mk_dir (repo: $REPO_DIR)"
fi
CI_WORK="$_mk_dir"
builtin unset -v -- _mk_dir _mk_rc _mk_canon _py_rc
mkdir -p -m 700 -- \
  "$CI_WORK/tmp" \
  "$CI_WORK/wt-scan" \
  "$CI_WORK/bun-cache" \
  "$CI_WORK/bun-home/.config" \
  "$CI_WORK/bun-home/.local/share" \
  "$CI_WORK/bun-home/.local/state" \
  "$CI_WORK/e2e-home"
EMPTY_IGNORE="$CI_WORK/empty.gitleaksignore"
: > "$EMPTY_IGNORE"
chmod 600 -- "$EMPTY_IGNORE"
umask "$old_umask"

export TMPDIR="$CI_WORK/tmp"
export TMP="$CI_WORK/tmp"
export TEMP="$CI_WORK/tmp"

cd -- "$REPO_DIR"

_py_rc=0
OMARCHY_CANON="$(validate_dir_py dir "$REPO_DIR/omarchy" "omarchy directory")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"
[[ "$OMARCHY_CANON" == "$REPO_DIR/omarchy" ]] \
  || die "omarchy directory resolved outside repo root: $OMARCHY_CANON"
_py_rc=0
SCRIPTS_CANON="$(validate_dir_py dir "$REPO_DIR/scripts" "scripts directory")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"
[[ "$SCRIPTS_CANON" == "$REPO_DIR/scripts" ]] \
  || die "scripts directory resolved outside repo root: $SCRIPTS_CANON"
_py_rc=0
CMAKE_LISTS_CANON="$(validate_file_py "$REPO_DIR/omarchy/CMakeLists.txt" "omarchy/CMakeLists.txt")" || _py_rc=$?
(( _py_rc == 0 )) || exit "$_py_rc"
[[ "$CMAKE_LISTS_CANON" == "$REPO_DIR/omarchy/CMakeLists.txt" ]] \
  || die "omarchy/CMakeLists.txt resolved outside repo root: $CMAKE_LISTS_CANON"
builtin unset -v -- _py_rc

validate_third_party_parent() {
  local required="${1:-0}"
  local tp="$REPO_DIR/omarchy/third_party"
  if [[ -e "$tp" || -L "$tp" ]]; then
    local tp_canon _py_rc=0
    tp_canon="$(validate_dir_py dir "$tp" "omarchy/third_party directory")" || _py_rc=$?
    (( _py_rc == 0 )) || return "$_py_rc"
    [[ "$tp_canon" == "$tp" ]] \
      || die "omarchy/third_party resolved outside repo root: $tp_canon"
  elif (( required == 1 )); then
    die "CEF SDK parent directory missing: $tp (run omarchy/fetch-cef.sh manually)"
  fi
}

# Pinned upstream Yab initial import commit (Serafim Korablev | Yab: first public source)
# contains 11 upstream Swift/Kotlin/sync-vector test-vector hits; all fork commits and all
# omarchy/+scripts/+working-tree files must be 100% clean with zero .gitleaks.toml bypasses.
readonly UPSTREAM_BASE="679760940650229bd08f1304bdc4fb2f5070315f"

stages_run=0
run_stage() {
  local label="$1"
  shift
  local start_s="$SECONDS"
  printf '\n=== [ci-local] %s ===\n' "$label"
  "$@"
  local elapsed=$((SECONDS - start_s))
  stages_run=$((stages_run + 1))
  printf -- '--- [ci-local] %s OK (%ds) ---\n' "$label" "$elapsed"
}

IN_GIT_REPO=0
detect_git_repo() {
  IN_GIT_REPO=0
  GIT_BIN=""
  if [[ -e "$REPO_DIR/.git" || -L "$REPO_DIR/.git" ]]; then
    [[ ! -L "$REPO_DIR/.git" ]] \
      || die "Refusing symlinked .git in repository root: $REPO_DIR/.git"
    [[ -d "$REPO_DIR/.git" || -f "$REPO_DIR/.git" ]] \
      || die "Refusing non-regular/non-directory .git in repository root: $REPO_DIR/.git"
    GIT_BIN="$(resolve_nonshim git)" \
      || die "Required tool not found on PATH: git"
    [[ -n "$GIT_BIN" && "$GIT_BIN" == /*/* ]] || die "Invalid GIT_BIN path: $GIT_BIN"
    local git_top canon_top _py_rc=0
    git_top="$("$GIT_BIN" rev-parse --show-toplevel 2>/dev/null)" \
      || die "Fail-closed: $REPO_DIR is not a valid git repository"
    [[ -n "$git_top" ]] || die "Fail-closed: $REPO_DIR is not a valid git repository"
    canon_top="$(validate_dir_py dir "$git_top" "git toplevel")" || _py_rc=$?
    (( _py_rc == 0 )) || return "$_py_rc"
    [[ "$canon_top" == "$REPO_DIR" ]] \
      || die "Fail-closed: git toplevel '$canon_top' does not match REPO_DIR '$REPO_DIR'"
    IN_GIT_REPO=1
  fi
}

check_no_gitleaks_overrides() {
  validate_third_party_parent 0

  local p
  for p in .gitleaks.toml .gitleaksignore; do
    if [[ -e "$p" || -L "$p" ]]; then
      die "Refusing unexpected gitleaks override file in repository root: $p"
    fi
  done

  local nested_file="$CI_WORK/gitleaks-overrides.nul"
  "$FIND_BIN" . \
    \( -type d \( -name '.git' -o -path './omarchy/build' -o -path './omarchy/third_party' -o -path './omarchy/ui/node_modules' \) -prune \) \
    -o \( -name '.gitleaks.toml' -o -name '.gitleaksignore' \) -print0 > "$nested_file" \
    || die "find failed while checking gitleaks overrides"
  if [[ -s "$nested_file" ]]; then
    printf 'ERROR [ci-local]: Unexpected gitleaks override file in repository:\n' >&2 || true
    local _ov=""
    while IFS= read -r -d '' _ov || [[ -n "$_ov" ]]; do
      printf '%s\n' "$_ov" >&2 || true
    done < "$nested_file"
    return 1
  fi

  # Also reject any git-tracked override file, even if located under a pruned directory.
  detect_git_repo
  if (( IN_GIT_REPO == 1 )); then
    local tracked_list="$CI_WORK/tracked-files.nul"
    "$GIT_BIN" ls-files -z > "$tracked_list" \
      || die "git ls-files -z failed while checking gitleaks overrides"
    local -a bad_tracked=()
    local rel=""
    while IFS= read -r -d '' rel || [[ -n "$rel" ]]; do
      [[ -n "$rel" ]] || continue
      case "/$rel/" in
        */.gitleaks.toml/*|*/.gitleaksignore/*)
          bad_tracked+=("$rel")
          ;;
      esac
    done < "$tracked_list"
    if (( ${#bad_tracked[@]} > 0 )); then
      printf 'ERROR [ci-local]: Unexpected tracked gitleaks override file in git index:\n' >&2 || true
      local item=""
      for item in "${bad_tracked[@]}"; do
        printf '  %s\n' "$item" >&2 || true
      done
      return 1
    fi
  fi

  printf 'No gitleaks override files found.\n'
}

check_git_repo_and_upstream() {
  detect_git_repo
  (( IN_GIT_REPO == 1 )) \
    || die "Fail-closed: $REPO_DIR is not a git repository (.git missing)"

  "$GIT_BIN" rev-parse --verify HEAD >/dev/null 2>&1 \
    || die "Fail-closed: HEAD commit missing in $REPO_DIR"
  "$GIT_BIN" cat-file -e "${UPSTREAM_BASE}^{commit}" 2>/dev/null \
    || die "Fail-closed: upstream base commit $UPSTREAM_BASE missing (shallow clone not supported for fail-closed history scan)"
  "$GIT_BIN" merge-base --is-ancestor "$UPSTREAM_BASE" HEAD \
    || die "Fail-closed: upstream base commit $UPSTREAM_BASE is not an ancestor of HEAD"

  printf 'Verified git repository and pinned upstream base %s.\n' "${UPSTREAM_BASE:0:8}"
}

# Stage tracked and working-tree files into $CI_WORK/wt-scan using strict dual-dir_fd
# + O_NOFOLLOW traversal on BOTH source and destination, rejecting '..' traversal,
# absolute paths, symlink escapes, non-regular files, and inode swaps. Uses direct
# os.write(2, ...) + warnings.showwarning direct-FD-2 hook and BaseException-safe
# FD closure so Bash 5.3 $(...) O_RDONLY FD 2 or broken-pipe stderr never triggers
# CPython exit 120.
copy_for_scan_batch() {
  local tracked_list="$1"
  local deleted_list="$2"
  local untracked_list="$3"
  "$PYTHON3_BIN" -I -B - "$REPO_DIR" "$CI_WORK/wt-scan" "$tracked_list" "$deleted_list" "$untracked_list" <<'PY'
import errno
import os
import shutil
import stat
import sys
import warnings


def err_write(msg):
    try:
        view = memoryview(msg.encode("utf-8", "replace"))
        while view:
            n = os.write(2, view)
            if n <= 0:
                break
            view = view[n:]
    except OSError:
        pass


_orig_showwarning = warnings.showwarning


def _showwarning(message, category, filename, lineno, file=None, line=None):
    if file is None:
        err_write(warnings.formatwarning(message, category, filename, lineno, line))
    else:
        _orig_showwarning(message, category, filename, lineno, file=file, line=line)


warnings.showwarning = _showwarning


def fail(msg):
    err_write(f"ERROR [ci-local]: {msg}\n")
    sys.exit(1)


def _safe_close(fd):
    if fd >= 0:
        try:
            os.close(fd)
        except OSError:
            pass


if not (hasattr(os, "O_NOFOLLOW") and hasattr(os, "O_DIRECTORY") and hasattr(os, "O_NONBLOCK")):
    fail("os.O_NOFOLLOW/O_DIRECTORY/O_NONBLOCK are required for safe secret-scan staging")

repo_dir, scan_dir, tracked_path, deleted_path, untracked_path = sys.argv[1:6]
repo_prefix = repo_dir + os.sep
override_names = {".gitleaks.toml", ".gitleaksignore"}


def read_nul_paths(path):
    if not path:
        return []
    try:
        with open(path, "rb") as f:
            raw = f.read()
    except OSError as exc:
        fail(f"failed to read secret-scan path list ({path}): {exc}")
    out = []
    for item in raw.split(b"\0"):
        if not item:
            continue
        rel = os.fsdecode(item)
        if rel.startswith("./"):
            rel = rel[2:]
        if not rel:
            fail("refusing empty relative path during secret scan")
        out.append(rel)
    return out


def is_heavy_untracked(parts):
    if len(parts) > 2 and parts[0] == "omarchy" and parts[1] in ("build", "third_party"):
        return True
    if len(parts) > 3 and parts[0] == "omarchy" and parts[1] == "ui" and parts[2] in ("dist", "node_modules"):
        return True
    return any(p == ".git" for p in parts[:-1])


dir_flags = os.O_RDONLY | os.O_DIRECTORY | os.O_NOFOLLOW | getattr(os, "O_CLOEXEC", 0)
leaf_flags = os.O_RDONLY | os.O_NOFOLLOW | os.O_NONBLOCK | getattr(os, "O_CLOEXEC", 0)
dst_flags = os.O_WRONLY | os.O_CREAT | os.O_EXCL | os.O_NOFOLLOW | getattr(os, "O_CLOEXEC", 0)


def stage_one(root_fd, scan_root_fd, rel, allow_deleted, deleted_set):
    if not rel or rel.startswith("/") or rel == ".":
        fail(f"refusing unsafe relative path during secret scan: {rel}")
    parts = rel.split("/")
    if any(p in ("", ".", "..") for p in parts):
        fail(f"refusing unsafe path component during secret scan: {rel}")
    if any(p in override_names for p in parts):
        fail(f"refusing gitleaks override file during secret scan: {rel}")

    cur_fd = root_fd
    dst_cur_fd = scan_root_fd
    leaf_fd = -1
    dst_fd = -1
    try:
        for comp in parts[:-1]:
            try:
                next_fd = os.open(comp, dir_flags, dir_fd=cur_fd)
            except OSError as exc:
                if allow_deleted and rel in deleted_set and exc.errno == errno.ENOENT:
                    return False
                fail(f"refusing unsafe or symlinked directory component '{comp}' in {rel}: {exc}")
            prev_fd = cur_fd
            cur_fd = next_fd
            if prev_fd != root_fd:
                _safe_close(prev_fd)

        try:
            leaf_fd = os.open(parts[-1], leaf_flags, dir_fd=cur_fd)
        except OSError as exc:
            if allow_deleted and rel in deleted_set and exc.errno == errno.ENOENT:
                return False
            fail(f"refusing symlink or unreadable file during secret scan: {rel} ({exc})")

        try:
            st_fd = os.fstat(leaf_fd)
        except OSError as exc:
            fail(f"failed to stat opened file during secret scan: {rel} ({exc})")
        if not stat.S_ISREG(st_fd.st_mode):
            fail(f"refusing non-regular file during secret scan: {rel}")

        full = os.path.join(repo_dir, *parts)
        try:
            canon = os.path.realpath(full, strict=True)
            st_canon = os.lstat(canon)
        except OSError as exc:
            fail(f"failed to canonicalize file during secret scan: {rel} ({exc})")
        if canon != os.path.normpath(full) or not canon.startswith(repo_prefix):
            fail(f"refusing file resolving outside repo or via symlink: {rel} -> {canon}")
        if (st_fd.st_dev, st_fd.st_ino) != (st_canon.st_dev, st_canon.st_ino):
            fail(f"refusing file whose inode changed during secret scan: {rel}")

        for comp in parts[:-1]:
            try:
                os.mkdir(comp, 0o700, dir_fd=dst_cur_fd)
            except FileExistsError:
                pass
            except OSError as exc:
                fail(f"failed to create staging directory '{comp}' for {rel}: {exc}")
            try:
                next_dst_fd = os.open(comp, dir_flags, dir_fd=dst_cur_fd)
            except OSError as exc:
                fail(f"failed to open staging directory '{comp}' for {rel}: {exc}")
            prev_dst_fd = dst_cur_fd
            dst_cur_fd = next_dst_fd
            if prev_dst_fd != scan_root_fd:
                _safe_close(prev_dst_fd)

        try:
            dst_fd = os.open(parts[-1], dst_flags, 0o600, dir_fd=dst_cur_fd)
        except OSError as exc:
            fail(f"failed to create staged file for secret scan: {rel} ({exc})")
        try:
            with os.fdopen(leaf_fd, "rb", closefd=True) as src:
                leaf_fd = -1
                with os.fdopen(dst_fd, "wb", closefd=True) as dst:
                    dst_fd = -1
                    shutil.copyfileobj(src, dst, length=1024 * 1024)
        except OSError as exc:
            fail(f"failed to copy file during secret scan: {rel} ({exc})")
        return True
    finally:
        _safe_close(dst_fd)
        _safe_close(leaf_fd)
        if dst_cur_fd != scan_root_fd:
            _safe_close(dst_cur_fd)
        if cur_fd != root_fd:
            _safe_close(cur_fd)


root_fd = -1
scan_root_fd = -1
try:
    try:
        root_fd = os.open(repo_dir, dir_flags)
    except OSError as exc:
        fail(f"failed to open repository root for secret scan ({repo_dir}): {exc}")
    try:
        scan_root_fd = os.open(scan_dir, dir_flags)
    except OSError as exc:
        fail(f"failed to open staging root for secret scan ({scan_dir}): {exc}")

    deleted_set = set(read_nul_paths(deleted_path))
    seen = set()
    copied = 0

    for rel in read_nul_paths(tracked_path):
        if rel in seen:
            continue
        seen.add(rel)
        parts = rel.split("/")
        if ".git" in parts[:-1]:
            continue
        if stage_one(root_fd, scan_root_fd, rel, True, deleted_set):
            copied += 1

    for rel in read_nul_paths(untracked_path):
        if rel in seen:
            continue
        seen.add(rel)
        parts = rel.split("/")
        if is_heavy_untracked(parts):
            continue
        if stage_one(root_fd, scan_root_fd, rel, False, deleted_set):
            copied += 1
finally:
    _safe_close(scan_root_fd)
    _safe_close(root_fd)

sys.stdout.write(str(copied))
PY
}

run_gitleaks_git() {
  [[ -n "$GIT_BIN" && "$GIT_BIN" == /*/* ]] || die "Invalid GIT_BIN path: $GIT_BIN"
  local git_dir="${GIT_BIN%/*}"
  "$ENV_BIN" -u GITLEAKS_CONFIG -u GITLEAKS_CONFIG_TOML \
    PATH="${git_dir}${PATH:+:$PATH}" \
    TMPDIR="$CI_WORK/tmp" TMP="$CI_WORK/tmp" TEMP="$CI_WORK/tmp" \
    "$GITLEAKS_BIN" git --no-banner --no-color --redact --ignore-gitleaks-allow \
    --gitleaks-ignore-path "$EMPTY_IGNORE" "$@"
}

run_gitleaks_dir() {
  "$ENV_BIN" -u GITLEAKS_CONFIG -u GITLEAKS_CONFIG_TOML \
    TMPDIR="$CI_WORK/tmp" TMP="$CI_WORK/tmp" TEMP="$CI_WORK/tmp" \
    "$GITLEAKS_BIN" dir --max-archive-depth 2 --no-banner --no-color --redact \
    --ignore-gitleaks-allow --gitleaks-ignore-path "$EMPTY_IGNORE" "$@"
}

# Stage 0: Fail-fast gitleaks override preflight & git/upstream verification
# (runs BEFORE build-tool checks and heavy C++ builds).
run_stage "gitleaks override preflight" check_no_gitleaks_overrides
GITLEAKS_BIN="$(resolve_gitleaks)" || die "Required tool not found on PATH: gitleaks"
run_stage "git repository & upstream base verification" check_git_repo_and_upstream

# Fail-fast required build/test tools (rejecting non-exec, FIFO, and mise/asdf/vp shims).
BASH_BIN="$(resolve_nonshim bash)" || die "Required tool not found on PATH: bash"
SH_BIN="$(resolve_nonshim sh)" || die "Required tool not found on PATH: sh"
CMAKE_BIN="$(resolve_nonshim cmake)" || die "Required tool not found on PATH: cmake"
MAKE_BIN="$(resolve_nonshim make)" || die "Required tool not found on PATH: make"
CXX_BIN="$(resolve_nonshim c++)" || die "Required tool not found on PATH: c++"
PKG_CONFIG_BIN="$(resolve_nonshim pkg-config)" || die "Required tool not found on PATH: pkg-config"
BUN_BIN="$(resolve_nonshim bun)" || die "Required tool not found on PATH: bun"
NODE_BIN="$(resolve_nonshim node)" || die "Required tool not found on PATH: node"
READELF_BIN="$(resolve_nonshim readelf)" || die "Required tool not found on PATH: readelf"
NM_BIN="$(resolve_nonshim nm)" || die "Required tool not found on PATH: nm"
JQ_BIN="$(resolve_nonshim jq)" || die "Required tool not found on PATH: jq"
GREP_BIN="$(resolve_nonshim grep)" || die "Required tool not found on PATH: grep"
WC_BIN="$(resolve_nonshim wc)" || die "Required tool not found on PATH: wc"
NPROC_BIN="$(resolve_nonshim nproc || true)"

# Compute OOM-safe C++ build parallelism (hard-capped <=2 on <=8 GiB hosts,
# dropping to 1 under low MemAvailable or SwapFree because zram uses physical RAM).
MEM_TOTAL_KB="$(mem_field_kb MemTotal)"
MEM_AVAIL_MB="$(( $(mem_field_kb MemAvailable) / 1024 ))"
SWAP_FREE_MB="$(( $(mem_field_kb SwapFree) / 1024 ))"
CPU_COUNT=1
if [[ -n "$NPROC_BIN" ]]; then
  CPU_COUNT="$("$NPROC_BIN" 2>/dev/null || echo 1)"
fi
[[ "$CPU_COUNT" =~ ^[1-9][0-9]*$ ]] || CPU_COUNT=1

MAX_JOBS="$CPU_COUNT"
if (( MEM_TOTAL_KB == 0 || MEM_TOTAL_KB <= 8388608 )); then
  (( MAX_JOBS > 2 )) && MAX_JOBS=2
fi
if (( MEM_AVAIL_MB < 2560 || SWAP_FREE_MB < 1536 )); then
  MAX_JOBS=1
fi

BUILD_JOBS="$MAX_JOBS"
if [[ -n "$RAW_CMAKE_JOBS" ]]; then
  if (( ${#RAW_CMAKE_JOBS} > 4 || RAW_CMAKE_JOBS > MAX_JOBS )); then
    printf '[ci-local] clamping requested build jobs %s -> %d (MemAvail=%dMB SwapFree=%dMB MemTotal=%dMB)\n' \
      "$RAW_CMAKE_JOBS" "$MAX_JOBS" "$MEM_AVAIL_MB" "$SWAP_FREE_MB" "$((MEM_TOTAL_KB / 1024))"
    BUILD_JOBS="$MAX_JOBS"
  else
    BUILD_JOBS="$RAW_CMAKE_JOBS"
  fi
fi
export CMAKE_BUILD_PARALLEL_LEVEL="$BUILD_JOBS"

# Set a clean, capped Node heap ceiling (ambient NODE_* was scrubbed at startup).
export NODE_OPTIONS="--max-old-space-size=1024"

printf '[ci-local] repo=%s jobs=%d (max=%d) mem_avail=%dMB swap_free=%dMB strict=%d tmpdir=%s\n' \
  "$REPO_DIR" "$BUILD_JOBS" "$MAX_JOBS" "$MEM_AVAIL_MB" "$SWAP_FREE_MB" "$STRICT" "$TMPDIR"

# Stage 1: Shell & WebUI build script syntax checks
check_syntax() {
  local s _py_rc=0
  local -a sh_scripts=(
    scripts/ci-local.sh
    omarchy/fetch-cef.sh
    omarchy/install.sh
    omarchy/qi.sh
    omarchy/core/tests/test_elf_binding.sh
    omarchy/core/tests/test_qi_sh.sh
    omarchy/core/tests/test_ci_local.sh
  )
  for s in "${sh_scripts[@]}"; do
    local file_canon
    _py_rc=0
    file_canon="$(validate_file_py "$REPO_DIR/$s" "$s")" || _py_rc=$?
    (( _py_rc == 0 )) || return "$_py_rc"
    [[ "$file_canon" == "$REPO_DIR/$s" ]] \
      || die "Refusing script resolving through symlinked directory: $s -> $file_canon"
    printf 'bash -n -- %s\n' "$s"
    "$BASH_BIN" -n -- "$s"
  done
  printf 'sh -n -- omarchy/qi.sh\n'
  "$SH_BIN" -n -- omarchy/qi.sh

  local build_mjs_canon
  _py_rc=0
  build_mjs_canon="$(validate_file_py "$REPO_DIR/omarchy/ui/build.mjs" "omarchy/ui/build.mjs")" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$build_mjs_canon" == "$REPO_DIR/omarchy/ui/build.mjs" ]] \
    || die "Refusing omarchy/ui/build.mjs resolving through symlinked directory: $build_mjs_canon"
  printf 'node --check -- omarchy/ui/build.mjs\n'
  "$NODE_BIN" --check -- omarchy/ui/build.mjs
}
run_stage "syntax checks (omarchy scripts + ui/build.mjs)" check_syntax

# Stage 2: WebUI TypeScript bundle build (isolated bun cache; never touches ~/.local/lib/qi)
UI_EXPECTED_FILES=(
  tokens.css
  sidebar.js
  palette.js
  peek.js
  find.js
  agent.js
  newtab.js
  library.js
  settings.js
  profiles.js
)

run_bun_isolated() {
  "$ENV_BIN" -u LD_LIBRARY_PATH -u LD_PRELOAD -u APPDIR -u APPIMAGE -u OWD \
    -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u DISPLAY -u WAYLAND_DISPLAY \
    BUN_DO_NOT_TRACK=1 \
    HOME="$CI_WORK/bun-home" \
    XDG_CONFIG_HOME="$CI_WORK/bun-home/.config" \
    XDG_CACHE_HOME="$CI_WORK/bun-cache" \
    XDG_DATA_HOME="$CI_WORK/bun-home/.local/share" \
    XDG_STATE_HOME="$CI_WORK/bun-home/.local/state" \
    TMPDIR="$CI_WORK/tmp" \
    "$BUN_BIN" "$@"
}

verify_ui_dist_artifacts() {
  local dist_canon _py_rc=0
  dist_canon="$(validate_dir_py dir "$REPO_DIR/omarchy/ui/dist" "omarchy/ui/dist directory")" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$dist_canon" == "$REPO_DIR/omarchy/ui/dist" ]] \
    || die "omarchy/ui/dist resolved outside repo root: $dist_canon"
  local f
  for f in "${UI_EXPECTED_FILES[@]}"; do
    [[ -f "$dist_canon/$f" && -s "$dist_canon/$f" && ! -L "$dist_canon/$f" ]] \
      || die "Expected non-empty WebUI bundle artifact missing: omarchy/ui/dist/$f"
  done
}

build_webui() {
  local ui_canon _py_rc=0
  ui_canon="$(validate_dir_py dir "$REPO_DIR/omarchy/ui" "omarchy/ui directory")" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$ui_canon" == "$REPO_DIR/omarchy/ui" ]] \
    || die "omarchy/ui resolved outside repo root: $ui_canon"
  [[ ! -L "$REPO_DIR/omarchy/ui/dist" ]] || die "Refusing symlinked omarchy/ui/dist directory"
  run_bun_isolated run "$REPO_DIR/omarchy/ui/build.mjs"
  verify_ui_dist_artifacts
  printf 'Verified %d WebUI bundle artifacts in omarchy/ui/dist.\n' "${#UI_EXPECTED_FILES[@]}"
}
run_stage "WebUI bundle build (omarchy/ui/build.mjs)" build_webui

# Stage 3: Hermetic offline WebUI unit, security & bundle verification suite
test_webui() {
  local ui_canon tests_canon test_count _py_rc=0
  ui_canon="$(validate_dir_py dir "$REPO_DIR/omarchy/ui" "omarchy/ui directory")" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$ui_canon" == "$REPO_DIR/omarchy/ui" ]] \
    || die "omarchy/ui resolved outside repo root: $ui_canon"
  _py_rc=0
  tests_canon="$(validate_dir_py dir "$REPO_DIR/omarchy/ui/tests" "omarchy/ui/tests directory")" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$tests_canon" == "$REPO_DIR/omarchy/ui/tests" ]] \
    || die "omarchy/ui/tests resolved outside repo root: $tests_canon"

  # Fail closed on any symlinked subdir/file or non-regular file inside omarchy/ui/tests
  # BEFORE executing bun test, and require >= 1 regular *.test.ts file.
  _py_rc=0
  test_count="$("$PYTHON3_BIN" -I -B - "$tests_canon" <<'PY'
import os
import stat
import sys
import warnings


def err_write(msg):
    try:
        view = memoryview(msg.encode("utf-8", "replace"))
        while view:
            n = os.write(2, view)
            if n <= 0:
                break
            view = view[n:]
    except OSError:
        pass


_orig_showwarning = warnings.showwarning


def _showwarning(message, category, filename, lineno, file=None, line=None):
    if file is None:
        err_write(warnings.formatwarning(message, category, filename, lineno, line))
    else:
        _orig_showwarning(message, category, filename, lineno, file=file, line=line)


warnings.showwarning = _showwarning


def fail(msg):
    err_write(f"ERROR [ci-local]: {msg}\n")
    sys.exit(1)


root = sys.argv[1]
root_prefix = root + os.sep
count = 0


def _on_walk_err(exc):
    fail(f"failed walking omarchy/ui/tests: {exc}")


for cur, dirnames, filenames in os.walk(root, topdown=True, followlinks=False, onerror=_on_walk_err):
    for d in list(dirnames):
        full = os.path.join(cur, d)
        try:
            st = os.lstat(full)
        except OSError as exc:
            fail(f"failed inspecting directory in omarchy/ui/tests: {full} ({exc})")
        if stat.S_ISLNK(st.st_mode):
            fail(f"refusing symlinked directory in omarchy/ui/tests: {full}")
        if not stat.S_ISDIR(st.st_mode):
            fail(f"refusing non-directory entry in omarchy/ui/tests: {full}")
        try:
            canon = os.path.realpath(full, strict=True)
        except OSError as exc:
            fail(f"failed canonicalizing directory in omarchy/ui/tests: {full} ({exc})")
        if not canon.startswith(root_prefix):
            fail(f"refusing directory resolving outside omarchy/ui/tests: {full}")
    for f in filenames:
        full = os.path.join(cur, f)
        try:
            st = os.lstat(full)
        except OSError as exc:
            fail(f"failed inspecting file in omarchy/ui/tests: {full} ({exc})")
        if stat.S_ISLNK(st.st_mode):
            fail(f"refusing symlinked file in omarchy/ui/tests: {full}")
        if not stat.S_ISREG(st.st_mode):
            fail(f"refusing non-regular file in omarchy/ui/tests: {full}")
        try:
            canon = os.path.realpath(full, strict=True)
        except OSError as exc:
            fail(f"failed canonicalizing file in omarchy/ui/tests: {full} ({exc})")
        if not canon.startswith(root_prefix):
            fail(f"refusing file resolving outside omarchy/ui/tests: {full}")
        if f.endswith(".test.ts"):
            count += 1

if count == 0:
    fail("no *.test.ts files found in omarchy/ui/tests")
sys.stdout.write(str(count))
PY
  )" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$test_count" =~ ^[1-9][0-9]*$ ]] || die "Unexpected WebUI test file count: $test_count"
  printf 'Running %s offline WebUI test file(s) in %s...\n' "$test_count" "$tests_canon"
  run_bun_isolated test "$tests_canon"
  verify_ui_dist_artifacts
}
run_stage "WebUI offline tests (bun test omarchy/ui/tests)" test_webui

# Stage 4: Bounded incremental C++ build (never runs fetch-cef.sh or make install)
build_omarchy_cpp() {
  local omarchy_dir="$REPO_DIR/omarchy"
  local cef_cmake="$omarchy_dir/third_party/cef/cmake/FindCEF.cmake"
  local build_dir="$omarchy_dir/build"
  local cache_file="$build_dir/CMakeCache.txt"
  local _py_rc=0

  # Require omarchy/third_party itself to be a non-symlink dir, while preserving the
  # intentional untracked local cache symlink omarchy/third_party/cef -> ~/.cache/qi-cef/...
  validate_third_party_parent 1
  if [[ ! -f "$cef_cmake" ]]; then
    die "CEF SDK not found at $cef_cmake; run omarchy/fetch-cef.sh manually (ci-local.sh never downloads CEF)"
  fi

  [[ ! -L "$build_dir" ]] || die "Refusing symlinked build directory: $build_dir"
  if [[ -e "$build_dir" && ! -d "$build_dir" ]]; then
    die "Build path exists and is not a directory: $build_dir"
  fi
  [[ ! -L "$cache_file" ]] || die "Refusing symlinked CMakeCache.txt: $cache_file"

  if [[ -f "$cache_file" ]]; then
    local cached_src="" cached_type="" cached_gen="" _line=""
    local seen_src=0 seen_type=0 seen_gen=0
    while IFS= read -r _line || [[ -n "$_line" ]]; do
      case "$_line" in
        CMAKE_HOME_DIRECTORY:INTERNAL=*)
          if (( seen_src == 0 )); then cached_src="${_line#*=}"; seen_src=1; fi
          ;;
        CMAKE_BUILD_TYPE:STRING=*)
          if (( seen_type == 0 )); then cached_type="${_line#*=}"; seen_type=1; fi
          ;;
        CMAKE_GENERATOR:INTERNAL=*)
          if (( seen_gen == 0 )); then cached_gen="${_line#*=}"; seen_gen=1; fi
          ;;
      esac
    done < "$cache_file"

    [[ -n "$cached_src" && -d "$cached_src" ]] \
      || die "Invalid CMAKE_HOME_DIRECTORY in $cache_file: '$cached_src'"
    local canon_cached_src
    _py_rc=0
    canon_cached_src="$(validate_dir_py dir "$cached_src" "CMake cached source directory")" || _py_rc=$?
    (( _py_rc == 0 )) || return "$_py_rc"
    [[ "$canon_cached_src" == "$omarchy_dir" ]] \
      || die "Stale CMake build directory points to '$canon_cached_src' instead of '$omarchy_dir' (remove omarchy/build manually to reconfigure)"
    [[ "$cached_type" == "Release" ]] \
      || die "Expected CMAKE_BUILD_TYPE=Release in $cache_file (got '${cached_type:-unset}')"

    case "$cached_gen" in
      "Unix Makefiles")
        [[ -f "$build_dir/Makefile" && ! -L "$build_dir/Makefile" ]] \
          || die "CMakeCache.txt specifies Unix Makefiles but $build_dir/Makefile is missing"
        ;;
      "Ninja")
        [[ -f "$build_dir/build.ninja" && ! -L "$build_dir/build.ninja" ]] \
          || die "CMakeCache.txt specifies Ninja but $build_dir/build.ninja is missing"
        ;;
      *)
        die "Unsupported CMake generator in $cache_file: '${cached_gen:-unknown}'"
        ;;
    esac
    printf 'Reusing warm CMake build in %s (generator=%s, type=%s)\n' "$build_dir" "$cached_gen" "$cached_type"
  else
    printf 'Configuring fresh CMake Release build in %s\n' "$build_dir"
    "$ENV_BIN" -u LD_LIBRARY_PATH -u APPDIR -u APPIMAGE -u OWD -u MAKEFLAGS -u GNUMAKEFLAGS -u MFLAGS \
      "$CMAKE_BIN" -S "$omarchy_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release
  fi

  # Sequential target builds guarantee zero overlap under Unix Makefiles or Ninja
  # and fail fast on unit-test compile errors before heavy CEF linking.
  printf 'Building target qi-tests (jobs=%d)...\n' "$BUILD_JOBS"
  "$ENV_BIN" -u LD_LIBRARY_PATH -u APPDIR -u APPIMAGE -u OWD -u MAKEFLAGS -u GNUMAKEFLAGS -u MFLAGS \
    CMAKE_BUILD_PARALLEL_LEVEL="$BUILD_JOBS" \
    "$CMAKE_BIN" --build "$build_dir" --target qi-tests -j "$BUILD_JOBS"

  printf 'Building target qi (jobs=%d)...\n' "$BUILD_JOBS"
  "$ENV_BIN" -u LD_LIBRARY_PATH -u APPDIR -u APPIMAGE -u OWD -u MAKEFLAGS -u GNUMAKEFLAGS -u MFLAGS \
    CMAKE_BUILD_PARALLEL_LEVEL="$BUILD_JOBS" \
    "$CMAKE_BIN" --build "$build_dir" --target qi -j "$BUILD_JOBS"

  local release_canon
  _py_rc=0
  release_canon="$(validate_dir_py dir "$build_dir/Release" "omarchy/build/Release directory")" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$release_canon" == "$omarchy_dir/build/Release" ]] \
    || die "omarchy/build/Release resolved outside repo root: $release_canon"
  [[ -x "$release_canon/qi-tests" && ! -L "$release_canon/qi-tests" ]] \
    || die "Expected built binary missing: $release_canon/qi-tests"
  [[ -x "$release_canon/qi" && ! -L "$release_canon/qi" ]] \
    || die "Expected built binary missing: $release_canon/qi"
  [[ -f "$release_canon/libqi_keyring.so" && ! -L "$release_canon/libqi_keyring.so" ]] \
    || die "Expected built library missing: $release_canon/libqi_keyring.so"

  # Sync fresh WebUI bundle into build/Release/ui even on UI-only edits where qi didn't relink.
  verify_ui_dist_artifacts
  local ui_dist_links="$CI_WORK/ui-dist-links.nul"
  "$FIND_BIN" "$omarchy_dir/ui/dist" -type l -print0 > "$ui_dist_links" \
    || die "find failed while checking omarchy/ui/dist symlinks"
  [[ ! -s "$ui_dist_links" ]] || die "Refusing symlink inside omarchy/ui/dist"

  [[ ! -L "$release_canon/ui" ]] || die "Refusing symlinked $release_canon/ui"
  if [[ -e "$release_canon/ui" && ! -d "$release_canon/ui" ]]; then
    die "Expected directory or absent path for $release_canon/ui"
  fi
  safe_rm_dir "$release_canon/ui"
  cp -a -- "$omarchy_dir/ui/dist" "$release_canon/ui"

  local ui_sync_canon
  _py_rc=0
  ui_sync_canon="$(validate_dir_py dir "$release_canon/ui" "omarchy/build/Release/ui directory")" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$ui_sync_canon" == "$release_canon/ui" ]] \
    || die "Synced UI directory resolved outside build/Release: $ui_sync_canon"
  local f
  for f in "${UI_EXPECTED_FILES[@]}"; do
    [[ -f "$ui_sync_canon/$f" && -s "$ui_sync_canon/$f" && ! -L "$ui_sync_canon/$f" ]] \
      || die "Synced WebUI bundle artifact missing: $ui_sync_canon/$f"
  done
  printf 'Synced omarchy/ui/dist -> omarchy/build/Release/ui (%d verified artifacts).\n' "${#UI_EXPECTED_FILES[@]}"
}
run_stage "bounded C++ build (qi-tests -> qi, jobs=$BUILD_JOBS) + UI sync" build_omarchy_cpp

# Stage 5: Omarchy unit, ELF binding, qi.sh crash-recovery, and R2 ci-local suites
run_omarchy_tests() {
  local release_dir="$REPO_DIR/omarchy/build/Release"
  printf 'Running qi-tests...\n'
  "$ENV_BIN" -u LD_LIBRARY_PATH -u LD_PRELOAD -u APPDIR -u APPIMAGE -u OWD \
    -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u DISPLAY -u WAYLAND_DISPLAY \
    "$release_dir/qi-tests"

  printf 'Running test_elf_binding.sh...\n'
  "$ENV_BIN" -u LD_LIBRARY_PATH -u LD_PRELOAD -u APPDIR -u APPIMAGE -u OWD \
    -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u DISPLAY -u WAYLAND_DISPLAY \
    "$BASH_BIN" -- "$REPO_DIR/omarchy/core/tests/test_elf_binding.sh" "$release_dir"

  printf 'Running test_qi_sh.sh...\n'
  "$ENV_BIN" -u LD_LIBRARY_PATH -u LD_PRELOAD -u APPDIR -u APPIMAGE -u OWD \
    -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u DISPLAY -u WAYLAND_DISPLAY \
    "$BASH_BIN" -- "$REPO_DIR/omarchy/core/tests/test_qi_sh.sh" "$release_dir/qi"

  printf 'Running test_ci_local.sh...\n'
  "$ENV_BIN" -u LD_LIBRARY_PATH -u LD_PRELOAD -u APPDIR -u APPIMAGE -u OWD \
    -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u DISPLAY -u WAYLAND_DISPLAY \
    "$BASH_BIN" -- "$REPO_DIR/omarchy/core/tests/test_ci_local.sh"
}
run_stage "omarchy unit, ELF binding, qi.sh & R2 ci-local suites" run_omarchy_tests

# Stage 6: Hermetic headless qi CLI E2E checks (zero real HOME/XDG/D-Bus/PATH leakage)
run_headless_e2e() {
  local qi_bin="$REPO_DIR/omarchy/build/Release/qi"
  local e2e_home="$CI_WORK/e2e-home"
  local e2e_cfg="$e2e_home/.config"
  local e2e_data="$e2e_home/.local/share"
  local e2e_state="$e2e_home/.local/state"
  local e2e_cache="$e2e_home/.cache"
  local e2e_run="$e2e_home/run"
  local e2e_bin="$e2e_home/bin"

  mkdir -p -m 700 -- \
    "$e2e_cfg/chromium/Default" \
    "$e2e_data" \
    "$e2e_state/omarchy/current/theme" \
    "$e2e_cache" \
    "$e2e_run" \
    "$e2e_bin"

  # Synthetic Omarchy 4 theme fixture
  printf 'ci-synthetic\n' > "$e2e_state/omarchy/current/theme.name"
  cat > "$e2e_state/omarchy/current/theme/colors.toml" <<'EOF'
mode = "dark"
accent = "#12ab34"
background = "#101214"
foreground = "#e4e6e8"
EOF

  # Synthetic Chromium profile fixture (zero cookies/keyring, strictly inside e2e_home)
  cat > "$e2e_cfg/chromium/Local State" <<'EOF'
{"profile":{"info_cache":{"Default":{"name":"CI Synthetic Profile"}}}}
EOF

  local e2e_path="/usr/bin:/bin"
  if [[ "$e2e_bin" != *:* && "$e2e_bin" != *$'\n'* && "$e2e_bin" != *$'\r'* ]]; then
    e2e_path="$e2e_bin:$e2e_path"
  fi

  run_qi_isolated() {
    "$ENV_BIN" -i \
      HOME="$e2e_home" \
      USER="${USER:-ci}" \
      LANG="${LANG:-C.UTF-8}" \
      PATH="$e2e_path" \
      TMPDIR="$CI_WORK/tmp" \
      XDG_CONFIG_HOME="$e2e_cfg" \
      XDG_DATA_HOME="$e2e_data" \
      XDG_STATE_HOME="$e2e_state" \
      XDG_CACHE_HOME="$e2e_cache" \
      XDG_RUNTIME_DIR="$e2e_run" \
      "$qi_bin" "$@"
  }

  # 1. --version
  local ver_out
  ver_out="$(run_qi_isolated --version)"
  printf 'qi --version -> %s\n' "$ver_out"
  [[ "$ver_out" =~ ^qi[[:space:]][0-9]+\.[0-9]+ ]] \
    || die "Unexpected qi --version output: $ver_out"

  # 2. --theme (must resolve synthetic Omarchy theme, not built-in tokyo-night)
  local theme_out
  theme_out="$(run_qi_isolated --theme)"
  printf '%s\n' "$theme_out" | "$GREP_BIN" -q '^Theme: ci-synthetic ' \
    || die "qi --theme did not load synthetic theme name: $theme_out"
  printf '%s\n' "$theme_out" | "$GREP_BIN" -q 'accent = #12ab34' \
    || die "qi --theme did not resolve synthetic accent #12ab34: $theme_out"
  printf '%s\n' "$theme_out" | "$GREP_BIN" -qF "Source: $e2e_state/omarchy/current/theme" \
    || die "qi --theme did not report synthetic theme source: $theme_out"
  printf 'qi --theme -> synthetic ci-synthetic (#12ab34) verified.\n'

  # 3. --list-profiles --json (must detect synthetic Chromium profile with no live D-Bus)
  local prof_json
  prof_json="$(run_qi_isolated --list-profiles --json)"
  printf '%s\n' "$prof_json" | "$JQ_BIN" -e --arg cfg "$e2e_cfg/chromium" '
    type == "array"
    and length == 1
    and .[0].id == "chromium"
    and .[0].dir == $cfg
    and .[0].keyring_status == "basic"
    and any(.[0].profiles[]; .dir == "Default" and .name == "CI Synthetic Profile")
  ' >/dev/null || die "qi --list-profiles --json failed validation: $prof_json"
  local stripped_prof="${prof_json//"$e2e_home"/<E2E_HOME>}"
  if printf '%s\n' "$stripped_prof" | "$GREP_BIN" -qF "$REAL_HOME"; then
    die "qi --list-profiles --json leaked host REAL_HOME path: $stripped_prof"
  fi
  printf 'qi --list-profiles --json -> synthetic Chromium root (keyring_status=basic) verified.\n'

  # 4. --list-acps (must emit TSV rows with zero leaked REAL_HOME references)
  local acps_out tab=$'\t'
  acps_out="$(run_qi_isolated --list-acps)"
  printf '%s\n' "$acps_out" | "$GREP_BIN" -Eq "^(installed|missing  )${tab}[a-z0-9-]+${tab}" \
    || die "qi --list-acps output did not match expected TSV format"
  local stripped_acps="${acps_out//"$e2e_home"/<E2E_HOME>}"
  if printf '%s\n' "$stripped_acps" | "$GREP_BIN" -qF "$REAL_HOME"; then
    die "qi --list-acps leaked host REAL_HOME path in isolated PATH"
  fi
  local acp_rows
  acp_rows="$(printf '%s\n' "$acps_out" | "$WC_BIN" -l)"
  printf 'qi --list-acps -> %s TSV harness rows verified (zero host HOME leakage).\n' "$acp_rows"
}
run_stage "hermetic headless qi CLI E2E (4 checks)" run_headless_e2e

# Stage 7: Post-build fail-closed R2 gitleaks secret scan
run_gitleaks_scan() {
  check_no_gitleaks_overrides
  check_git_repo_and_upstream

  [[ ! -L "$CI_WORK/wt-scan" ]] || die "Refusing symlinked secret-scan staging directory: $CI_WORK/wt-scan"
  safe_rm_dir "$CI_WORK/wt-scan"
  mkdir -p -m 700 -- "$CI_WORK/wt-scan"

  printf 'Scanning all fork git history (excluding pinned upstream import %s)...\n' "${UPSTREAM_BASE:0:8}"
  run_gitleaks_git --log-opts="--full-history -m --all ^$UPSTREAM_BASE"

  local staged_rc=0
  "$GIT_BIN" diff --cached --quiet -- || staged_rc=$?
  if (( staged_rc == 1 )); then
    printf 'Scanning staged changes with gitleaks...\n'
    run_gitleaks_git --staged
  elif (( staged_rc > 1 )); then
    die "git diff --cached --quiet failed with exit code $staged_rc"
  fi

  # Write NUL-delimited file lists to separate files so git errors fail closed
  # and deletion/pruning policies stay strictly scoped.
  local wt_tracked="$CI_WORK/wt-tracked.nul"
  local wt_deleted="$CI_WORK/wt-deleted.nul"
  local wt_untracked="$CI_WORK/wt-untracked.nul"
  : > "$wt_tracked"
  "$GIT_BIN" ls-files -z -- omarchy/ scripts/ >> "$wt_tracked" \
    || die "git ls-files -z failed while enumerating tracked files"
  "$GIT_BIN" diff --no-renames -z --name-only --diff-filter=d >> "$wt_tracked" \
    || die "git diff failed while enumerating working-tree files"
  "$GIT_BIN" ls-files -z --deleted > "$wt_deleted" \
    || die "git ls-files -z --deleted failed while enumerating deleted files"
  "$GIT_BIN" ls-files -z --others --exclude-standard > "$wt_untracked" \
    || die "git ls-files -z --others failed while enumerating untracked files"

  # git ls-files silently omits FIFOs/sockets/devices; append any special files
  # outside pruned generated/cache dirs so copy_for_scan_batch rejects them fail-closed.
  "$FIND_BIN" . \
    \( -type d \( -name '.git' -o -path './omarchy/build' -o -path './omarchy/third_party' -o -path './omarchy/ui/dist' -o -path './omarchy/ui/node_modules' \) -prune \) \
    -o \( ! -type d ! -type f ! -type l \) -print0 >> "$wt_untracked" \
    || die "find failed while enumerating special working-tree files"

  local copied _py_rc=0
  copied="$(copy_for_scan_batch "$wt_tracked" "$wt_deleted" "$wt_untracked")" || _py_rc=$?
  (( _py_rc == 0 )) || return "$_py_rc"
  [[ "$copied" =~ ^[0-9]+$ ]] || die "Unexpected secret-scan staged file count: $copied"
  (( copied > 0 )) || die "No tracked omarchy/scripts or working-tree files copied for gitleaks dir scan"
  printf 'Scanning %d omarchy/scripts/working-tree file(s) with gitleaks dir...\n' "$copied"
  run_gitleaks_dir -- "$CI_WORK/wt-scan"
}
run_stage "R2 fail-closed gitleaks secret scan" run_gitleaks_scan

printf '\n[ci-local] ALL STAGES PASSED (%d stages)\n' "$stages_run"
