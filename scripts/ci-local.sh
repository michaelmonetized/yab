#!/usr/bin/env bash
# Local CI verification suite for Qi (michaelmonetized/yab, omarchy/).
# Headless, OOM-safe (5 GB RAM / zram), fail-closed (zero GitHub Actions,
# zero CEF network downloads, zero ~/.local/lib/qi mutations).
#
# Recommended invocation (handles /tmp/fleet-ci-heavy.lock, RAM/swap guard,
# cgroup v2 ceiling, and logging):
#   FLEET_CI_STRICT=1 ~/Projects/fleet-ci/run-ci.sh --no-pull ~/Projects/yab
#
# Standalone invocation should serialize heavy C++ builds externally (do NOT
# self-lock inside this script, or run-ci.sh would deadlock):
#   flock -o -w 600 /tmp/fleet-ci-heavy.lock nice -n 10 bash scripts/ci-local.sh
set -euo pipefail

# Capture optional job override before sanitizing ambient environment.
RAW_CMAKE_JOBS="${FLEET_CI_CMAKE_JOBS:-${CMAKE_BUILD_PARALLEL_LEVEL:-}}"

unset CDPATH GIT_DIR GIT_WORK_TREE GIT_INDEX_FILE GIT_COMMON_DIR \
  GIT_OBJECT_DIRECTORY GIT_ALTERNATE_OBJECT_DIRECTORIES GIT_PREFIX \
  DISPLAY WAYLAND_DISPLAY DBUS_SESSION_BUS_ADDRESS \
  HYPRLAND_INSTANCE_SIGNATURE SWAYSOCK \
  LD_LIBRARY_PATH LD_PRELOAD APPDIR APPIMAGE OWD \
  GNOME_KEYRING_CONTROL XDG_CURRENT_DESKTOP DESKTOP_SESSION \
  MISE_DATA_DIR MAKEFLAGS GNUMAKEFLAGS MFLAGS \
  GITLEAKS_CONFIG GITLEAKS_CONFIG_TOML \
  PREFIX NPROC

while IFS= read -r env_var; do
  case "$env_var" in
    QI_*|OMAWEB_*) unset "$env_var" ;;
  esac
done < <(compgen -e)

usage() {
  cat <<'USAGE'
Usage: scripts/ci-local.sh [options]

Run Qi's headless, OOM-safe, fail-closed local CI verification suite:
  1. Shell & WebUI build script syntax checks (bash -n, sh -n, node --check)
  2. WebUI TypeScript bundle build check (bun run omarchy/ui/build.mjs)
  3. Bounded incremental C++ build (qi-tests then qi; reuses warm omarchy/build,
     never runs fetch-cef.sh or make install) + ui/dist sync
  4. Omarchy unit, ELF D-Bus binding, and qi.sh crash-recovery suites
  5. Hermetic headless qi CLI E2E checks (--version, --theme, --list-profiles, --list-acps)
  6. Fail-closed gitleaks secret scan (all fork history since upstream import,
     staged changes, and tracked omarchy/+scripts/+uncommitted working-tree files)

Options:
  --strict        Enforce strict mode (default behavior; kept for fleet uniformity)
  -h, --help      Show this help and exit

Environment overrides (pass through fleet-ci/run-ci.sh):
  FLEET_CI_REPO_DIR       Override target repository root (non-symlink)
  FLEET_CI_STRICT=1       Equivalent to --strict
  FLEET_CI_CMAKE_JOBS     Requested parallel build jobs (clamped to <=2 on <=8 GiB hosts)
USAGE
}

die() {
  printf 'ERROR [ci-local]: %s\n' "$*" >&2
  exit 1
}

die_usage() {
  printf 'ERROR [ci-local]: %s\n' "$*" >&2
  exit 2
}

bootstrap_path() {
  local new_path="" entry
  local -a preferred=(
    "$HOME/.local/bin"
    "$HOME/.vite-plus/bin"
    "$HOME/.bun/bin"
    "$HOME/.cargo/bin"
    "$HOME/.local/share/pnpm"
    "$HOME/.local/share/mise/shims"
  )
  for entry in "${preferred[@]}"; do
    if [[ -d "$entry" ]]; then
      case ":${new_path}:" in
        *":$entry:"*) ;;
        *) new_path="${new_path:+$new_path:}$entry" ;;
      esac
    fi
  done
  local -a old_entries=()
  IFS=':' read -r -a old_entries <<< "${PATH:-}"
  for entry in "${old_entries[@]}"; do
    [[ -n "$entry" ]] || continue
    case ":${new_path}:" in
      *":$entry:"*) ;;
      *) new_path="${new_path:+$new_path:}$entry" ;;
    esac
  done
  export PATH="$new_path"
}

mem_field_kb() {
  local key="$1"
  if [[ -r /proc/meminfo ]]; then
    awk -v k="${key}:" '$1 == k { printf "%d\n", $2; found=1; exit } END { if (!found) print 0 }' /proc/meminfo
  else
    printf '0\n'
  fi
}

STRICT=0
if [[ "${FLEET_CI_STRICT:-0}" == "1" ]]; then
  STRICT=1
fi

while (( $# > 0 )); do
  case "$1" in
    --strict) STRICT=1; shift ;;
    -h|--help) usage; exit 0 ;;
    *) die_usage "Unknown option: $1 (use --help for usage)" ;;
  esac
done

bootstrap_path

SCRIPT_SOURCE="${BASH_SOURCE[0]}"
[[ -f "$SCRIPT_SOURCE" && ! -L "$SCRIPT_SOURCE" ]] || die "Refusing missing or symlinked script path: $SCRIPT_SOURCE"
SCRIPT_DIR="$(cd -- "$(dirname -- "$SCRIPT_SOURCE")" && pwd -P)"

if [[ -n "${FLEET_CI_REPO_DIR:-}" ]]; then
  [[ -d "$FLEET_CI_REPO_DIR" && ! -L "$FLEET_CI_REPO_DIR" ]] \
    || die "FLEET_CI_REPO_DIR must be an existing non-symlink directory: $FLEET_CI_REPO_DIR"
  REPO_DIR="$(realpath -e -- "$FLEET_CI_REPO_DIR")"
else
  REPO_DIR="$(realpath -e -- "$SCRIPT_DIR/..")"
fi

cd -- "$REPO_DIR"
[[ -d "$REPO_DIR/omarchy" && ! -L "$REPO_DIR/omarchy" ]] || die "omarchy/ directory missing or symlink in $REPO_DIR"
[[ -f "$REPO_DIR/omarchy/CMakeLists.txt" && ! -L "$REPO_DIR/omarchy/CMakeLists.txt" ]] \
  || die "omarchy/CMakeLists.txt missing or symlink in $REPO_DIR"

# Fail-fast required tools (gitleaks and build/test toolchain are all fail-closed)
for tool in bash sh cmake make c++ pkg-config bun node git python3 readelf nm jq gitleaks; do
  command -v "$tool" >/dev/null 2>&1 || die "Required tool not found on PATH: $tool"
done

# Disk-backed private CI_WORK inside canonical $HOME; NEVER delete caller's TMPDIR
# (fleet-ci/run-ci.sh stores output.fifo and watchdog.triggered in caller TMPDIR).
[[ -n "${HOME:-}" && -d "$HOME" ]] || die "HOME must be an existing directory"
REAL_HOME="$(realpath -e -- "$HOME")"

BASE_TMP=""
if [[ -n "${TMPDIR:-}" && -d "$TMPDIR" && ! -L "$TMPDIR" && -w "$TMPDIR" ]]; then
  canon_tmp="$(realpath -e -- "$TMPDIR")"
  fs_type="$(stat -f -c '%T' -- "$canon_tmp" 2>/dev/null || echo unknown)"
  if [[ "$canon_tmp" == "$REAL_HOME/"* && "$fs_type" != "tmpfs" ]]; then
    BASE_TMP="$canon_tmp"
  fi
fi
if [[ -z "$BASE_TMP" ]]; then
  [[ ! -L "$REAL_HOME/.cache" ]] || die "Refusing symlink cache directory: $REAL_HOME/.cache"
  mkdir -p -- "$REAL_HOME/.cache"
  [[ -d "$REAL_HOME/.cache" && ! -L "$REAL_HOME/.cache" && -w "$REAL_HOME/.cache" ]] \
    || die "Cache directory is not a writable non-symlink directory: $REAL_HOME/.cache"
  BASE_TMP="$REAL_HOME/.cache"
fi

CI_WORK=""
CLEANUP_DONE=0
cleanup() {
  local rc=$?
  if (( CLEANUP_DONE == 1 )); then
    return "$rc"
  fi
  CLEANUP_DONE=1
  set +e
  if [[ -n "${CI_WORK:-}" && -d "$CI_WORK" ]]; then
    rm -rf -- "$CI_WORK"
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

old_umask="$(umask)"
umask 077
CI_WORK="$(mktemp -d "$BASE_TMP/yab-ci.XXXXXX")"
mkdir -p -m 700 -- "$CI_WORK/tmp" "$CI_WORK/wt-scan" "$CI_WORK/bun-cache" "$CI_WORK/e2e-home"
EMPTY_IGNORE="$CI_WORK/empty.gitleaksignore"
: > "$EMPTY_IGNORE"
umask "$old_umask"

export TMPDIR="$CI_WORK/tmp"
export TMP="$CI_WORK/tmp"
export TEMP="$CI_WORK/tmp"

# Compute OOM-safe C++ build parallelism (hard-capped <=2 on <=8 GiB hosts,
# dropping to 1 under low MemAvailable or SwapFree because zram uses physical RAM).
MEM_TOTAL_KB="$(mem_field_kb MemTotal)"
MEM_AVAIL_MB="$(( $(mem_field_kb MemAvailable) / 1024 ))"
SWAP_FREE_MB="$(( $(mem_field_kb SwapFree) / 1024 ))"
CPU_COUNT="$(nproc 2>/dev/null || echo 1)"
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
  [[ "$RAW_CMAKE_JOBS" =~ ^[1-9][0-9]*$ ]] \
    || die "FLEET_CI_CMAKE_JOBS / CMAKE_BUILD_PARALLEL_LEVEL must be a positive integer (got '$RAW_CMAKE_JOBS')"
  if (( RAW_CMAKE_JOBS > MAX_JOBS )); then
    printf '[ci-local] clamping requested build jobs %d -> %d (MemAvail=%dMB SwapFree=%dMB MemTotal=%dMB)\n' \
      "$RAW_CMAKE_JOBS" "$MAX_JOBS" "$MEM_AVAIL_MB" "$SWAP_FREE_MB" "$((MEM_TOTAL_KB / 1024))"
    BUILD_JOBS="$MAX_JOBS"
  else
    BUILD_JOBS="$RAW_CMAKE_JOBS"
  fi
fi
export CMAKE_BUILD_PARALLEL_LEVEL="$BUILD_JOBS"

# Cap Node heap if node is used in any tooling
if [[ "${NODE_OPTIONS:-}" != *"--max-old-space-size"* ]]; then
  export NODE_OPTIONS="${NODE_OPTIONS:+${NODE_OPTIONS} }--max-old-space-size=1024"
fi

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

printf '[ci-local] repo=%s jobs=%d (max=%d) mem_avail=%dMB swap_free=%dMB strict=%d tmpdir=%s\n' \
  "$REPO_DIR" "$BUILD_JOBS" "$MAX_JOBS" "$MEM_AVAIL_MB" "$SWAP_FREE_MB" "$STRICT" "$TMPDIR"

# Stage 1: Shell & WebUI build script syntax checks
check_syntax() {
  local s
  local -a sh_scripts=(
    scripts/ci-local.sh
    omarchy/fetch-cef.sh
    omarchy/install.sh
    omarchy/qi.sh
    omarchy/core/tests/test_elf_binding.sh
    omarchy/core/tests/test_qi_sh.sh
  )
  for s in "${sh_scripts[@]}"; do
    [[ -f "$s" && ! -L "$s" ]] || die "Missing or symlinked script: $s"
    printf 'bash -n -- %s\n' "$s"
    bash -n -- "$s"
  done
  printf 'sh -n -- omarchy/qi.sh\n'
  sh -n -- omarchy/qi.sh

  [[ -f omarchy/ui/build.mjs && ! -L omarchy/ui/build.mjs ]] || die "Missing or symlinked omarchy/ui/build.mjs"
  printf 'node --check -- omarchy/ui/build.mjs\n'
  node --check -- omarchy/ui/build.mjs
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

build_webui() {
  BUN_DO_NOT_TRACK=1 XDG_CACHE_HOME="$CI_WORK/bun-cache" \
    bun run "$REPO_DIR/omarchy/ui/build.mjs"
  local f
  for f in "${UI_EXPECTED_FILES[@]}"; do
    [[ -s "$REPO_DIR/omarchy/ui/dist/$f" && ! -L "$REPO_DIR/omarchy/ui/dist/$f" ]] \
      || die "Expected non-empty WebUI bundle artifact missing: omarchy/ui/dist/$f"
  done
  printf 'Verified %d WebUI bundle artifacts in omarchy/ui/dist.\n' "${#UI_EXPECTED_FILES[@]}"
}
run_stage "WebUI bundle build (omarchy/ui/build.mjs)" build_webui

# Stage 3: Bounded incremental C++ build (never runs fetch-cef.sh or make install)
build_omarchy_cpp() {
  local omarchy_dir="$REPO_DIR/omarchy"
  local cef_cmake="$omarchy_dir/third_party/cef/cmake/FindCEF.cmake"
  local build_dir="$omarchy_dir/build"
  local cache_file="$build_dir/CMakeCache.txt"

  # Allow third_party/cef symlink (created by fetch-cef.sh), but NEVER download CEF here.
  if [[ ! -f "$cef_cmake" ]]; then
    die "CEF SDK not found at $cef_cmake; run omarchy/fetch-cef.sh manually (ci-local.sh never downloads CEF)"
  fi

  [[ ! -L "$build_dir" ]] || die "Refusing symlinked build directory: $build_dir"
  [[ ! -L "$cache_file" ]] || die "Refusing symlinked CMakeCache.txt: $cache_file"

  if [[ -f "$cache_file" ]]; then
    local cached_src cached_type cached_gen
    cached_src="$(awk -F= '/^CMAKE_HOME_DIRECTORY:INTERNAL=/ { print substr($0, index($0, "=") + 1); exit }' "$cache_file")"
    cached_type="$(awk -F= '/^CMAKE_BUILD_TYPE:STRING=/ { print substr($0, index($0, "=") + 1); exit }' "$cache_file")"
    cached_gen="$(awk -F= '/^CMAKE_GENERATOR:INTERNAL=/ { print substr($0, index($0, "=") + 1); exit }' "$cache_file")"

    [[ -n "$cached_src" && -d "$cached_src" ]] \
      || die "Invalid CMAKE_HOME_DIRECTORY in $cache_file: '$cached_src'"
    local canon_cached_src
    canon_cached_src="$(realpath -e -- "$cached_src")"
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
    env -u LD_LIBRARY_PATH -u APPDIR -u APPIMAGE -u OWD -u MAKEFLAGS -u GNUMAKEFLAGS -u MFLAGS \
      cmake -S "$omarchy_dir" -B "$build_dir" -DCMAKE_BUILD_TYPE=Release
  fi

  # Sequential target builds guarantee zero overlap under Unix Makefiles or Ninja
  # and fail fast on unit-test compile errors before heavy CEF linking.
  printf 'Building target qi-tests (jobs=%d)...\n' "$BUILD_JOBS"
  env -u LD_LIBRARY_PATH -u APPDIR -u APPIMAGE -u OWD -u MAKEFLAGS -u GNUMAKEFLAGS -u MFLAGS \
    CMAKE_BUILD_PARALLEL_LEVEL="$BUILD_JOBS" \
    cmake --build "$build_dir" --target qi-tests -j "$BUILD_JOBS"

  printf 'Building target qi (jobs=%d)...\n' "$BUILD_JOBS"
  env -u LD_LIBRARY_PATH -u APPDIR -u APPIMAGE -u OWD -u MAKEFLAGS -u GNUMAKEFLAGS -u MFLAGS \
    CMAKE_BUILD_PARALLEL_LEVEL="$BUILD_JOBS" \
    cmake --build "$build_dir" --target qi -j "$BUILD_JOBS"

  [[ -x "$build_dir/Release/qi-tests" && ! -L "$build_dir/Release/qi-tests" ]] \
    || die "Expected built binary missing: $build_dir/Release/qi-tests"
  [[ -x "$build_dir/Release/qi" && ! -L "$build_dir/Release/qi" ]] \
    || die "Expected built binary missing: $build_dir/Release/qi"
  [[ -f "$build_dir/Release/libqi_keyring.so" && ! -L "$build_dir/Release/libqi_keyring.so" ]] \
    || die "Expected built library missing: $build_dir/Release/libqi_keyring.so"

  # Sync fresh WebUI bundle into build/Release/ui even on UI-only edits where qi didn't relink.
  [[ ! -L "$build_dir/Release/ui" ]] || die "Refusing symlinked $build_dir/Release/ui"
  rm -rf -- "$build_dir/Release/ui"
  cp -a -- "$omarchy_dir/ui/dist" "$build_dir/Release/ui"
  local f
  for f in "${UI_EXPECTED_FILES[@]}"; do
    [[ -s "$build_dir/Release/ui/$f" && ! -L "$build_dir/Release/ui/$f" ]] \
      || die "Synced WebUI bundle artifact missing: $build_dir/Release/ui/$f"
  done
  printf 'Synced omarchy/ui/dist -> omarchy/build/Release/ui (%d verified artifacts).\n' "${#UI_EXPECTED_FILES[@]}"
}
run_stage "bounded C++ build (qi-tests -> qi, jobs=$BUILD_JOBS) + UI sync" build_omarchy_cpp

# Stage 4: Existing Omarchy unit, ELF binding, and qi.sh crash-recovery suites
run_omarchy_tests() {
  local release_dir="$REPO_DIR/omarchy/build/Release"
  printf 'Running qi-tests...\n'
  env -u LD_LIBRARY_PATH -u LD_PRELOAD -u APPDIR -u APPIMAGE -u OWD \
    -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u DISPLAY -u WAYLAND_DISPLAY \
    "$release_dir/qi-tests"

  printf 'Running test_elf_binding.sh...\n'
  env -u LD_LIBRARY_PATH -u LD_PRELOAD -u APPDIR -u APPIMAGE -u OWD \
    -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u DISPLAY -u WAYLAND_DISPLAY \
    bash -- "$REPO_DIR/omarchy/core/tests/test_elf_binding.sh" "$release_dir"

  printf 'Running test_qi_sh.sh...\n'
  env -u LD_LIBRARY_PATH -u LD_PRELOAD -u APPDIR -u APPIMAGE -u OWD \
    -u DBUS_SESSION_BUS_ADDRESS -u XDG_RUNTIME_DIR -u DISPLAY -u WAYLAND_DISPLAY \
    bash -- "$REPO_DIR/omarchy/core/tests/test_qi_sh.sh" "$release_dir/qi"
}
run_stage "omarchy unit, ELF binding & qi.sh suites" run_omarchy_tests

# Stage 5: Hermetic headless qi CLI E2E checks (zero real HOME/XDG/D-Bus/PATH leakage)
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

  run_qi_isolated() {
    env -i \
      HOME="$e2e_home" \
      USER="${USER:-ci}" \
      LANG="${LANG:-C.UTF-8}" \
      PATH="$e2e_bin:/usr/bin:/bin" \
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
  printf '%s\n' "$theme_out" | grep -q '^Theme: ci-synthetic ' \
    || die "qi --theme did not load synthetic theme name: $theme_out"
  printf '%s\n' "$theme_out" | grep -q 'accent = #12ab34' \
    || die "qi --theme did not resolve synthetic accent #12ab34: $theme_out"
  printf '%s\n' "$theme_out" | grep -qF "Source: $e2e_state/omarchy/current/theme" \
    || die "qi --theme did not report synthetic theme source: $theme_out"
  printf 'qi --theme -> synthetic ci-synthetic (#12ab34) verified.\n'

  # 3. --list-profiles --json (must detect synthetic Chromium profile with no live D-Bus)
  local prof_json
  prof_json="$(run_qi_isolated --list-profiles --json)"
  printf '%s\n' "$prof_json" | jq -e --arg cfg "$e2e_cfg/chromium" '
    type == "array"
    and length == 1
    and .[0].id == "chromium"
    and .[0].dir == $cfg
    and .[0].keyring_status == "basic"
    and any(.[0].profiles[]; .dir == "Default" and .name == "CI Synthetic Profile")
  ' >/dev/null || die "qi --list-profiles --json failed validation: $prof_json"
  local stripped_prof="${prof_json//"$e2e_home"/<E2E_HOME>}"
  if printf '%s\n' "$stripped_prof" | grep -qF "$REAL_HOME"; then
    die "qi --list-profiles --json leaked host REAL_HOME path: $stripped_prof"
  fi
  printf 'qi --list-profiles --json -> synthetic Chromium root (keyring_status=basic) verified.\n'

  # 4. --list-acps (must emit TSV rows with zero leaked REAL_HOME references)
  local acps_out tab=$'\t'
  acps_out="$(run_qi_isolated --list-acps)"
  printf '%s\n' "$acps_out" | grep -Eq "^(installed|missing  )${tab}[a-z0-9-]+${tab}" \
    || die "qi --list-acps output did not match expected TSV format"
  local stripped_acps="${acps_out//"$e2e_home"/<E2E_HOME>}"
  if printf '%s\n' "$stripped_acps" | grep -qF "$REAL_HOME"; then
    die "qi --list-acps leaked host REAL_HOME path in isolated PATH"
  fi
  local acp_rows
  acp_rows="$(printf '%s\n' "$acps_out" | wc -l)"
  printf 'qi --list-acps -> %s TSV harness rows verified (zero host HOME leakage).\n' "$acp_rows"
}
run_stage "hermetic headless qi CLI E2E (4 checks)" run_headless_e2e

# Stage 6: Fail-closed gitleaks secret scan
# Pinned upstream Yab initial import commit (Serafim Korablev | Yab: first public source)
# contains 11 upstream Swift/Kotlin/sync-vector test-vector hits; all fork commits and all
# omarchy/+scripts/+working-tree files must be 100% clean with zero .gitleaks.toml bypasses.
UPSTREAM_BASE="679760940650229bd08f1304bdc4fb2f5070315f"

check_no_gitleaks_overrides() {
  local p
  for p in .gitleaks.toml .gitleaksignore; do
    if [[ -e "$p" || -L "$p" ]]; then
      die "Refusing unexpected gitleaks override file in repository root: $p"
    fi
  done
  local nested
  nested="$(find . \( -path './.git' -o -path './omarchy/build' -o -path './omarchy/third_party' \) -prune \
    -o \( -name '.gitleaks.toml' -o -name '.gitleaksignore' \) -print)"
  if [[ -n "$nested" ]]; then
    printf 'Unexpected gitleaks override file in repository:\n%s\n' "$nested" >&2
    return 1
  fi
  printf 'No gitleaks override files found.\n'
}
run_stage "gitleaks override check" check_no_gitleaks_overrides

copy_for_scan() {
  local rel="$1"
  [[ -n "$rel" ]] || return 1
  if [[ "$rel" == /* || "$rel" == ".." || "$rel" == "../"* || "$rel" == *"/../"* || "$rel" == *"/.." ]]; then
    die "Refusing unsafe relative path during secret scan: $rel"
  fi
  [[ -f "$rel" && ! -L "$rel" ]] || return 1
  local canon
  canon="$(realpath -e -- "$rel")"
  [[ "$canon" == "$REPO_DIR/"* ]] || die "Refusing file resolving outside repo during secret scan: $rel -> $canon"
  local parent
  parent="$(dirname -- "$rel")"
  mkdir -p -- "$CI_WORK/wt-scan/$parent"
  cp -P -- "./$rel" "$CI_WORK/wt-scan/$rel"
  return 0
}

run_gitleaks_scan() {
  local git_top canon_top
  git_top="$(git rev-parse --show-toplevel 2>/dev/null || true)"
  [[ -n "$git_top" && -d "$git_top" ]] || die "Fail-closed: $REPO_DIR is not a git repository"
  canon_top="$(realpath -e -- "$git_top")"
  [[ "$canon_top" == "$REPO_DIR" ]] || die "Fail-closed: git toplevel '$canon_top' does not match REPO_DIR '$REPO_DIR'"

  git rev-parse --verify HEAD >/dev/null 2>&1 || die "Fail-closed: HEAD commit missing in $REPO_DIR"
  git cat-file -e "${UPSTREAM_BASE}^{commit}" 2>/dev/null \
    || die "Fail-closed: upstream base commit $UPSTREAM_BASE missing (shallow clone not supported for fail-closed history scan)"
  git merge-base --is-ancestor "$UPSTREAM_BASE" HEAD \
    || die "Fail-closed: upstream base commit $UPSTREAM_BASE is not an ancestor of HEAD"

  printf 'Scanning all fork git history (excluding pinned upstream import %s)...\n' "${UPSTREAM_BASE:0:8}"
  env -u GITLEAKS_CONFIG -u GITLEAKS_CONFIG_TOML TMPDIR="$CI_WORK/tmp" \
    gitleaks git --log-opts="--full-history -m --all ^$UPSTREAM_BASE" \
    --no-banner --redact --ignore-gitleaks-allow --gitleaks-ignore-path "$EMPTY_IGNORE"

  local staged_rc=0
  git diff --cached --quiet -- || staged_rc=$?
  if (( staged_rc == 1 )); then
    printf 'Scanning staged changes with gitleaks...\n'
    env -u GITLEAKS_CONFIG -u GITLEAKS_CONFIG_TOML TMPDIR="$CI_WORK/tmp" \
      gitleaks git --staged --no-banner --redact \
      --ignore-gitleaks-allow --gitleaks-ignore-path "$EMPTY_IGNORE"
  elif (( staged_rc > 1 )); then
    die "git diff --cached --quiet failed with exit code $staged_rc"
  fi

  # Write NUL-delimited file lists to a file (never < <(...)) so git errors fail closed.
  local wt_list="$CI_WORK/wt-files.nul"
  : > "$wt_list"
  git ls-files -z -- omarchy/ scripts/ >> "$wt_list"
  git diff -z --name-only --diff-filter=ACMRT >> "$wt_list"
  git ls-files -z --others --exclude-standard >> "$wt_list"

  local -A seen=()
  local copied=0 rel
  while IFS= read -r -d '' rel; do
    [[ -n "$rel" && -z "${seen[$rel]:-}" ]] || continue
    seen["$rel"]=1
    if copy_for_scan "$rel"; then
      copied=$((copied + 1))
    fi
  done < "$wt_list"

  (( copied > 0 )) || die "No tracked omarchy/scripts or working-tree files copied for gitleaks dir scan"
  printf 'Scanning %d omarchy/scripts/working-tree file(s) with gitleaks dir...\n' "$copied"
  env -u GITLEAKS_CONFIG -u GITLEAKS_CONFIG_TOML TMPDIR="$CI_WORK/tmp" \
    gitleaks dir --max-archive-depth 2 --no-banner --redact \
    --ignore-gitleaks-allow --gitleaks-ignore-path "$EMPTY_IGNORE" \
    -- "$CI_WORK/wt-scan"
}
run_stage "gitleaks secret scan" run_gitleaks_scan

printf '\n[ci-local] ALL STAGES PASSED (%d stages)\n' "$stages_run"
