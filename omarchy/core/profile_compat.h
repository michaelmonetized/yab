// CEF-free browser profile compatibility, flags parsing, crypto/keyring preflight,
// per-root workspace state helpers, and subprocess env sanitization.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "chrome_data.h"

namespace qi {

struct ChromeProfile {
  std::string dir;        // "Default", "Profile 1"
  std::string name;       // "Michael"
  std::string gaia_name;  // "Michael Monetized"
  std::string avatar;     // chrome://theme/IDR_PROFILE_AVATAR_26
  std::string picture;    // <dir>/Google Profile Picture.png if present
  uint32_t color = 0;     // profile_highlight_color (ARGB), 0 for none
};

struct KeyringIdentity {
  std::string app_name;        // "chromium", "chrome", "brave"
  std::string key_name;        // "Chromium Safe Storage", "Chrome Safe Storage", "Brave Safe Storage"
  std::string kwallet_folder;  // "Chromium Keys", "Chrome Keys", "Brave Keys"

  bool needs_remap() const { return !app_name.empty() && app_name != "chromium"; }
};

struct ParsedFlag {
  std::string key;
  std::string value;
  bool has_value = false;
};

struct ProfileCryptoInfo {
  bool has_cookies_db = false;
  bool has_login_db = false;
  bool has_v10 = false;
  bool has_v11 = false;
  bool has_portal_prefix = false;  // v12 or pe
  bool has_portal_token = false;   // Local State os_crypt.portal.token
  bool is_sandboxed_path = false;  // Flatpak (~/.var/app/...) or Snap (~/snap/...)
  bool schema_too_new = false;     // Cookies meta.last_compatible_version > supported
  bool unknown = false;            // hot journal, oversize, busy, or read error
  int cookie_schema_version = 0;
  int cookie_last_compatible_version = 0;

  bool is_portal_isolated() const {
    return has_portal_prefix || has_portal_token || is_sandboxed_path;
  }
  bool has_portal_crypto() const { return has_portal_prefix || has_portal_token; }
};

struct KeyringProbeResult {
  bool bus_available = false;
  bool probe_error = false;
  bool secret_service_running = false;
  bool secret_collection_locked = false;
  bool secret_item_found = false;
  bool kwallet6_running = false;
  bool kwallet5_running = false;
};

struct LaunchDecision {
  std::string effective_password_store;  // "" = leave default, or gnome-libsecret/kwallet6/kwallet5/basic
  std::string store_source;              // "cli", "flags", "auto-v11", "desktop", "default"
  KeyringIdentity keyring;
  bool activate_keyring_shim = false;
  bool disable_secret_portal_encryption = false;
  bool force_snapshot = false;
  std::string force_snapshot_reason;
  std::string keyring_status;            // compact status for --list-profiles / UI
  std::string summary_line;
};

// Browser root canonicalization, aliases, path checks, and keyring identity mapping.
std::string CanonicalBrowserRootId(const std::string& raw);
bool ValidateProfileFolderName(const std::string& name);
bool IsFlatpakOrSnapPath(const std::string& path);
std::string CanonicalPathStr(const std::string& path);
std::string Fnv1aHex(const std::string& input);
KeyringIdentity KeyringIdentityForRoot(const std::string& root_id,
                                       const std::string& user_data_dir,
                                       const std::string& explicit_override = "");

// Flags file discovery and safe shell-word parser (no wordexp/shell execution).
std::string ResolveFlagsFilePath(const std::string& root_id, const std::string& config_dir);
bool IsAllowedBrowserFlag(const std::string& key);
std::vector<ParsedFlag> ParseFlagsFileText(const std::string& content);
std::string ExtractPasswordStoreFromFlagsFile(const std::string& flags_file_path);
std::string MergeCommaFeatureList(const std::string& existing, const std::string& extra);

// Non-mutating SQLite + Local State encryption metadata inspection.
// Reflink/copies DB + sidecars into a 0700 temp dir, never opening live DBs directly,
// and unlinks the temp dir before returning. Never reads cookie values or passwords.
ProfileCryptoInfo InspectProfileCrypto(const std::string& user_data_dir,
                                       const std::string& profile_dir,
                                       int cef_chromium_major,
                                       const std::string& probe_base_dir = "");

// Sweep stale .qi-probe-* dirs left by crashed processes.
void SweepStaleProbeDirs(const std::string& probe_base_dir);

// Non-activating D-Bus probe (per-call timeout bounded; note dbus_bus_get_private
// uses libdbus's default Hello timeout if the session bus daemon itself is wedged).
// Never prompts for unlock and never calls GetSecrets.
KeyringProbeResult ProbeKeyringStatus(const std::string& target_app, int timeout_ms = 300);

// Desktop default store heuristic matching Chromium's SelectBackend().
std::string DesktopDefaultStore(const std::string& xdg_current_desktop);

// Pure launch decision engine (testable offline in qi-tests).
LaunchDecision DecideProfileLaunch(const std::string& root_id,
                                   const std::string& root_label,
                                   const std::string& user_data_dir,
                                   const std::string& explicit_cli_store,
                                   const std::string& flags_file_store,
                                   const std::string& explicit_keyring_override,
                                   const std::string& xdg_current_desktop,
                                   const ProfileCryptoInfo& crypto,
                                   const KeyringProbeResult& probe,
                                   bool is_snapshot);

// Per-root workspace state directory and one-time legacy workspace.json migration.
std::string WorkspaceDirForRoot(const std::string& state_dir,
                                const std::string& root_id,
                                const std::string& root_dir);
bool MigrateLegacyWorkspaceIfNeeded(const std::string& state_dir,
                                    const std::string& target_ws_dir,
                                    const std::vector<std::string>& known_root_profiles,
                                    bool is_fallback_root);

// Build a clean child environ array stripping all QI_KEYRING_* variables.
std::vector<std::string> BuildSpawnEnv(char* const* envp);

// CEF-free hardened Chrome profile, bookmark, extension, history, and favicon readers
// (shared by profiles.cc, chrome_data.cc, scheme.cc, main.cc, and qi-tests).
inline constexpr uint64_t kMaxChromeSqliteCopyBytes = 128ull * 1024ull * 1024ull;
inline constexpr uint64_t kMaxChromeWalCopyBytes = 64ull * 1024ull * 1024ull;
inline constexpr size_t kMaxFaviconBlobBytes = 2 * 1024 * 1024;
inline constexpr size_t kMaxBookmarkNodes = 50000;
inline constexpr int kMaxBookmarkDepth = 48;

// Detects safe raster image MIME strictly from magic bytes & minimum lengths.
// Returns "" for SVG, HTML, truncated, or unrecognized payloads.
std::string DetectSafeRasterImageMime(const std::string& bytes);

bool HasRegularNonSymlinkLocalState(const std::string& root_dir);
std::vector<ChromeProfile> ListChromeProfilesInDir(const std::string& dir,
                                                   bool* local_state_absent_out = nullptr);
std::string LastUsedProfileInDir(const std::string& dir);

std::vector<HistoryEntry> QueryChromeHistoryFromDir(const std::string& data_dir,
                                                    const std::string& state_dir,
                                                    const std::string& profile_dir,
                                                    const std::string& query = "",
                                                    int limit = 100);

bool ReadChromeFaviconBytesFromDir(const std::string& data_dir,
                                   const std::string& state_dir,
                                   const std::string& profile_dir,
                                   const std::string& page_url,
                                   std::string* bytes_out,
                                   std::string* mime_out);

std::vector<BookmarkEntry> ReadChromeBookmarksFromDir(const std::string& data_dir,
                                                      const std::string& profile_dir);

std::string SanitizeExtensionPopupPath(const std::string& raw);
std::string ResolveSafeExtensionIcon(const std::string& ext_dir, const std::string& raw_rel);

std::vector<InstalledExtension> ReadChromeExtensionsFromDir(
    const std::string& data_dir,
    const std::string& profile_dir,
    const std::vector<std::string>& unpacked_ext_dirs);

// Removes all generation-stamped SQLite snapshot files & this process's db-cache/p-<pid> dir.
// Call after CefShutdown() (once IO-thread favicon readers have stopped) and between tests.
void CleanupSqliteSnapshotCache();

}  // namespace qi
