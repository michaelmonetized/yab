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
    find "$d" -type d ! -perm -u+rwx -exec chmod u+rwx -- {} \; 2>/dev/null || true
    rm -rf -- "$d"
  fi
}

cleanup() {
  local rc=$?
  if (( CLEANUP_DONE == 1 )); then
    return "$rc"
  fi
  CLEANUP_DONE=1
  set +e
  safe_rm_dir "${TEST_ROOT:-}"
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
  LAST_OUT="$(REPO_DIR="$BATCH_REPO" CI_WORK="$BATCH_WORK" "$REAL_BASH" -- "$BATCH_HELPER" "$tracked" "$deleted" "$untracked" 2>&1)" || LAST_RC=$?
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
    "REAL_HOME", "BASE_TMP", "UPSTREAM_BASE", "OMARCHY_CANON",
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
        "shopt", "export", "exec", "printf", "exit", "wait", "env", "readlink",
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
  set read true : export exec printf exit wait env readlink dirname basename \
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

(( PASS_COUNT == 8 )) || fail "expected 8 passing regression groups, got $PASS_COUNT"
printf '\nALL %d YAB CI-LOCAL REGRESSION GROUPS PASSED\n' "$PASS_COUNT"
