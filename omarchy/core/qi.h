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
#include "include/cef_jsdialog_handler.h"
#include "include/cef_permission_handler.h"
#include "include/cef_request_context.h"
#include "include/views/cef_browser_view.h"
#include "paths.h"
#include "profile_compat.h"
#include "safety.h"
#include "theme.h"

class CefWindow;

namespace qi {

// ---- paths & logging -------------------------------------------------------
void MigrateLegacyDirs();
void Tell(const std::string& msg);
void Notify(const std::string& title, const std::string& body);

// ---- theme -----------------------------------------------------------------
void ApplyTheme(CefRefPtr<CefRequestContext> ctx);

// ---- real Chrome profiles (profiles.cc) ------------------------------------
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
std::string WorkspaceStateDir();
void SetWorkspaceStateDir(const std::string& dir);
void SetLaunchDecision(const LaunchDecision& d);
const LaunchDecision& CurrentLaunchDecision();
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
bool IsWaylandSession();
void SetWaylandSession(bool wayland);

// ---- windows & shell orchestration (shell.cc) ------------------------------
void InitShellSystem();
void ShutdownShellSystem();
void HandleCommandLine(CefRefPtr<CefCommandLine> cl);
void OpenNewWindow(const std::string& profile_dir,
                   const std::string& url,
                   bool priv = false,
                   const std::string& window_id = "",
                   const std::string& preferred_space_id = "");
void SpawnForRoot(const std::string& root_id,
                  const std::string& profile_dir,
                  const std::string& custom_dir = "");
void BroadcastThemeChange();
void CloseAllWindows();

// Callbacks from CefClient into the owning QiWindow
bool HandlePagePopup(CefRefPtr<CefBrowser> opener,
                     const std::string& url,
                     CefLifeSpanHandler::WindowOpenDisposition disp);
void OnPageCreated(CefRefPtr<CefBrowser> browser);
bool OnPageDoClose(CefRefPtr<CefBrowser> browser);
void OnPageClosed(CefRefPtr<CefBrowser> browser);
void OnPageLoadStart(CefRefPtr<CefBrowser> browser, bool is_main);
void OnPageTitle(CefRefPtr<CefBrowser> browser, const std::string& title);
void OnPageAddress(CefRefPtr<CefBrowser> browser, const std::string& url);
void OnPageFavicon(CefRefPtr<CefBrowser> browser, const std::string& favicon_url);
void OnPageLoading(CefRefPtr<CefBrowser> browser, bool loading, bool can_back, bool can_fwd);
void OnPageMediaAccessChange(CefRefPtr<CefBrowser> browser, bool has_video, bool has_audio);
bool OnPageRequestMediaAccess(CefRefPtr<CefBrowser> browser,
                              CefRefPtr<CefFrame> frame,
                              const std::string& requesting_origin,
                              uint32_t requested_permissions,
                              CefRefPtr<CefMediaAccessCallback> callback);
bool OnPageShowPermissionPrompt(CefRefPtr<CefBrowser> browser,
                                uint64_t prompt_id,
                                const std::string& requesting_origin,
                                uint32_t requested_permissions,
                                CefRefPtr<CefPermissionPromptCallback> callback);
void OnPageDismissPermissionPrompt(CefRefPtr<CefBrowser> browser,
                                   uint64_t prompt_id,
                                   cef_permission_request_result_t result);
bool OnPageBeforeUnload(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefJSDialogCallback> callback);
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
bool OnGlobalShortcut(CefRefPtr<CefBrowser> browser,
                      int key,
                      uint32_t mods,
                      bool execute = true,
                      bool focus_on_editable_field = false);
bool OnChromeCommandAction(CefRefPtr<CefBrowser> browser, int command_id);
void CloseTabForBrowser(CefRefPtr<CefBrowser> browser);
void CloseOwningWindow(CefRefPtr<CefBrowser> browser);

// ---- client (client.cc) ----------------------------------------------------
CefRefPtr<CefClient> PageClient();
CefRefPtr<CefClient> UiClient();

}  // namespace qi
