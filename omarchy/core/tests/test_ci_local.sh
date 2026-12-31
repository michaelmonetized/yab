#!/usr/bin/env bash
# Offline R2 regression test suite for scripts/ci-local.sh and omarchy/install.sh.
# Runs completely isolated on lightweight synthetic temp fixtures (~200 KB disk,
# zero C++ rebuilds, zero 511 MB libcef copies, zero host HOME/repo mutations).
set -euo pipefail

SCRIPT_SOURCE="${BASH_SOURCE[0]:-}"
[[ -f "$SCRIPT_SOURCE" && ! -L "$SCRIPT_SOURCE" ]] || {
  printf 'FAIL: missing or symlinked test script: %s\n' "$SCRIPT_SOURCE" >&2
  exit 1
}
ROOT="$(CDPATH='' cd -- "$(dirname -- "$SCRIPT_SOURCE")/../../.." && pwd -P)"
CI_LOCAL="$ROOT/scripts/ci-local.sh"
INSTALL_SH="$ROOT/omarchy/install.sh"
UPSTREAM_BASE="679760940650229bd08f1304bdc4fb2f5070315f"

PASS_COUNT=0
FAIL_COUNT=0
TEST_ROOT=""
CLEANUP_DONE=0

safe_rm_dir() {
  local d="$1"
  if [[ -n "$d" && "$d" == /* && "$d" != "/" && ! -L "$d" && -d "$d" ]]; then
    find "$d" -type d ! -perm -u+rwx -exec chmod u+rwx -- {} + 2>/dev/null || true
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
  safe_rm_dir "${TEST_ROOT:-}"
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

pass() {
  PASS_COUNT=$((PASS_COUNT + 1))
  printf 'PASS: %s\n' "$1"
}

fail() {
  FAIL_COUNT=$((FAIL_COUNT + 1))
  printf 'FAIL: %s\n' "$1" >&2
  exit 1
}

resolve_bin() {
  local name="$1"
  local found=""
  if found="$(command -v "$name" 2>/dev/null)"; then
    readlink -f -- "$found"
    return 0
  fi
  if [[ -n "${HOME:-}" && -x "$HOME/.local/bin/$name" ]]; then
    readlink -f -- "$HOME/.local/bin/$name"
    return 0
  fi
  fail "required host binary not found on PATH: $name"
}

REAL_BASH="$(resolve_bin bash)"
REAL_PYTHON3="$(resolve_bin python3)"
REAL_GIT="$(resolve_bin git)"
REAL_GITLEAKS="$(resolve_bin gitleaks)"
REAL_JQ="$(resolve_bin jq)"
REAL_CAT="$(resolve_bin cat)"
REAL_RM="$(resolve_bin rm)"
REAL_SLEEP="$(resolve_bin sleep)"
REAL_MKFIFO="$(resolve_bin mkfifo)"
REAL_DIRNAME="$(resolve_bin dirname)"
REAL_READLINK="$(resolve_bin readlink)"
REAL_PRINTF=""
if REAL_PRINTF="$(type -P printf 2>/dev/null)" && [[ -x "$REAL_PRINTF" ]]; then
  REAL_PRINTF="$(readlink -f -- "$REAL_PRINTF")"
elif [[ -x /usr/bin/printf ]]; then
  REAL_PRINTF="$(readlink -f -- /usr/bin/printf)"
else
  fail "required external host binary not found: printf"
fi

# Pick a disk-backed scratch parent disjoint from $ROOT (never tmpfs/ramfs or symlinked cache).
SCRATCH_PARENT=""
if [[ -n "${TMPDIR:-}" && -d "$TMPDIR" && ! -L "$TMPDIR" ]]; then
  cand="$(readlink -f -- "$TMPDIR")"
  cand_fs="$(LC_ALL=C stat -f -c '%T' -- "$cand" 2>/dev/null || true)"
  if [[ "$cand" != "$ROOT" && "$cand" != "$ROOT/"* && -n "$cand_fs" && "$cand_fs" != "tmpfs" && "$cand_fs" != "ramfs" ]]; then
    SCRATCH_PARENT="$cand"
  fi
fi
if [[ -z "$SCRATCH_PARENT" ]]; then
  [[ -n "${HOME:-}" && -d "$HOME" && ! -L "$HOME" ]] || fail "HOME must be a non-symlink directory"
  home_real="$(readlink -f -- "$HOME")"
  [[ ! -L "$home_real/.cache" ]] || fail "HOME/.cache must not be a symlink"
  mkdir -p -- "$home_real/.cache"
  SCRATCH_PARENT="$home_real/.cache"
fi

old_umask="$(umask)"
umask 077
TEST_ROOT="$(mktemp -d -- "$SCRATCH_PARENT/yab-ci-test.XXXXXX")"
umask "$old_umask"

# Assemble synthetic secret & allow-tag dynamically at runtime so this test
# script contains zero literal secret patterns.
SYNTH_PREFIX="gh"
SYNTH_PREFIX="${SYNTH_PREFIX}p_"
SYNTH_TOKEN="${SYNTH_PREFIX}9kLm2NpQr8StUv3WxYz7AbCd4EfGh6IjKl5Q"
SYNTH_LINE="const token = \"${SYNTH_TOKEN}\";"
ALLOW_TAG="gitleaks"
ALLOW_TAG="${ALLOW_TAG}:allow"
SYNTH_ALLOW_LINE="const token = \"${SYNTH_TOKEN}\"; // ${ALLOW_TAG}"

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

# Allowlisted stub bin directory: stub heavy build tools (bun/cmake/make/c++),
# keep real bash/sh/python3/git/gitleaks/jq/node/coreutils.
make_stub_bin() {
  local bin_dir="$1"
  local inc_gitleaks="${2:-1}"
  mkdir -p -- "$bin_dir"

  cat > "$bin_dir/bun" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
# Verify strict Bun isolation & BUN_* scrubbing on both `bun run` and `bun test`.
if [[ "${BUN_DO_NOT_TRACK:-}" != "1" ]]; then
  printf 'bun-stub: expected BUN_DO_NOT_TRACK=1 (got %q)\n' "${BUN_DO_NOT_TRACK:-}" >&2
  exit 2
fi
if [[ -n "${BUN_TEST_VAR+x}" ]]; then
  printf 'bun-stub: leaked ambient BUN_TEST_VAR=%s\n' "$BUN_TEST_VAR" >&2
  exit 2
fi
if [[ "${HOME:-}" != */bun-home || "${XDG_CONFIG_HOME:-}" != */bun-home/.config || "${XDG_CACHE_HOME:-}" != */bun-cache || "${TMPDIR:-}" != */tmp ]]; then
  printf 'bun-stub: missing isolated HOME/XDG/TMPDIR (HOME=%q XDG_CONFIG_HOME=%q XDG_CACHE_HOME=%q TMPDIR=%q)\n' \
    "${HOME:-}" "${XDG_CONFIG_HOME:-}" "${XDG_CACHE_HOME:-}" "${TMPDIR:-}" >&2
  exit 2
fi
# Simulate `bun run <repo>/omarchy/ui/build.mjs` by populating omarchy/ui/dist artifacts.
if [[ "${1:-}" == "run" && -n "${2:-}" && "${2}" == */omarchy/ui/build.mjs ]]; then
  ui_dir="$(dirname -- "$2")"
  mkdir -p -- "$ui_dir/dist"
  for f in tokens.css sidebar.js palette.js peek.js find.js agent.js newtab.js library.js settings.js profiles.js; do
    printf '/* stub %s */\n' "$f" > "$ui_dir/dist/$f"
  done
  exit 0
fi
# Simulate `bun test <repo>/omarchy/ui/tests` (canonical absolute path only).
if [[ "${1:-}" == "test" && -n "${2:-}" && "${2}" == /*/omarchy/ui/tests && -d "${2}" ]]; then
  if [[ -f "${2}/FAIL_NOW" ]]; then
    printf 'bun-stub: simulated test failure\n' >&2
    exit 1
  fi
  if [[ -f "${2}/DELETE_DIST" ]]; then
    rm -f -- "$(dirname -- "${2}")/dist/sidebar.js"
  fi
  printf 'bun-stub: tested %s\n' "${2}"
  exit 0
fi
printf 'bun-stub: unexpected arguments: %s\n' "$*" >&2
exit 2
EOF
  chmod 0755 "$bin_dir/bun"

  cat > "$bin_dir/cmake" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
# Simulate configure (-S ... -B ...) and build (--build ... --target ...) without compiling C++.
if [[ "${1:-}" == "-S" ]]; then
  src="$2"
  bdir="$4"
  mkdir -p -- "$bdir/Release"
  cat > "$bdir/CMakeCache.txt" <<CACHE
CMAKE_HOME_DIRECTORY:INTERNAL=$src
CMAKE_BUILD_TYPE:STRING=Release
CMAKE_GENERATOR:INTERNAL=Unix Makefiles
CACHE
  printf 'all:\n\t@true\n' > "$bdir/Makefile"
  exit 0
fi
if [[ "${1:-}" == "--build" ]]; then
  bdir="$2"
  mkdir -p -- "$bdir/Release"
  cat > "$bdir/Release/qi-tests" <<'QT'
#!/usr/bin/env bash
echo "qi-tests: stub OK"
exit 0
QT
  chmod 0755 "$bdir/Release/qi-tests"
  cat > "$bdir/Release/qi" <<'QI'
#!/usr/bin/env bash
set -euo pipefail
_qi_rest="${PATH:+${PATH}:}"
while [[ -n "$_qi_rest" ]]; do
  _qi_seg="${_qi_rest%%:*}"
  _qi_rest="${_qi_rest#*:}"
  if [[ -z "$_qi_seg" || "$_qi_seg" != /* || "$_qi_seg" == *$'\n'* || "$_qi_seg" == *$'\r'* ]]; then
    printf 'qi-stub: refusing tainted PATH segment: %q (PATH=%q)\n' "$_qi_seg" "${PATH:-}" >&2
    exit 2
  fi
done
case "${1:-}" in
  --version)
    echo "qi 2.1.0-stub"
    ;;
  --theme)
    echo "Theme: ci-synthetic (dark)"
    echo "Source: ${XDG_STATE_HOME}/omarchy/current/theme"
    echo "accent = #12ab34"
    ;;
  --list-profiles)
    printf '[{"id":"chromium","dir":"%s/chromium","keyring_status":"basic","profiles":[{"dir":"Default","name":"CI Synthetic Profile"}]}]\n' "${XDG_CONFIG_HOME}"
    ;;
  --list-acps)
    printf 'missing  \tclaude-acp\t@agentclientprotocol/claude-agent-acp\n'
    ;;
  *)
    exit 0
    ;;
esac
QI
  chmod 0755 "$bdir/Release/qi"
  printf 'stub-keyring\n' > "$bdir/Release/libqi_keyring.so"
  exit 0
fi
exit 0
EOF
  chmod 0755 "$bin_dir/cmake"

  for stub in make c++ pkg-config readelf nm; do
    printf '#!/usr/bin/env bash\nexit 0\n' > "$bin_dir/$stub"
    chmod 0755 "$bin_dir/$stub"
  done

  # Minimal node stub supporting --check (avoids relying on host vite-plus shim XDG state).
  cat > "$bin_dir/node" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
if [[ "${1:-}" == "--check" ]]; then
  shift
  [[ "${1:-}" == "--" ]] && shift
  [[ -f "${1:-}" ]] || exit 1
  exit 0
fi
exit 0
EOF
  chmod 0755 "$bin_dir/node"

  ln -sf "$REAL_PYTHON3" "$bin_dir/python3"
  ln -sf "$REAL_GIT" "$bin_dir/git"
  ln -sf "$REAL_JQ" "$bin_dir/jq"
  if [[ "$inc_gitleaks" == "1" ]]; then
    ln -sf "$REAL_GITLEAKS" "$bin_dir/gitleaks"
  fi

  local tool resolved
  for tool in \
    bash sh find mktemp mkdir rm cp mv chmod \
    dirname basename env awk grep sed tr cat uname sort tail head ls stat wc readlink nproc; do
    if resolved="$(command -v "$tool" 2>/dev/null)"; then
      resolved="$(readlink -f -- "$resolved")"
      if [[ ! -e "$bin_dir/$tool" ]]; then
        ln -sf "$resolved" "$bin_dir/$tool"
      fi
    fi
  done
}

git_clean() {
  local repo_dir="$1"
  shift
  env -i \
    PATH="/usr/bin:/bin" \
    HOME="$repo_dir" \
    GIT_AUTHOR_NAME="Michael C. Hurley" \
    GIT_AUTHOR_EMAIL="test@example.com" \
    GIT_COMMITTER_NAME="Michael C. Hurley" \
    GIT_COMMITTER_EMAIL="test@example.com" \
    "$REAL_GIT" -C "$repo_dir" "$@"
}

populate_stub_omarchy() {
  local repo_dir="$1"
  local cef_target="$2"
  mkdir -p -- \
    "$repo_dir/scripts" \
    "$repo_dir/omarchy/core/tests" \
    "$repo_dir/omarchy/ui/tests" \
    "$repo_dir/omarchy/third_party" \
    "$cef_target/cmake"

  printf '# stub FindCEF\n' > "$cef_target/cmake/FindCEF.cmake"
  ln -sfn "$cef_target" "$repo_dir/omarchy/third_party/cef"

  cat > "$repo_dir/.gitignore" <<'EOF'
/omarchy/third_party/
/omarchy/build/
/omarchy/ui/dist/
/omarchy/ui/node_modules/
EOF
  printf 'cmake_minimum_required(VERSION 3.21)\nproject(qi)\n' > "$repo_dir/omarchy/CMakeLists.txt"
  printf 'export default {};\n' > "$repo_dir/omarchy/ui/build.mjs"
  printf 'export {};\n' > "$repo_dir/omarchy/ui/tests/smoke.test.ts"
  printf '#!/usr/bin/env bash\nexit 0\n' > "$repo_dir/scripts/ci-local.sh"
  # Fail loudly (exit 97) if ci-local.sh ever invokes fetch-cef.sh or install.sh!
  printf '#!/usr/bin/env bash\nexit 97\n' > "$repo_dir/omarchy/fetch-cef.sh"
  printf '#!/usr/bin/env bash\nexit 97\n' > "$repo_dir/omarchy/install.sh"
  printf '#!/bin/sh\nexit 0\n' > "$repo_dir/omarchy/qi.sh"
  printf '#!/usr/bin/env bash\nexit 0\n' > "$repo_dir/omarchy/core/tests/test_elf_binding.sh"
  printf '#!/usr/bin/env bash\nexit 0\n' > "$repo_dir/omarchy/core/tests/test_qi_sh.sh"
  printf '#!/usr/bin/env bash\nexit 0\n' > "$repo_dir/omarchy/core/tests/test_ci_local.sh"
  chmod 0755 \
    "$repo_dir/scripts/ci-local.sh" \
    "$repo_dir/omarchy/fetch-cef.sh" \
    "$repo_dir/omarchy/install.sh" \
    "$repo_dir/omarchy/qi.sh" \
    "$repo_dir/omarchy/core/tests/test_elf_binding.sh" \
    "$repo_dir/omarchy/core/tests/test_qi_sh.sh" \
    "$repo_dir/omarchy/core/tests/test_ci_local.sh"
}

# Build a lightweight git repo with UPSTREAM_BASE as ancestor via read-only
# objects/info/alternates (~200 KB disk, zero repo copy, zero worktrees).
init_upstream_fixture() {
  local repo_dir="$1"
  local cef_target="$2"
  mkdir -p -- "$repo_dir"
  git_clean "$repo_dir" init -q -b main
  git_clean "$repo_dir" config user.name "Michael C. Hurley"
  git_clean "$repo_dir" config user.email "test@example.com"
  printf '%s\n' "$ROOT/.git/objects" > "$repo_dir/.git/objects/info/alternates"
  git_clean "$repo_dir" read-tree "$UPSTREAM_BASE"
  git_clean "$repo_dir" checkout-index -f --prefix=./ -- $(git_clean "$repo_dir" ls-files -- scripts/)
  populate_stub_omarchy "$repo_dir" "$cef_target"
  # Explicit add only (never `git add -A`) so un-checked-out upstream files stay
  # intact in the commit tree and `--diff-filter=d` ignores them.
  git_clean "$repo_dir" add -- \
    .gitignore \
    scripts/ci-local.sh \
    omarchy/CMakeLists.txt \
    omarchy/ui/build.mjs \
    omarchy/ui/tests/smoke.test.ts \
    omarchy/fetch-cef.sh \
    omarchy/install.sh \
    omarchy/qi.sh \
    omarchy/core/tests/test_elf_binding.sh \
    omarchy/core/tests/test_qi_sh.sh \
    omarchy/core/tests/test_ci_local.sh
  local tree_sha commit_sha
  tree_sha="$(git_clean "$repo_dir" write-tree)"
  commit_sha="$(git_clean "$repo_dir" commit-tree "$tree_sha" -p "$UPSTREAM_BASE" -m "Fixture fork commit")"
  git_clean "$repo_dir" update-ref refs/heads/main "$commit_sha"
}

init_plain_git_fixture() {
  local repo_dir="$1"
  local cef_target="$2"
  mkdir -p -- "$repo_dir"
  populate_stub_omarchy "$repo_dir" "$cef_target"
  git_clean "$repo_dir" init -q -b main
  git_clean "$repo_dir" config user.name "Michael C. Hurley"
  git_clean "$repo_dir" config user.email "test@example.com"
  git_clean "$repo_dir" add -- \
    .gitignore \
    scripts/ci-local.sh \
    omarchy/CMakeLists.txt \
    omarchy/ui/build.mjs \
    omarchy/ui/tests/smoke.test.ts \
    omarchy/fetch-cef.sh \
    omarchy/install.sh \
    omarchy/qi.sh \
    omarchy/core/tests/test_elf_binding.sh \
    omarchy/core/tests/test_qi_sh.sh \
    omarchy/core/tests/test_ci_local.sh
  git_clean "$repo_dir" commit -q -m "Plain fixture without upstream base"
}

LAST_RC=0
LAST_OUT=""
run_ci() {
  local home_dir="$1"
  local bin_dir="$2"
  local repo_dir="$3"
  shift 3
  local ci_script="$CI_LOCAL"
  local -a extra_env=()
  local -a cli_args=()
  local in_args=0
  local has_active_override=0
  local item
  for item in "$@"; do
    if (( in_args == 0 )) && [[ "$item" == "--" ]]; then
      in_args=1
      continue
    fi
    if (( in_args == 0 )); then
      if [[ "$item" == __SCRIPT__=* ]]; then
        ci_script="${item#__SCRIPT__=}"
      else
        extra_env+=("$item")
        if [[ "$item" == _YAB_CI_ACTIVE_REPO=* ]]; then
          has_active_override=1
        fi
      fi
    else
      cli_args+=("$item")
    fi
  done

  local -a full_env=(
    "HOME=$home_dir"
    "PATH=$bin_dir"
    "LANG=C.UTF-8"
    "LC_ALL=C.UTF-8"
    "FLEET_CI_REPO_DIR=$repo_dir"
  )
  if (( has_active_override == 0 )); then
    full_env+=("_YAB_CI_ACTIVE_REPO=${_YAB_CI_ACTIVE_REPO:-$ROOT}")
  fi
  if (( ${#extra_env[@]} > 0 )); then
    full_env+=("${extra_env[@]}")
  fi

  LAST_RC=0
  LAST_OUT="$(env -i "${full_env[@]}" "$REAL_BASH" -- "$ci_script" "${cli_args[@]}" 2>&1)" || LAST_RC=$?
}

assert_rc() {
  local expected="$1"
  local label="$2"
  if [[ "$LAST_RC" -ne "$expected" ]]; then
    printf -- '--- output (%s) ---\n%s\n---\n' "$label" "$LAST_OUT" >&2
    fail "$label: expected exit code $expected, got $LAST_RC"
  fi
}

assert_match() {
  local pattern="$1"
  local label="$2"
  if ! grep -Eq -- "$pattern" <<< "$LAST_OUT"; then
    printf -- '--- output (%s) ---\n%s\n---\n' "$label" "$LAST_OUT" >&2
    fail "$label: output did not match /$pattern/"
  fi
}

make_fixture_case() {
  local name="$1"
  local mode="${2:-upstream}"
  local inc_gl="${3:-1}"
  FX_DIR="$TEST_ROOT/$name"
  FX_HOME="$FX_DIR/home"
  FX_TMP="$FX_HOME/tmp"
  FX_BIN="$FX_DIR/bin"
  FX_REPO="$FX_DIR/repo"
  FX_CEF="$FX_HOME/.cache/qi-cef/cef_stub"
  mkdir -p -- "$FX_TMP"
  make_stub_bin "$FX_BIN" "$inc_gl"
  if [[ "$mode" == "upstream" ]]; then
    init_upstream_fixture "$FX_REPO" "$FX_CEF"
  else
    init_plain_git_fixture "$FX_REPO" "$FX_CEF"
  fi
}

# 1. CLI flags, strict 0|1 bool & positive-int validation, clean full-pipeline exit 0
make_fixture_case "cli-clean" "upstream" 1

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" "FLEET_CI_STRICT=true" -- --help
assert_rc 0 "--help exits 0 even with invalid FLEET_CI_STRICT"
assert_match "Usage: scripts/ci-local\\.sh" "--help usage text"

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" -- --bogus-flag
assert_rc 2 "unknown flag exits 2"

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" "FLEET_CI_STRICT=yes" --
assert_rc 1 "invalid FLEET_CI_STRICT fails closed"
assert_match "must be 0 or 1" "invalid FLEET_CI_STRICT message"

for kv in "FLEET_CI_CMAKE_JOBS=0" "FLEET_CI_CMAKE_JOBS=abc" "FLEET_CI_CMAKE_JOBS=-2"; do
  run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" "$kv" --
  assert_rc 1 "invalid $kv fails closed"
  assert_match "must be a positive integer" "invalid $kv message"
done

# Clean full end-to-end fixture (verifies intentional omarchy/third_party/cef symlink passes!)
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" "FLEET_CI_STRICT=1" --
assert_rc 0 "clean UPSTREAM_BASE-ancestor fixture passes all stages (preserving omarchy/third_party/cef symlink)"
assert_match "WebUI offline tests" "WebUI offline tests stage ran"
assert_match "bun-stub: tested .*/omarchy/ui/tests" "bun test ran on canonical omarchy/ui/tests"
assert_match "ALL STAGES PASSED" "all stages passed banner"
[[ -d "$FX_TMP" ]] || fail "caller TMPDIR must survive ci-local.sh exit"

# Valid external non-symlink TMPDIR upgrades cleanly to $HOME/.cache/yab-ci.*
EXT_TMP="$FX_DIR/ext-tmp"
mkdir -p -- "$EXT_TMP"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$EXT_TMP" --
assert_rc 0 "valid external non-symlink TMPDIR upgrades cleanly to HOME/.cache"
assert_match "tmpdir=${FX_HOME}/\\.cache/yab-ci\\." "upgraded TMPDIR under HOME/.cache"
[[ -d "$EXT_TMP" ]] || fail "external caller TMPDIR must survive ci-local.sh exit"
pass "CLI validation, clean full-pipeline pass (with omarchy/third_party/cef symlink), and TMPDIR upgrade"

# 2. Path & symlink fail-closed hardening (TMPDIR, HOME/.cache, FLEET_CI_REPO_DIR, SCRIPT_SOURCE, omarchy/, scripts/, .git, recursion)
make_fixture_case "path-hardening" "upstream" 1

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=relative/tmp" --
assert_rc 1 "relative TMPDIR rejected"
assert_match "must be an absolute path" "relative TMPDIR msg"

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=/" --
assert_rc 1 "root TMPDIR rejected"
assert_match "refusing root directory as TMPDIR" "root TMPDIR msg"

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP/../tmp" --
assert_rc 1 "'..' in TMPDIR rejected"
assert_match "refusing '\\.\\.' component in TMPDIR" "dotdot TMPDIR msg"

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=${FX_TMP}"$'\n'"bad" --
assert_rc 1 "newline in TMPDIR rejected"
assert_match "refusing newline in TMPDIR" "newline TMPDIR msg"

ln -s "$FX_TMP" "$FX_HOME/tmp-link"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_HOME/tmp-link" --
assert_rc 1 "direct symlink TMPDIR rejected"
assert_match "refusing symlinked TMPDIR" "direct symlink TMPDIR msg"

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_HOME/tmp-link/" --
assert_rc 1 "trailing-slash symlink TMPDIR rejected"
assert_match "refusing symlinked TMPDIR" "trailing-slash symlink TMPDIR msg"

mkdir -p -- "$FX_TMP/sub"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_HOME/tmp-link/sub" --
assert_rc 1 "ancestor symlink TMPDIR rejected"
assert_match "refusing symlinked TMPDIR or symlink component" "ancestor symlink TMPDIR msg"

mkdir -p -- "$FX_REPO/in-repo-tmp"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_REPO/in-repo-tmp" --
rm -rf -- "$FX_REPO/in-repo-tmp"
assert_rc 1 "in-repo TMPDIR rejected"
assert_match "Refusing TMPDIR inside repository directory" "in-repo TMPDIR msg"

# Symlinked FLEET_CI_REPO_DIR rejected
ln -s "$FX_REPO" "$FX_DIR/repo-link"
run_ci "$FX_HOME" "$FX_BIN" "$FX_DIR/repo-link" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_DIR/repo-link"
assert_rc 1 "symlinked FLEET_CI_REPO_DIR rejected"
assert_match "refusing symlink FLEET_CI_REPO_DIR" "symlink FLEET_CI_REPO_DIR msg"

# Symlinked SCRIPT_SOURCE (created strictly inside TEST_ROOT) rejected
ln -s "$CI_LOCAL" "$FX_DIR/ci-local-link.sh"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "__SCRIPT__=$FX_DIR/ci-local-link.sh" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_DIR/ci-local-link.sh"
assert_rc 1 "symlinked SCRIPT_SOURCE rejected"
assert_match "refusing symlinked script path" "symlink SCRIPT_SOURCE msg"

# Symlinked HOME/.cache rejected when TMPDIR unset
mv "$FX_HOME/.cache" "$FX_DIR/real-cache"
ln -s "$FX_DIR/real-cache" "$FX_HOME/.cache"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" --
rm -f -- "$FX_HOME/.cache"
mv "$FX_DIR/real-cache" "$FX_HOME/.cache"
assert_rc 1 "symlinked HOME/.cache rejected when TMPDIR unset"
assert_match "Refusing symlinked cache directory" "symlink cache msg"

# Symlinked omarchy/ directory rejected
mv "$FX_REPO/omarchy" "$FX_DIR/real-omarchy"
ln -s "$FX_DIR/real-omarchy" "$FX_REPO/omarchy"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy"
mv "$FX_DIR/real-omarchy" "$FX_REPO/omarchy"
assert_rc 1 "symlinked omarchy/ directory rejected"
assert_match "refusing symlink omarchy directory" "symlink omarchy msg"

# Symlinked scripts/ directory rejected
mv "$FX_REPO/scripts" "$FX_DIR/real-scripts"
ln -s "$FX_DIR/real-scripts" "$FX_REPO/scripts"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/scripts"
mv "$FX_DIR/real-scripts" "$FX_REPO/scripts"
assert_rc 1 "symlinked scripts/ directory rejected"
assert_match "refusing symlink scripts directory" "symlink scripts msg"

# Symlinked .git rejected
mv "$FX_REPO/.git" "$FX_DIR/real-git"
ln -s "$FX_DIR/real-git" "$FX_REPO/.git"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/.git"
mv "$FX_DIR/real-git" "$FX_REPO/.git"
assert_rc 1 "symlinked .git rejected"
assert_match "Refusing symlinked \\.git" "symlink .git msg"

# Symlinked omarchy/third_party parent directory itself rejected (even though third_party/cef symlink is allowed)
mv "$FX_REPO/omarchy/third_party" "$FX_DIR/real-third-party"
ln -s "$FX_DIR/real-third-party" "$FX_REPO/omarchy/third_party"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/third_party"
mv "$FX_DIR/real-third-party" "$FX_REPO/omarchy/third_party"
assert_rc 1 "symlinked omarchy/third_party parent directory rejected"
assert_match "refusing symlink omarchy/third_party directory" "symlink third_party msg"

# Symlinked omarchy/ui/tests directory rejected
mv "$FX_REPO/omarchy/ui/tests" "$FX_DIR/real-ui-tests"
ln -s "$FX_DIR/real-ui-tests" "$FX_REPO/omarchy/ui/tests"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/ui/tests"
mv "$FX_DIR/real-ui-tests" "$FX_REPO/omarchy/ui/tests"
assert_rc 1 "symlinked omarchy/ui/tests directory rejected"
assert_match "refusing symlink omarchy/ui/tests directory" "symlink ui/tests msg"

# Symlinked test file inside omarchy/ui/tests rejected BEFORE executing bun test
printf 'export {};\n' > "$FX_DIR/ext-test.test.ts"
ln -s "$FX_DIR/ext-test.test.ts" "$FX_REPO/omarchy/ui/tests/evil.test.ts"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/ui/tests/evil.test.ts" "$FX_DIR/ext-test.test.ts"
assert_rc 1 "symlinked file inside omarchy/ui/tests rejected"
assert_match "refusing symlinked file in omarchy/ui/tests" "symlink ui/tests file msg"

# Symlinked subdirectory inside omarchy/ui/tests rejected BEFORE executing bun test
mkdir -p -- "$FX_DIR/ext-sub"
ln -s "$FX_DIR/ext-sub" "$FX_REPO/omarchy/ui/tests/sub-link"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/ui/tests/sub-link"
assert_rc 1 "symlinked subdirectory inside omarchy/ui/tests rejected"
assert_match "refusing symlinked directory in omarchy/ui/tests" "symlink ui/tests dir msg"

# Empty omarchy/ui/tests (zero *.test.ts files) fails closed
mv "$FX_REPO/omarchy/ui/tests/smoke.test.ts" "$FX_DIR/smoke.test.ts.bak"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
mv "$FX_DIR/smoke.test.ts.bak" "$FX_REPO/omarchy/ui/tests/smoke.test.ts"
assert_rc 1 "empty omarchy/ui/tests fails closed"
assert_match "no \\*\\.test\\.ts files found in omarchy/ui/tests" "empty ui/tests msg"

# Failing bun test fails closed BEFORE cmake runs
rm -rf -- "$FX_REPO/omarchy/build"
: > "$FX_REPO/omarchy/ui/tests/FAIL_NOW"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/ui/tests/FAIL_NOW"
assert_rc 1 "failing bun test fails closed before cmake"
[[ ! -e "$FX_REPO/omarchy/build/CMakeCache.txt" ]] || fail "cmake must not run when bun test fails"

# Post-bun-test deleted dist artifact fails closed
: > "$FX_REPO/omarchy/ui/tests/DELETE_DIST"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/ui/tests/DELETE_DIST"
assert_rc 1 "deleted omarchy/ui/dist artifact after bun test fails closed"
assert_match "Expected non-empty WebUI bundle artifact missing: omarchy/ui/dist/sidebar\\.js" "missing post-test dist msg"

# Same-repo recursion guard (_YAB_CI_ACTIVE_REPO)
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" "_YAB_CI_ACTIVE_REPO=$FX_REPO" --
assert_rc 1 "same-repo recursion guard fails closed"
assert_match "Refusing nested recursive invocation" "recursion guard msg"
pass "TMPDIR, HOME/.cache, FLEET_CI_REPO_DIR, SCRIPT_SOURCE, omarchy/, scripts/, third_party/, .git & recursion hardening"

# 3. Override preflight (root/broken/nested/tracked-pruned), missing gitleaks, missing/non-ancestor UPSTREAM_BASE
make_fixture_case "preflight" "upstream" 0

run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
assert_rc 1 "missing gitleaks fails closed"
assert_match "Required tool not found on PATH: gitleaks" "missing gitleaks msg"

printf 'fake:fp:1\n' > "$FX_REPO/.gitleaksignore"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/.gitleaksignore"
assert_rc 1 "root .gitleaksignore fails BEFORE missing gitleaks"
assert_match "unexpected gitleaks override file" "root override msg"

ln -s "$FX_DIR/nonexistent.toml" "$FX_REPO/.gitleaks.toml"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/.gitleaks.toml"
assert_rc 1 "broken symlink .gitleaks.toml rejected"
assert_match "unexpected gitleaks override file" "broken symlink override msg"

mkdir -p -- "$FX_REPO/omarchy/nested"
printf 'fake:fp:1\n' > "$FX_REPO/omarchy/nested/.gitleaksignore"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -rf -- "$FX_REPO/omarchy/nested"
assert_rc 1 "nested .gitleaksignore rejected"
assert_match "Unexpected gitleaks override file" "nested override msg"

mkdir -p -- "$FX_REPO/omarchy/build"
printf 'fake:fp:1\n' > "$FX_REPO/omarchy/build/.gitleaksignore"
git_clean "$FX_REPO" add -f -- omarchy/build/.gitleaksignore
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
git_clean "$FX_REPO" rm -q -f -- omarchy/build/.gitleaksignore
assert_rc 1 "tracked override inside pruned omarchy/build caught via git ls-files"
assert_match "Unexpected tracked gitleaks override file" "tracked pruned override msg"

# Missing UPSTREAM_BASE (plain repo without alternates) fails closed
make_fixture_case "no-upstream" "plain" 1
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
assert_rc 1 "missing UPSTREAM_BASE fails closed"
assert_match "upstream base commit .* missing" "missing upstream base msg"

# Non-ancestor UPSTREAM_BASE (orphan commit with alternates present) fails closed
printf '%s\n' "$ROOT/.git/objects" > "$FX_REPO/.git/objects/info/alternates"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
assert_rc 1 "non-ancestor UPSTREAM_BASE fails closed"
assert_match "is not an ancestor of HEAD" "non-ancestor upstream base msg"
pass "gitleaks override preflight, missing gitleaks, and missing/non-ancestor UPSTREAM_BASE fail-closed"

# 4. Non-vacuous dynamic env scrubbing + real gitleaks E2E (fork history HEAD~1, staged, unstaged allow-bypass)
make_fixture_case "gitleaks-e2e" "upstream" 1

# Inject env-scrub assertion inside fixture's test_qi_sh.sh
cat > "$FX_REPO/omarchy/core/tests/test_qi_sh.sh" <<'EOF'
#!/usr/bin/env bash
set -euo pipefail
for v in QI_TEST_VAR OMAWEB_TEST_VAR BUN_TEST_VAR DISPLAY WAYLAND_DISPLAY \
  PYTHONPATH PYTHONSTARTUP BASH_ENV ENV CDPATH \
  GIT_DIR GIT_WORK_TREE GIT_CONFIG_PARAMETERS GIT_CONFIG_COUNT GIT_CONFIG_KEY_0 \
  GITLEAKS_CONFIG GITLEAKS_CONFIG_TOML; do
  if [[ -n "${!v+x}" ]]; then
    printf 'LEAKED ENV VAR: %s=%s\n' "$v" "${!v}" >&2
    exit 1
  fi
done
exit 0
EOF
chmod 0755 "$FX_REPO/omarchy/core/tests/test_qi_sh.sh"
git_clean "$FX_REPO" add -- omarchy/core/tests/test_qi_sh.sh
git_clean "$FX_REPO" commit -q -m "add env scrub assertion"

CLEAN_DECOY="$FX_DIR/clean-decoy"
DIRTY_DECOY="$FX_DIR/dirty-decoy"
init_upstream_fixture "$CLEAN_DECOY" "$FX_CEF"
init_upstream_fixture "$DIRTY_DECOY" "$FX_CEF"
printf '%s\n' "$SYNTH_LINE" > "$DIRTY_DECOY/omarchy/decoy_leak.cc"
git_clean "$DIRTY_DECOY" add -- omarchy/decoy_leak.cc
git_clean "$DIRTY_DECOY" commit -q -m "dirty decoy commit"

POISON_GL="$FX_DIR/allow-all.toml"
cat > "$POISON_GL" <<'EOF'
title = "poison allow all"
[allowlist]
regexes = [".*"]
EOF
POISON_BASH="$FX_DIR/poison.sh"
cat > "$POISON_BASH" <<EOF
if [[ "\${_YAB_CI_ACTIVE_REPO:-}" == "$FX_REPO" ]]; then
  exit 99
fi
EOF
POISON_PY="$FX_DIR/poison.py"
printf 'raise SystemExit(98)\n' > "$POISON_PY"

# Clean repo + dirty GIT_DIR decoy + allow-all GITLEAKS_CONFIG + poisoned env MUST PASS
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" \
  "TMPDIR=$FX_TMP" \
  "QI_TEST_VAR=leak" \
  "OMAWEB_TEST_VAR=leak" \
  "BUN_TEST_VAR=leak" \
  "BUN_DO_NOT_TRACK=0" \
  "DISPLAY=:99" \
  "WAYLAND_DISPLAY=wayland-9" \
  "PYTHONPATH=/bad/py" \
  "PYTHONSTARTUP=$POISON_PY" \
  "BASH_ENV=$POISON_BASH" \
  "ENV=$POISON_BASH" \
  "CDPATH=/tmp" \
  "GIT_DIR=$DIRTY_DECOY/.git" \
  "GIT_WORK_TREE=$DIRTY_DECOY" \
  "GIT_CONFIG_PARAMETERS='core.autocrlf=true'" \
  "GIT_CONFIG_COUNT=1" \
  "GIT_CONFIG_KEY_0=core.editor" \
  "GITLEAKS_CONFIG=$POISON_GL" \
  "GITLEAKS_CONFIG_TOML=$POISON_GL" \
  --
assert_rc 0 "clean repo with poisoned env and dirty GIT_DIR decoy passes"

# Dirty untracked secret with inline gitleaks:allow + clean GIT_DIR decoy + allow-all GITLEAKS_CONFIG MUST FAIL
printf '%s\n' "$SYNTH_ALLOW_LINE" > "$FX_REPO/omarchy/untracked_secret.cc"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" \
  "TMPDIR=$FX_TMP" \
  "GIT_DIR=$CLEAN_DECOY/.git" \
  "GIT_WORK_TREE=$CLEAN_DECOY" \
  "GITLEAKS_CONFIG=$POISON_GL" \
  "GITLEAKS_CONFIG_TOML=$POISON_GL" \
  --
rm -f -- "$FX_REPO/omarchy/untracked_secret.cc"
assert_rc 1 "untracked secret with inline gitleaks:allow caught despite clean GIT_DIR & allow-all GITLEAKS_CONFIG"

# Staged secret caught
printf '%s\n' "$SYNTH_LINE" > "$FX_REPO/omarchy/staged_secret.cc"
git_clean "$FX_REPO" add -- omarchy/staged_secret.cc
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
git_clean "$FX_REPO" reset -q HEAD -- omarchy/staged_secret.cc
rm -f -- "$FX_REPO/omarchy/staged_secret.cc"
assert_rc 1 "staged secret caught by gitleaks --staged"
assert_match "Scanning staged changes" "staged scan ran"

# Fork history secret in HEAD~1 (removed in HEAD) caught via ^UPSTREAM_BASE history scan
printf '%s\n' "$SYNTH_LINE" > "$FX_REPO/omarchy/hist_secret.cc"
git_clean "$FX_REPO" add -- omarchy/hist_secret.cc
git_clean "$FX_REPO" commit -q -m "add secret"
git_clean "$FX_REPO" rm -q -- omarchy/hist_secret.cc
git_clean "$FX_REPO" commit -q -m "remove secret in HEAD"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
assert_rc 1 "historical fork secret in HEAD~1 caught despite clean HEAD"
pass "non-vacuous env scrubbing and real gitleaks E2E (untracked+allow-bypass, staged, fork HEAD~1 history)"

# 5. In-situ O_NOFOLLOW rejection through scripts/ci-local.sh (symlink leaf, broken symlink, ancestor dir symlink, deleted-replaced-by-symlink, FIFO)
EXT_DIR="$TEST_ROOT/external-escape"
mkdir -p -- "$EXT_DIR"
printf 'outside secret\n' > "$EXT_DIR/outside.txt"

make_fixture_case "nofollow-e2e" "upstream" 1

ln -s "$EXT_DIR/outside.txt" "$FX_REPO/omarchy/escape.cc"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/escape.cc"
assert_rc 1 "in-situ external symlink leaf rejected"
assert_match "refusing symlink or unreadable file" "symlink leaf msg"

ln -s "$EXT_DIR/missing.txt" "$FX_REPO/omarchy/broken.cc"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/broken.cc"
assert_rc 1 "in-situ broken symlink rejected"
assert_match "refusing symlink or unreadable file" "broken symlink msg"

# Tracked subdir replaced by symlink to empty external dir (ancestor-symlink deletion bypass test!)
mkdir -p -- "$FX_REPO/omarchy/sub"
printf 'tracked\n' > "$FX_REPO/omarchy/sub/a.cc"
git_clean "$FX_REPO" add -- omarchy/sub/a.cc
git_clean "$FX_REPO" commit -q -m "add omarchy/sub/a.cc"
EMPTY_EXT="$FX_DIR/empty-ext"
mkdir -p -- "$EMPTY_EXT"
rm -rf -- "$FX_REPO/omarchy/sub"
ln -s "$EMPTY_EXT" "$FX_REPO/omarchy/sub"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/sub"
git_clean "$FX_REPO" checkout -q -- omarchy/sub/a.cc
assert_rc 1 "in-situ tracked subdir replaced by symlink to empty dir fails closed (no deletion bypass)"
assert_match "refusing (symlink or unreadable file|unsafe or symlinked directory component)" "ancestor symlink deletion bypass msg"

# Genuine unstaged deletion of tracked file passes cleanly
rm -f -- "$FX_REPO/omarchy/sub/a.cc"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
git_clean "$FX_REPO" checkout -q -- omarchy/sub/a.cc
assert_rc 0 "genuine unstaged deletion of tracked file passes cleanly"

# FIFO non-regular file fails closed without hanging (via O_NONBLOCK)
mkfifo "$FX_REPO/omarchy/pipe.fifo"
run_ci "$FX_HOME" "$FX_BIN" "$FX_REPO" "TMPDIR=$FX_TMP" --
rm -f -- "$FX_REPO/omarchy/pipe.fifo"
assert_rc 1 "in-situ FIFO fails closed without hanging"
assert_match "refusing non-regular file" "FIFO msg"
pass "in-situ O_NOFOLLOW symlink, broken symlink, ancestor-symlink deletion bypass, genuine deletion, and FIFO checks"

# 6. Direct copy_for_scan_batch unit checks (extracted directly from scripts/ci-local.sh — zero code duplication)
BATCH_DIR="$TEST_ROOT/batch-unit"
BATCH_REPO="$BATCH_DIR/repo"
BATCH_WORK="$BATCH_DIR/work"
mkdir -p -- "$BATCH_REPO/omarchy/core" "$BATCH_REPO/omarchy/third_party" "$BATCH_WORK/wt-scan"
printf 'hello\n' > "$BATCH_REPO/omarchy/core/ok.cc"
ln -s "$EXT_DIR" "$BATCH_REPO/omarchy/third_party/cef"
ln -s "$EXT_DIR/outside.txt" "$BATCH_REPO/omarchy/core/link.cc"
mkfifo "$BATCH_REPO/omarchy/core/node.fifo"

BATCH_HELPER="$BATCH_DIR/run-batch.sh"
"$REAL_PYTHON3" -I -B - "$CI_LOCAL" "$BATCH_HELPER" <<'PY'
import re, sys
src_path, dst_path = sys.argv[1], sys.argv[2]
text = open(src_path, "r", encoding="utf-8").read()
m = re.search(r"^copy_for_scan_batch\(\) \{.*?^\}", text, re.M | re.S)
if not m:
    sys.stderr.write("Failed to extract copy_for_scan_batch from scripts/ci-local.sh\n")
    sys.exit(1)
with open(dst_path, "w", encoding="utf-8") as f:
    f.write("#!/usr/bin/env bash\nset -euo pipefail\n")
    f.write(m.group(0) + "\n")
    f.write('copy_for_scan_batch "$1" "$2" "$3"\n')
PY
chmod 0755 "$BATCH_HELPER"

run_batch_case() {
  local tracked="$1" deleted="$2" untracked="$3"
  rm -rf -- "$BATCH_WORK/wt-scan"
  mkdir -p -m 700 -- "$BATCH_WORK/wt-scan"
  LAST_RC=0
  LAST_OUT="$(REPO_DIR="$BATCH_REPO" CI_WORK="$BATCH_WORK" PYTHON3_BIN="$REAL_PYTHON3" "$REAL_BASH" -- "$BATCH_HELPER" "$tracked" "$deleted" "$untracked" 2>&1)" || LAST_RC=$?
}

printf 'omarchy/core/ok.cc\0omarchy/core/gone.cc\0' > "$BATCH_DIR/t.nul"
printf 'omarchy/core/gone.cc\0' > "$BATCH_DIR/d.nul"
printf 'omarchy/third_party/cef/lib.so\0' > "$BATCH_DIR/u.nul"
run_batch_case "$BATCH_DIR/t.nul" "$BATCH_DIR/d.nul" "$BATCH_DIR/u.nul"
assert_rc 0 "copy_for_scan_batch positive copy + deleted skip + heavy third_party/cef skip"
[[ "$LAST_OUT" == "1" ]] || fail "expected copied count 1, got '$LAST_OUT'"
[[ -f "$BATCH_WORK/wt-scan/omarchy/core/ok.cc" ]] || fail "copied file missing from wt-scan"

: > "$BATCH_DIR/empty.nul"
for bad_path in \
  "../escape.txt" \
  "/etc/passwd" \
  "omarchy/../escape.txt" \
  "omarchy//core/ok.cc" \
  "omarchy/core/.gitleaksignore" \
  "omarchy/core/link.cc" \
  "omarchy/core/node.fifo"; do
  printf '%s\0' "$bad_path" > "$BATCH_DIR/bad.nul"
  run_batch_case "$BATCH_DIR/empty.nul" "$BATCH_DIR/empty.nul" "$BATCH_DIR/bad.nul"
  assert_rc 1 "copy_for_scan_batch rejects malicious input '$bad_path'"
done
pass "direct copy_for_scan_batch unit checks (positive, third_party/cef skip, traversal, absolute, override, symlink, FIFO)"

# 7. Zero-copy sandboxed omarchy/install.sh atomicity & Freedesktop Exec= escaping checks
INST_DIR="$TEST_ROOT/install-fx"
INST_OMARCHY="$INST_DIR/omarchy"
mkdir -p -- "$INST_OMARCHY/build/Release" "$INST_OMARCHY/data"
cp -- "$INSTALL_SH" "$INST_OMARCHY/install.sh"
cp -- "$ROOT/omarchy/qi.sh" "$INST_OMARCHY/qi.sh"
cp -- "$ROOT/omarchy/data/qi.svg" "$INST_OMARCHY/data/qi.svg"
cp -- "$ROOT/omarchy/data/qi.desktop" "$INST_OMARCHY/data/qi.desktop"
chmod 0755 "$INST_OMARCHY/install.sh" "$INST_OMARCHY/qi.sh"
printf '#!/bin/sh\nexit 0\n' > "$INST_OMARCHY/build/Release/qi"
printf '#!/bin/sh\nexit 0\n' > "$INST_OMARCHY/build/Release/qi-tests"
chmod 0755 "$INST_OMARCHY/build/Release/qi" "$INST_OMARCHY/build/Release/qi-tests"
printf 'stub-keyring\n' > "$INST_OMARCHY/build/Release/libqi_keyring.so"
printf 'stub-libcef\n' > "$INST_OMARCHY/build/Release/libcef.so"

# Test PREFIX with spaces, quotes, %, and backslash -> verify 2-pass Freedesktop Exec=, qi-tests excluded, zero temp files
SPECIAL_PREFIX="$INST_DIR/my prefix \"q\" \\ 100% dir"
INST_RC=0
INST_OUT="$(PREFIX="$SPECIAL_PREFIX" "$REAL_BASH" -- "$INST_OMARCHY/install.sh" 2>&1)" || INST_RC=$?
[[ "$INST_RC" -eq 0 ]] || { printf '%s\n' "$INST_OUT" >&2; fail "install.sh failed on special PREFIX (rc=$INST_RC)"; }
[[ ! -e "$SPECIAL_PREFIX/lib/qi/qi-tests" ]] || fail "install.sh must remove qi-tests from installed lib/qi"
[[ -f "$SPECIAL_PREFIX/share/applications/qi.desktop" ]] || fail "qi.desktop missing after install.sh"
leftover_apps="$(find "$SPECIAL_PREFIX/share/applications" -maxdepth 1 -name '.qi.desktop.*' -print)"
[[ -z "$leftover_apps" ]] || fail "leftover desktop temp files: $leftover_apps"
leftover_lib="$(find "$SPECIAL_PREFIX/lib/qi" -maxdepth 1 -name '*stripped*' -print)"
[[ -z "$leftover_lib" ]] || fail "leftover stripped temp files: $leftover_lib"

# Validate Exec= line against GLib GKeyFile + g_shell_parse_argv via python3 ctypes if libglib is present,
# plus exact string verification.
"$REAL_PYTHON3" -I -B - "$SPECIAL_PREFIX/share/applications/qi.desktop" "$SPECIAL_PREFIX/bin/qi" <<'PY'
import ctypes, sys
desktop_path, expected_bin = sys.argv[1], sys.argv[2]
exec_lines = [l.rstrip("\n") for l in open(desktop_path, encoding="utf-8") if l.startswith("Exec=")]
assert len(exec_lines) == 1, f"expected 1 Exec= line, got {exec_lines}"
# Verify exact 2-pass Freedesktop escaping
e = expected_bin.replace("\\", "\\\\").replace('"', '\\"').replace("$", "\\$").replace("`", "\\`").replace("%", "%%")
e = e.replace("\\", "\\\\")
expected_line = f'Exec="{e}" %U'
assert exec_lines[0] == expected_line, f"Exec mismatch:\n  got:  {exec_lines[0]!r}\n  want: {expected_line!r}"
try:
    glib = ctypes.CDLL("libglib-2.0.so.0")
    glib.g_key_file_new.restype = ctypes.c_void_p
    glib.g_key_file_load_from_file.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_int, ctypes.c_void_p]
    glib.g_key_file_load_from_file.restype = ctypes.c_int
    glib.g_key_file_get_string.argtypes = [ctypes.c_void_p, ctypes.c_char_p, ctypes.c_char_p, ctypes.c_void_p]
    glib.g_key_file_get_string.restype = ctypes.c_char_p
    glib.g_shell_parse_argv.argtypes = [ctypes.c_char_p, ctypes.POINTER(ctypes.c_int), ctypes.POINTER(ctypes.POINTER(ctypes.c_char_p)), ctypes.c_void_p]
    glib.g_shell_parse_argv.restype = ctypes.c_int
    kf = glib.g_key_file_new()
    assert glib.g_key_file_load_from_file(kf, desktop_path.encode(), 0, None) == 1
    raw_exec = glib.g_key_file_get_string(kf, b"Desktop Entry", b"Exec", None)
    assert raw_exec is not None, "GKeyFile rejected Exec= as NULL"
    argc = ctypes.c_int(0)
    argv = ctypes.POINTER(ctypes.c_char_p)()
    assert glib.g_shell_parse_argv(raw_exec, ctypes.byref(argc), ctypes.byref(argv), None) == 1
    assert argc.value == 2, f"expected 2 argv tokens, got {argc.value}"
    got_cmd = argv[0].decode("utf-8").replace("%%", "%")
    assert got_cmd == expected_bin, f"GLib parsed Exec[0]={got_cmd!r} != {expected_bin!r}"
    assert argv[1].decode("utf-8") == "%U"
except OSError:
    pass
PY

# Test failing strip cleans up its temp file and preserves original libcef.so
STRIP_BIN="$INST_DIR/strip-bin"
mkdir -p -- "$STRIP_BIN"
REAL_STAT="$(resolve_bin stat)"
cat > "$STRIP_BIN/stat" <<EOF
#!/usr/bin/env bash
for arg in "\$@"; do
  case "\$arg" in
    */libcef.so) echo "500000001"; exit 0 ;;
  esac
done
exec "$REAL_STAT" "\$@"
EOF
cat > "$STRIP_BIN/strip" <<'EOF'
#!/usr/bin/env bash
# Write partial garbage to -o target, then fail to verify trap cleanup.
while (( $# > 0 )); do
  if [[ "$1" == "-o" ]]; then
    printf 'partial-strip' > "$2"
    exit 1
  fi
  shift
done
exit 1
EOF
chmod 0755 "$STRIP_BIN/stat" "$STRIP_BIN/strip"

STRIP_PREFIX="$INST_DIR/strip-prefix"
STRIP_RC=0
PATH="$STRIP_BIN:$PATH" PREFIX="$STRIP_PREFIX" "$REAL_BASH" -- "$INST_OMARCHY/install.sh" >/dev/null 2>&1 || STRIP_RC=$?
[[ "$STRIP_RC" -ne 0 ]] || fail "install.sh should fail when strip fails"
[[ "$(cat "$STRIP_PREFIX/lib/qi/libcef.so")" == "stub-libcef" ]] || fail "original libcef.so was corrupted after failed strip"
leftover_strip="$(find "$STRIP_PREFIX/lib/qi" -maxdepth 1 -name '*stripped*' -print)"
[[ -z "$leftover_strip" ]] || fail "failed strip left stray temp file: $leftover_strip"

# Test invalid control-char PREFIX rejected fail-closed
BAD_PREFIX_RC=0
PREFIX=$'/tmp/bad\nExec=evil' "$REAL_BASH" -- "$INST_OMARCHY/install.sh" >/dev/null 2>&1 || BAD_PREFIX_RC=$?
[[ "$BAD_PREFIX_RC" -ne 0 ]] || fail "install.sh must reject newline in PREFIX"
pass "sandboxed omarchy/install.sh atomicity, 2-pass Freedesktop Exec= escaping, and failed-strip cleanup"

# 8. Adversarial pre-set BASH_FUNC_*, SHELLOPTS/BASHOPTS/TMOUT/IFS, Bash 5.3 FD-preserving
#    unset BASH_XTRACEFD, POSIXLY_CORRECT smuggling, colon-HOME & relative-PATH hardening
group_8() {
make_fixture_case "sec8-hostile" "upstream" 1

local hijack_log="$FX_DIR/hijack.log"
local sec8_out="$FX_DIR/run.out"
local sec8_err="$FX_DIR/run.err"
local probe_cwd="$FX_DIR/probe-cwd"
local colon_decoy_dir="$FX_DIR/colon-decoy"
local colon_home="${colon_decoy_dir}:tail"
local colon_hits="$FX_DIR/colon-decoy.hits"
local relpath_cwd="$FX_DIR/relpath-cwd"
local relpath_hits="$FX_DIR/relpath-decoy.hits"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"

mkdir -p -m 700 -- "$probe_cwd" "$colon_decoy_dir" "$relpath_cwd"
# Harmless file matching `a*b` so an unquoted glob during function scrubbing or leaked
# GLOBIGNORE='*'/noglob fails visibly.
: > "$probe_cwd/a1b"
: > "$FX_REPO/a1b"

# Child probe executed by ci-local.sh Stage 5: verifies zero inherited functions/options/env/FDs,
# non-vacuous GLOBIGNORE/noglob expansion, clean absolute PATH, and FLEET_CI_CMAKE_JOBS propagation.
cat > "$FX_REPO/omarchy/core/tests/test_ci_local.sh" <<EOF
#!/usr/bin/env bash
set -euo pipefail
if [[ -n "\$(compgen -A function || true)" ]]; then
  echo "CHILD_FUNC_LEAK:\$(compgen -A function | tr '\n' ',')" >&2
  exit 1
fi
for opt_ch in a C f k; do
  if [[ "\$-" == *"\$opt_ch"* ]]; then
    echo "CHILD_OPT_LEAK:\$opt_ch (\$-)" >&2
    exit 1
  fi
done
if [[ "\$IFS" != \$' \t\n' ]]; then
  echo "CHILD_IFS_LEAK" >&2
  exit 1
fi
if shopt -q nocasematch || shopt -q inherit_errexit || shopt -q localvar_inherit || shopt -q varredir_close; then
  echo "CHILD_SHOPT_LEAK" >&2
  exit 1
fi
_g8_glob=(a*b)
if (( \${#_g8_glob[@]} != 1 )) || [[ "\${_g8_glob[0]}" != "a1b" ]]; then
  echo "CHILD_GLOB_LEAK:\${_g8_glob[*]}" >&2
  exit 1
fi
"$REAL_PYTHON3" -I -B - "$colon_decoy_dir" "$FX_REPO" <<'PY'
import fcntl
import os
import sys

colon_decoy_dir, expected_repo = sys.argv[1:3]
banned = {
    "POSIXLY_CORRECT", "TMOUT", "SHELLOPTS", "BASHOPTS",
    "GLOBIGNORE", "FUNCNEST", "BASH_COMPAT", "BASH_XTRACEFD", "PS4",
    "TAR_OPTIONS", "UNZIP", "UNZIPOPT", "GZIP", "BZIP", "BZIP2",
    "XZ_OPT", "XZ_DEFAULTS",
    "RAW_CMAKE_JOBS", "CLI_STRICT", "STRICT", "BUILD_JOBS", "MAX_JOBS",
    "CI_WORK", "CI_TMPDIR", "EMPTY_IGNORE", "REPO_DIR", "CANON_HOME",
    "REAL_HOME", "BASE_TMP", "BASE_TMPDIR", "CLEANUP_DONE", "IN_GIT_REPO",
    "INVOKED_SCRIPT", "INVOKED_DIR", "SCRIPT_CANON", "INVOKED_CANON",
    "XDG_SESSION_TYPE", "UPSTREAM_BASE", "OMARCHY_CANON",
    "SCRIPTS_CANON", "stages_run",
}
bad = [
    k for k in os.environ
    if k.startswith("BASH_FUNC_")
    or k.startswith(("_yab_ci_", "_fleet_ci_"))
    or k in banned
]
if bad:
    sys.stderr.write("CHILD_ENV_LEAK:" + ",".join(sorted(bad)) + "\n")
    sys.exit(1)
if os.environ.get("_YAB_CI_ACTIVE_REPO") != expected_repo:
    sys.stderr.write(
        f"CHILD_ACTIVE_REPO_MISMATCH:{os.environ.get('_YAB_CI_ACTIVE_REPO')!r}\n"
    )
    sys.exit(1)
path_val = os.environ.get("PATH", "")
path_parts = path_val.split(":") if path_val else []
if not path_parts:
    sys.stderr.write("CHILD_EMPTY_PATH\n")
    sys.exit(1)
for seg in path_parts:
    if (
        not seg
        or not seg.startswith("/")
        or seg == "/"
        or "\n" in seg
        or "\r" in seg
        or "/../" in f"/{seg}/"
    ):
        sys.stderr.write(f"CHILD_BAD_PATH_SEG:{seg!r}\n")
        sys.exit(1)
if colon_decoy_dir in path_parts:
    sys.stderr.write("CHILD_COLON_PATH_LEAK\n")
    sys.exit(1)
extra_fds = []
for fd in range(3, 1024):
    try:
        fcntl.fcntl(fd, fcntl.F_GETFD)
        extra_fds.append(fd)
    except OSError:
        pass
if extra_fds:
    sys.stderr.write("CHILD_FD_LEAK:" + ",".join(map(str, extra_fds)) + "\n")
    sys.exit(1)
PY
echo "YAB_G8_CMAKE_JOBS=\${FLEET_CI_CMAKE_JOBS:-<unset>}:\${CMAKE_BUILD_PARALLEL_LEVEL:-<unset>}"
echo "YAB_G8_CHILD_PROBE_OK"
EOF
chmod 0755 "$FX_REPO/omarchy/core/tests/test_ci_local.sh"
git_clean "$FX_REPO" add -- a1b omarchy/core/tests/test_ci_local.sh
git_clean "$FX_REPO" commit -q -m "Add Group 8 child probe and glob fixture"

_g8_run_hostile() {
  local mode="$1" cwd="$2"
  shift 2
  rm -f -- "$hijack_log"
  "$REAL_PYTHON3" -I -B - "$mode" "$cwd" "$hijack_log" "$REAL_PRINTF" "$@" <<'PY'
import os
import subprocess
import sys

mode, cwd, hijack_log, printf_bin = sys.argv[1:5]
rest = sys.argv[5:]
if "--" not in rest:
    sys.stderr.write("_g8_run_hostile internal error: missing '--'\n")
    sys.exit(2)
sep = rest.index("--")
extra_kvs = rest[:sep]
cmd = rest[sep + 1 :]


def sh_single_quote(s):
    return "'" + s.replace("'", "'\"'\"'") + "'"


def make_func_body(name):
    q_name = sh_single_quote(name)
    q_log = sh_single_quote(hijack_log)
    q_pf = sh_single_quote(printf_bin)
    return (
        f"() {{ {q_pf} 'HIJACK_%s\\n' {q_name} >> {q_log}; "
        f"{q_pf} 'HIJACK_%s\\n' {q_name} >&2; return 0; }}"
    )


env = {
    "LANG": "C.UTF-8",
    "LC_ALL": "C.UTF-8",
}

close_stdin = False
if mode in ("full", "full_closed_stdin"):
    shadow_names = [
        "set", "unset", "builtin", "command", "compgen", "read", "true", ":",
        "shopt", "export", "exec", "break", "printf", "exit", "wait", "env", "readlink",
        "dirname", "basename", "cd", "umask", "mkdir", "rm", "chmod", "sh",
        "bash", "git", "python3", "gitleaks", "bun", "node", "cmake", "make",
        "c++", "pkg-config", "readelf", "nm", "jq", "find", "mktemp", "stat",
        "awk", "cat",
        "-f", "--", "-e", "-v", "a:b", "a*b",
    ]
    for name in shadow_names:
        env[f"BASH_FUNC_{name}%%"] = make_func_body(name)
    if mode == "full_closed_stdin":
        env["SHELLOPTS"] = "errexit:allexport:noclobber:noglob:keyword"
        close_stdin = True
    else:
        env["SHELLOPTS"] = "allexport:noclobber:noglob:keyword"
    env["BASHOPTS"] = "nocasematch:localvar_inherit:varredir_close"
    env["XDG_SESSION_TYPE"] = "wayland"
    env["TMOUT"] = "1"
    env["IFS"] = "a:e:"
    env["GLOBIGNORE"] = "*"
    env["FUNCNEST"] = "2"
    env["BASH_COMPAT"] = "4.2"
    env["BASH_XTRACEFD"] = "2"
    env["PS4"] = "HOSTILE_PS4+"
    env["TAR_OPTIONS"] = "--checkpoint=1 --checkpoint-action=exec=false"
    env["UNZIP"] = "-Z"
    env["UNZIPOPT"] = "-Z"
    env["GZIP"] = "--invalid-hostile-gzip-opt"
    env["BZIP"] = "--invalid-hostile-bzip-opt"
    env["BZIP2"] = "--invalid-hostile-bzip2-opt"
    env["XZ_OPT"] = "--invalid-hostile-xz-opt"
    env["XZ_DEFAULTS"] = "--invalid-hostile-xz-defaults"
elif mode == "smuggle_one":
    env["POSIXLY_CORRECT"] = "1"
    env["BASH_FUNC_my-cmd%%"] = make_func_body("my-cmd")
elif mode == "smuggle_empty":
    env["POSIXLY_CORRECT"] = ""
    env["BASH_FUNC_my-cmd%%"] = make_func_body("my-cmd")
elif mode == "posix_valid":
    env["POSIXLY_CORRECT"] = "1"
    for name in (
        "builtin", "command", "compgen", "read", "true", "shopt", "env",
        "readlink", "dirname", "basename", "cd", "umask", "mkdir", "rm",
        "chmod", "sh", "bash", "git", "python3", "gitleaks", "bun", "node",
        "cmake", "make", "readelf", "nm", "jq", "find", "mktemp", "stat",
        "awk", "cat",
    ):
        env[f"BASH_FUNC_{name}%%"] = make_func_body(name)
else:
    sys.stderr.write(f"_g8_run_hostile internal error: unknown mode {mode!r}\n")
    sys.exit(2)

for kv in extra_kvs:
    k, v = kv.split("=", 1)
    env[k] = v

if "HOME" not in env or "PATH" not in env:
    sys.stderr.write("_g8_run_hostile internal error: HOME and PATH must be set explicitly\n")
    sys.exit(2)


def _close_fd0():
    try:
        os.close(0)
    except OSError:
        pass


proc = subprocess.run(
    cmd,
    cwd=cwd,
    env=env,
    stdin=None if close_stdin else subprocess.DEVNULL,
    close_fds=True,
    preexec_fn=_close_fd0 if close_stdin else None,
)
sys.exit(proc.returncode)
PY
}

_g8_run_clean_env() {
  local cwd="$1"
  shift
  "$REAL_PYTHON3" -I -B - "$cwd" "$@" <<'PY'
import subprocess
import sys

cwd = sys.argv[1]
rest = sys.argv[2:]
if "--" not in rest:
    sys.stderr.write("_g8_run_clean_env internal error: missing '--'\n")
    sys.exit(2)
sep = rest.index("--")
env = {
    "LANG": "C.UTF-8",
    "LC_ALL": "C.UTF-8",
}
for kv in rest[:sep]:
    k, v = kv.split("=", 1)
    env[k] = v
if "HOME" not in env or "PATH" not in env:
    sys.stderr.write("_g8_run_clean_env internal error: HOME and PATH must be set explicitly\n")
    sys.exit(2)
proc = subprocess.run(
    rest[sep + 1 :],
    cwd=cwd,
    env=env,
    stdin=subprocess.DEVNULL,
    close_fds=True,
)
sys.exit(proc.returncode)
PY
}

_g8_assert_no_hijack() {
  local label="$1"
  if [[ -s "$hijack_log" ]]; then
    fail "$label: hostile BASH_FUNC_* executed! hijack_log=$(cat -- "$hijack_log")"
  fi
}

# 8.0a Positive control: prove hostile shadows load cleanly with zero bash import errors,
#      hijack an unhardened bash shell (including exec/exit/gitleaks/git/python3/bun/cmake),
#      and activate all hostile SHELLOPTS/BASHOPTS/env vars.
local rc=0 out="" opts_line="" expected_hit="" flag_ch="" expected_fn=""
out="$(
  _g8_run_hostile full "$probe_cwd" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" \
    -- "$REAL_BASH" -c '
      pf="$1"
      set -e
      unset -f gitleaks
      builtin true
      command true
      compgen -A function
      shopt -q nocasematch
      exec /bin/false
      exit 42
      gitleaks_rc=0
      gitleaks || gitleaks_rc=$?
      git status
      python3 -c "import sys; sys.exit(99)"
      bun --version
      cmake --version
      readlink /tmp
      env
      "$pf" "GL_RC:%d\n" "$gitleaks_rc"
      "$pf" "OPTS:%s\n" "$-"
      "$pf" "TMOUT:%s\n" "$TMOUT"
      "$pf" "GLOBIGNORE:%s\n" "$GLOBIGNORE"
      "$pf" "FUNCNEST:%s\n" "$FUNCNEST"
      "$pf" "BASH_COMPAT:%s\n" "$BASH_COMPAT"
      "$pf" "BASH_XTRACEFD:%s\n" "$BASH_XTRACEFD"
      "$pf" "PS4:%s\n" "$PS4"
      "$pf" "TAR_OPTIONS:%s\n" "$TAR_OPTIONS"
      "$pf" "UNZIP:%s\n" "$UNZIP"
      "$pf" "UNZIPOPT:%s\n" "$UNZIPOPT"
      "$pf" "GZIP:%s\n" "$GZIP"
      "$pf" "BZIP:%s\n" "$BZIP"
      "$pf" "BZIP2:%s\n" "$BZIP2"
      "$pf" "XZ_OPT:%s\n" "$XZ_OPT"
      "$pf" "XZ_DEFAULTS:%s\n" "$XZ_DEFAULTS"
      POSIXLY_CORRECT=1
      unset -f -- unset builtin command compgen shopt
      set +o posix +o keyword
      if builtin shopt -q nocasematch; then "$pf" "NOCASEMATCH:on\n"; fi
      if builtin shopt -q localvar_inherit; then "$pf" "LOCALVAR_INHERIT:on\n"; fi
      if builtin shopt -q varredir_close; then "$pf" "VARREDIR_CLOSE:on\n"; fi
      "$pf" "FUNCS_START\n"
      builtin compgen -A function
      "$pf" "FUNCS_END\n"
    ' _ "$REAL_PRINTF" 2>&1
)" || rc=$?
(( rc == 0 )) || fail "8.0a positive control failed (rc=$rc): $out"
if grep -Fq "error importing function definition" <<< "$out"; then
  fail "8.0a positive control had bash import errors: $out"
fi
[[ -s "$hijack_log" ]] || fail "8.0a positive control expected hijack_log to be populated"
for expected_hit in \
  HIJACK_set HIJACK_unset HIJACK_builtin HIJACK_command HIJACK_compgen \
  HIJACK_shopt HIJACK_exec HIJACK_exit HIJACK_gitleaks HIJACK_git \
  HIJACK_python3 HIJACK_bun HIJACK_cmake HIJACK_readlink HIJACK_env; do
  grep -Fxq "$expected_hit" "$hijack_log" || fail "8.0a positive control missing $expected_hit in hijack_log"
done
grep -Fq "GL_RC:0" <<< "$out" || fail "8.0a positive control expected hijacked gitleaks rc=0: $out"
grep -Fq "TMOUT:1" <<< "$out" || fail "8.0a positive control expected TMOUT=1: $out"
grep -Fq "GLOBIGNORE:*" <<< "$out" || fail "8.0a positive control expected GLOBIGNORE=*: $out"
grep -Fq "FUNCNEST:2" <<< "$out" || fail "8.0a positive control expected FUNCNEST=2: $out"
grep -Fq "BASH_COMPAT:4.2" <<< "$out" || fail "8.0a positive control expected BASH_COMPAT=4.2: $out"
grep -Fq "BASH_XTRACEFD:2" <<< "$out" || fail "8.0a positive control expected BASH_XTRACEFD=2: $out"
grep -Fq "PS4:HOSTILE_PS4+" <<< "$out" || fail "8.0a positive control expected PS4=HOSTILE_PS4+: $out"
grep -Fq "TAR_OPTIONS:--checkpoint=1 --checkpoint-action=exec=false" <<< "$out" || fail "8.0a positive control expected TAR_OPTIONS: $out"
grep -Fq "UNZIP:-Z" <<< "$out" || fail "8.0a positive control expected UNZIP=-Z: $out"
grep -Fq "UNZIPOPT:-Z" <<< "$out" || fail "8.0a positive control expected UNZIPOPT=-Z: $out"
grep -Fq "GZIP:--invalid-hostile-gzip-opt" <<< "$out" || fail "8.0a positive control expected GZIP: $out"
grep -Fq "BZIP:--invalid-hostile-bzip-opt" <<< "$out" || fail "8.0a positive control expected BZIP: $out"
grep -Fq "BZIP2:--invalid-hostile-bzip2-opt" <<< "$out" || fail "8.0a positive control expected BZIP2: $out"
grep -Fq "XZ_OPT:--invalid-hostile-xz-opt" <<< "$out" || fail "8.0a positive control expected XZ_OPT: $out"
grep -Fq "XZ_DEFAULTS:--invalid-hostile-xz-defaults" <<< "$out" || fail "8.0a positive control expected XZ_DEFAULTS: $out"
grep -Fq "NOCASEMATCH:on" <<< "$out" || fail "8.0a positive control expected nocasematch on: $out"
grep -Fq "LOCALVAR_INHERIT:on" <<< "$out" || fail "8.0a positive control expected localvar_inherit on: $out"
grep -Fq "VARREDIR_CLOSE:on" <<< "$out" || fail "8.0a positive control expected varredir_close on: $out"
opts_line="$(grep -m1 '^OPTS:' <<< "$out" || true)"
for flag_ch in a C f k; do
  [[ "$opts_line" == *"$flag_ch"* ]] || fail "8.0a positive control missing shell opt '$flag_ch' in '$opts_line'"
done
for expected_fn in \
  set read true : export exec break printf exit wait env readlink dirname basename \
  cd umask mkdir rm chmod sh bash git python3 gitleaks bun node cmake make \
  c++ pkg-config readelf nm jq find mktemp stat awk cat \
  -f -- -e -v a:b 'a*b'; do
  grep -Fxq -- "$expected_fn" <<< "$out" || fail "8.0a positive control missing imported function '$expected_fn'"
done

# 8.0b Positive controls for full_closed_stdin (closed FD 0 + errexit) and Bash >= 5.3 bare unset BASH_XTRACEFD FD-drop
rc=0
out="$(
  _g8_run_hostile full_closed_stdin "$probe_cwd" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" \
    -- "$REAL_BASH" -c '
      POSIXLY_CORRECT=1
      unset -f -- unset builtin set
      set +o posix
      if { builtin true 9<&0; } 2>/dev/null; then
        "$1" "FD0_OPEN\n"
      else
        "$1" "FD0_CLOSED\n"
      fi
      "$1" "OPTS:%s\n" "$-"
    ' _ "$REAL_PRINTF" 2>&1
)" || rc=$?
(( rc == 0 )) || fail "8.0b full_closed_stdin positive control failed (rc=$rc): $out"
_g8_assert_no_hijack "8.0b full_closed_stdin positive control"
grep -Fxq "FD0_CLOSED" <<< "$out" || fail "8.0b expected FD0_CLOSED under full_closed_stdin: $out"
opts_line="$(grep -m1 '^OPTS:' <<< "$out" || true)"
[[ "$opts_line" == *e* ]] || fail "8.0b expected errexit ('e') in '$opts_line'"

if (( BASH_VERSINFO[0] > 5 || (BASH_VERSINFO[0] == 5 && BASH_VERSINFO[1] >= 3) )); then
  rc=0
  _g8_run_clean_env "$probe_cwd" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "BASH_XTRACEFD=2" \
    -- "$REAL_BASH" -c 'builtin unset -v -- BASH_XTRACEFD; echo "OUT_OK"; echo "ERR_LOST" >&2' \
    > "$sec8_out" 2> "$sec8_err" || rc=$?
  (( rc != 0 )) || fail "8.0b expected bare unset BASH_XTRACEFD=2 stderr write to fail on Bash ${BASH_VERSION}"
  grep -Fq "OUT_OK" "$sec8_out" || fail "8.0b expected OUT_OK on stdout under bare BASH_XTRACEFD=2"
  [[ ! -s "$sec8_err" ]] || fail "8.0b expected empty stderr after bare unset BASH_XTRACEFD=2; got: $(cat -- "$sec8_err")"

  rc=0
  _g8_run_clean_env "$probe_cwd" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "BASH_XTRACEFD=1" \
    -- "$REAL_BASH" -c 'builtin unset -v -- BASH_XTRACEFD; echo "ERR_OK" >&2; echo "OUT_LOST"' \
    > "$sec8_out" 2> "$sec8_err" || rc=$?
  (( rc != 0 )) || fail "8.0b expected bare unset BASH_XTRACEFD=1 stdout write to fail on Bash ${BASH_VERSION}"
  grep -Fq "ERR_OK" "$sec8_err" || fail "8.0b expected ERR_OK on stderr under bare BASH_XTRACEFD=1"
  [[ ! -s "$sec8_out" ]] || fail "8.0b expected empty stdout after bare unset BASH_XTRACEFD=1; got: $(cat -- "$sec8_out")"
fi

# 8.1 Clean fixture under full hostile shadows + Bash 5.3 FD preservation (BASH_XTRACEFD=2 closed-stdin & BASH_XTRACEFD=1)
#     + non-vacuous FLEET_CI_CMAKE_JOBS=1 preservation, allexport/GLOBIGNORE/noglob checks, and zero FD leaks
local case_spec="" h_mode="" xfd="" case_lbl=""
for case_spec in "full_closed_stdin|2" "full|1"; do
  IFS='|' read -r h_mode xfd <<< "$case_spec"
  case_lbl="8.1($h_mode,BASH_XTRACEFD=$xfd)"
  rc=0
  _g8_run_hostile "$h_mode" "$FX_REPO" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "FLEET_CI_CMAKE_JOBS=1" "CMAKE_BUILD_PARALLEL_LEVEL=99" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL" \
    > "$sec8_out" 2> "$sec8_err" || rc=$?
  (( rc == 0 )) || fail "$case_lbl clean pass failed (rc=$rc) out=$(cat -- "$sec8_out") err=$(cat -- "$sec8_err")"
  _g8_assert_no_hijack "$case_lbl"
  grep -Fq "YAB_G8_CMAKE_JOBS=1:1" "$sec8_out" || fail "$case_lbl missing YAB_G8_CMAKE_JOBS=1:1 on stdout"
  grep -Fq "jobs=1 " "$sec8_out" || fail "$case_lbl missing jobs=1 banner on stdout"
  grep -Fq "YAB_G8_CHILD_PROBE_OK" "$sec8_out" || fail "$case_lbl missing YAB_G8_CHILD_PROBE_OK on stdout"
  grep -Fq "ALL STAGES PASSED (9 stages)" "$sec8_out" || fail "$case_lbl missing ALL STAGES PASSED (9 stages) on stdout"
  grep -Fq "no leaks found" "$sec8_err" || fail "$case_lbl missing gitleaks stderr output"
done

# 8.2 Fail-closed die() stderr preservation (BASH_XTRACEFD=2 closed-stdin & BASH_XTRACEFD=1)
#     + non-vacuous BASHOPTS=nocasematch / die_usage() exit-2 verification (--HELP)
for case_spec in "full_closed_stdin|2" "full|1"; do
  IFS='|' read -r h_mode xfd <<< "$case_spec"
  case_lbl="8.2($h_mode,BASH_XTRACEFD=$xfd)"
  rc=0
  _g8_run_hostile "$h_mode" "$FX_REPO" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "FLEET_CI_STRICT=yes" "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL" \
    > "$sec8_out" 2> "$sec8_err" || rc=$?
  (( rc == 1 )) || fail "$case_lbl expected rc=1, got $rc; out=$(cat -- "$sec8_out") err=$(cat -- "$sec8_err")"
  _g8_assert_no_hijack "$case_lbl"
  [[ ! -s "$sec8_out" ]] || fail "$case_lbl expected empty stdout; got: $(cat -- "$sec8_out")"
  grep -Fq "ERROR [ci-local]: FLEET_CI_STRICT must be 0 or 1" "$sec8_err" \
    || fail "$case_lbl lost stderr diagnostic; err=$(cat -- "$sec8_err") out=$(cat -- "$sec8_out")"
done

rc=0
_g8_run_hostile full "$FX_REPO" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  "BASH_XTRACEFD=2" \
  -- "$REAL_BASH" -- "$CI_LOCAL" --HELP \
  > "$sec8_out" 2> "$sec8_err" || rc=$?
(( rc == 2 )) || fail "8.2 nocasematch --HELP expected rc=2, got $rc; out=$(cat -- "$sec8_out") err=$(cat -- "$sec8_err")"
_g8_assert_no_hijack "8.2 nocasematch --HELP"
[[ ! -s "$sec8_out" ]] || fail "8.2 nocasematch --HELP expected empty stdout; got: $(cat -- "$sec8_out")"
grep -Fq "ERROR [ci-local]: Unknown option: --HELP" "$sec8_err" \
  || fail "8.2 nocasematch --HELP unexpected stderr: $(cat -- "$sec8_err")"

# 8.3 Non-vacuous dirty fixtures fail closed under full hostile shadows (gitleaks + env returning 0):
#     both untracked working-tree leak and committed fork-history HEAD~1 leak (clean HEAD)
printf '%s\n' "$SYNTH_LINE" > "$FX_REPO/omarchy/sec8_untracked_leak.cc"
rc=0
_g8_run_hostile full "$FX_REPO" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL" \
  > "$sec8_out" 2> "$sec8_err" || rc=$?
rm -f -- "$FX_REPO/omarchy/sec8_untracked_leak.cc"
(( rc == 1 )) || fail "8.3 dirty untracked fixture expected rc=1 under hostile shadows, got $rc"
_g8_assert_no_hijack "8.3 dirty untracked fixture"
grep -Eq "Scanning [0-9]+ omarchy/scripts/working-tree file\(s\) with gitleaks dir" "$sec8_out" \
  || fail "8.3 dirty untracked fixture missing working-tree scan header on stdout: $(cat -- "$sec8_out")"
grep -Fq "leaks found" "$sec8_err" \
  || fail "8.3 dirty untracked fixture missing 'leaks found' on stderr: $(cat -- "$sec8_err")"

local dirty_repo="$FX_DIR/dirty-repo"
init_upstream_fixture "$dirty_repo" "$FX_CEF"
printf '%s\n' "$SYNTH_LINE" > "$dirty_repo/omarchy/sec8_hist_leak.cc"
git_clean "$dirty_repo" add -- omarchy/sec8_hist_leak.cc
git_clean "$dirty_repo" commit -q -m "Add synthetic leak in HEAD~1"
git_clean "$dirty_repo" rm -q -- omarchy/sec8_hist_leak.cc
git_clean "$dirty_repo" commit -q -m "Remove synthetic leak in HEAD"
rc=0
_g8_run_hostile full "$dirty_repo" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
  "FLEET_CI_REPO_DIR=$dirty_repo" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL" \
  > "$sec8_out" 2> "$sec8_err" || rc=$?
(( rc == 1 )) || fail "8.3 dirty committed HEAD~1 fixture expected rc=1 under hostile shadows, got $rc"
_g8_assert_no_hijack "8.3 dirty committed HEAD~1 fixture"
grep -Fq "Scanning all fork git history" "$sec8_out" \
  || fail "8.3 dirty committed HEAD~1 fixture missing fork history scan header on stdout: $(cat -- "$sec8_out")"
if grep -Eq "Scanning [0-9]+ omarchy/scripts/working-tree" "$sec8_out"; then
  fail "8.3 dirty committed HEAD~1 fixture should have failed during history scan before working-tree scan"
fi
grep -Fq "leaks found" "$sec8_err" \
  || fail "8.3 dirty committed HEAD~1 fixture missing 'leaks found' on stderr: $(cat -- "$sec8_err")"

# 8.4 POSIXLY_CORRECT smuggling fail-closed (1, "", and 1 + BASH_XTRACEFD=2) + valid POSIXLY_CORRECT=1 pass
local smuggle_spec="" smuggle_mode="" smuggle_xfd=""
for smuggle_spec in "smuggle_one|" "smuggle_empty|" "smuggle_one|2"; do
  IFS='|' read -r smuggle_mode smuggle_xfd <<< "$smuggle_spec"
  case_lbl="8.4(${smuggle_mode}${smuggle_xfd:+,BASH_XTRACEFD=$smuggle_xfd})"
  local -a extra_smuggle=()
  if [[ -n "$smuggle_xfd" ]]; then
    extra_smuggle+=("BASH_XTRACEFD=$smuggle_xfd")
  fi
  rc=0
  _g8_run_hostile "$smuggle_mode" "$FX_REPO" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "${extra_smuggle[@]+"${extra_smuggle[@]}"}" \
    -- "$REAL_BASH" -- "$CI_LOCAL" \
    > "$sec8_out" 2> "$sec8_err" || rc=$?
  (( rc == 1 )) || fail "$case_lbl expected rc=1, got $rc; out=$(cat -- "$sec8_out") err=$(cat -- "$sec8_err")"
  _g8_assert_no_hijack "$case_lbl"
  [[ ! -s "$sec8_out" ]] || fail "$case_lbl expected empty stdout (fail-closed before Stage 0); got: $(cat -- "$sec8_out")"
  grep -Fq "ERROR [ci-local]: refusing residual BASH_FUNC_* environment variable: BASH_FUNC_my-cmd%%" "$sec8_err" \
    || fail "$case_lbl unexpected stderr: $(cat -- "$sec8_err")"
done

rc=0
_g8_run_hostile posix_valid "$FX_REPO" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL" \
  > "$sec8_out" 2> "$sec8_err" || rc=$?
(( rc == 0 )) || fail "8.4 posix_valid expected rc=0, got $rc; out=$(cat -- "$sec8_out") err=$(cat -- "$sec8_err")"
_g8_assert_no_hijack "8.4 posix_valid"
if grep -Fq "error importing function definition" "$sec8_err"; then
  fail "8.4 posix_valid had bash function import errors: $(cat -- "$sec8_err")"
fi
grep -Fq "YAB_G8_CHILD_PROBE_OK" "$sec8_out" || fail "8.4 posix_valid missing YAB_G8_CHILD_PROBE_OK on stdout"
grep -Fq "ALL STAGES PASSED" "$sec8_out" || fail "8.4 posix_valid missing ALL STAGES PASSED on stdout"
grep -Fq "no leaks found" "$sec8_err" || fail "8.4 posix_valid missing gitleaks stderr output"

# 8.5 Non-vacuous colon-HOME rejection in bootstrap_path() & run_qi_isolated()
#     + non-vacuous relative-PATH decoy rejection on both --help and full CI runs
mkdir -p -m 700 -- \
  "$colon_home/.local/bin" \
  "$colon_home/.vite-plus/bin" \
  "$colon_home/.bun/bin" \
  "$colon_home/.cargo/bin" \
  "$colon_home/.local/share/pnpm" \
  "$colon_home/.local/share/mise/shims"
local decoy_tool=""
for decoy_tool in git gitleaks python3 bun node cmake jq bash awk cat env; do
  cat > "$colon_decoy_dir/$decoy_tool" <<EOF
#!$REAL_BASH
printf 'COLON_DECOY_%s\n' "$decoy_tool" >> "$colon_hits"
exit 99
EOF
  chmod 0755 "$colon_decoy_dir/$decoy_tool"
done
rm -f -- "$colon_hits"

rc=0
_g8_run_clean_env "$FX_REPO" \
  "HOME=$colon_home" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL" \
  > "$sec8_out" 2> "$sec8_err" || rc=$?
(( rc == 0 )) || fail "8.5 colon-HOME run failed (rc=$rc); out=$(cat -- "$sec8_out") err=$(cat -- "$sec8_err")"
[[ ! -s "$colon_hits" ]] || fail "8.5 colon-HOME executed decoy binary: $(cat -- "$colon_hits")"
grep -Fq "YAB_G8_CHILD_PROBE_OK" "$sec8_out" || fail "8.5 colon-HOME missing YAB_G8_CHILD_PROBE_OK on stdout"
grep -Fq "ALL STAGES PASSED" "$sec8_out" || fail "8.5 colon-HOME missing ALL STAGES PASSED on stdout"
grep -Fq "no leaks found" "$sec8_err" || fail "8.5 colon-HOME missing gitleaks stderr output"

# Place decoys for --help (cat) AND tools invoked before cd -- "$REPO_DIR" on full CI runs
for decoy_tool in cat awk env python3 dirname stat mktemp mkdir chmod; do
  cat > "$relpath_cwd/$decoy_tool" <<EOF
#!$REAL_BASH
printf 'RELPATH_DECOY_%s\n' "$decoy_tool" >> "$relpath_hits"
exit 98
EOF
  chmod 0755 "$relpath_cwd/$decoy_tool"
done
rm -f -- "$relpath_hits"

rc=0
_g8_run_clean_env "$relpath_cwd" \
  "HOME=$FX_HOME" "PATH=.:$FX_BIN" "TMPDIR=$FX_TMP" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL" --help \
  > "$sec8_out" 2> "$sec8_err" || rc=$?
(( rc == 0 )) || fail "8.5 relative-PATH --help failed (rc=$rc); out=$(cat -- "$sec8_out") err=$(cat -- "$sec8_err")"
[[ ! -s "$relpath_hits" ]] || fail "8.5 relative-PATH --help executed decoy: $(cat -- "$relpath_hits")"
grep -Fq "Usage: scripts/ci-local.sh" "$sec8_out" || fail "8.5 relative-PATH --help missing usage output"

rc=0
_g8_run_clean_env "$relpath_cwd" \
  "HOME=$FX_HOME" "PATH=.:$FX_BIN" "TMPDIR=$FX_TMP" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL" \
  > "$sec8_out" 2> "$sec8_err" || rc=$?
(( rc == 0 )) || fail "8.5 relative-PATH normal run failed (rc=$rc); out=$(cat -- "$sec8_out") err=$(cat -- "$sec8_err")"
[[ ! -s "$relpath_hits" ]] || fail "8.5 relative-PATH normal run executed decoy: $(cat -- "$relpath_hits")"
grep -Fq "YAB_G8_CHILD_PROBE_OK" "$sec8_out" || fail "8.5 relative-PATH normal run missing YAB_G8_CHILD_PROBE_OK"
grep -Fq "ALL STAGES PASSED" "$sec8_out" || fail "8.5 relative-PATH normal run missing ALL STAGES PASSED"
grep -Fq "no leaks found" "$sec8_err" || fail "8.5 relative-PATH normal run missing gitleaks stderr output"

# 8.6 Zero leaked scratch directories across FX_TMP, FX_HOME/.cache (preserving qi-cef), and colon_home/.cache
[[ -d "$FX_TMP" && -z "$(ls -A -- "$FX_TMP")" ]] \
  || fail "8.6 FX_TMP missing or leaked entries: $(ls -A -- "$FX_TMP" 2>&1)"
[[ -d "$FX_HOME/.cache/qi-cef" ]] \
  || fail "8.6 FX_HOME/.cache/qi-cef missing"
local cache_leaks=""
cache_leaks="$(find "$FX_HOME/.cache" -mindepth 1 -maxdepth 1 ! -name 'qi-cef' -print)"
[[ -z "$cache_leaks" ]] \
  || fail "8.6 FX_HOME/.cache leaked entries: $cache_leaks"
[[ -d "$colon_home/.cache" && -z "$(ls -A -- "$colon_home/.cache")" ]] \
  || fail "8.6 colon_home/.cache missing or leaked entries: $(ls -A -- "$colon_home/.cache" 2>&1)"

pass "adversarial pre-set BASH_FUNC_*, SHELLOPTS/BASHOPTS/TMOUT/IFS, Bash 5.3 FD-preserving unset BASH_XTRACEFD, POSIXLY_CORRECT smuggling, colon-HOME, and relative-PATH hardening"
}
group_8

# Shared adversarial helpers for Groups 9-12 (exact env, closed-FD preexec, process-group timeout)
run_adv() {
  local close_fds="$1" timeout_s="$2" cwd="$3" out_f="$4" err_f="$5"
  shift 5
  LAST_RC=0
  "$REAL_PYTHON3" -I -B - "$close_fds" "$timeout_s" "$cwd" "$out_f" "$err_f" "$@" <<'PY' || LAST_RC=$?
import os
import signal
import subprocess
import sys

close_spec, timeout_s, cwd, out_f, err_f = (
    sys.argv[1], float(sys.argv[2]), sys.argv[3], sys.argv[4], sys.argv[5],
)
rest = sys.argv[6:]
if "--" not in rest:
    sys.stderr.write("run_adv internal error: missing '--'\n")
    sys.exit(2)
sep = rest.index("--")
env = {}
for kv in rest[:sep]:
    k, v = kv.split("=", 1)
    env[k] = v
cmd = rest[sep + 1 :]

fds_to_close = []
if close_spec != "none":
    for tok in close_spec.split(","):
        if tok:
            fds_to_close.append(int(tok))

def _preexec():
    os.setsid()
    for fd in fds_to_close:
        try:
            os.close(fd)
        except OSError:
            pass

with open(out_f, "wb") as fout, open(err_f, "wb") as ferr:
    proc = subprocess.Popen(
        cmd,
        cwd=cwd,
        env=env,
        stdin=None if 0 in fds_to_close else subprocess.DEVNULL,
        stdout=fout,
        stderr=ferr,
        close_fds=True,
        preexec_fn=_preexec,
    )
    try:
        rc = proc.wait(timeout=timeout_s)
        sys.exit(rc)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
        ferr.write(f"\nRUN_ADV_TIMEOUT_AFTER_{timeout_s}S\n".encode("ascii"))
        sys.exit(124)
PY
}

run_hostile_adv() {
  local mode="$1" close_fds="$2" timeout_s="$3" cwd="$4" hijack_log="$5" out_f="$6" err_f="$7"
  shift 7
  rm -f -- "$hijack_log"
  LAST_RC=0
  "$REAL_PYTHON3" -I -B - \
    "$mode" "$close_fds" "$timeout_s" "$cwd" "$hijack_log" "$out_f" "$err_f" "$REAL_PRINTF" "$@" <<'PY' || LAST_RC=$?
import os
import signal
import subprocess
import sys

mode, close_spec, timeout_s, cwd, hijack_log, out_f, err_f, printf_bin = (
    sys.argv[1], sys.argv[2], float(sys.argv[3]), sys.argv[4],
    sys.argv[5], sys.argv[6], sys.argv[7], sys.argv[8],
)
rest = sys.argv[9:]
if "--" not in rest:
    sys.stderr.write("run_hostile_adv internal error: missing '--'\n")
    sys.exit(2)
sep = rest.index("--")
extra_kvs = rest[:sep]
cmd = rest[sep + 1 :]


def sh_single_quote(s):
    return "'" + s.replace("'", "'\"'\"'") + "'"


def make_func_body(name):
    q_name = sh_single_quote(name)
    q_log = sh_single_quote(hijack_log)
    q_pf = sh_single_quote(printf_bin)
    return (
        f"() {{ {q_pf} 'HIJACK_%s\\n' {q_name} >> {q_log}; "
        f"{q_pf} 'HIJACK_%s\\n' {q_name} >&2; return 0; }}"
    )


env = {
    "LANG": "C.UTF-8",
    "LC_ALL": "C.UTF-8",
}

fds_to_close = []
if close_spec != "none":
    for tok in close_spec.split(","):
        if tok:
            fds_to_close.append(int(tok))

if mode in ("full", "full_closed_stdin"):
    shadow_names = [
        "set", "unset", "builtin", "command", "compgen", "read", "true", ":",
        "shopt", "export", "exec", "break", "printf", "exit", "wait", "env", "readlink",
        "dirname", "basename", "cd", "umask", "mkdir", "rm", "chmod", "sh",
        "bash", "git", "python3", "gitleaks", "bun", "node", "cmake", "make",
        "c++", "pkg-config", "readelf", "nm", "jq", "find", "mktemp", "stat",
        "awk", "cat", "grep", "wc",
        "-f", "--", "-e", "-v", "a:b", "a*b",
    ]
    for name in shadow_names:
        env[f"BASH_FUNC_{name}%%"] = make_func_body(name)
    if mode == "full_closed_stdin":
        env["SHELLOPTS"] = "errexit:allexport:noclobber:noglob:keyword"
        if 0 not in fds_to_close:
            fds_to_close.append(0)
    else:
        env["SHELLOPTS"] = "allexport:noclobber:noglob:keyword"
    env["BASHOPTS"] = "nocasematch:localvar_inherit:varredir_close:bash_source_fullpath"
    env["XDG_SESSION_TYPE"] = "wayland"
    env["TMOUT"] = "1"
    env["IFS"] = "a:e:"
    env["GLOBIGNORE"] = "*"
    env["FUNCNEST"] = "2"
    env["EXECIGNORE"] = "*"
    env["BASH_COMPAT"] = "4.2"
    env["BASH_XTRACEFD"] = "2"
    env["PS4"] = "HOSTILE_PS4+"
    env["TAR_OPTIONS"] = "--checkpoint=1 --checkpoint-action=exec=false"
    env["UNZIP"] = "-Z"
    env["UNZIPOPT"] = "-Z"
    env["GZIP"] = "--invalid-hostile-gzip-opt"
    env["BZIP"] = "--invalid-hostile-bzip-opt"
    env["BZIP2"] = "--invalid-hostile-bzip2-opt"
    env["XZ_OPT"] = "--invalid-hostile-xz-opt"
    env["XZ_DEFAULTS"] = "--invalid-hostile-xz-defaults"
elif mode == "smuggle_one":
    env["POSIXLY_CORRECT"] = "1"
    env["BASH_FUNC_my-cmd%%"] = make_func_body("my-cmd")
else:
    sys.stderr.write(f"run_hostile_adv internal error: unknown mode {mode!r}\n")
    sys.exit(2)

for kv in extra_kvs:
    k, v = kv.split("=", 1)
    env[k] = v


def _preexec():
    os.setsid()
    for fd in fds_to_close:
        try:
            os.close(fd)
        except OSError:
            pass


with open(out_f, "wb") as fout, open(err_f, "wb") as ferr:
    proc = subprocess.Popen(
        cmd,
        cwd=cwd,
        env=env,
        stdin=None if 0 in fds_to_close else subprocess.DEVNULL,
        stdout=fout,
        stderr=ferr,
        close_fds=True,
        preexec_fn=_preexec,
    )
    try:
        rc = proc.wait(timeout=timeout_s)
        sys.exit(rc)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        try:
            proc.wait(timeout=5)
        except subprocess.TimeoutExpired:
            pass
        ferr.write(f"\nRUN_HOSTILE_ADV_TIMEOUT_AFTER_{timeout_s}S\n".encode("ascii"))
        sys.exit(124)
PY
}

make_decoy_dir() {
  local dir="$1" hits_file="$2" tag="$3"
  shift 3
  mkdir -p -m 700 -- "$dir"
  local t
  for t in "$@"; do
    cat > "$dir/$t" <<EOF
#!${REAL_BASH}
${REAL_PRINTF} '%s:%s\n' "${tag}" "${t}" >> "${hits_file}"
exit 98
EOF
    chmod 0755 "$dir/$t"
  done
}

assert_yab_scratch_clean() {
  local label="$1" tmp_dir="${2:-}" home_dir="${3:-}"
  if [[ -n "$tmp_dir" ]]; then
    [[ -d "$tmp_dir" && -z "$(ls -A -- "$tmp_dir")" ]] \
      || fail "$label: leaked scratch in tmp_dir=$tmp_dir: $(ls -A -- "$tmp_dir" 2>&1)"
  fi
  if [[ -n "$home_dir" && -d "$home_dir/.cache" ]]; then
    local leaks=""
    leaks="$(find "$home_dir/.cache" -mindepth 1 -maxdepth 1 ! -name 'qi-cef' -print)"
    [[ -z "$leaks" ]] || fail "$label: leaked entries in $home_dir/.cache: $leaks"
  fi
}

# 9. Structural invariants, pre-FD-save varredir_close & bash_source_fullpath hardening,
#    and destructive 2>&- / 1>&- paired with BASH_XTRACEFD=1|2
group_9() {
make_fixture_case "sec9-fd-shopt" "upstream" 1

local out_f="$FX_DIR/g9.out"
local err_f="$FX_DIR/g9.err"
local hlog="$FX_DIR/g9.hijack"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"

# 9.0 Structural invariant check on scripts/ci-local.sh
"$REAL_PYTHON3" -I -B - "$CI_LOCAL" <<'PY' || fail "9.0 structural invariant check failed"
import re
import sys

path = sys.argv[1]
txt = open(path, encoding="utf-8").read()

m_unset = re.search(r"^unset -f -- ([^\n]+)$", txt, re.M)
if not m_unset:
    sys.stderr.write("9.0 missing pre-set unset -f line\n")
    sys.exit(1)
unset_tokens = m_unset.group(1).split()
for tok in (":", "exec", "break", "unset", "builtin", "shopt", "set", "export", "compgen", "read", "true", "command"):
    if tok not in unset_tokens:
        sys.stderr.write(f"9.0 unset -f missing {tok!r}\n")
        sys.exit(1)

m_set = re.search(r"^set \+o posix [^\n]+$", txt, re.M)
if not m_set:
    sys.stderr.write("9.0 missing pre-set set +o posix line\n")
    sys.exit(1)
for flag in ("+o errexit", "+o nounset", "+o pipefail"):
    if flag not in m_set.group(0):
        sys.stderr.write(f"9.0 pre-set set line missing {flag}\n")
        sys.exit(1)

m_pre_unset_v = re.search(r"^builtin unset -v -- POSIXLY_CORRECT[^\n]+$", txt, re.M)
if not m_pre_unset_v:
    sys.stderr.write("9.0 missing pre-set builtin unset -v scratch var line\n")
    sys.exit(1)
for sv in ("_fleet_ci_fd0", "_fleet_ci_fd1", "_fleet_ci_fd2", "_fleet_ci_fd2_closed", "_fleet_ci_fn", "_fleet_ci_env", "_fleet_ci_env_bin"):
    if sv not in m_pre_unset_v.group(0).split():
        sys.stderr.write(f"9.0 pre-set builtin unset -v missing {sv}\n")
        sys.exit(1)

shopt_idx = txt.find("builtin shopt -u ")
fd2_idx = txt.find("_fleet_ci_fd2_closed=0")
xtrace_idx = txt.find('if [[ -n "${BASH_XTRACEFD+x}" ]]')
if min(shopt_idx, fd2_idx, xtrace_idx) < 0 or not (shopt_idx < fd2_idx < xtrace_idx):
    sys.stderr.write("9.0 require strict ordering: builtin shopt -u < _fleet_ci_fd2_closed=0 < BASH_XTRACEFD\n")
    sys.exit(1)
shopt_line = txt[shopt_idx : txt.find("\n", shopt_idx)]
for opt in (
    "cdable_vars", "assoc_expand_once", "array_expand_once",
    "varredir_close", "bash_source_fullpath",
    "compat31", "compat32", "compat40", "compat41", "compat42", "compat43", "compat44",
):
    if opt not in shopt_line:
        sys.stderr.write(f"9.0 pre-FD-save shopt -u missing {opt}\n")
        sys.exit(1)

fd2_block = txt[fd2_idx:xtrace_idx]
for needle in ("/proc/self/fdinfo/2", '(8#"$_fleet_ci_env" & 3) == 0', "builtin break"):
    if needle not in fd2_block:
        sys.stderr.write(f"9.0 _fleet_ci_fd2_closed block missing {needle!r}\n")
        sys.exit(1)

xtrace_end = txt.find("\nfi\n", xtrace_idx)
xtrace_block = txt[xtrace_idx:xtrace_end]
if "(( _fleet_ci_fd2_closed == 0 )) && { builtin true 9>&2; }" not in xtrace_block:
    sys.stderr.write("9.0 BASH_XTRACEFD FD-2 save must be gated on _fleet_ci_fd2_closed == 0\n")
    sys.exit(1)

compgen_idx = txt.find("builtin compgen -A function")
env_idx = txt.find('done < <("$_fleet_ci_env_bin" -0)')
if compgen_idx < 0 or env_idx < 0:
    sys.stderr.write("9.0 missing compgen or env -0 loop\n")
    sys.exit(1)
if 'builtin wait "$!"' not in txt[compgen_idx : compgen_idx + 250]:
    sys.stderr.write("9.0 missing builtin wait after compgen -A function\n")
    sys.exit(1)
post_env_head = txt[env_idx : env_idx + 180]
if 'builtin wait "$!"' not in post_env_head:
    sys.stderr.write("9.0 missing builtin wait after env -0\n")
    sys.exit(1)
if "if (( _fleet_ci_fd2_closed == 1 )); then\n  exec 2>&-\nfi" not in post_env_head:
    sys.stderr.write("9.0 missing exec 2>&- procsub teardown guard immediately after env -0\n")
    sys.exit(1)

# Zero post-startup process substitutions (< <( or > >() anywhere after env -0
post_startup = txt[env_idx + len('done < <("$_fleet_ci_env_bin" -0)'):]
for ln_no, line in enumerate(post_startup.splitlines(), start=1):
    s = line.lstrip()
    if s.startswith("#"):
        continue
    if "< <(" in line or "> >(" in line:
        sys.stderr.write(f"9.0 forbidden post-startup process substitution: {line!r}\n")
        sys.exit(1)

# Every >&2 diagnostic sink must end with || true or || builtin true
for ln_no, line in enumerate(txt.splitlines(), start=1):
    s = line.strip()
    if not s or s.startswith("#") or ">&2" not in s:
        continue
    if any(tok in s for tok in ("9>&2", "}>&2", "2>&1", "2>&-")):
        continue
    if not (s.endswith("|| true") or s.endswith("|| builtin true")):
        sys.stderr.write(f"9.0 unguarded >&2 diagnostic on line {ln_no}: {s!r}\n")
        sys.exit(1)

# Zero raw sys.stderr.write and zero subprocess.run in scripts/ci-local.sh
if "sys.stderr.write" in txt:
    sys.stderr.write("9.0 forbidden raw sys.stderr.write found (must use os.write(2, ...))\n")
    sys.exit(1)
if "subprocess.run" in txt:
    sys.stderr.write("9.0 forbidden subprocess.run found (check_no_gitleaks_overrides must use pure Bash git ls-files -z)\n")
    sys.exit(1)

# Pure-Bash resolve_nonshim, $0 INVOKED_SCRIPT/INVOKED_CANON guard, and ${GIT_BIN%/*} PATH prepend
for needle in (
    'INVOKED_SCRIPT="${0:-}"',
    '[[ "$INVOKED_DIR" == "$SCRIPT_DIR" ]]',
    '[[ "$INVOKED_CANON" == "$SCRIPT_CANON" ]]',
    'local git_dir="${GIT_BIN%/*}"',
    'PATH="${git_dir}${PATH:+:$PATH}"',
    '"$GIT_BIN" ls-files -z > "$tracked_list"',
):
    if needle not in txt:
        sys.stderr.write(f"9.0 missing required ae172bd1 invariant: {needle!r}\n")
        sys.exit(1)

m_res_exec = re.search(r"^resolve_exec\(\) \{.*?^\}", txt, re.M | re.S)
m_res_ns = re.search(r"^resolve_nonshim\(\) \{.*?^\}", txt, re.M | re.S)
if not m_res_exec or not m_res_ns or "type -P" in m_res_exec.group(0) or "type -P" in m_res_ns.group(0):
    sys.stderr.write("9.0 resolve_exec and resolve_nonshim must walk PATH in pure Bash without type -P\n")
    sys.exit(1)

cl_idx = txt.find("cleanup() {")
os_idx = txt.find("on_signal() {")
if cl_idx < 0 or os_idx < 0:
    sys.stderr.write("9.0 missing cleanup() or on_signal()\n")
    sys.exit(1)
cl_body = txt[cl_idx : cl_idx + 350]
rc_idx = cl_body.find("local rc=$?")
t_idx = cl_body.find("trap '' INT TERM HUP")
se_idx = cl_body.find("set +e")
d_idx = cl_body.find("CLEANUP_DONE=1")
if min(rc_idx, t_idx, se_idx, d_idx) < 0 or not (rc_idx < t_idx < d_idx and se_idx < d_idx):
    sys.stderr.write("9.0 cleanup() must run local rc=$?, trap '' INT TERM HUP, set +e strictly before CLEANUP_DONE=1\n")
    sys.exit(1)
os_body = txt[os_idx : os_idx + 200]
if "trap '' INT TERM HUP" not in os_body or "trap - INT TERM HUP" in os_body:
    sys.stderr.write("9.0 on_signal() must use trap '' INT TERM HUP (never trap -)\n")
    sys.exit(1)
PY

# Child probe confirming varredir_close & bash_source_fullpath are OFF and zero extra FDs leak
cat > "$FX_REPO/omarchy/core/tests/test_ci_local.sh" <<EOF
#!${REAL_BASH}
set -euo pipefail
if shopt -q varredir_close || shopt -q bash_source_fullpath || shopt -q cdable_vars; then
  echo "G9_SHOPT_LEAK" >&2
  exit 1
fi
"${REAL_PYTHON3}" -I -B -c '
import fcntl, sys
for fd in range(3, 1024):
    try:
        fcntl.fcntl(fd, fcntl.F_GETFD)
        sys.stderr.write(f"G9_FD_LEAK:{fd}\n")
        sys.exit(1)
    except OSError:
        pass
'
echo "YAB_G9_CHILD_OK"
EOF
chmod 0755 "$FX_REPO/omarchy/core/tests/test_ci_local.sh"
git_clean "$FX_REPO" add -- omarchy/core/tests/test_ci_local.sh
git_clean "$FX_REPO" commit -q -m "Add Group 9 child probe"

# 9.1 Positive control on Bash >= 5.3
if (( BASH_VERSINFO[0] > 5 || (BASH_VERSINFO[0] == 5 && BASH_VERSINFO[1] >= 3) )); then
  run_adv none 10 "$FX_DIR" "$out_f" "$err_f" \
    "PATH=/usr/bin:/bin" \
    "BASHOPTS=varredir_close:bash_source_fullpath" \
    -- "$REAL_BASH" -c 'shopt -q varredir_close && echo "VR_ON"; shopt -q bash_source_fullpath && echo "BSF_ON"'
  (( LAST_RC == 0 )) || fail "9.1 positive control shopt probe failed (rc=$LAST_RC)"
  grep -Fq "VR_ON" "$out_f" || fail "9.1 expected varredir_close ON in unhardened Bash 5.3"
  grep -Fq "BSF_ON" "$out_f" || fail "9.1 expected bash_source_fullpath ON in unhardened Bash 5.3"

  run_adv 2 10 "$FX_DIR" "$out_f" "$err_f" \
    "PATH=/usr/bin:/bin" "BASH_XTRACEFD=1" \
    -- "$REAL_BASH" -c 'builtin unset -v -- BASH_XTRACEFD; echo "LOST_STDOUT"'
  (( LAST_RC != 0 )) || fail "9.1 expected bare unset BASH_XTRACEFD=1 with 2>&- to fail on Bash ${BASH_VERSION}"
  [[ ! -s "$out_f" ]] || fail "9.1 expected empty stdout after bare unset BASH_XTRACEFD=1 with 2>&-"

  run_adv 1 10 "$FX_DIR" "$out_f" "$err_f" \
    "PATH=/usr/bin:/bin" "BASH_XTRACEFD=2" \
    -- "$REAL_BASH" -c 'builtin unset -v -- BASH_XTRACEFD; echo "LOST_STDERR" >&2'
  (( LAST_RC != 0 )) || fail "9.1 expected bare unset BASH_XTRACEFD=2 with 1>&- to fail on Bash ${BASH_VERSION}"
  [[ ! -s "$err_f" ]] || fail "9.1 expected empty stderr after bare unset BASH_XTRACEFD=2 with 1>&-"
fi

# 9.2 Full clean-pass under varredir_close + bash_source_fullpath + hostile shadows + BASH_XTRACEFD=2|1
local case_spec="" h_mode="" xfd=""
for case_spec in "full_closed_stdin|2" "full|1"; do
  IFS='|' read -r h_mode xfd <<< "$case_spec"
  run_hostile_adv "$h_mode" none 30 "$FX_REPO" "$hlog" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 0 )) || fail "9.2($h_mode,xfd=$xfd) failed (rc=$LAST_RC) out=$(cat -- "$out_f") err=$(cat -- "$err_f")"
  [[ ! -s "$hlog" ]] || fail "9.2($h_mode,xfd=$xfd) hijack executed: $(cat -- "$hlog")"
  grep -Fq "YAB_G9_CHILD_OK" "$out_f" || fail "9.2($h_mode,xfd=$xfd) missing YAB_G9_CHILD_OK"
  grep -Fq "ALL STAGES PASSED (9 stages)" "$out_f" || fail "9.2($h_mode,xfd=$xfd) missing ALL STAGES PASSED"
  grep -Fq "no leaks found" "$err_f" || fail "9.2($h_mode,xfd=$xfd) missing gitleaks stderr"
done

# 9.3 Closed stderr (2>&-) + BASH_XTRACEFD=1|2 + varredir_close + bash_source_fullpath + errexit
local cat_probe_bin="$FX_DIR/cat-fd2-bin"
local py_probe_bin="$FX_DIR/py-fd2-bin"
mkdir -p -m 700 -- "$cat_probe_bin" "$py_probe_bin"

cat > "$cat_probe_bin/cat" <<EOF
#!${REAL_BASH}
set -euo pipefail
"${REAL_PYTHON3}" -I -B -c '
import fcntl, os, sys
try:
    os.write(2, b"x")
    sys.exit(92)
except OSError:
    pass
for fd in range(3, 1024):
    try:
        fcntl.fcntl(fd, fcntl.F_GETFD)
        sys.exit(93)
    except OSError:
        pass
'
: > "${FX_DIR}/cat-fd2.ran"
exec "${REAL_CAT}" "\$@"
EOF
chmod 0755 "$cat_probe_bin/cat"

cat > "$py_probe_bin/python3" <<EOF
#!${REAL_BASH}
set -euo pipefail
"${REAL_PYTHON3}" -I -B -c '
import fcntl, os, sys
try:
    os.write(2, b"x")
    sys.exit(92)
except OSError:
    pass
for fd in range(3, 1024):
    try:
        fcntl.fcntl(fd, fcntl.F_GETFD)
        sys.exit(93)
    except OSError:
        pass
'
: > "${FX_DIR}/py-fd2.ran"
exec "${REAL_PYTHON3}" "\$@"
EOF
chmod 0755 "$py_probe_bin/python3"

for xfd in 1 2; do
  rm -f -- "$FX_DIR/cat-fd2.ran"
  run_adv 2 15 "$FX_DIR" "$out_f" "$err_f" \
    "HOME=$FX_HOME" \
    "PATH=$cat_probe_bin:$FX_BIN" \
    "LANG=C.UTF-8" \
    "SHELLOPTS=errexit:allexport:noclobber:noglob" \
    "BASHOPTS=varredir_close:bash_source_fullpath" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL" --help
  (( LAST_RC == 0 )) || fail "9.3 --help (2>&-, xfd=$xfd) failed (rc=$LAST_RC) out=$(cat -- "$out_f")"
  [[ -f "$FX_DIR/cat-fd2.ran" ]] || fail "9.3 --help (2>&-, xfd=$xfd) cat FD-2 probe did not run"
  grep -Fq "Usage: scripts/ci-local.sh" "$out_f" || fail "9.3 --help (2>&-, xfd=$xfd) missing Usage on stdout"

  rm -f -- "$FX_DIR/py-fd2.ran"
  run_adv 2 30 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" \
    "PATH=$py_probe_bin:$FX_BIN" \
    "TMPDIR=$FX_TMP" \
    "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" \
    "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "SHELLOPTS=errexit:allexport:noclobber:noglob" \
    "BASHOPTS=varredir_close:bash_source_fullpath" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 0 )) || fail "9.3 full run (2>&-, xfd=$xfd) failed (rc=$LAST_RC) out=$(cat -- "$out_f")"
  [[ -f "$FX_DIR/py-fd2.ran" ]] || fail "9.3 full run (2>&-, xfd=$xfd) python3 FD-2 probe did not run"
  grep -Fq "YAB_G9_CHILD_OK" "$out_f" || fail "9.3 full run (2>&-, xfd=$xfd) missing YAB_G9_CHILD_OK on stdout"
  grep -Fq "ALL STAGES PASSED (9 stages)" "$out_f" || fail "9.3 full run (2>&-, xfd=$xfd) missing ALL STAGES PASSED on stdout"
done

# 9.4 Closed stdout (1>&-) + BASH_XTRACEFD=2|1 + varredir_close + bash_source_fullpath + errexit
for xfd in 2 1; do
  run_adv 1 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" \
    "PATH=$FX_BIN" \
    "TMPDIR=$FX_TMP" \
    "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" \
    "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "FLEET_CI_STRICT=yes" \
    "SHELLOPTS=errexit:allexport:noclobber:noglob" \
    "BASHOPTS=varredir_close:bash_source_fullpath" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "9.4 FLEET_CI_STRICT=yes (1>&-, xfd=$xfd) expected rc=1, got $LAST_RC"
  grep -Fq "ERROR [ci-local]: FLEET_CI_STRICT must be 0 or 1" "$err_f" \
    || fail "9.4 FLEET_CI_STRICT=yes (1>&-, xfd=$xfd) lost stderr diagnostic: $(cat -- "$err_f")"
  if grep -Eiq 'bad file descriptor|ambiguous redirect' "$err_f"; then
    fail "9.4 FLEET_CI_STRICT=yes (1>&-, xfd=$xfd) emitted FD error noise: $(cat -- "$err_f")"
  fi
  if [[ "$xfd" == "2" ]] && grep -Eiq 'invalid.*file descriptor' "$err_f"; then
    fail "9.4 FLEET_CI_STRICT=yes (1>&-, xfd=2) emitted invalid FD noise: $(cat -- "$err_f")"
  fi

  run_adv 1 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" \
    "PATH=$FX_BIN" \
    "TMPDIR=$FX_TMP" \
    "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" \
    "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "SHELLOPTS=errexit:allexport:noclobber:noglob" \
    "BASHOPTS=varredir_close:bash_source_fullpath" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL" --bogus-opt
  (( LAST_RC == 2 )) || fail "9.4 --bogus-opt (1>&-, xfd=$xfd) expected rc=2, got $LAST_RC"
  grep -Fq "ERROR [ci-local]: Unknown option: --bogus-opt" "$err_f" \
    || fail "9.4 --bogus-opt (1>&-, xfd=$xfd) lost stderr diagnostic: $(cat -- "$err_f")"
  if grep -Eiq 'bad file descriptor|ambiguous redirect' "$err_f"; then
    fail "9.4 --bogus-opt (1>&-, xfd=$xfd) emitted FD error noise: $(cat -- "$err_f")"
  fi
  if [[ "$xfd" == "2" ]] && grep -Eiq 'invalid.*file descriptor' "$err_f"; then
    fail "9.4 --bogus-opt (1>&-, xfd=2) emitted invalid FD noise: $(cat -- "$err_f")"
  fi
done

assert_yab_scratch_clean "Group 9" "$FX_TMP" "$FX_HOME"
pass "structural invariants, pre-FD-save varredir_close & bash_source_fullpath hardening, and 2>&- / 1>&- + BASH_XTRACEFD=1|2"
}
group_9

# 10. '//'-collapse caller & HOME shim deferral, hostile/unset/trailing-slash HOME + lstat('/sym/.')
#     closure, relative ./scripts/ci-local.sh invocation, and empty/relative PATH fallback
group_10() {
make_fixture_case "sec10-path-home" "upstream" 1

local out_f="$FX_DIR/g10.out"
local err_f="$FX_DIR/g10.err"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"

# Child probe verifying deferred shims appear strictly AFTER FX_BIN in PATH
cat > "$FX_REPO/omarchy/core/tests/test_ci_local.sh" <<EOF
#!${REAL_BASH}
set -euo pipefail
if [[ -n "\${YAB_G10_ASSERT_DEFERRED:-}" ]]; then
  "${REAL_PYTHON3}" -I -B - "${FX_BIN}" "\$YAB_G10_ASSERT_DEFERRED" <<'PY'
import os, sys

fx_bin, expected_raw = sys.argv[1], sys.argv[2]
parts = [p for p in os.environ.get("PATH", "").split(":") if p]
if fx_bin not in parts:
    sys.stderr.write(f"G10_MISSING_FX_BIN:{fx_bin} in {parts}\n")
    sys.exit(1)
fx_idx = parts.index(fx_bin)
for shim in expected_raw.split(":"):
    if not shim:
        continue
    if shim not in parts:
        sys.stderr.write(f"G10_MISSING_DEFERRED_SHIM:{shim} in {parts}\n")
        sys.exit(1)
    if parts.index(shim) <= fx_idx:
        sys.stderr.write(f"G10_SHIM_NOT_DEFERRED:{shim} idx={parts.index(shim)} <= fx_bin idx={fx_idx}\n")
        sys.exit(1)
PY
fi
echo "YAB_G10_CHILD_OK"
EOF
chmod 0755 "$FX_REPO/omarchy/core/tests/test_ci_local.sh"
git_clean "$FX_REPO" add -- omarchy/core/tests/test_ci_local.sh
git_clean "$FX_REPO" commit -q -m "Add Group 10 PATH deferral probe"

local shim_hits="$FX_DIR/shim.hits"
local fake_mise="$FX_DIR/fake/mise/shims"
local fake_dotasdf="$FX_DIR/fake/.asdf/shims"
local fake_asdf="$FX_DIR/fake/asdf/shims"
local fake_vp="$FX_DIR/fake/.vite-plus/bin"
make_decoy_dir "$fake_mise" "$shim_hits" "CALLER_MISE" python3 git gitleaks bun node cmake jq find
make_decoy_dir "$fake_dotasdf" "$shim_hits" "CALLER_DOTASDF" python3 git gitleaks bun node cmake jq find
make_decoy_dir "$fake_asdf" "$shim_hits" "CALLER_ASDF" python3 git gitleaks bun node cmake jq find
make_decoy_dir "$fake_vp" "$shim_hits" "CALLER_VP" python3 git gitleaks bun node cmake jq find

# 10.1 Caller PATH duplicate-slash shims placed BEFORE FX_BIN
rm -f -- "$shim_hits"
local caller_shim_prefix="$FX_DIR/fake/mise//shims///:$FX_DIR/fake/.asdf//shims///:$FX_DIR/fake/asdf//shims:$FX_DIR/fake/.vite-plus//bin//"
local caller_shim_expect="$fake_mise:$fake_dotasdf:$fake_asdf:$fake_vp"
run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" \
  "PATH=${caller_shim_prefix}:${FX_BIN}" \
  "TMPDIR=$FX_TMP" \
  "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" \
  "_YAB_CI_ACTIVE_REPO=$active_repo" \
  "YAB_G10_ASSERT_DEFERRED=$caller_shim_expect" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 0 )) || fail "10.1 caller mise//shims deferral failed (rc=$LAST_RC) out=$(cat -- "$out_f") err=$(cat -- "$err_f")"
[[ ! -s "$shim_hits" ]] || fail "10.1 caller shim decoy executed: $(cat -- "$shim_hits")"
grep -Fq "YAB_G10_CHILD_OK" "$out_f" || fail "10.1 missing child probe"
grep -Fq "ALL STAGES PASSED" "$out_f" || fail "10.1 missing ALL STAGES PASSED"

# 10.2 home_deferred_shims: valid HOME with decoys in .vite-plus/bin, .local/share/mise/shims, .asdf/shims
local shim_home="$FX_DIR/shim-home"
mkdir -p -m 700 -- "$shim_home/tmp"
make_decoy_dir "$shim_home/.vite-plus/bin" "$shim_hits" "HOME_VP" python3 git gitleaks bun node cmake jq find
make_decoy_dir "$shim_home/.local/share/mise/shims" "$shim_hits" "HOME_MISE" python3 git gitleaks bun node cmake jq find
make_decoy_dir "$shim_home/.asdf/shims" "$shim_hits" "HOME_ASDF" python3 git gitleaks bun node cmake jq find
local home_shim_expect="$shim_home/.vite-plus/bin:$shim_home/.local/share/mise/shims:$shim_home/.asdf/shims"
rm -f -- "$shim_hits"
run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$shim_home" \
  "PATH=$FX_BIN" \
  "TMPDIR=$shim_home/tmp" \
  "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" \
  "_YAB_CI_ACTIVE_REPO=$active_repo" \
  "YAB_G10_ASSERT_DEFERRED=$home_shim_expect" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 0 )) || fail "10.2 home_deferred_shims failed (rc=$LAST_RC) out=$(cat -- "$out_f") err=$(cat -- "$err_f")"
[[ ! -s "$shim_hits" ]] || fail "10.2 home_deferred_shims decoy executed: $(cat -- "$shim_hits")"
grep -Fq "YAB_G10_CHILD_OK" "$out_f" || fail "10.2 missing child probe"
assert_yab_scratch_clean "10.2 shim_home" "$shim_home/tmp" "$shim_home"

# 10.3 Shim-only PATH fails closed at resolve_python3 (before FIND_BIN/ENV_BIN)
local no_py_bin="$FX_DIR/no-py-bin"
mkdir -p -m 700 -- "$no_py_bin"
cp -a -- "$FX_BIN"/. "$no_py_bin/"
rm -f -- "$no_py_bin/python3"
local shim_only_path=""
for shim_only_path in "$FX_DIR/fake/mise//shims" "$FX_DIR/fake/mise//shims:$no_py_bin"; do
  rm -f -- "$shim_hits"
  run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" \
    "PATH=$shim_only_path" \
    "TMPDIR=$FX_TMP" \
    "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" \
    "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "10.3 shim-only ($shim_only_path) expected rc=1, got $LAST_RC err=$(cat -- "$err_f")"
  [[ ! -s "$shim_hits" ]] || fail "10.3 shim-only hit decoy: $(cat -- "$shim_hits")"
  grep -Fq "Required non-shim tool not found on PATH: python3" "$err_f" \
    || fail "10.3 shim-only unexpected stderr: $(cat -- "$err_f")"
done

# 10.4 Hostile/unset/trailing-slash HOME + lstat('/sym/.') closure + ./scripts/ci-local.sh
local home_hits="$FX_DIR/home-decoy.hits"
local bad_home_dir="$FX_DIR/hostile-home-target"
local bad_home_sub="$bad_home_dir/sub"
local bad_home_sym="$FX_DIR/hostile-home-sym"
local bad_home_file="$FX_DIR/hostile-home-file"
local bad_colon_dir="$FX_DIR/hostile-colon-direct"
local bad_colon_home="${bad_colon_dir}:tail"
mkdir -p -m 700 -- "$bad_home_sub" "$bad_colon_dir" "$bad_colon_home/tmp"
ln -s "$bad_home_dir" "$bad_home_sym"
: > "$bad_home_file"
make_decoy_dir "$bad_home_dir/.local/bin" "$home_hits" "BAD_HOME" python3 git gitleaks bun node cmake jq cat
make_decoy_dir "$bad_colon_dir" "$home_hits" "BAD_COLON_DIRECT" python3 git gitleaks bun node cmake jq cat
make_decoy_dir "$bad_colon_home/.local/bin" "$home_hits" "BAD_COLON_LOCAL" python3 git gitleaks bun node cmake jq cat
rm -f -- "$home_hits"

# Unset HOME --help exits 0
run_adv none 10 "$FX_DIR" "$out_f" "$err_f" \
  "PATH=$FX_BIN" "LANG=C.UTF-8" \
  -- "$REAL_BASH" -- "$CI_LOCAL" --help
(( LAST_RC == 0 )) || fail "10.4 unset HOME --help failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
grep -Fq "Usage: scripts/ci-local.sh" "$out_f" || fail "10.4 unset HOME --help missing Usage"

local h_spec="" bad_home="" run_cwd=""
for h_spec in \
  "|$FX_DIR" \
  ".|$bad_home_dir" \
  "..|$bad_home_sub" \
  "$bad_home_dir/.|$FX_DIR" \
  "$bad_home_dir//./|$FX_DIR" \
  "$bad_home_sub/..|$FX_DIR" \
  "$bad_home_sub//../|$FX_DIR" \
  "$bad_home_sym|$FX_DIR" \
  "$bad_home_sym/|$FX_DIR" \
  "$bad_home_sym/.|$FX_DIR" \
  "$bad_home_sym/./|$FX_DIR" \
  "$FX_DIR//hostile-home-sym|$FX_DIR" \
  "//|$FX_DIR" \
  "$bad_home_file|$FX_DIR" \
  "$bad_colon_home|$FX_DIR" \
  "${bad_home_dir}"$'\r'"|$FX_DIR" \
  "${bad_home_dir}"$'\n'"|$FX_DIR"; do
  bad_home="${h_spec%%|*}"
  run_cwd="${h_spec#*|}"
  run_adv none 10 "$run_cwd" "$out_f" "$err_f" \
    "HOME=$bad_home" "PATH=$FX_BIN" "LANG=C.UTF-8" \
    -- "$REAL_BASH" -- "$CI_LOCAL" --help
  (( LAST_RC == 0 )) || fail "10.4 hostile HOME --help failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
  grep -Fq "Usage: scripts/ci-local.sh" "$out_f" || fail "10.4 hostile HOME --help missing Usage"
  [[ ! -s "$home_hits" ]] || fail "10.4 hostile HOME --help executed decoy: $(cat -- "$home_hits")"
done

# Valid trailing-slash HOME/ and HOME/// with TMPDIR UNSET pass cleanly (preserving qi-cef)
local valid_home="$FX_DIR/valid-slash-home"
mkdir -p -m 700 -- "$valid_home/.cache/qi-cef"
printf 'keep-cef\n' > "$valid_home/.cache/qi-cef/sentinel"
local vhome_arg=""
for vhome_arg in "${valid_home}/" "${valid_home}///"; do
  run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$vhome_arg" \
    "PATH=$FX_BIN" \
    "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" \
    "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 0 )) || fail "10.4 trailing-slash HOME ($vhome_arg) failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
  grep -Fq "tmpdir=${valid_home}/.cache/yab-ci." "$out_f" \
    || fail "10.4 trailing-slash HOME ($vhome_arg) unexpected tmpdir banner: $(cat -- "$out_f")"
  [[ -f "$valid_home/.cache/qi-cef/sentinel" ]] || fail "10.4 qi-cef sentinel deleted!"
  assert_yab_scratch_clean "10.4 $vhome_arg" "" "$valid_home"
done

# Real colon-HOME with valid TMPDIR passes cleanly (preserving Group 8.5 & run_qi_isolated isolation)
run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$bad_colon_home" \
  "PATH=$FX_BIN" \
  "TMPDIR=$bad_colon_home/tmp" \
  "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" \
  "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 0 )) || fail "10.4 real colon-HOME failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
[[ ! -s "$home_hits" ]] || fail "10.4 real colon-HOME executed decoy: $(cat -- "$home_hits")"
assert_yab_scratch_clean "10.4 real colon-HOME" "$bad_colon_home/tmp" "$bad_colon_home"

# Invalid HOME variants on non-help runs ALL fail closed (including unset HOME & lstat('/sym/.'))
run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
  "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "10.4 unset HOME full run expected rc=1, got $LAST_RC"
grep -Fq "HOME is empty" "$err_f" || fail "10.4 unset HOME unexpected stderr: $(cat -- "$err_f")"

for h_spec in \
  "|$FX_DIR" \
  ".|$bad_home_dir" \
  "..|$bad_home_sub" \
  "$bad_home_dir/.|$FX_DIR" \
  "$bad_home_dir//./|$FX_DIR" \
  "$bad_home_sub/..|$FX_DIR" \
  "$bad_home_sub//../|$FX_DIR" \
  "$bad_home_sym|$FX_DIR" \
  "$bad_home_sym/|$FX_DIR" \
  "$bad_home_sym/.|$FX_DIR" \
  "$bad_home_sym/./|$FX_DIR" \
  "$FX_DIR//hostile-home-sym|$FX_DIR" \
  "//|$FX_DIR" \
  "$bad_home_file|$FX_DIR" \
  "${bad_home_dir}"$'\r'"|$FX_DIR" \
  "${bad_home_dir}"$'\n'"|$FX_DIR"; do
  bad_home="${h_spec%%|*}"
  run_cwd="${h_spec#*|}"
  run_adv none 15 "$run_cwd" "$out_f" "$err_f" \
    "HOME=$bad_home" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "10.4 invalid HOME full run expected rc=1, got $LAST_RC err=$(cat -- "$err_f")"
  [[ ! -s "$home_hits" ]] || fail "10.4 invalid HOME full run executed decoy: $(cat -- "$home_hits")"
  grep -Fq "HOME" "$err_f" || fail "10.4 invalid HOME failed vacuously without HOME label: $(cat -- "$err_f")"
done
[[ ! -e "$bad_home_dir/.cache" ]] || fail "10.4 symlinked HOME created .cache through symlink!"

# Dedicated non-vacuous lstat('/sym/.') and '/sym/./' checks for TMPDIR and FLEET_CI_REPO_DIR
local sym_tmp="$FX_DIR/sym-tmp"
local sym_repo="$FX_DIR/sym-repo"
ln -s "$FX_TMP" "$sym_tmp"
ln -s "$FX_REPO" "$sym_repo"

local dot_cand=""
for dot_cand in "$sym_tmp/." "$sym_tmp/./"; do
  run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$dot_cand" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "10.4 TMPDIR=$dot_cand expected rc=1, got $LAST_RC"
  grep -Fq "refusing '.' component in TMPDIR" "$err_f" \
    || fail "10.4 TMPDIR=$dot_cand unexpected stderr: $(cat -- "$err_f")"
done

for dot_cand in "$sym_repo/." "$sym_repo/./" "./sym-repo/."; do
  run_adv none 15 "$FX_DIR" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$dot_cand" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "10.4 FLEET_CI_REPO_DIR=$dot_cand expected rc=1, got $LAST_RC"
  grep -Fq "refusing '.' component in FLEET_CI_REPO_DIR" "$err_f" \
    || fail "10.4 FLEET_CI_REPO_DIR=$dot_cand unexpected stderr: $(cat -- "$err_f")"
done

# Relative ./scripts/ci-local.sh invocation smoke check (against lightweight fixture repo)
run_adv none 30 "$ROOT" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- ./scripts/ci-local.sh
(( LAST_RC == 0 )) || fail "10.4 relative ./scripts/ci-local.sh failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
grep -Fq "ALL STAGES PASSED" "$out_f" || fail "10.4 relative ./scripts/ci-local.sh missing ALL STAGES PASSED"

# 10.5 Hoisted bootstrap_path() unset/empty/relative/leading-colon/'/.'/'/..' PATH fallback to /usr/bin:/bin
local rel_cwd="$FX_DIR/rel-path-cwd"
local rel_hits="$FX_DIR/rel-path.hits"
make_decoy_dir "$rel_cwd" "$rel_hits" "CWD_DECOY" cat
make_decoy_dir "$rel_cwd/relative_bin" "$rel_hits" "REL_DECOY" cat
rm -f -- "$rel_hits"

run_adv none 10 "$rel_cwd" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "LANG=C.UTF-8" \
  -- "$REAL_BASH" -- "$CI_LOCAL" --help
(( LAST_RC == 0 )) || fail "10.5 --help (unset PATH) failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
grep -Fq "Usage: scripts/ci-local.sh" "$out_f" || fail "10.5 --help (unset PATH) missing Usage"
[[ ! -s "$rel_hits" ]] || fail "10.5 (unset PATH) executed CWD/relative decoy: $(cat -- "$rel_hits")"

local bad_path=""
for bad_path in \
  "" \
  ".:..:relative_bin" \
  ".:..:relative_bin:/usr/bin:/bin" \
  ":/usr/bin:/bin" \
  "$rel_cwd/." \
  "$rel_cwd/relative_bin/.."; do
  run_adv none 10 "$rel_cwd" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$bad_path" "LANG=C.UTF-8" \
    -- "$REAL_BASH" -- "$CI_LOCAL" --help
  (( LAST_RC == 0 )) || fail "10.5 --help (PATH='$bad_path') failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
  grep -Fq "Usage: scripts/ci-local.sh" "$out_f" || fail "10.5 --help (PATH='$bad_path') missing Usage"
  [[ ! -s "$rel_hits" ]] || fail "10.5 (PATH='$bad_path') executed CWD/relative decoy: $(cat -- "$rel_hits")"
done

assert_yab_scratch_clean "Group 10" "$FX_TMP" "$FX_HOME"
pass "'//'-collapse caller/HOME shim deferral, hostile/unset/trailing-slash HOME + lstat('/sym/.') closure, ./scripts/ci-local.sh, and PATH fallback"
}
group_10

# 11. Timeout-guarded non-executable, FIFO (mkfifo -m 0755), and mise-symlink
#     python3, gitleaks, git, build-tool, and env decoy rejection
group_11() {
make_fixture_case "sec11-decoys" "upstream" 1

local out_f="$FX_DIR/g11.out"
local err_f="$FX_DIR/g11.err"
local hlog="$FX_DIR/g11.hijack"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"

cat > "$FX_REPO/omarchy/core/tests/test_ci_local.sh" <<EOF
#!${REAL_BASH}
set -euo pipefail
echo "YAB_G11_CHILD_OK"
EOF
chmod 0755 "$FX_REPO/omarchy/core/tests/test_ci_local.sh"
git_clean "$FX_REPO" add -- omarchy/core/tests/test_ci_local.sh
git_clean "$FX_REPO" commit -q -m "Add Group 11 child probe"

local fake_mise_real="$FX_DIR/fake-mise-real"
local mise_hits="$FX_DIR/mise-link.hits"
mkdir -p -m 700 -- "$fake_mise_real"
cat > "$fake_mise_real/mise" <<EOF
#!${REAL_BASH}
${REAL_PRINTF} 'MISE_LINK_HIT:%s\n' "\$0" >> "${mise_hits}"
exit 98
EOF
chmod 0755 "$fake_mise_real/mise"
rm -f -- "$mise_hits"

make_bin_without() {
  local dst="$1" drop="$2"
  mkdir -p -m 700 -- "$dst"
  cp -a -- "$FX_BIN"/. "$dst/"
  rm -f -- "$dst/$drop"
}

local no_py_bin="$FX_DIR/no-py-bin"
local no_gl_bin="$FX_DIR/no-gl-bin"
local no_git_bin="$FX_DIR/no-git-bin"
local no_find_bin="$FX_DIR/no-find-bin"
local no_cmake_bin="$FX_DIR/no-cmake-bin"
local no_bun_bin="$FX_DIR/no-bun-bin"
local no_node_bin="$FX_DIR/no-node-bin"
local no_env_bin="$FX_DIR/no-env-bin"
make_bin_without "$no_py_bin" python3
make_bin_without "$no_gl_bin" gitleaks
make_bin_without "$no_git_bin" git
make_bin_without "$no_find_bin" find
make_bin_without "$no_cmake_bin" cmake
make_bin_without "$no_bun_bin" bun
make_bin_without "$no_node_bin" node
make_bin_without "$no_env_bin" env

# 11.1 python3 decoys only (nonexec, 0755 FIFO, mise-symlink) fail closed
local py_nonexec="$FX_DIR/py-nonexec"
local py_fifo="$FX_DIR/py-fifo"
local py_mise="$FX_DIR/py-mise"
mkdir -p -m 700 -- "$py_nonexec" "$py_fifo" "$py_mise"
printf '#!%s\nexit 97\n' "$REAL_BASH" > "$py_nonexec/python3"
chmod 0644 "$py_nonexec/python3"
mkfifo -m 0755 "$py_fifo/python3"
ln -s "$fake_mise_real/mise" "$py_mise/python3"

local d_spec="" d_lbl="" d_dir=""
for d_spec in "nonexec|$py_nonexec" "fifo|$py_fifo" "mise_symlink|$py_mise"; do
  IFS='|' read -r d_lbl d_dir <<< "$d_spec"
  run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$d_dir:$no_py_bin" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC != 124 )) || fail "11.1 python3 $d_lbl timed out (FIFO hang)"
  (( LAST_RC == 1 )) || fail "11.1 python3 $d_lbl expected rc=1, got $LAST_RC err=$(cat -- "$err_f")"
  grep -Fq "Required non-shim tool not found on PATH: python3" "$err_f" \
    || fail "11.1 python3 $d_lbl unexpected stderr: $(cat -- "$err_f")"
  [[ ! -s "$mise_hits" ]] || fail "11.1 python3 $d_lbl executed mise decoy!"
done

# 11.2 python3 precedence skip (FIFO + nonexec + mise-symlink BEFORE real FX_BIN, TMPDIR UNSET)
run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" \
  "PATH=$py_fifo:$py_nonexec:$py_mise:$FX_BIN" \
  "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" \
  "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC != 124 )) || fail "11.2 python3 decoy-skip timed out"
(( LAST_RC == 0 )) || fail "11.2 python3 decoy-skip failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
grep -Fq "ALL STAGES PASSED" "$out_f" || fail "11.2 python3 decoy-skip missing ALL STAGES PASSED"
[[ ! -s "$mise_hits" ]] || fail "11.2 python3 decoy-skip executed mise decoy!"
assert_yab_scratch_clean "11.2 python3 skip" "" "$FX_HOME"

# 11.3 gitleaks decoys (decoy-only fails closed; leading decoys before real skip & pass)
local gl_nonexec="$FX_DIR/gl-nonexec"
local gl_fifo="$FX_DIR/gl-fifo"
local gl_mise="$FX_DIR/gl-mise"
local gl_shim="$FX_DIR/gl-shim/mise/shims"
mkdir -p -m 700 -- "$gl_nonexec" "$gl_fifo" "$gl_mise" "$gl_shim"
printf '#!%s\nexit 0\n' "$REAL_BASH" > "$gl_nonexec/gitleaks"
chmod 0644 "$gl_nonexec/gitleaks"
mkfifo -m 0755 "$gl_fifo/gitleaks"
ln -s "$fake_mise_real/mise" "$gl_mise/gitleaks"
ln -s "$REAL_GITLEAKS" "$gl_shim/gitleaks"

local g_spec="" g_lbl="" g_path=""
for g_spec in \
  "nonexec|$gl_nonexec:$no_gl_bin" \
  "fifo_only|$gl_fifo:$no_gl_bin" \
  "mise_symlink_only|$gl_mise:$no_gl_bin" \
  "shim_dir_only|$gl_shim:$no_gl_bin"; do
  IFS='|' read -r g_lbl g_path <<< "$g_spec"
  run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$g_path" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC != 124 )) || fail "11.3 gitleaks $g_lbl timed out (FIFO hang)"
  (( LAST_RC == 1 )) || fail "11.3 gitleaks $g_lbl expected rc=1, got $LAST_RC err=$(cat -- "$err_f")"
  grep -Fq "Required tool not found on PATH: gitleaks" "$err_f" \
    || fail "11.3 gitleaks $g_lbl unexpected stderr: $(cat -- "$err_f")"
  [[ ! -s "$mise_hits" ]] || fail "11.3 gitleaks $g_lbl executed mise decoy!"
  assert_yab_scratch_clean "11.3 gitleaks $g_lbl" "$FX_TMP" "$FX_HOME"
done

for g_spec in \
  "fifo_before_real|$gl_fifo:$FX_BIN" \
  "mise_symlink_before_real|$gl_mise:$FX_BIN"; do
  IFS='|' read -r g_lbl g_path <<< "$g_spec"
  run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$g_path" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC != 124 )) || fail "11.3 gitleaks $g_lbl timed out (FIFO hang)"
  (( LAST_RC == 0 )) || fail "11.3 gitleaks $g_lbl expected rc=0 (skip decoy), got $LAST_RC err=$(cat -- "$err_f")"
  grep -Fq "ALL STAGES PASSED" "$out_f" || fail "11.3 gitleaks $g_lbl missing ALL STAGES PASSED"
  grep -Fq "no leaks found" "$err_f" || fail "11.3 gitleaks $g_lbl missing gitleaks stderr"
  [[ ! -s "$mise_hits" ]] || fail "11.3 gitleaks $g_lbl executed mise decoy!"
  assert_yab_scratch_clean "11.3 gitleaks $g_lbl" "$FX_TMP" "$FX_HOME"
done

# 11.4 git decoys (decoy-only fails closed; leading decoys before real skip & pass via ${GIT_BIN%/*})
local git_nonexec="$FX_DIR/git-nonexec"
local git_fifo="$FX_DIR/git-fifo"
local git_mise="$FX_DIR/git-mise"
mkdir -p -m 700 -- "$git_nonexec" "$git_fifo" "$git_mise"
printf '#!%s\nexit 0\n' "$REAL_BASH" > "$git_nonexec/git"
chmod 0644 "$git_nonexec/git"
mkfifo -m 0755 "$git_fifo/git"
ln -s "$fake_mise_real/mise" "$git_mise/git"

for g_spec in \
  "nonexec|$git_nonexec:$no_git_bin" \
  "fifo_only|$git_fifo:$no_git_bin" \
  "mise_symlink_only|$git_mise:$no_git_bin"; do
  IFS='|' read -r g_lbl g_path <<< "$g_spec"
  run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$g_path" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC != 124 )) || fail "11.4 git $g_lbl timed out (FIFO hang)"
  (( LAST_RC == 1 )) || fail "11.4 git $g_lbl expected rc=1, got $LAST_RC err=$(cat -- "$err_f")"
  grep -Fq "Required tool not found on PATH: git" "$err_f" \
    || fail "11.4 git $g_lbl unexpected stderr: $(cat -- "$err_f")"
  [[ ! -s "$mise_hits" ]] || fail "11.4 git $g_lbl executed mise decoy!"
  assert_yab_scratch_clean "11.4 git $g_lbl" "$FX_TMP" "$FX_HOME"
done

for g_spec in \
  "fifo_before_real|$git_fifo:$FX_BIN" \
  "mise_symlink_before_real|$git_mise:$FX_BIN"; do
  IFS='|' read -r g_lbl g_path <<< "$g_spec"
  run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$g_path" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC != 124 )) || fail "11.4 git $g_lbl timed out (FIFO hang)"
  (( LAST_RC == 0 )) || fail "11.4 git $g_lbl expected rc=0 (skip decoy), got $LAST_RC err=$(cat -- "$err_f")"
  grep -Fq "ALL STAGES PASSED" "$out_f" || fail "11.4 git $g_lbl missing ALL STAGES PASSED"
  grep -Fq "no leaks found" "$err_f" || fail "11.4 git $g_lbl missing gitleaks stderr"
  [[ ! -s "$mise_hits" ]] || fail "11.4 git $g_lbl executed mise decoy!"
  assert_yab_scratch_clean "11.4 git $g_lbl" "$FX_TMP" "$FX_HOME"
done

# 11.5 Build/check tool decoys (find, cmake, bun, node: decoy-only fails closed; leading decoys skip & pass)
local tool_name="" tool_no_bin="" t_fifo="" t_mise=""
for g_spec in \
  "find|$no_find_bin" \
  "cmake|$no_cmake_bin" \
  "bun|$no_bun_bin" \
  "node|$no_node_bin"; do
  IFS='|' read -r tool_name tool_no_bin <<< "$g_spec"
  t_fifo="$FX_DIR/${tool_name}-fifo"
  t_mise="$FX_DIR/${tool_name}-mise"
  mkdir -p -m 700 -- "$t_fifo" "$t_mise"
  mkfifo -m 0755 "$t_fifo/$tool_name"
  ln -s "$fake_mise_real/mise" "$t_mise/$tool_name"

  local t_case="" t_lbl="" t_path=""
  for t_case in \
    "fifo_only|$t_fifo:$tool_no_bin" \
    "mise_only|$t_mise:$tool_no_bin"; do
    IFS='|' read -r t_lbl t_path <<< "$t_case"
    run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
      "HOME=$FX_HOME" "PATH=$t_path" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
      "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
      -- "$REAL_BASH" -- "$CI_LOCAL"
    (( LAST_RC != 124 )) || fail "11.5 $tool_name $t_lbl timed out (FIFO hang)"
    (( LAST_RC == 1 )) || fail "11.5 $tool_name $t_lbl expected rc=1, got $LAST_RC err=$(cat -- "$err_f")"
    grep -Fq "Required tool not found on PATH: $tool_name" "$err_f" \
      || fail "11.5 $tool_name $t_lbl unexpected stderr: $(cat -- "$err_f")"
    [[ ! -s "$mise_hits" ]] || fail "11.5 $tool_name $t_lbl executed mise decoy!"
    assert_yab_scratch_clean "11.5 $tool_name $t_lbl" "$FX_TMP" "$FX_HOME"
  done

  for t_case in \
    "fifo_before_real|$t_fifo:$FX_BIN" \
    "mise_before_real|$t_mise:$FX_BIN"; do
    IFS='|' read -r t_lbl t_path <<< "$t_case"
    run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
      "HOME=$FX_HOME" "PATH=$t_path" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
      "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
      -- "$REAL_BASH" -- "$CI_LOCAL"
    (( LAST_RC != 124 )) || fail "11.5 $tool_name $t_lbl timed out (FIFO hang)"
    (( LAST_RC == 0 )) || fail "11.5 $tool_name $t_lbl expected rc=0 (skip decoy), got $LAST_RC err=$(cat -- "$err_f")"
    grep -Fq "ALL STAGES PASSED" "$out_f" || fail "11.5 $tool_name $t_lbl missing ALL STAGES PASSED"
    [[ ! -s "$mise_hits" ]] || fail "11.5 $tool_name $t_lbl executed mise decoy!"
    assert_yab_scratch_clean "11.5 $tool_name $t_lbl" "$FX_TMP" "$FX_HOME"
  done
done

# 11.6 env decoy resilience: /usr/bin/env beats missing, nonexec, FIFO, mise-symlink, and silent-0 env decoys
local env_nonexec="$FX_DIR/env-nonexec"
local env_fifo="$FX_DIR/env-fifo"
local env_mise="$FX_DIR/env-mise"
local env_silent="$FX_DIR/env-silent"
local env_hits="$FX_DIR/env-decoy.hits"
mkdir -p -m 700 -- "$env_nonexec" "$env_fifo" "$env_mise" "$env_silent"
printf '#!%s\nexit 0\n' "$REAL_BASH" > "$env_nonexec/env"
chmod 0644 "$env_nonexec/env"
mkfifo -m 0755 "$env_fifo/env"
ln -s "$fake_mise_real/mise" "$env_mise/env"
cat > "$env_silent/env" <<EOF
#!${REAL_BASH}
${REAL_PRINTF} 'ENV_SILENT_HIT\n' >> "${env_hits}"
exit 0
EOF
chmod 0755 "$env_silent/env"
rm -f -- "$env_hits"

for g_spec in \
  "no_env|$no_env_bin" \
  "nonexec|$env_nonexec:$no_env_bin" \
  "fifo|$env_fifo:$no_env_bin" \
  "mise_symlink|$env_mise:$no_env_bin" \
  "fake_silent|$env_silent:$no_env_bin"; do
  IFS='|' read -r g_lbl g_path <<< "$g_spec"
  run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$g_path" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC != 124 )) || fail "11.6 env $g_lbl normal run timed out"
  (( LAST_RC == 0 )) || fail "11.6 env $g_lbl normal run failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
  [[ ! -s "$env_hits" && ! -s "$mise_hits" ]] || fail "11.6 env $g_lbl executed decoy!"
  grep -Fq "YAB_G11_CHILD_OK" "$out_f" || fail "11.6 env $g_lbl missing child probe"
  grep -Fq "ALL STAGES PASSED" "$out_f" || fail "11.6 env $g_lbl missing ALL STAGES PASSED"
  grep -Fq "no leaks found" "$err_f" || fail "11.6 env $g_lbl missing gitleaks stderr"
  assert_yab_scratch_clean "11.6 env $g_lbl normal" "$FX_TMP" "$FX_HOME"

  run_hostile_adv smuggle_one none 15 "$FX_REPO" "$hlog" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$g_path" "TMPDIR=$FX_TMP" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC != 124 )) || fail "11.6 env $g_lbl smuggle_one timed out"
  (( LAST_RC == 1 )) || fail "11.6 env $g_lbl smuggle_one expected rc=1, got $LAST_RC"
  [[ ! -s "$hlog" && ! -s "$env_hits" && ! -s "$mise_hits" ]] || fail "11.6 env $g_lbl smuggle_one hit decoy!"
  grep -Fq "ERROR [ci-local]: refusing residual BASH_FUNC_* environment variable: BASH_FUNC_my-cmd%%" "$err_f" \
    || fail "11.6 env $g_lbl smuggle_one unexpected stderr: $(cat -- "$err_f")"
done

pass "timeout-guarded non-executable, FIFO (0755), and mise-symlink python3, gitleaks, git, build-tool, and env decoy rejection"
}
group_11

# 12. Dynamic/static env scrubbing (BASH_XTRACEFD unset, real /usr/bin/node positive control,
#     caller CI_TMPDIR/CI_WORK survival) and zero-race double-signal cleanup() hygiene
group_12() {
make_fixture_case "sec12-env-sig" "upstream" 1

local out_f="$FX_DIR/g12.out"
local err_f="$FX_DIR/g12.err"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"

# 12.1 Non-vacuous real /usr/bin/node positive control + dynamic/static env scrub (BASH_XTRACEFD unset)
[[ -f /usr/bin/node && ! -L /usr/bin/node && -x /usr/bin/node ]] \
  || fail "12.1 required real non-symlink executable /usr/bin/node not found"

run_adv none 10 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=/usr/bin:/bin" "LANG=C.UTF-8" \
  "NODE_OPTIONS=--require /nonexistent/poison.js" \
  -- /usr/bin/node --check -- "$FX_REPO/omarchy/ui/build.mjs"
(( LAST_RC != 0 )) || fail "12.1 positive control expected /usr/bin/node --check to fail on poisoned NODE_OPTIONS"

local g12_bin="$FX_DIR/g12-bin"
local node_marker="$FX_DIR/real-node.ran"
mkdir -p -m 700 -- "$g12_bin"
cp -a -- "$FX_BIN"/. "$g12_bin/"
rm -f -- "$g12_bin/node"
cat > "$g12_bin/node" <<EOF
#!${REAL_BASH}
set -euo pipefail
if [[ "\${NODE_OPTIONS:-}" != "--max-old-space-size=1024" ]]; then
  echo "G12_BAD_NODE_OPTIONS:\${NODE_OPTIONS:-<unset>}" >&2
  exit 2
fi
: > "${node_marker}"
exec /usr/bin/node "\$@"
EOF
chmod 0755 "$g12_bin/node"
rm -f -- "$node_marker"

local sentinel_ci_tmp="$FX_DIR/caller-ci-tmpdir"
local sentinel_ci_work="$FX_DIR/caller-ci-work"
mkdir -p -m 700 -- "$sentinel_ci_tmp" "$sentinel_ci_work"
printf 'keep-tmp\n' > "$sentinel_ci_tmp/keep.txt"
printf 'keep-work\n' > "$sentinel_ci_work/keep.txt"

cat > "$FX_REPO/omarchy/core/tests/test_ci_local.sh" <<EOF
#!${REAL_BASH}
set -euo pipefail
"${REAL_PYTHON3}" -I -B - <<'PY'
import os, sys

banned = {
    "EXECIGNORE", "BASH_COMPAT",
    "_fleet_ci_fd0", "_fleet_ci_fd1", "_fleet_ci_fd2",
    "_yab_ci_fd0", "_yab_ci_fd1", "_yab_ci_fd2",
    "CI_TMPDIR", "CI_WORK",
    "TAR_OPTIONS", "UNZIP", "UNZIPOPT", "GZIP", "BZIP", "BZIP2", "XZ_OPT", "XZ_DEFAULTS",
    "NODE_EXTRA_CA_CERTS", "NPM_CONFIG_REGISTRY", "npm_config_cache", "BUN_INSTALL",
    "CMAKE_TOOLCHAIN_FILE", "CMAKE_CXX_COMPILER", "CMAKE_CXX_FLAGS", "CTEST_PARALLEL_LEVEL",
    "CC", "CXX", "CPP", "CFLAGS", "CXXFLAGS", "CPPFLAGS", "LDFLAGS", "LD", "AR", "NM", "RANLIB", "STRIP",
    "CPATH", "C_INCLUDE_PATH", "CPLUS_INCLUDE_PATH", "LIBRARY_PATH",
    "PKG_CONFIG", "PKG_CONFIG_PATH", "PKG_CONFIG_LIBDIR",
    "NINJA_STATUS", "CCACHE_DIR", "CCACHE_PREFIX",
    "QI_POISON", "OMAWEB_POISON",
}
leaked = sorted(k for k in banned if k in os.environ)
if leaked:
    sys.stderr.write("G12_ENV_LEAK:" + ",".join(leaked) + "\n")
    sys.exit(1)

if os.environ.get("NODE_OPTIONS") != "--max-old-space-size=1024":
    sys.stderr.write(f"G12_NODE_OPTIONS_MISMATCH:{os.environ.get('NODE_OPTIONS')!r}\n")
    sys.exit(1)
if os.environ.get("CMAKE_BUILD_PARALLEL_LEVEL") != "1":
    sys.stderr.write(f"G12_CMAKE_JOBS_MISMATCH:{os.environ.get('CMAKE_BUILD_PARALLEL_LEVEL')!r}\n")
    sys.exit(1)
tmpdir = os.environ.get("TMPDIR", "")
if "/yab-work." not in tmpdir or os.environ.get("TMP") != tmpdir or os.environ.get("TEMP") != tmpdir:
    sys.stderr.write(
        f"G12_TMP_MISMATCH: TMPDIR={tmpdir!r} TMP={os.environ.get('TMP')!r} TEMP={os.environ.get('TEMP')!r}\n"
    )
    sys.exit(1)
print("YAB_G12_ENV_PROBE_OK")
PY
EOF
chmod 0755 "$FX_REPO/omarchy/core/tests/test_ci_local.sh"
git_clean "$FX_REPO" add -- omarchy/core/tests/test_ci_local.sh
git_clean "$FX_REPO" commit -q -m "Add Group 12 env probe"

run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" \
  "PATH=$g12_bin" \
  "TMPDIR=$FX_TMP" \
  "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" \
  "_YAB_CI_ACTIVE_REPO=$active_repo" \
  "FLEET_CI_CMAKE_JOBS=1" \
  "TMP=/bad/tmp" \
  "TEMP=/bad/temp" \
  "CI_TMPDIR=$sentinel_ci_tmp" \
  "CI_WORK=$sentinel_ci_work" \
  "EXECIGNORE=*" \
  "BASH_COMPAT=4.2" \
  "_fleet_ci_fd0=99" \
  "_fleet_ci_fd1=99" \
  "_fleet_ci_fd2=99" \
  "_yab_ci_fd0=99" \
  "_yab_ci_fd1=99" \
  "_yab_ci_fd2=99" \
  "TAR_OPTIONS=--checkpoint=1 --checkpoint-action=exec=false" \
  "UNZIP=-invalid-hostile" \
  "UNZIPOPT=-invalid-hostile" \
  "GZIP=--invalid-hostile" \
  "BZIP=--invalid-hostile" \
  "BZIP2=--invalid-hostile" \
  "XZ_OPT=--invalid-hostile" \
  "XZ_DEFAULTS=--invalid-hostile" \
  "NODE_OPTIONS=--require /nonexistent/poison.js --max-old-space-size=9999" \
  "NODE_EXTRA_CA_CERTS=/nonexistent/ca.pem" \
  "NPM_CONFIG_REGISTRY=https://invalid.example.test" \
  "npm_config_cache=/nonexistent/npm-cache" \
  "BUN_INSTALL=/nonexistent/bun" \
  "CMAKE_TOOLCHAIN_FILE=/nonexistent/tc.cmake" \
  "CMAKE_CXX_COMPILER=/nonexistent/cxx" \
  "CMAKE_CXX_FLAGS=-fplugin=/nonexistent.so" \
  "CTEST_PARALLEL_LEVEL=99" \
  "CC=/nonexistent/cc" \
  "CXX=/nonexistent/cxx" \
  "CPP=/nonexistent/cpp" \
  "CFLAGS=-invalid" \
  "CXXFLAGS=-invalid" \
  "CPPFLAGS=-invalid" \
  "LDFLAGS=-invalid" \
  "LD=/nonexistent/ld" \
  "AR=/nonexistent/ar" \
  "NM=/nonexistent/nm" \
  "RANLIB=/nonexistent/ranlib" \
  "STRIP=/nonexistent/strip" \
  "CPATH=/nonexistent/inc" \
  "C_INCLUDE_PATH=/nonexistent/inc" \
  "CPLUS_INCLUDE_PATH=/nonexistent/inc" \
  "LIBRARY_PATH=/nonexistent/lib" \
  "PKG_CONFIG=/nonexistent/pc" \
  "PKG_CONFIG_PATH=/nonexistent/pcdir" \
  "PKG_CONFIG_LIBDIR=/nonexistent/pclib" \
  "NINJA_STATUS=poison" \
  "CCACHE_DIR=/nonexistent/ccache" \
  "CCACHE_PREFIX=/nonexistent/ccache-bin" \
  "QI_POISON=1" \
  "OMAWEB_POISON=1" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 0 )) || fail "12.1 env scrub (BASH_XTRACEFD unset) failed (rc=$LAST_RC) out=$(cat -- "$out_f") err=$(cat -- "$err_f")"
[[ -f "$node_marker" ]] || fail "12.1 real /usr/bin/node wrapper did not run"
grep -Fq "YAB_G12_ENV_PROBE_OK" "$out_f" || fail "12.1 missing child env probe"
grep -Fq "ALL STAGES PASSED" "$out_f" || fail "12.1 missing ALL STAGES PASSED"
[[ -f "$sentinel_ci_tmp/keep.txt" && -f "$sentinel_ci_work/keep.txt" ]] \
  || fail "12.1 caller-exported CI_TMPDIR/CI_WORK sentinel dirs were mutated or deleted!"
assert_yab_scratch_clean "12.1 env scrub" "$FX_TMP" "$FX_HOME"

# 12.2 Zero-race double-signal (SIGTERM + SIGINT while cleanup() is actively running)
#      preserving $sig_home/.cache/qi-cef/sentinel while removing 0500 ro-sub/pinned
local sig_home="$FX_DIR/sig-home"
local sig_cef="$sig_home/.cache/qi-cef/cef_stub"
local sig_repo="$FX_DIR/sig-repo"
local sig_bin="$FX_DIR/sig-bin"
local stage_ready="$FX_DIR/stage.ready"
local in_cleanup_ready="$FX_DIR/in-cleanup.ready"
local sig_out="$FX_DIR/sig.out"
local sig_err="$FX_DIR/sig.err"
mkdir -p -m 700 -- "$sig_home/.cache/qi-cef" "$sig_bin"
printf 'keep-qi-cef\n' > "$sig_home/.cache/qi-cef/sentinel"

init_upstream_fixture "$sig_repo" "$sig_cef"
cat > "$sig_repo/omarchy/core/tests/test_ci_local.sh" <<EOF
#!${REAL_BASH}
set -euo pipefail
mkdir -p -m 700 -- "\$TMPDIR/ro-sub"
: > "\$TMPDIR/ro-sub/pinned"
chmod 0500 -- "\$TMPDIR/ro-sub"
${REAL_PRINTF} '%s\n' "\$TMPDIR" > "${stage_ready}.tmp"
mv -- "${stage_ready}.tmp" "${stage_ready}"
exec "${REAL_SLEEP}" 30
EOF
chmod 0755 "$sig_repo/omarchy/core/tests/test_ci_local.sh"
git_clean "$sig_repo" add -- omarchy/core/tests/test_ci_local.sh
git_clean "$sig_repo" commit -q -m "Add Group 12 double-signal stage stub"

cp -a -- "$FX_BIN"/. "$sig_bin/"
rm -f -- "$sig_bin/rm"
cat > "$sig_bin/rm" <<EOF
#!${REAL_BASH}
set -euo pipefail
_pause=0
for _a in "\$@"; do
  case "\$_a" in
    */yab-work.*) _pause=1 ;;
  esac
done
if (( _pause == 1 )); then
  : > "${in_cleanup_ready}.tmp"
  mv -- "${in_cleanup_ready}.tmp" "${in_cleanup_ready}"
  "${REAL_SLEEP}" 0.15
fi
exec "${REAL_RM}" "\$@"
EOF
chmod 0755 "$sig_bin/rm"
rm -f -- "$stage_ready" "${stage_ready}.tmp" "$in_cleanup_ready" "${in_cleanup_ready}.tmp"

"$REAL_PYTHON3" -I -B - \
  "$REAL_BASH" "$CI_LOCAL" "$sig_home" "$sig_bin" "$sig_repo" \
  "$active_repo" "$stage_ready" "$in_cleanup_ready" "$sig_out" "$sig_err" <<'PY' \
  || fail "12.2 double-signal cleanup() test failed"
import os
import re
import signal
import subprocess
import sys
import time

(
    bash_bin, ci_local, sig_home, sig_bin, sig_repo,
    active_repo, stage_ready, in_cleanup_ready, out_path, err_path,
) = sys.argv[1:11]

env = {
    "HOME": sig_home,
    "PATH": sig_bin,
    "LANG": "C.UTF-8",
    "LC_ALL": "C.UTF-8",
    "FLEET_CI_REPO_DIR": sig_repo,
    "_YAB_CI_ACTIVE_REPO": active_repo,
}

with open(out_path, "wb") as fout, open(err_path, "wb") as ferr:
    proc = subprocess.Popen(
        [bash_bin, "--", ci_local],
        cwd=sig_repo,
        env=env,
        stdin=subprocess.DEVNULL,
        stdout=fout,
        stderr=ferr,
        close_fds=True,
        start_new_session=True,
    )
    deadline = time.monotonic() + 20.0
    while time.monotonic() < deadline:
        if os.path.exists(stage_ready):
            break
        if proc.poll() is not None:
            sys.stderr.write(f"12.2 ci-local exited early before Stage 5 ready (rc={proc.returncode})\n")
            sys.exit(1)
        time.sleep(0.05)

    if not os.path.exists(stage_ready):
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        proc.wait(timeout=5)
        sys.stderr.write("12.2 timed out waiting for Stage 5 ready sentinel\n")
        sys.exit(1)

    work_tmp = open(stage_ready, encoding="utf-8").read().strip()
    ci_work = os.path.dirname(work_tmp)
    ro_pinned = os.path.join(work_tmp, "ro-sub", "pinned")
    cache_dir = os.path.join(sig_home, ".cache")
    cef_sentinel = os.path.join(cache_dir, "qi-cef", "sentinel")
    cache_entries = [os.path.join(cache_dir, e) for e in os.listdir(cache_dir)] if os.path.isdir(cache_dir) else []
    ci_tmpdirs = [p for p in cache_entries if os.path.basename(p).startswith("yab-ci.")]

    fout.flush()
    out_text = open(out_path, encoding="utf-8", errors="replace").read()
    m = re.search(r"tmpdir=(\S+)", out_text)
    banner_tmpdir = m.group(1) if m else ""

    if (
        not ci_tmpdirs
        or not os.path.isdir(ci_work)
        or not os.path.basename(ci_work).startswith("yab-work.")
        or not os.path.isfile(ro_pinned)
        or not os.path.isfile(cef_sentinel)
        or not banner_tmpdir
        or not banner_tmpdir.startswith(ci_work)
    ):
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        proc.wait(timeout=5)
        sys.stderr.write(
            f"12.2 pre-signal invariant failed: ci_tmpdirs={ci_tmpdirs} ci_work={ci_work} "
            f"ro_pinned={os.path.isfile(ro_pinned)} banner_tmpdir={banner_tmpdir}\n"
        )
        sys.exit(1)

    # First signal: SIGTERM to the entire process group
    try:
        os.killpg(proc.pid, signal.SIGTERM)
    except OSError:
        pass

    # Synchronize deterministically until cleanup() is actively inside rm of yab-work.*
    c_deadline = time.monotonic() + 10.0
    while time.monotonic() < c_deadline:
        if os.path.exists(in_cleanup_ready):
            break
        if proc.poll() is not None:
            break
        time.sleep(0.01)

    if not os.path.exists(in_cleanup_ready):
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        proc.wait(timeout=5)
        sys.stderr.write("12.2 in-cleanup.ready sentinel was never observed\n")
        sys.exit(1)

    # Deliver SIGINT storm while cleanup() is actively executing
    try:
        os.killpg(proc.pid, signal.SIGINT)
    except OSError:
        pass
    time.sleep(0.02)
    try:
        os.killpg(proc.pid, signal.SIGINT)
    except OSError:
        pass

    try:
        rc = proc.wait(timeout=15)
    except subprocess.TimeoutExpired:
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        proc.wait(timeout=5)
        sys.stderr.write("12.2 timed out waiting for ci-local to exit after SIGTERM+SIGINT\n")
        sys.exit(1)

if rc != 143:
    sys.stderr.write(f"12.2 expected on_signal SIGTERM exit 143 (not {rc}) when SIGINT arrives during masked cleanup()\n")
    sys.exit(1)

for p in ci_tmpdirs + [ci_work]:
    if os.path.lexists(p):
        sys.stderr.write(f"12.2 leaked temp dir after SIGTERM+SIGINT cleanup: {p}\n")
        sys.exit(1)

remaining = sorted(os.listdir(cache_dir)) if os.path.isdir(cache_dir) else []
if remaining != ["qi-cef"]:
    sys.stderr.write(f"12.2 expected sig_home/.cache to contain only ['qi-cef'], got {remaining}\n")
    sys.exit(1)
if not os.path.isfile(cef_sentinel):
    sys.stderr.write("12.2 qi-cef/sentinel was deleted during cleanup!\n")
    sys.exit(1)
PY
pass "EXECIGNORE/BASH_COMPAT/_fleet_ci_fd0..2/_yab_ci_fd0..2/archive/NODE*/BUN*/NPM*/CMAKE*/compiler scrubbing (real /usr/bin/node) and zero-race double-signal cleanup hygiene"
}
group_12

# 13. BASH_FUNC_break%% hijack, Bash 5.3 2>&- true EBADF + CPython 120 closure
#     (2>&- and broken-pipe EPIPE), and 1>&- stderr survival
run_adv_epipe() {
  local timeout_s="$1" cwd="$2" out_f="$3"
  shift 3
  LAST_RC=0
  "$REAL_PYTHON3" -I -B - "$timeout_s" "$cwd" "$out_f" "$@" <<'PY' || LAST_RC=$?
import os
import signal
import subprocess
import sys

timeout_s, cwd, out_f = float(sys.argv[1]), sys.argv[2], sys.argv[3]
rest = sys.argv[4:]
if "--" not in rest:
    sys.stderr.write("run_adv_epipe internal error: missing '--'\n")
    sys.exit(2)
sep = rest.index("--")
env = {}
for kv in rest[:sep]:
    k, v = kv.split("=", 1)
    env[k] = v
cmd = rest[sep + 1 :]

r_fd, w_fd = os.pipe()
os.close(r_fd)
try:
    with open(out_f, "wb") as fout:
        proc = subprocess.Popen(
            cmd,
            cwd=cwd,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=fout,
            stderr=w_fd,
            close_fds=True,
            start_new_session=True,
        )
        os.close(w_fd)
        w_fd = -1
        try:
            rc = proc.wait(timeout=timeout_s)
            sys.exit(rc)
        except subprocess.TimeoutExpired:
            try:
                os.killpg(proc.pid, signal.SIGKILL)
            except OSError:
                pass
            try:
                proc.wait(timeout=5)
            except subprocess.TimeoutExpired:
                pass
            sys.exit(124)
finally:
    if w_fd >= 0:
        os.close(w_fd)
PY
}

group_13() {
make_fixture_case "sec13-break-fd2" "upstream" 1

local out_f="$FX_DIR/g13.out"
local err_f="$FX_DIR/g13.err"
local hlog="$FX_DIR/g13.hijack"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"

# 13.1a Positive control: BASH_FUNC_break%% hijacks unhardened /proc/self/fdinfo/2 while loop
local pc_break_log="$FX_DIR/pc-break.log"
rm -f -- "$pc_break_log"
run_adv none 10 "$FX_DIR" "$out_f" "$err_f" \
  "PATH=/usr/bin:/bin" \
  "BASH_FUNC_break%%=() { ${REAL_PRINTF} 'HIJACK_break\n' >> '${pc_break_log}'; return 0; }" \
  -- "$REAL_BASH" -c '
    saw_after=0
    saw_flags=0
    while IFS=$'\'' \t'\'' read -r k v _r; do
      if (( saw_flags == 1 )); then saw_after=1; fi
      if [[ "$k" == "flags:" ]]; then
        saw_flags=1
        break
      fi
    done < /proc/self/fdinfo/2
    printf "FLAGS=%d AFTER=%d\n" "$saw_flags" "$saw_after"
  '
(( LAST_RC == 0 )) || fail "13.1a BASH_FUNC_break%% positive control failed (rc=$LAST_RC)"
grep -Fxq "HIJACK_break" "$pc_break_log" || fail "13.1a expected BASH_FUNC_break%% hijack in unhardened loop"
grep -Fq "FLAGS=1 AFTER=1" "$out_f" || fail "13.1a expected hijacked break to fall through loop: $(cat -- "$out_f")"

# 13.1b Positive control: Bash >= 5.3 unhardened script under 2>&- opens the script O_RDONLY
#       (or procsub pipe:) onto FD 2, causing raw sys.stderr.write in CPython to exit 120
if (( BASH_VERSINFO[0] > 5 || (BASH_VERSINFO[0] == 5 && BASH_VERSINFO[1] >= 3) )); then
  local pc_fd2_script="$FX_DIR/pc-fd2-leak.sh"
  cat > "$pc_fd2_script" <<EOF
#!${REAL_BASH}
while IFS= read -r _x; do :; done < <(echo hi)
wait "\$!"
"${REAL_PYTHON3}" -I -B -c '
import os, sys
try:
    print("FD2_TARGET=" + os.readlink("/proc/self/fd/2"))
except OSError as e:
    print("FD2_CLOSED=" + str(e))
sys.stderr.write("boom\n")
sys.exit(1)
'
EOF
  chmod 0755 -- "$pc_fd2_script"
  run_adv 2 10 "$FX_DIR" "$out_f" "$err_f" \
    "PATH=/usr/bin:/bin" \
    -- "$REAL_BASH" -- "$pc_fd2_script"
  (( LAST_RC == 120 )) || fail "13.1b expected unhardened Bash 5.3 script under 2>&- to cause CPython exit 120, got $LAST_RC out=$(cat -- "$out_f")"
  grep -Eq "^FD2_TARGET=(pipe:|${pc_fd2_script})$" "$out_f" \
    || fail "13.1b expected leaked O_RDONLY script or pipe: on FD 2: $(cat -- "$out_f")"

  # Also prove bare procsub after exec 2>&- leaks pipe: onto FD 2 and exits 120
  local pc_pipe_script="$FX_DIR/pc-fd2-pipe.sh"
  cat > "$pc_pipe_script" <<EOF
#!${REAL_BASH}
exec 2>&-
while IFS= read -r _x; do :; done < <(echo hi)
wait "\$!"
"${REAL_PYTHON3}" -I -B -c '
import os, sys
try:
    print("FD2_TARGET=" + os.readlink("/proc/self/fd/2"))
except OSError as e:
    print("FD2_CLOSED=" + str(e))
sys.stderr.write("boom\n")
sys.exit(1)
'
EOF
  chmod 0755 -- "$pc_pipe_script"
  run_adv 2 10 "$FX_DIR" "$out_f" "$err_f" \
    "PATH=/usr/bin:/bin" \
    -- "$REAL_BASH" -- "$pc_pipe_script"
  (( LAST_RC == 120 )) || fail "13.1b expected unhardened Bash 5.3 procsub after exec 2>&- to cause CPython exit 120, got $LAST_RC out=$(cat -- "$out_f")"
  grep -Fq "FD2_TARGET=pipe:" "$out_f" || fail "13.1b expected leaked pipe: on FD 2 after procsub: $(cat -- "$out_f")"
fi

# 13.1c Positive control: broken-pipe stderr causes even try/except sys.stderr.write+flush to exit 120
run_adv_epipe 10 "$FX_DIR" "$out_f" \
  "PATH=/usr/bin:/bin" \
  -- "$REAL_PYTHON3" -I -B -c '
import sys
try:
    sys.stderr.write("boom\n")
    sys.stderr.flush()
except OSError:
    pass
sys.exit(1)
'
(( LAST_RC == 120 )) || fail "13.1c expected broken-pipe sys.stderr.write to exit 120, got $LAST_RC"

# 13.2 BASH_FUNC_break%% + 2>&- + full hostile shadows + BASH_XTRACEFD=2|1
#      with DIRECT #!${REAL_PYTHON3} true-EBADF probes on both --help (cat) and Stage 5 (qi-tests)
local direct_cat_bin="$FX_DIR/g13-cat-bin"
local direct_cat_ran="$FX_DIR/g13-cat.ran"
mkdir -p -m 700 -- "$direct_cat_bin"
cat > "$direct_cat_bin/cat" <<EOF
#!${REAL_PYTHON3}
import errno, fcntl, os, sys
try:
    fcntl.fcntl(2, fcntl.F_GETFD)
    sys.exit(91)
except OSError as exc:
    if exc.errno != errno.EBADF:
        sys.exit(92)
try:
    os.readlink("/proc/self/fd/2")
    sys.exit(93)
except OSError:
    pass
for fd in range(3, 1024):
    try:
        fcntl.fcntl(fd, fcntl.F_GETFD)
        sys.exit(94)
    except OSError:
        pass
open("${direct_cat_ran}", "wb").close()
os.execv("${REAL_CAT}", ["${REAL_CAT}"] + sys.argv[1:])
EOF
chmod 0755 -- "$direct_cat_bin/cat"

local g13_bin="$FX_DIR/g13-bin"
cp -a -- "$FX_BIN" "$g13_bin"
rm -f -- "$g13_bin/cmake"
cat > "$g13_bin/cmake" <<EOF
#!${REAL_BASH}
set -euo pipefail
if [[ "\${1:-}" == "-S" ]]; then
  src="\$2"; bdir="\$4"
  mkdir -p -- "\$bdir/Release"
  printf 'CMAKE_HOME_DIRECTORY:INTERNAL=%s\nCMAKE_BUILD_TYPE:STRING=Release\nCMAKE_GENERATOR:INTERNAL=Unix Makefiles\n' "\$src" > "\$bdir/CMakeCache.txt"
  printf 'all:\n\t@true\n' > "\$bdir/Makefile"
  exit 0
fi
if [[ "\${1:-}" == "--build" ]]; then
  bdir="\$2"
  mkdir -p -- "\$bdir/Release"
  cat > "\$bdir/Release/qi-tests" <<'QT'
#!${REAL_PYTHON3}
import errno, fcntl, os, sys
try:
    fcntl.fcntl(2, fcntl.F_GETFD)
    sys.exit(91)
except OSError as exc:
    if exc.errno != errno.EBADF:
        sys.exit(92)
try:
    os.readlink("/proc/self/fd/2")
    sys.exit(93)
except OSError:
    pass
for fd in range(3, 1024):
    try:
        fcntl.fcntl(fd, fcntl.F_GETFD)
        sys.exit(94)
    except OSError:
        pass
print("YAB_G13_QI_TESTS_EBADF_OK")
QT
  chmod 0755 -- "\$bdir/Release/qi-tests"
  cat > "\$bdir/Release/qi" <<'QI'
#!${REAL_BASH}
set -euo pipefail
case "\${1:-}" in
  --version) echo "qi 2.1.0-stub" ;;
  --theme)
    echo "Theme: ci-synthetic (dark)"
    echo "Source: \${XDG_STATE_HOME}/omarchy/current/theme"
    echo "accent = #12ab34"
    ;;
  --list-profiles)
    printf '[{"id":"chromium","dir":"%s/chromium","keyring_status":"basic","profiles":[{"dir":"Default","name":"CI Synthetic Profile"}]}]\n' "\${XDG_CONFIG_HOME}"
    ;;
  --list-acps)
    printf 'missing  \tclaude-acp\t@agentclientprotocol/claude-agent-acp\n'
    ;;
esac
QI
  chmod 0755 -- "\$bdir/Release/qi"
  printf 'stub-keyring\n' > "\$bdir/Release/libqi_keyring.so"
fi
exit 0
EOF
chmod 0755 -- "$g13_bin/cmake"

local xfd=""
for xfd in 2 1; do
  rm -f -- "$direct_cat_ran"
  run_hostile_adv full 2 20 "$FX_REPO" "$hlog" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$direct_cat_bin:$g13_bin" "TMPDIR=$FX_TMP" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL" --help
  (( LAST_RC == 0 )) || fail "13.2 --help (2>&-, break shadow, xfd=$xfd) failed (rc=$LAST_RC) out=$(cat -- "$out_f")"
  [[ ! -s "$hlog" ]] || fail "13.2 --help hijack executed (incl. break): $(cat -- "$hlog")"
  [[ -f "$direct_cat_ran" ]] || fail "13.2 --help direct Python EBADF cat probe did not run"
  grep -Fq "Usage: scripts/ci-local.sh" "$out_f" || fail "13.2 --help missing Usage"

  run_hostile_adv full 2 30 "$FX_REPO" "$hlog" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$g13_bin" "TMPDIR=$FX_TMP" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 0 )) || fail "13.2 full run (2>&-, break shadow, xfd=$xfd) failed (rc=$LAST_RC) out=$(cat -- "$out_f")"
  [[ ! -s "$hlog" ]] || fail "13.2 full run hijack executed (incl. break): $(cat -- "$hlog")"
  grep -Fq "YAB_G13_QI_TESTS_EBADF_OK" "$out_f" || fail "13.2 full run missing direct Python EBADF qi-tests probe"
  grep -Fq "ALL STAGES PASSED (9 stages)" "$out_f" || fail "13.2 full run missing ALL STAGES PASSED"
done

# 13.3a Exact exit-code preservation under 2>&- (Bash + Python error paths, NEVER 120)
run_adv 2 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "SHELLOPTS=errexit" "BASH_XTRACEFD=2" \
  -- "$REAL_BASH" -- "$CI_LOCAL" --bogus-opt
(( LAST_RC == 2 )) || fail "13.3a die_usage under 2>&- expected rc=2, got $LAST_RC"

run_adv 2 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_STRICT=yes" "SHELLOPTS=errexit" "BASH_XTRACEFD=2" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "13.3a die under 2>&- expected rc=1, got $LAST_RC"

run_adv 2 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=/" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "13.3a validate_dir_py (TMPDIR=/) under 2>&- expected rc=1 (not 120), got $LAST_RC"

run_hostile_adv smuggle_one 2 15 "$FX_REPO" "$hlog" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "13.3a POSIXLY_CORRECT smuggling under 2>&- expected rc=1, got $LAST_RC"

# Tracked override in pruned dir under 2>&-
mkdir -p -- "$FX_REPO/omarchy/build"
printf 'fake:fp:1\n' > "$FX_REPO/omarchy/build/.gitleaksignore"
git_clean "$FX_REPO" add -f -- omarchy/build/.gitleaksignore
run_adv 2 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
git_clean "$FX_REPO" rm -q -f -- omarchy/build/.gitleaksignore
(( LAST_RC == 1 )) || fail "13.3a tracked override under 2>&- expected rc=1, got $LAST_RC"

# External symlink leaf (copy_for_scan_batch) under 2>&-
ln -s "$EXT_DIR/outside.txt" "$FX_REPO/omarchy/g13_escape.cc"
run_adv 2 30 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
rm -f -- "$FX_REPO/omarchy/g13_escape.cc"
(( LAST_RC == 1 )) || fail "13.3a copy_for_scan_batch symlink under 2>&- expected rc=1 (not 120), got $LAST_RC"

# 13.3b Broken-pipe stderr (EPIPE, where _fleet_ci_fd2_closed == 0) across ALL 4 inline Python error paths (NEVER 120!)
# (1) validate_dir_py (TMPDIR=/)
run_adv_epipe 15 "$FX_REPO" "$out_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=/" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "13.3b validate_dir_py under broken-pipe stderr expected rc=1 (not 120), got $LAST_RC"

# (2) validate_file_py (symlinked omarchy/CMakeLists.txt)
mv -- "$FX_REPO/omarchy/CMakeLists.txt" "$FX_DIR/CMakeLists.bak"
ln -s "$FX_DIR/CMakeLists.bak" "$FX_REPO/omarchy/CMakeLists.txt"
run_adv_epipe 15 "$FX_REPO" "$out_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
rm -f -- "$FX_REPO/omarchy/CMakeLists.txt"
mv -- "$FX_DIR/CMakeLists.bak" "$FX_REPO/omarchy/CMakeLists.txt"
(( LAST_RC == 1 )) || fail "13.3b validate_file_py under broken-pipe stderr expected rc=1 (not 120), got $LAST_RC"

# (3) test_webui (symlinked test file inside omarchy/ui/tests)
printf 'export {};\n' > "$FX_DIR/g13-ext.test.ts"
ln -s "$FX_DIR/g13-ext.test.ts" "$FX_REPO/omarchy/ui/tests/g13-evil.test.ts"
run_adv_epipe 20 "$FX_REPO" "$out_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
rm -f -- "$FX_REPO/omarchy/ui/tests/g13-evil.test.ts" "$FX_DIR/g13-ext.test.ts"
(( LAST_RC == 1 )) || fail "13.3b test_webui under broken-pipe stderr expected rc=1 (not 120), got $LAST_RC"

# (4) copy_for_scan_batch (extracted helper so gitleaks stderr does not hit EPIPE first)
local g13_batch_work="$FX_DIR/g13-batch-work"
mkdir -p -m 700 -- "$g13_batch_work/wt-scan"
: > "$FX_DIR/g13-empty.nul"
printf 'omarchy/core/link.cc\0' > "$FX_DIR/g13-bad.nul"
run_adv_epipe 15 "$FX_DIR" "$out_f" \
  "PATH=/usr/bin:/bin" "REPO_DIR=$BATCH_REPO" "CI_WORK=$g13_batch_work" "PYTHON3_BIN=$REAL_PYTHON3" \
  -- "$REAL_BASH" -- "$BATCH_HELPER" "$FX_DIR/g13-empty.nul" "$FX_DIR/g13-empty.nul" "$FX_DIR/g13-bad.nul"
(( LAST_RC == 1 )) || fail "13.3b copy_for_scan_batch under broken-pipe stderr expected rc=1 (not 120), got $LAST_RC"

# 13.4 Closed stdout (1>&-) stderr survival on Python & smuggling paths under BASH_XTRACEFD=2|1
for xfd in 2 1; do
  run_adv 1 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=/" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "13.4 TMPDIR=/ under 1>&- (xfd=$xfd) expected rc=1, got $LAST_RC"
  grep -Fq "ERROR [ci-local]: refusing root directory as TMPDIR" "$err_f" \
    || fail "13.4 TMPDIR=/ under 1>&- (xfd=$xfd) lost stderr: $(cat -- "$err_f")"

  run_hostile_adv smuggle_one 1 15 "$FX_REPO" "$hlog" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "BASH_XTRACEFD=$xfd" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "13.4 smuggling under 1>&- (xfd=$xfd) expected rc=1, got $LAST_RC"
  grep -Fq "ERROR [ci-local]: refusing residual BASH_FUNC_* environment variable: BASH_FUNC_my-cmd%%" "$err_f" \
    || fail "13.4 smuggling under 1>&- (xfd=$xfd) lost stderr: $(cat -- "$err_f")"
done

assert_yab_scratch_clean "Group 13" "$FX_TMP" "$FX_HOME"
pass "BASH_FUNC_break%% hijack, Bash 5.3 2>&- true EBADF & CPython 120 closure (2>&- and broken-pipe EPIPE), and 1>&- stderr survival"
}
group_13

# 14. Direct is_valid_nonshim_bin (/./ & /../), batched leading non-shim-dir decoys across
#     all Qi tools (STAT_BIN skip, ${GIT_BIN%/*} PATH prepend, pure-Bash git ls-files -z),
#     and /usr/bin/env decoy rejection
group_14() {
make_fixture_case "sec14-nonshim" "upstream" 1

local out_f="$FX_DIR/g14.out"
local err_f="$FX_DIR/g14.err"
local hlog="$FX_DIR/g14.hijack"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"

# 14.1 Direct extracted is_valid_nonshim_bin unit test (/./, /../, // shim, CR/LF, mise/asdf/vp, READLINK_BIN="")
local ns_helper="$FX_DIR/test-nonshim.sh"
"$REAL_PYTHON3" -I -B - "$CI_LOCAL" "$ns_helper" <<'PY'
import re, sys
src_path, dst_path = sys.argv[1], sys.argv[2]
txt = open(src_path, encoding="utf-8").read()
m_init = re.search(r"^_init_readlink_bin\(\) \{.*?^\}", txt, re.M | re.S)
m_val = re.search(r"^is_valid_nonshim_bin\(\) \{.*?^\}", txt, re.M | re.S)
if not m_init or not m_val:
    sys.stderr.write("14.1 failed to extract _init_readlink_bin / is_valid_nonshim_bin\n")
    sys.exit(1)
with open(dst_path, "w", encoding="utf-8") as f:
    f.write("#!/usr/bin/env bash\nset -euo pipefail\nREADLINK_BIN=\"\"\n")
    f.write(m_init.group(0) + "\n" + m_val.group(0) + "\n")
    f.write('if [[ "${TEST_NO_READLINK:-0}" == "0" ]]; then _init_readlink_bin; fi\n')
    f.write('is_valid_nonshim_bin "$1"\n')
PY
chmod 0755 -- "$ns_helper"

local shim_real="$FX_DIR/shim-real"
local shim_hits="$FX_DIR/g14-shim.hits"
mkdir -p -m 700 -- "$shim_real" "$FX_DIR/fake-shim/mise/shims"
rm -f -- "$shim_hits"
local sname=""
for sname in mise asdf vp; do
  cat > "$shim_real/$sname" <<EOF
#!${REAL_BASH}
${REAL_PRINTF} 'G14_SHIM_HIT:%s\n' "${sname}" >> "${shim_hits}"
exit 98
EOF
  chmod 0755 -- "$shim_real/$sname"
done
ln -s "$REAL_PYTHON3" "$FX_DIR/fake-shim/mise/shims/python3"
ln -s "$shim_real/mise" "$FX_DIR/link-mise"
ln -s "$shim_real/asdf" "$FX_DIR/link-asdf"
ln -s "$shim_real/vp" "$FX_DIR/link-vp"
local real_reg_bin="$FX_DIR/reg-exec"
printf '#!%s\nexit 0\n' "$REAL_BASH" > "$real_reg_bin"
chmod 0755 -- "$real_reg_bin"
ln -s "$real_reg_bin" "$FX_DIR/link-real"

local ns_rc=0
"$REAL_BASH" -- "$ns_helper" "$FX_BIN/python3" || ns_rc=$?
(( ns_rc == 0 )) || fail "14.1 valid non-shim python3 should pass is_valid_nonshim_bin (rc=$ns_rc)"

local bad_ns=""
for bad_ns in \
  "${FX_BIN}/./python3" \
  "${FX_BIN}/../bin/python3" \
  "${FX_DIR}/fake-shim/mise//shims/python3" \
  "${FX_DIR}/link-mise" \
  "${FX_DIR}/link-asdf" \
  "${FX_DIR}/link-vp" \
  "${real_reg_bin}"$'\n'"x" \
  "${real_reg_bin}"$'\r'"x"; do
  ns_rc=0
  "$REAL_BASH" -- "$ns_helper" "$bad_ns" || ns_rc=$?
  (( ns_rc != 0 )) || fail "14.1 is_valid_nonshim_bin should reject: $bad_ns"
done

ns_rc=0
TEST_NO_READLINK=1 "$REAL_BASH" -- "$ns_helper" "$FX_DIR/link-real" || ns_rc=$?
(( ns_rc != 0 )) || fail "14.1 READLINK_BIN='' should reject symlinked binary"
ns_rc=0
TEST_NO_READLINK=1 "$REAL_BASH" -- "$ns_helper" "$real_reg_bin" || ns_rc=$?
(( ns_rc == 0 )) || fail "14.1 READLINK_BIN='' should allow regular non-symlink binary"

# 14.2 Batched leading non-shim-dir decoys across ALL 23 Qi tools ahead of a #!${REAL_BASH} stub bin
local g14_bin="$FX_DIR/g14-bin"
mkdir -p -m 700 -- "$g14_bin"
cp -a -- "$FX_BIN"/. "$g14_bin/"

cat > "$g14_bin/bun" <<EOF
#!${REAL_BASH}
set -euo pipefail
if [[ "\${1:-}" == "run" && -n "\${2:-}" && "\${2}" == */omarchy/ui/build.mjs ]]; then
  ui_dir="\$("${REAL_DIRNAME}" -- "\$2")"
  mkdir -p -- "\$ui_dir/dist"
  for f in tokens.css sidebar.js palette.js peek.js find.js agent.js newtab.js library.js settings.js profiles.js; do
    printf '/* g14 %s */\n' "\$f" > "\$ui_dir/dist/\$f"
  done
  exit 0
fi
if [[ "\${1:-}" == "test" && -n "\${2:-}" && "\${2}" == /*/omarchy/ui/tests && -d "\${2}" ]]; then
  printf 'bun-g14: tested %s\n' "\${2}"
  exit 0
fi
exit 2
EOF
cat > "$g14_bin/cmake" <<EOF
#!${REAL_BASH}
set -euo pipefail
if [[ "\${1:-}" == "-S" ]]; then
  src="\$2"; bdir="\$4"
  mkdir -p -- "\$bdir/Release"
  printf 'CMAKE_HOME_DIRECTORY:INTERNAL=%s\nCMAKE_BUILD_TYPE:STRING=Release\nCMAKE_GENERATOR:INTERNAL=Unix Makefiles\n' "\$src" > "\$bdir/CMakeCache.txt"
  printf 'all:\n\t@true\n' > "\$bdir/Makefile"
  exit 0
fi
if [[ "\${1:-}" == "--build" ]]; then
  bdir="\$2"
  mkdir -p -- "\$bdir/Release"
  printf '#!%s\necho "qi-tests: g14 OK"\nexit 0\n' "${REAL_BASH}" > "\$bdir/Release/qi-tests"
  chmod 0755 -- "\$bdir/Release/qi-tests"
  cat > "\$bdir/Release/qi" <<'QI'
#!${REAL_BASH}
set -euo pipefail
case "\${1:-}" in
  --version) echo "qi 2.1.0-stub" ;;
  --theme)
    echo "Theme: ci-synthetic (dark)"
    echo "Source: \${XDG_STATE_HOME}/omarchy/current/theme"
    echo "accent = #12ab34"
    ;;
  --list-profiles)
    printf '[{"id":"chromium","dir":"%s/chromium","keyring_status":"basic","profiles":[{"dir":"Default","name":"CI Synthetic Profile"}]}]\n' "\${XDG_CONFIG_HOME}"
    ;;
  --list-acps)
    printf 'missing  \tclaude-acp\t@agentclientprotocol/claude-agent-acp\n'
    ;;
esac
QI
  chmod 0755 -- "\$bdir/Release/qi"
  printf 'stub-keyring\n' > "\$bdir/Release/libqi_keyring.so"
fi
exit 0
EOF
cat > "$g14_bin/node" <<EOF
#!${REAL_BASH}
set -euo pipefail
exit 0
EOF
for sname in make c++ pkg-config readelf nm; do
  printf '#!%s\nexit 0\n' "$REAL_BASH" > "$g14_bin/$sname"
  chmod 0755 -- "$g14_bin/$sname"
done
chmod 0755 -- "$g14_bin/bun" "$g14_bin/cmake" "$g14_bin/node"

local lead_fifo="$FX_DIR/lead-fifo"
local lead_nonexec="$FX_DIR/lead-nonexec"
local lead_dir="$FX_DIR/lead-dir"
local lead_mise="$FX_DIR/lead-mise"
local lead_asdf="$FX_DIR/lead-asdf"
local lead_vp="$FX_DIR/lead-vp"
mkdir -p -m 700 -- "$lead_fifo" "$lead_nonexec" "$lead_dir" "$lead_mise" "$lead_asdf" "$lead_vp"
local lt=""
for lt in \
  python3 gitleaks git find mktemp dirname stat readlink env \
  bash sh cmake make c++ pkg-config bun node readelf nm jq grep wc nproc; do
  "$REAL_MKFIFO" -m 0755 "$lead_fifo/$lt"
  printf '#!%s\nexit 97\n' "$REAL_BASH" > "$lead_nonexec/$lt"
  chmod 0644 -- "$lead_nonexec/$lt"
  mkdir -p -m 755 -- "$lead_dir/$lt"
  ln -s "$shim_real/mise" "$lead_mise/$lt"
  ln -s "$shim_real/asdf" "$lead_asdf/$lt"
  ln -s "$shim_real/vp" "$lead_vp/$lt"
done
local lead_prefix="${lead_fifo}:${lead_nonexec}:${lead_dir}:${lead_mise}:${lead_asdf}:${lead_vp}"

# Clean run: skips all 23x6 leading decoys, adopts in-HOME FX_TMP (proving STAT_BIN skip)
run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=${lead_prefix}:${g14_bin}" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC != 124 )) || fail "14.2 clean batched leading decoys hung (rc=124)"
(( LAST_RC == 0 )) || fail "14.2 clean batched leading decoys failed (rc=$LAST_RC) out=$(cat -- "$out_f") err=$(cat -- "$err_f")"
[[ ! -s "$shim_hits" ]] || fail "14.2 clean run hit shim decoy: $(cat -- "$shim_hits")"
grep -Fq "ALL STAGES PASSED (9 stages)" "$out_f" || fail "14.2 missing ALL STAGES PASSED"
grep -Fq "no leaks found" "$err_f" || fail "14.2 missing gitleaks stderr"
grep -Eq "tmpdir=${FX_TMP}/yab-work\\.[^[:space:]/]+/tmp" "$out_f" \
  || fail "14.2 expected adopted TMPDIR (proving STAT_BIN skipped leading stat decoys): $(cat -- "$out_f")"
assert_yab_scratch_clean "14.2 clean batched leading decoys" "$FX_TMP" "$FX_HOME"

# Dirty HEAD~1 fork-history fixture under SAME leading git decoys -> proves ${GIT_BIN%/*} PATH prepend
local dirty_repo="$FX_DIR/g14-dirty-repo"
init_upstream_fixture "$dirty_repo" "$FX_CEF"
printf '%s\n' "$SYNTH_LINE" > "$dirty_repo/omarchy/g14_hist_leak.cc"
git_clean "$dirty_repo" add -- omarchy/g14_hist_leak.cc
git_clean "$dirty_repo" commit -q -m "add g14 secret in HEAD~1"
git_clean "$dirty_repo" rm -q -- omarchy/g14_hist_leak.cc
git_clean "$dirty_repo" commit -q -m "remove g14 secret in HEAD"
run_adv none 30 "$dirty_repo" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=${lead_prefix}:${g14_bin}" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$dirty_repo" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC != 124 )) || fail "14.2 dirty HEAD~1 leading decoys hung (rc=124)"
(( LAST_RC == 1 )) || fail "14.2 dirty HEAD~1 leading decoys expected rc=1, got $LAST_RC"
[[ ! -s "$shim_hits" ]] || fail "14.2 dirty HEAD~1 hit shim decoy: $(cat -- "$shim_hits")"
grep -Fq "Scanning all fork git history" "$out_f" || fail "14.2 dirty HEAD~1 missing history scan header"
grep -Fq "leaks found" "$err_f" || fail "14.2 dirty HEAD~1 missing leaks found"
assert_yab_scratch_clean "14.2 dirty HEAD~1" "$FX_TMP" "$FX_HOME"

# Pure-Bash git ls-files -z tracked override under BOTH leading git decoys AND 2>&-
mkdir -p -- "$FX_REPO/omarchy/build"
printf 'fake:fp:1\n' > "$FX_REPO/omarchy/build/.gitleaksignore"
git_clean "$FX_REPO" add -f -- omarchy/build/.gitleaksignore
run_adv 2 20 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=${lead_prefix}:${g14_bin}" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
git_clean "$FX_REPO" rm -q -f -- omarchy/build/.gitleaksignore
(( LAST_RC != 124 )) || fail "14.2 tracked override under leading decoys + 2>&- hung"
(( LAST_RC == 1 )) || fail "14.2 tracked override under leading decoys + 2>&- expected rc=1, got $LAST_RC"
[[ ! -s "$shim_hits" ]] || fail "14.2 tracked override hit shim decoy!"
assert_yab_scratch_clean "14.2 tracked override" "$FX_TMP" "$FX_HOME"

# 14.3 /usr/bin/env resilience under dir/fifo/nonexec/mise/asdf/vp/silent-0 decoys
local no_env_bin="$FX_DIR/g14-no-env"
local env_silent="$FX_DIR/g14-env-silent"
local env_hits="$FX_DIR/g14-env.hits"
cp -a -- "$g14_bin" "$no_env_bin"
rm -f -- "$no_env_bin/env"
mkdir -p -m 700 -- "$env_silent"
cat > "$env_silent/env" <<EOF
#!${REAL_BASH}
${REAL_PRINTF} 'G14_ENV_SILENT\n' >> "${env_hits}"
exit 0
EOF
chmod 0755 -- "$env_silent/env"
rm -f -- "$env_hits"

local e_case="" e_lbl="" e_path=""
for e_case in \
  "dir|$lead_dir:$no_env_bin" \
  "fifo|$lead_fifo:$no_env_bin" \
  "nonexec|$lead_nonexec:$no_env_bin" \
  "mise|$lead_mise:$no_env_bin" \
  "asdf|$lead_asdf:$no_env_bin" \
  "vp|$lead_vp:$no_env_bin" \
  "silent|$env_silent:$no_env_bin"; do
  e_lbl="${e_case%%|*}"
  e_path="${e_case#*|}"
  run_hostile_adv smuggle_one none 15 "$FX_REPO" "$hlog" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$e_path" "TMPDIR=$FX_TMP" \
    -- "$REAL_BASH" -- "$CI_LOCAL" --help
  (( LAST_RC != 124 )) || fail "14.3 env=$e_lbl hung (rc=124)"
  (( LAST_RC == 1 )) || fail "14.3 env=$e_lbl expected rc=1, got $LAST_RC"
  [[ ! -s "$env_hits" && ! -s "$shim_hits" ]] || fail "14.3 env=$e_lbl hit decoy!"
  grep -Fq "refusing residual BASH_FUNC_* environment variable: BASH_FUNC_my-cmd%%" "$err_f" \
    || fail "14.3 env=$e_lbl unexpected stderr: $(cat -- "$err_f")"
done

pass "is_valid_nonshim_bin (/./ & /../), 23-tool batched leading decoys (STAT_BIN skip + \${GIT_BIN%/*} prepend + pure-Bash git ls-files -z), and /usr/bin/env decoy rejection"
}
group_14

# 15. lstat('/sym/.') & '..' closure (incl. git_top & validate_file_py), Bash 5.3 bash_source_fullpath
#     $0 guard (same-dir & cross-dir spoof), _YAB_CI_ACTIVE_REPO normalization, Release/ui sync safety,
#     hostile mktemp post-validation, and expanded internal-var/XDG_SESSION_TYPE scrub
group_15() {
make_fixture_case "sec15-sym-mktemp-scrub" "upstream" 1

local out_f="$FX_DIR/g15.out"
local err_f="$FX_DIR/g15.err"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"
mkdir -p -m 700 -- "$FX_HOME/.cache/qi-cef"
printf 'keep-cef-15\n' > "$FX_HOME/.cache/qi-cef/sentinel"

local sym_repo="$FX_DIR/sym-repo"
ln -s "$FX_REPO" "$sym_repo"

# 15.1 lstat('/sym/.') & '..' closure on FLEET_CI_REPO_DIR and git_top
local bad_repo=""
for bad_repo in "$sym_repo/omarchy/.." "./sym-repo/omarchy/.."; do
  run_adv none 15 "$FX_DIR" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$bad_repo" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "15.1 FLEET_CI_REPO_DIR=$bad_repo expected rc=1, got $LAST_RC"
  grep -Fq "refusing '..' component in FLEET_CI_REPO_DIR" "$err_f" \
    || fail "15.1 FLEET_CI_REPO_DIR=$bad_repo unexpected stderr: $(cat -- "$err_f")"
done

# Stub git returning hostile git_top values (/sym/., /sym/./, /sym, /sym/omarchy/..)
local gtop_bin="$FX_DIR/gtop-bin"
cp -a -- "$FX_BIN" "$gtop_bin"
rm -f -- "$gtop_bin/git"
cat > "$gtop_bin/git" <<EOF
#!${REAL_BASH}
if [[ "\${1:-}" == "rev-parse" && "\${2:-}" == "--show-toplevel" ]]; then
  printf '%s\n' "\${YAB_TEST_FAKE_GTOP}"
  exit 0
fi
exec "${REAL_GIT}" "\$@"
EOF
chmod 0755 -- "$gtop_bin/git"

local gt_spec="" gt_val="" gt_pat=""
for gt_spec in \
  "${sym_repo}/.|refusing '.' component in git toplevel" \
  "${sym_repo}/./|refusing '.' component in git toplevel" \
  "${sym_repo}|refusing symlink git toplevel" \
  "${sym_repo}/omarchy/..|refusing '..' component in git toplevel"; do
  gt_val="${gt_spec%%|*}"
  gt_pat="${gt_spec#*|}"
  run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$gtop_bin" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "YAB_TEST_FAKE_GTOP=$gt_val" \
    -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "15.1 git_top=$gt_val expected rc=1, got $LAST_RC"
  grep -Fq "$gt_pat" "$err_f" || fail "15.1 git_top=$gt_val unexpected stderr: $(cat -- "$err_f")"
done

# 15.2 Bash 5.3 bash_source_fullpath positive control + $0 spoof guard (symlink, dot/dotdot, cross-dir, same-dir)
local bsf_dir="$FX_DIR/bsf"
mkdir -p -m 700 -- "$bsf_dir"
if (( BASH_VERSINFO[0] > 5 || (BASH_VERSINFO[0] == 5 && BASH_VERSINFO[1] >= 3) )); then
  local bsf_probe="$bsf_dir/real-bsf-probe.sh"
  cat > "$bsf_probe" <<'EOF'
#!/usr/bin/env bash
printf 'BS=%s\nARG0=%s\n' "${BASH_SOURCE[0]}" "$0"
EOF
  chmod 0755 -- "$bsf_probe"
  ln -s "$bsf_probe" "$bsf_dir/sym-bsf-probe.sh"
  run_adv none 10 "$bsf_dir" "$out_f" "$err_f" \
    "PATH=/usr/bin:/bin" "BASHOPTS=bash_source_fullpath" \
    -- "$REAL_BASH" -- "$bsf_dir/sym-bsf-probe.sh"
  (( LAST_RC == 0 )) || fail "15.2 Bash 5.3 bash_source_fullpath positive control failed (rc=$LAST_RC)"
  grep -Fq "BS=$bsf_probe" "$out_f" || fail "15.2 expected BASH_SOURCE[0] pre-dereferenced"
  grep -Fq "ARG0=$bsf_dir/sym-bsf-probe.sh" "$out_f" || fail "15.2 expected \$0 un-dereferenced"
fi

ln -s "$CI_LOCAL" "$bsf_dir/sym-ci-local.sh"
ln -s "$ROOT/scripts" "$bsf_dir/sym-scripts"
local staged_repo="$FX_DIR/staged-repo"
mkdir -p -m 700 -- "$staged_repo/scripts/sub" "$bsf_dir/other-dir"
cp -- "$CI_LOCAL" "$staged_repo/scripts/ci-local.sh"
chmod 0755 -- "$staged_repo/scripts/ci-local.sh"
printf '#!/usr/bin/env bash\nexit 0\n' > "$staged_repo/scripts/decoy.sh"
printf '#!/usr/bin/env bash\nexit 0\n' > "$bsf_dir/other-dir/real.sh"
chmod 0755 -- "$staged_repo/scripts/decoy.sh" "$bsf_dir/other-dir/real.sh"

local bad_inv=""
for bad_inv in \
  "$bsf_dir/sym-ci-local.sh" \
  "$bsf_dir/sym-scripts/ci-local.sh" \
  "$bsf_dir/sym-scripts/./ci-local.sh" \
  "./sym-scripts/./ci-local.sh" \
  "././sym-scripts/ci-local.sh" \
  "$staged_repo/scripts/sub/../ci-local.sh"; do
  run_adv none 15 "$bsf_dir" "$out_f" "$err_f" \
    "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
    "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
    "BASHOPTS=bash_source_fullpath" \
    -- "$REAL_BASH" -- "$bad_inv"
  (( LAST_RC == 1 )) || fail "15.2 ci-local.sh $bad_inv expected rc=1, got $LAST_RC"
  grep -Eiq "refusing symlink|refusing '\.' component|refusing '\.\.' component" "$err_f" \
    || fail "15.2 ci-local.sh $bad_inv unexpected stderr: $(cat -- "$err_f")"
done

# Cross-dir $0 spoof (exercises INVOKED_DIR == SCRIPT_DIR)
run_adv none 15 "$bsf_dir" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -c 's="$1"; shift; source "$s"' "$bsf_dir/other-dir/real.sh" "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "15.2 cross-dir \$0 spoof expected rc=1, got $LAST_RC"
grep -Fq "Invoked script directory" "$err_f" || fail "15.2 cross-dir \$0 spoof unexpected stderr: $(cat -- "$err_f")"

# Same-dir $0 spoof inside FX_DIR/staged-repo/scripts (exercises INVOKED_CANON == SCRIPT_CANON without touching $ROOT)
run_adv none 15 "$staged_repo" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -c 's="$1"; shift; source "$s"' "$staged_repo/scripts/decoy.sh" "$staged_repo/scripts/ci-local.sh"
(( LAST_RC == 1 )) || fail "15.2 same-dir \$0 spoof expected rc=1, got $LAST_RC"
grep -Fq "does not match script path" "$err_f" || fail "15.2 same-dir \$0 spoof unexpected stderr: $(cat -- "$err_f")"

# Valid relative ./scripts/ci-local.sh under bash_source_fullpath passes
run_adv none 30 "$ROOT" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  "BASHOPTS=bash_source_fullpath" \
  -- "$REAL_BASH" -- ./scripts/ci-local.sh
(( LAST_RC == 0 )) || fail "15.2 valid relative ./scripts/ci-local.sh under bash_source_fullpath failed (rc=$LAST_RC) err=$(cat -- "$err_f")"
grep -Fq "ALL STAGES PASSED" "$out_f" || fail "15.2 relative pass missing ALL STAGES PASSED"

# 15.3 _YAB_CI_ACTIVE_REPO trailing-slash/'//' recursion block
run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=${FX_REPO}///" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "15.3 _YAB_CI_ACTIVE_REPO trailing-slash expected rc=1, got $LAST_RC"
grep -Fq "Refusing nested recursive invocation" "$err_f" || fail "15.3 unexpected stderr: $(cat -- "$err_f")"

# 15.4 omarchy/build/Release/ui sync safety (non-dir build, symlink ui, non-dir ui, symlink in ui/dist)
local ui_repo="$FX_DIR/ui-sync-repo"
init_upstream_fixture "$ui_repo" "$FX_CEF"

: > "$ui_repo/omarchy/build"
run_adv none 20 "$ui_repo" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$ui_repo" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
rm -f -- "$ui_repo/omarchy/build"
(( LAST_RC == 1 )) || fail "15.4 non-dir omarchy/build expected rc=1, got $LAST_RC"
grep -Fq "Build path exists and is not a directory" "$err_f" || fail "15.4 non-dir build stderr: $(cat -- "$err_f")"

mkdir -p -m 700 -- "$ui_repo/omarchy/build/Release" "$FX_DIR/ui-target"
ln -s "$FX_DIR/ui-target" "$ui_repo/omarchy/build/Release/ui"
run_adv none 20 "$ui_repo" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$ui_repo" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
rm -f -- "$ui_repo/omarchy/build/Release/ui"
(( LAST_RC == 1 )) || fail "15.4 symlinked Release/ui expected rc=1, got $LAST_RC"
grep -Fq "Refusing symlinked" "$err_f" || fail "15.4 symlinked Release/ui stderr: $(cat -- "$err_f")"

: > "$ui_repo/omarchy/build/Release/ui"
run_adv none 20 "$ui_repo" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$ui_repo" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
rm -rf -- "$ui_repo/omarchy/build"
(( LAST_RC == 1 )) || fail "15.4 regular-file Release/ui expected rc=1, got $LAST_RC"
grep -Fq "Expected directory or absent path" "$err_f" || fail "15.4 regular-file Release/ui stderr: $(cat -- "$err_f")"

local sym_dist_bin="$FX_DIR/sym-dist-bin"
cp -a -- "$FX_BIN" "$sym_dist_bin"
rm -f -- "$sym_dist_bin/bun"
cat > "$sym_dist_bin/bun" <<EOF
#!${REAL_BASH}
set -euo pipefail
if [[ "\${1:-}" == "run" && "\${2:-}" == */omarchy/ui/build.mjs ]]; then
  ui_dir="\$("${REAL_DIRNAME}" -- "\$2")"
  mkdir -p -- "\$ui_dir/dist"
  for f in tokens.css sidebar.js palette.js peek.js find.js agent.js newtab.js library.js settings.js profiles.js; do
    printf '/* s */\n' > "\$ui_dir/dist/\$f"
  done
  "${REAL_PYTHON3}" -I -B -c 'import os, sys; os.symlink(sys.argv[1], sys.argv[2])' "${EXT_DIR}/outside.txt" "\$ui_dir/dist/extra.lnk"
  exit 0
fi
exit 0
EOF
chmod 0755 -- "$sym_dist_bin/bun"
run_adv none 20 "$ui_repo" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$sym_dist_bin" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$ui_repo" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
rm -rf -- "$ui_repo/omarchy/ui/dist" "$ui_repo/omarchy/build"
(( LAST_RC == 1 )) || fail "15.4 symlink inside omarchy/ui/dist expected rc=1, got $LAST_RC"
grep -Fq "Refusing symlink inside omarchy/ui/dist" "$err_f" || fail "15.4 symlink in dist stderr: $(cat -- "$err_f")"

# 15.5 Hostile mktemp post-validation (protects qi-cef/sentinel & caller TMPDIR from trap cleanup EXIT!)
local mk_bin="$FX_DIR/mk-bin"
cp -a -- "$FX_BIN" "$mk_bin"
rm -f -- "$mk_bin/mktemp"
cat > "$mk_bin/mktemp" <<EOF
#!${REAL_BASH}
if [[ "\${YAB_TEST_MK_FAIL:-0}" == "1" ]]; then exit 1; fi
printf '%s\n' "\${YAB_TEST_MK_OUT}"
exit 0
EOF
chmod 0755 -- "$mk_bin/mktemp"

ln -s "$FX_HOME/.cache/qi-cef" "$FX_HOME/.cache/yab-ci.link"
mkdir -p -m 700 -- "$FX_HOME/.cache/yab-ci.slash" "$FX_REPO/yab-ci.inrepo"
local mk_spec="" mk_mode="" mk_out=""
for mk_spec in \
  "unset|${FX_HOME}/.cache/qi-cef" \
  "adopted|${FX_HOME}/.cache/qi-cef" \
  "unset|${FX_HOME}/.cache/yab-ci.x/../qi-cef" \
  "unset|${FX_HOME}/.cache/yab-ci.link" \
  "unset|${FX_HOME}/.cache/yab-ci.slash/" \
  "unset|${FX_REPO}/yab-ci.inrepo" \
  "unset|FAIL"; do
  mk_mode="${mk_spec%%|*}"
  mk_out="${mk_spec#*|}"
  local -a mk_env=("HOME=$FX_HOME" "PATH=$mk_bin" "LANG=C.UTF-8" "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo")
  if [[ "$mk_mode" == "adopted" ]]; then
    mk_env+=("TMPDIR=$FX_TMP")
  fi
  if [[ "$mk_out" == "FAIL" ]]; then
    mk_env+=("YAB_TEST_MK_FAIL=1")
  else
    mk_env+=("YAB_TEST_MK_OUT=$mk_out")
  fi
  run_adv none 15 "$FX_REPO" "$out_f" "$err_f" "${mk_env[@]}" -- "$REAL_BASH" -- "$CI_LOCAL"
  (( LAST_RC == 1 )) || fail "15.5 hostile mktemp ($mk_mode, $mk_out) expected rc=1, got $LAST_RC"
  [[ -f "$FX_HOME/.cache/qi-cef/sentinel" ]] || fail "15.5 hostile mktemp ($mk_mode, $mk_out) DELETED qi-cef/sentinel!"
done

# Newline mktemp output
run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$mk_bin" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  "YAB_TEST_MK_OUT=${FX_HOME}/.cache/yab-ci.nl"$'\n'"extra" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "15.5 newline mktemp expected rc=1, got $LAST_RC"
[[ -f "$FX_HOME/.cache/qi-cef/sentinel" ]] || fail "15.5 newline mktemp deleted qi-cef/sentinel!"
rm -rf -- "$FX_HOME/.cache/yab-ci.link" "$FX_HOME/.cache/yab-ci.slash" "$FX_REPO/yab-ci.inrepo"

# 15.6 Expanded internal-var, UPSTREAM_BASE, UI_EXPECTED_FILES & XDG_SESSION_TYPE scrub + caller-sentinel survival
local sent_ci_tmp="$FX_DIR/s15-ci-tmp"
local sent_ci_work="$FX_DIR/s15-ci-work"
local sent_base_tmp="$FX_DIR/s15-base-tmp"
local sent_empty_ign="$FX_DIR/s15-empty-ign"
mkdir -p -m 700 -- "$sent_ci_tmp" "$sent_ci_work" "$sent_base_tmp"
printf 'keep\n' > "$sent_ci_tmp/keep.txt"
printf 'keep\n' > "$sent_ci_work/keep.txt"
printf 'keep\n' > "$sent_base_tmp/keep.txt"
printf 'keep\n' > "$sent_empty_ign"

cat > "$FX_REPO/omarchy/core/tests/test_ci_local.sh" <<EOF
#!${REAL_BASH}
set -euo pipefail
"${REAL_PYTHON3}" -I -B - <<'PY'
import os, sys
banned = {
    "CI_TMPDIR", "CI_WORK", "BASE_TMPDIR", "BASE_TMP", "EMPTY_IGNORE",
    "CLEANUP_DONE", "FIND_BIN", "_fleet_ci_fd2_closed", "_yab_ci_fd2_closed",
    "_yab_ci_fn", "UPSTREAM_BASE", "UI_EXPECTED_FILES", "RAW_CMAKE_JOBS",
    "STRICT", "IN_GIT_REPO", "INVOKED_SCRIPT", "INVOKED_DIR", "XDG_SESSION_TYPE",
}
leaked = sorted(k for k in banned if k in os.environ)
if leaked:
    sys.stderr.write("G15_ENV_LEAK:" + ",".join(leaked) + "\n")
    sys.exit(1)
print("YAB_G15_SCRUB_OK")
PY
EOF
chmod 0755 -- "$FX_REPO/omarchy/core/tests/test_ci_local.sh"
git_clean "$FX_REPO" add -- omarchy/core/tests/test_ci_local.sh
git_clean "$FX_REPO" commit -q -m "add g15 scrub probe"

local -a g15_poison=(
  "CI_TMPDIR=$sent_ci_tmp"
  "CI_WORK=$sent_ci_work"
  "BASE_TMPDIR=$sent_base_tmp"
  "BASE_TMP=$sent_base_tmp"
  "EMPTY_IGNORE=$sent_empty_ign"
  "CLEANUP_DONE=1"
  "FIND_BIN=/nonexistent/evil-find"
  "_fleet_ci_fd2_closed=1"
  "_yab_ci_fd2_closed=1"
  "_yab_ci_fn=poison"
  "UPSTREAM_BASE=evil"
  "UI_EXPECTED_FILES=poison"
  "RAW_CMAKE_JOBS=99"
  "STRICT=1"
  "IN_GIT_REPO=1"
  "INVOKED_SCRIPT=/bad/inv"
  "INVOKED_DIR=/bad"
  "XDG_SESSION_TYPE=wayland"
)

# (a) --help
run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "LANG=C.UTF-8" "${g15_poison[@]}" \
  -- "$REAL_BASH" -- "$CI_LOCAL" --help
(( LAST_RC == 0 )) || fail "15.6 --help failed (rc=$LAST_RC)"

# (b) early die() (FLEET_CI_STRICT=yes)
run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_STRICT=yes" "${g15_poison[@]}" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "15.6 early die expected rc=1, got $LAST_RC"

# (c) post-trap fail (TMPDIR=/)
run_adv none 15 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=/" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" "${g15_poison[@]}" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 1 )) || fail "15.6 post-trap fail expected rc=1, got $LAST_RC"

# (d) clean full pass (verifies CLEANUP_DONE=1 scrubbed, _fleet_ci_fd2_closed=1 scrubbed via stderr, strict=0 preserved)
run_adv none 30 "$FX_REPO" "$out_f" "$err_f" \
  "HOME=$FX_HOME" "PATH=$FX_BIN" "TMPDIR=$FX_TMP" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" "${g15_poison[@]}" \
  -- "$REAL_BASH" -- "$CI_LOCAL"
(( LAST_RC == 0 )) || fail "15.6 clean pass failed (rc=$LAST_RC) out=$(cat -- "$out_f") err=$(cat -- "$err_f")"
grep -Fq "YAB_G15_SCRUB_OK" "$out_f" || fail "15.6 missing YAB_G15_SCRUB_OK"
grep -Fq "strict=0 " "$out_f" || fail "15.6 caller STRICT=1 leaked!"
grep -Fq "no leaks found" "$err_f" || fail "15.6 caller _fleet_ci_fd2_closed=1 closed stderr!"
grep -Fq "ALL STAGES PASSED" "$out_f" || fail "15.6 missing ALL STAGES PASSED"

[[ -f "$sent_ci_tmp/keep.txt" && -f "$sent_ci_work/keep.txt" && -f "$sent_base_tmp/keep.txt" && -f "$sent_empty_ign" ]] \
  || fail "15.6 caller sentinel dirs/files were mutated or deleted!"
[[ -f "$FX_HOME/.cache/qi-cef/sentinel" ]] || fail "15.6 qi-cef/sentinel was deleted!"
assert_yab_scratch_clean "Group 15" "$FX_TMP" "$FX_HOME"
pass "lstat('/sym/.')/.. closure (incl. git_top), bash_source_fullpath \$0 guard, Release/ui sync, hostile mktemp, and expanded env scrub"
}
group_15

# 16. Deterministic two-way handshake SIGTERM + SIGINT storm cleanup
#     (unset TMPDIR with 0500 subdirs in CI_WORK & CI_TMPDIR + in-HOME adopted TMPDIR with output.fifo)
group_16() {
make_fixture_case "sec16-two-way-storm" "upstream" 1

local sig_bin="$FX_DIR/g16-sig-bin"
local in_cleanup="$FX_DIR/in-cleanup.ready"
local storm_done="$FX_DIR/storm-done.ready"
local stage_ready="$FX_DIR/stage.ready"
local out_f="$FX_DIR/g16.out"
local err_f="$FX_DIR/g16.err"
local active_repo="${_YAB_CI_ACTIVE_REPO:-$ROOT}"

cp -a -- "$FX_BIN" "$sig_bin"
rm -f -- "$sig_bin/rm"

# Match basename ${_a##*/} against yab-work.* (never matching wt-scan!)
cat > "$sig_bin/rm" <<EOF
#!${REAL_BASH}
set -euo pipefail
_pause=0
for _a in "\$@"; do
  case "\${_a##*/}" in
    yab-work.*) _pause=1 ;;
  esac
done
if (( _pause == 1 )) && [[ ! -f "${in_cleanup}" ]]; then
  : > "${in_cleanup}.tmp"
  mv -- "${in_cleanup}.tmp" "${in_cleanup}"
  _w=0
  while (( _w < 150 )) && [[ ! -f "${storm_done}" ]]; do
    "${REAL_SLEEP}" 0.02
    _w=\$((_w + 1))
  done
fi
exec "${REAL_RM}" "\$@"
EOF
chmod 0755 -- "$sig_bin/rm"

cat > "$FX_REPO/omarchy/core/tests/test_ci_local.sh" <<EOF
#!${REAL_BASH}
set -euo pipefail
mkdir -p -m 700 -- "\$TMPDIR/ro-sub"
: > "\$TMPDIR/ro-sub/pinned"
chmod 0500 -- "\$TMPDIR/ro-sub"
${REAL_PRINTF} '%s\n' "\$TMPDIR" > "${stage_ready}.tmp"
mv -- "${stage_ready}.tmp" "${stage_ready}"
exec "${REAL_SLEEP}" 30
EOF
chmod 0755 -- "$FX_REPO/omarchy/core/tests/test_ci_local.sh"
git_clean "$FX_REPO" add -- omarchy/core/tests/test_ci_local.sh
git_clean "$FX_REPO" commit -q -m "add g16 two-way signal storm hook"

run_yab_sig_storm() {
  "$REAL_PYTHON3" -I -B - "$@" <<'PY'
import os
import re
import signal
import stat
import subprocess
import sys
import time

(
    mode, stage_ready, in_cleanup_ready, storm_done_ready,
    cache_dir, adopted_tmp, out_path, err_path,
) = sys.argv[1:9]
sep = sys.argv.index("--")
env = {}
for kv in sys.argv[9:sep]:
    k, v = kv.split("=", 1)
    env[k] = v
cmd = sys.argv[sep + 1 :]

for f in (
    stage_ready, stage_ready + ".tmp",
    in_cleanup_ready, in_cleanup_ready + ".tmp",
    storm_done_ready, storm_done_ready + ".tmp",
):
    try:
        os.unlink(f)
    except FileNotFoundError:
        pass

proc = None
ro_extra = []
try:
    with open(out_path, "wb") as fout, open(err_path, "wb") as ferr:
        proc = subprocess.Popen(
            cmd,
            env=env,
            stdin=subprocess.DEVNULL,
            stdout=fout,
            stderr=ferr,
            close_fds=True,
            start_new_session=True,
        )
        deadline = time.monotonic() + 25.0
        while time.monotonic() < deadline:
            if os.path.exists(stage_ready):
                break
            if proc.poll() is not None:
                fout.flush()
                ferr.flush()
                sys.stderr.write(
                    f"16({mode}) exited early (rc={proc.returncode})\n"
                    f"out={open(out_path, errors='replace').read()}\n"
                    f"err={open(err_path, errors='replace').read()}\n"
                )
                sys.exit(1)
            time.sleep(0.05)
        if not os.path.exists(stage_ready):
            sys.stderr.write(f"16({mode}) timed out waiting for stage_ready\n")
            sys.exit(1)

        work_tmp = open(stage_ready, encoding="utf-8").read().strip()
        ci_work = os.path.dirname(work_tmp)
        ro_extra.append(os.path.join(work_tmp, "ro-sub"))
        assert os.path.isfile(os.path.join(work_tmp, "ro-sub", "pinned")), (
            f"16({mode}) missing non-empty 0500 ro-sub/pinned inside {work_tmp}"
        )

        fout.flush()
        out_text = open(out_path, encoding="utf-8", errors="replace").read()
        m = re.search(r"tmpdir=(\S+)", out_text)
        banner_tmpdir = m.group(1) if m else ""
        assert banner_tmpdir == work_tmp, (
            f"16({mode}) banner tmpdir mismatch: banner={banner_tmpdir!r} work_tmp={work_tmp!r}"
        )

        ci_tmpdirs = []
        if mode == "unset_tmp":
            ci_tmpdirs = [
                os.path.join(cache_dir, e)
                for e in os.listdir(cache_dir)
                if e.startswith("yab-ci.")
            ]
            assert len(ci_tmpdirs) == 1, f"16(unset_tmp) expected 1 CI_TMPDIR, got {ci_tmpdirs}"
            assert os.path.dirname(ci_work) == ci_tmpdirs[0], (
                f"16(unset_tmp) expected CI_WORK inside {ci_tmpdirs[0]}, got {ci_work}"
            )
            ro_sib = os.path.join(ci_tmpdirs[0], "ro-sib")
            os.makedirs(ro_sib, mode=0o700, exist_ok=True)
            with open(os.path.join(ro_sib, "pinned"), "wb"):
                pass
            os.chmod(ro_sib, 0o500)
            ro_extra.append(ro_sib)
        elif mode == "adopted_tmp":
            assert work_tmp.startswith(adopted_tmp + "/yab-work."), (
                f"16(adopted_tmp) expected adopted work_tmp under {adopted_tmp}/yab-work.*, got {work_tmp}"
            )

        os.killpg(proc.pid, signal.SIGTERM)

        c_deadline = time.monotonic() + 12.0
        while time.monotonic() < c_deadline:
            if os.path.exists(in_cleanup_ready) or proc.poll() is not None:
                break
            time.sleep(0.01)
        assert os.path.exists(in_cleanup_ready), f"16({mode}) in-cleanup.ready never observed"

        # Deliver SIGINT storm while cleanup() is actively paused inside wrapper rm;
        # killpg MUST succeed (no ESRCH), proving cleanup() is alive and masked.
        for _ in range(2):
            os.killpg(proc.pid, signal.SIGINT)
            time.sleep(0.02)

        with open(storm_done_ready + ".tmp", "wb"):
            pass
        os.replace(storm_done_ready + ".tmp", storm_done_ready)

        rc = proc.wait(timeout=20)
        proc = None

    assert rc == 143, f"16({mode}) expected exit 143 under SIGTERM+SIGINT storm, got {rc}"
    assert not os.path.lexists(work_tmp), f"16({mode}) leaked work_tmp: {work_tmp}"
    assert not os.path.lexists(ci_work), f"16({mode}) leaked CI_WORK: {ci_work}"
    for p in ci_tmpdirs:
        assert not os.path.lexists(p), f"16({mode}) leaked CI_TMPDIR: {p}"
    assert sorted(os.listdir(cache_dir)) == ["qi-cef"], (
        f"16({mode}) expected cache_dir to contain only ['qi-cef'], got {os.listdir(cache_dir)}"
    )
    assert open(os.path.join(cache_dir, "qi-cef", "sentinel"), encoding="utf-8").read() == "keep-qi-cef-16\n"
    if mode == "adopted_tmp":
        assert sorted(os.listdir(adopted_tmp)) == ["output.fifo", "watchdog.triggered"], (
            f"16(adopted_tmp) caller adopted TMPDIR drifted: {os.listdir(adopted_tmp)}"
        )
        assert stat.S_ISFIFO(os.lstat(os.path.join(adopted_tmp, "output.fifo")).st_mode), (
            "16(adopted_tmp) output.fifo is no longer a FIFO!"
        )
        assert open(os.path.join(adopted_tmp, "watchdog.triggered"), encoding="utf-8").read() == "0\n"
finally:
    if proc is not None and proc.poll() is None:
        try:
            with open(storm_done_ready + ".tmp", "wb"):
                pass
            os.replace(storm_done_ready + ".tmp", storm_done_ready)
        except OSError:
            pass
        try:
            os.killpg(proc.pid, signal.SIGKILL)
        except OSError:
            pass
        try:
            proc.wait(timeout=3)
        except subprocess.TimeoutExpired:
            pass
    for d in ro_extra:
        if os.path.isdir(d):
            try:
                os.chmod(d, 0o700)
            except OSError:
                pass
PY
}

# Mode 1: unset TMPDIR (non-empty 0500 subdirs in BOTH CI_WORK/tmp and CI_TMPDIR; qi-cef/sentinel preserved)
local home_unset="$FX_DIR/home-unset"
mkdir -p -m 700 -- "$home_unset/.cache/qi-cef"
printf 'keep-qi-cef-16\n' > "$home_unset/.cache/qi-cef/sentinel"
run_yab_sig_storm "unset_tmp" "$stage_ready" "$in_cleanup" "$storm_done" \
  "$home_unset/.cache" "" "$out_f" "$err_f" \
  "HOME=$home_unset" "PATH=$sig_bin" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL" || fail "16 Mode 1 (unset_tmp) signal storm failed"

# Mode 2: in-HOME adopted TMPDIR (real mkfifo output.fifo + watchdog.triggered + qi-cef/sentinel preserved)
local home_adopted="$FX_DIR/home-adopted"
local adopted_tmp="$home_adopted/tmp"
mkdir -p -m 700 -- "$home_adopted/.cache/qi-cef" "$adopted_tmp"
printf 'keep-qi-cef-16\n' > "$home_adopted/.cache/qi-cef/sentinel"
"$REAL_MKFIFO" -m 0600 "$adopted_tmp/output.fifo"
printf '0\n' > "$adopted_tmp/watchdog.triggered"
run_yab_sig_storm "adopted_tmp" "$stage_ready" "$in_cleanup" "$storm_done" \
  "$home_adopted/.cache" "$adopted_tmp" "$out_f" "$err_f" \
  "HOME=$home_adopted" "PATH=$sig_bin" "TMPDIR=$adopted_tmp" "LANG=C.UTF-8" \
  "FLEET_CI_REPO_DIR=$FX_REPO" "_YAB_CI_ACTIVE_REPO=$active_repo" \
  -- "$REAL_BASH" -- "$CI_LOCAL" || fail "16 Mode 2 (adopted_tmp) signal storm failed"

pass "deterministic two-way handshake SIGTERM + SIGINT storm cleanup (unset TMPDIR & adopted TMPDIR; rc=143, non-empty 0500 subdirs removed, qi-cef & output.fifo preserved)"
}
group_16

(( PASS_COUNT == 16 )) || fail "expected 16 passing regression groups, got $PASS_COUNT"
printf '\nALL %d YAB CI-LOCAL REGRESSION GROUPS PASSED\n' "$PASS_COUNT"
