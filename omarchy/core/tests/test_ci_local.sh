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

printf '\nALL %d YAB CI-LOCAL REGRESSION GROUPS PASSED\n' "$PASS_COUNT"
