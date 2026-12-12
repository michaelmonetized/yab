// Qi: unified declarations across native core modules.
#pragma once

#include <cstdint>
#include <functional>
#include <string>
#include <utility>
#include <vector>

#include "config.h"
#include "include/cef_browser.h"
#include "include/cef_command_line.h"
#include "include/cef_request_context.h"
#include "include/views/cef_browser_view.h"
#include "theme.h"

class CefWindow;

namespace qi {

// ---- paths & logging -------------------------------------------------------
std::string HomeDir();
std::string DataDir();   // ~/.local/share/qi
std::string StateDir();  // ~/.local/state/qi
std::string ExeDir();    // Directory containing the qi binary + ui/
void MigrateLegacyDirs();
bool MakeDirs(const std::string& path);
bool Exists(const std::string& path);
bool IsDirectory(const std::string& path);
void Tell(const std::string& msg);
void Notify(const std::string& title, const std::string& body);

// ---- theme -----------------------------------------------------------------
void ApplyTheme(CefRefPtr<CefRequestContext> ctx);

// ---- real Chrome profiles (profiles.cc) ------------------------------------
struct ChromeRoot {
  std::string id;          // "chromium", "google-chrome", "brave", "qi"
  std::string label;       // "Chromium"
  std::string dir;         // ~/.config/chromium
  std::string flags_file;  // ~/.config/chromium-flags.conf ("" for none)
};

struct ChromeProfile {
  std::string dir;        // "Default", "Profile 1"
  std::string name;       // "Michael"
  std::string gaia_name;  // "Michael Monetized"
  std::string avatar;     // chrome://theme/IDR_PROFILE_AVATAR_26
  std::string picture;    // <dir>/Google Profile Picture.png if present
  uint32_t color = 0;     // profile_highlight_color (ARGB), 0 for none
};

std::vector<ChromeRoot> KnownRoots();
ChromeRoot RootById(const std::string& id);
std::vector<ChromeProfile> ProfilesIn(const ChromeRoot& root);
const ChromeRoot& ActiveRoot();
void SetActiveRoot(const ChromeRoot& root, const std::string& data_dir);
const std::string& ActiveDataDir();
bool IsSnapshotMode();
void SetSnapshotMode(bool snap, const std::string& reason);
std::string SnapshotReason();
std::string ResolveProfileDir(const std::string& name_or_dir);
std::string ProfileLabel(const std::string& dir);
CefRefPtr<CefRequestContext> ContextFor(const std::string& profile_dir);
std::vector<CefRefPtr<CefRequestContext>> AllOpenContexts();
void SetStartupProfile(const std::string& dir);
const std::string& StartupProfile();

struct Space {
  std::string id, name, profile;
};
std::vector<Space> Spaces();
std::string ProfileForSpace(int index);
std::string ResolveSpaceSwitch(const std::string& selector);
bool KnownProfileFolder(const ChromeRoot& root, const std::string& dir);
void RestoreOpenStartupPrefs();
const std::vector<std::string>& UnpackedExtensionDirs();
void SetUnpackedExtensionDirs(const std::vector<std::string>& dirs);

// ---- safety: locks, backups, snapshots, session hold (safety.cc) -----------
std::string LiveLockHolder(const std::string& user_data_dir);
bool LockHeldByQi(const std::string& user_data_dir);
enum class ProfileClaim { Owner, Busy, Error, Preparing };
ProfileClaim ClaimProfile(const std::string& data_dir);
void ReleaseProfileClaim();
std::string SnapshotDirFor(const ChromeRoot& root);
bool SnapshotClobbersSource(const std::string& source, const std::string& dest);
bool SnapshotCanReuse(const std::string& data_dir, const std::string& source);
bool WriteSnapshotMarker(const std::string& data_dir,
                         const std::string& source,
                         const std::string& label);
std::string AbsolutePath(const std::string& path);
bool CopyUserDataDir(const std::string& src, const std::string& dest, std::string* error);
std::string BackupUserDataDir(const ChromeRoot& root, std::string* error);
bool RememberStartupPrefs(const std::string& data_dir);
void RestoreStartupPrefsOnDisk();
void DiscardStartupPrefs();
bool ApplyStartupPrefFile(const std::string& path);
bool HoldBrowserSessions(const std::string& data_dir);
void ReleaseBrowserSessions(const std::string& data_dir);
const std::vector<std::pair<std::string, int>>& OpenStartupPrefValues();

// ---- windows & shell orchestration (shell.cc) ------------------------------
void InitShellSystem();
void ShutdownShellSystem();
void HandleCommandLine(CefRefPtr<CefCommandLine> cl);
void OpenNewWindow(const std::string& profile_dir,
                   const std::string& url,
                   bool priv = false,
                   const std::string& window_id = "");
void SpawnForRoot(const std::string& root_id, const std::string& profile_dir);
void BroadcastThemeChange();
void CloseAllWindows();

// Callbacks from CefClient into the owning QiWindow
bool HandlePagePopup(CefRefPtr<CefBrowser> opener,
                     const std::string& url,
                     CefLifeSpanHandler::WindowOpenDisposition disp);
void OnPageCreated(CefRefPtr<CefBrowser> browser);
void OnPageClosed(CefRefPtr<CefBrowser> browser);
void OnPageTitle(CefRefPtr<CefBrowser> browser, const std::string& title);
void OnPageAddress(CefRefPtr<CefBrowser> browser, const std::string& url);
void OnPageFavicon(CefRefPtr<CefBrowser> browser, const std::string& favicon_url);
void OnPageLoading(CefRefPtr<CefBrowser> browser, bool loading, bool can_back, bool can_fwd);
void OnPageFindResult(CefRefPtr<CefBrowser> browser, int count, int active_idx, bool final_update);
void OnPageStatusMessage(CefRefPtr<CefBrowser> browser, const std::string& url);
void OnPageBlockedRequest(CefRefPtr<CefBrowser> browser, const std::string& url);
void OnPageDownloadUpdated(int id,
                           const std::string& filename,
                           const std::string& full_path,
                           const std::string& url,
                           int64_t received,
                           int64_t total,
                           int state);  // 0=in_progress, 1=complete, 2=canceled
bool OnUiBridgeMessage(CefRefPtr<CefBrowser> browser,
                       const std::string& name,
                       CefRefPtr<CefListValue> args);
bool OnPageHelperMessage(CefRefPtr<CefBrowser> browser,
                         const std::string& name,
                         CefRefPtr<CefListValue> args);
bool OnGlobalShortcut(CefRefPtr<CefBrowser> browser, int key, uint32_t mods, bool execute = true);
void CloseTabForBrowser(CefRefPtr<CefBrowser> browser);
void CloseOwningWindow(CefRefPtr<CefBrowser> browser);

// ---- client (client.cc) ----------------------------------------------------
CefRefPtr<CefClient> PageClient();
CefRefPtr<CefClient> UiClient();

}  // namespace qi
