// QiWindow: Unified frameless Wayland CefWindow hosting Chrome-style + Alloy tabs,
// Arc/Yab WebUI Sidebar (docked, floating Peek card, compact icon rail),
// Arc Command Bar (Ctrl+L/T/K), Yab Link Peek + Link Preview Cards,
// Split View, Native Chrome Extensions bar (LastPass!), Find Bar, and AI Agent panel.
#include "shell.h"
#include "acp.h"
#include "blocker.h"
#include "chrome_data.h"
#include "config.h"
#include "net_preview.h"
#include "qi.h"
#include "scheme.h"
#include "theme.h"
#include "workspace.h"

#include <spawn.h>
#include <unistd.h>

#include <algorithm>
#include <chrono>
#include <cmath>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "include/cef_app.h"
#include "include/cef_command_ids.h"
#include "include/cef_parser.h"
#include "include/cef_task.h"
#include "include/cef_version.h"
#include "include/views/cef_box_layout.h"
#include "include/views/cef_browser_view.h"
#include "include/views/cef_browser_view_delegate.h"
#include "include/views/cef_button.h"
#include "include/views/cef_button_delegate.h"
#include "include/views/cef_fill_layout.h"
#include "include/views/cef_label_button.h"
#include "include/views/cef_overlay_controller.h"
#include "include/views/cef_panel.h"
#include "include/views/cef_panel_delegate.h"
#include "include/views/cef_window.h"
#include "include/views/cef_window_delegate.h"
#include "include/wrapper/cef_helpers.h"

extern char** environ;
namespace fs = std::filesystem;

namespace qi {
namespace {

// ---- Helpers ----------------------------------------------------------------

void CopyToClipboard(const std::string& text) {
  FILE* p = popen("wl-copy", "w");
  if (!p) return;
  fwrite(text.data(), 1, text.size(), p);
  pclose(p);
}

void OpenExternalPath(const std::string& path) {
  std::string cmd = "xdg-open \"$QI_OPEN_PATH\" >/dev/null 2>&1 &";
  setenv("QI_OPEN_PATH", path.c_str(), 1);
  if (std::system(cmd.c_str()) != 0) {}
}

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool ContainsI(const std::string& hay, const std::string& needle) {
  if (needle.empty()) return true;
  return Lower(hay).find(Lower(needle)) != std::string::npos;
}

CefRefPtr<CefDictionaryValue> UiExtraInfo() {
  auto d = CefDictionaryValue::Create();
  d->SetBool("qi_ui", true);
  return d;
}

void SendUiEvent(CefRefPtr<CefBrowserView> view,
                 const std::string& event_name,
                 const std::string& payload_json) {
  if (!view) return;
  auto b = view->GetBrowser();
  if (!b || !b->GetMainFrame()) return;
  auto msg = CefProcessMessage::Create("qi.ui.event");
  auto args = msg->GetArgumentList();
  args->SetString(0, event_name);
  args->SetString(1, payload_json);
  b->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
}

void SendUiReply(CefRefPtr<CefBrowser> browser,
                 int call_id,
                 bool ok,
                 const std::string& payload_json) {
  if (!browser || !browser->GetMainFrame()) return;
  auto msg = CefProcessMessage::Create("qi.ui.reply");
  auto args = msg->GetArgumentList();
  args->SetInt(0, call_id);
  args->SetBool(1, ok);
  args->SetString(2, payload_json);
  browser->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
}

void SendPageCmd(CefRefPtr<CefBrowser> browser,
                 const std::string& cmd,
                 const std::string& payload_json) {
  if (!browser || !browser->GetMainFrame()) return;
  auto msg = CefProcessMessage::Create("qi.page.cmd");
  auto args = msg->GetArgumentList();
  args->SetString(0, cmd);
  args->SetString(1, payload_json);
  browser->GetMainFrame()->SendProcessMessage(PID_RENDERER, msg);
}

// ---- Shared Official ACP Runtime & UI thread dispatcher ---------------------
class LambdaCefTask : public CefTask {
 public:
  explicit LambdaCefTask(std::function<void()> fn) : fn_(std::move(fn)) {}
  void Execute() override {
    if (fn_) fn_();
  }

 private:
  std::function<void()> fn_;
  IMPLEMENT_REFCOUNTING(LambdaCefTask);
};

void PostToUi(std::function<void()> fn) {
  CefPostTask(TID_UI, new LambdaCefTask(std::move(fn)));
}

std::unique_ptr<AcpManager>& AcpInstancePtr() {
  static std::unique_ptr<AcpManager> inst;
  return inst;
}

AcpManager& Acp() {
  auto& ptr = AcpInstancePtr();
  if (!ptr) {
    ptr = std::make_unique<AcpManager>(StateDir() + "/acp-prefs.json", HomeDir());
    ptr->RefreshHarnesses(CurrentConfig());
  }
  return *ptr;
}

void BroadcastAcpEvent(const std::string& event_name, const std::string& payload_json);
void BroadcastAcpStateAndSyncConfig(const std::string& snapshot_json);

// ---- Download tracking (shared across windows) ------------------------------
struct DownloadRecord {
  int id = 0;
  std::string filename;
  std::string full_path;
  std::string url;
  int64_t received = 0;
  int64_t total = 0;
  int state = 0;  // 0=in_progress, 1=complete, 2=canceled
  int64_t updated_at = 0;
};

std::vector<DownloadRecord>& Downloads() {
  static std::vector<DownloadRecord> d;
  return d;
}

std::string DownloadsJson() {
  std::ostringstream o;
  o << "[";
  auto& list = Downloads();
  for (size_t i = 0; i < list.size(); ++i) {
    if (i) o << ",";
    const auto& d = list[i];
    o << "{\"id\":" << d.id
      << ",\"filename\":\"" << JsonEscape(d.filename)
      << "\",\"full_path\":\"" << JsonEscape(d.full_path)
      << "\",\"url\":\"" << JsonEscape(d.url)
      << "\",\"received\":" << d.received
      << ",\"total\":" << d.total
      << ",\"state\":" << d.state
      << ",\"updated_at\":" << d.updated_at << "}";
  }
  o << "]";
  return o.str();
}

// ---- Dynamic-size CEF View Delegates ----------------------------------------

class SizedPanelDelegate : public CefPanelDelegate {
 public:
  SizedPanelDelegate(int w, int h) : size_(w, h) {}
  void SetSize(int w, int h) { size_ = {w, h}; }
  CefSize GetPreferredSize(CefRefPtr<CefView>) override {
    return {std::max(1, size_.width), std::max(1, size_.height)};
  }
  CefSize GetMinimumSize(CefRefPtr<CefView>) override {
    return {std::min(std::max(1, size_.width), 1), std::min(std::max(1, size_.height), 1)};
  }
  int GetHeightForWidth(CefRefPtr<CefView>, int) override {
    return size_.height > 1 ? size_.height : 0;
  }

 private:
  CefSize size_;
  IMPLEMENT_REFCOUNTING(SizedPanelDelegate);
};

class SizedBrowserViewDelegate : public CefBrowserViewDelegate {
 public:
  explicit SizedBrowserViewDelegate(CefSize pref = {1, 1}, CefSize min_sz = {1, 1})
      : pref_(pref), min_(min_sz) {}
  void SetPreferred(CefSize s) { pref_ = s; }
  cef_runtime_style_t GetBrowserRuntimeStyle() override { return CEF_RUNTIME_STYLE_ALLOY; }
  CefSize GetPreferredSize(CefRefPtr<CefView>) override {
    // CEF ignores empty sizes (width <= 0 || height <= 0), so always return >= 1 on both axes.
    return {std::max(1, pref_.width), std::max(1, pref_.height)};
  }
  CefSize GetMinimumSize(CefRefPtr<CefView>) override {
    return {std::max(1, min_.width), std::max(1, min_.height)};
  }
  int GetHeightForWidth(CefRefPtr<CefView>, int) override {
    return pref_.height > 1 ? pref_.height : 0;
  }

 private:
  CefSize pref_;
  CefSize min_;
  IMPLEMENT_REFCOUNTING(SizedBrowserViewDelegate);
};

std::string FriendlyQiTitle(const std::string& url, const std::string& fallback) {
  if (url.rfind("qi://ui/settings.html", 0) == 0) return "Settings";
  if (url.rfind("qi://ui/profiles.html", 0) == 0) return "Chrome Profiles";
  if (url.rfind("qi://ui/library.html", 0) == 0) return "Library";
  if (url.rfind("qi://ui/newtab.html", 0) == 0) return "New Tab";
  return fallback;
}

// ---- QiWindow ---------------------------------------------------------------

class QiWindow;
std::vector<CefRefPtr<QiWindow>>& AllWindows() {
  static std::vector<CefRefPtr<QiWindow>> w;
  return w;
}
CefRefPtr<QiWindow> g_focused_window;

// Last window and quit skip Browser destruction. Chrome CHECKs if a Chrome-style
// browser is force-closed after its window widget is gone.
void ExitQiProcess() {
  static volatile sig_atomic_t once = 0;
  if (once) _exit(0);
  once = 1;
  Workspace::MarkCleanExit();
  RestoreOpenStartupPrefs();
  RestoreStartupPrefsOnDisk();
  if (!ActiveDataDir().empty()) ReleaseBrowserSessions(ActiveDataDir());
  RestoreLastVersion();
  ReleaseProfileClaim();
  _exit(0);
}

class QiWindow : public CefBaseRefCounted {
 public:
  bool alive = true;
  bool closing = false;
  bool user_requested_close_ = false;
  bool priv = false;
  std::string initial_profile;
  std::string initial_url;
  std::string restore_window_id;
  std::string preferred_space_id;
  std::chrono::steady_clock::time_point last_tab_close_{};
  int last_accel_id_ = 0;
  std::chrono::steady_clock::time_point last_accel_at_{};

  Workspace ws;
  CefRefPtr<CefRequestContext> priv_ctx;
  CefRefPtr<CefWindow> window;

  // Layout containers
  CefRefPtr<CefPanel> root_panel;
  CefRefPtr<CefBoxLayout> root_layout;
  CefRefPtr<SizedPanelDelegate> gutter_del;
  CefRefPtr<CefPanel> gutter_panel;
  CefRefPtr<CefPanel> content_area;
  CefRefPtr<CefBoxLayout> content_layout;
  CefRefPtr<CefPanel> main_col;
  CefRefPtr<CefBoxLayout> main_col_layout;
  CefRefPtr<CefPanel> ext_bar_panel;
  CefRefPtr<CefView> chrome_toolbar;
  CefRefPtr<CefPanel> page_area;
  CefRefPtr<CefBoxLayout> page_area_layout;
  CefRefPtr<CefPanel> primary_stack;
  CefRefPtr<CefBoxLayout> primary_layout;
  CefRefPtr<CefPanel> split_divider;
  CefRefPtr<CefPanel> split_stack;
  CefRefPtr<CefBoxLayout> split_layout;

  // Primary Chrome-style view (hosts Tab 0, Web Store, chrome://extensions, native toolbar!)
  CefRefPtr<CefBrowserView> chrome_view;
  CefRefPtr<CefBrowserViewDelegate> chrome_del;
  std::string chrome_tab_id;  // which TabModel currently owns chrome_view
  bool ext_bar_open = false;

  // Live Alloy views keyed by tab_id
  std::map<std::string, CefRefPtr<CefBrowserView>> alloy_views;
  std::vector<std::pair<int, CefRefPtr<CefBrowserView>>> pending_closed_views;
  std::string focused_pane = "primary";  // "primary" or "split"

  // WebUI views + overlays
  CefRefPtr<CefBrowserView> sidebar_view;
  CefRefPtr<CefOverlayController> side_overlay;
  CefRefPtr<CefLabelButton> edge_btn;
  CefRefPtr<CefButtonDelegate> edge_del;
  CefRefPtr<CefOverlayController> edge_overlay;

  CefRefPtr<CefBrowserView> palette_view;
  CefRefPtr<CefOverlayController> palette_overlay;

  CefRefPtr<CefPanel> peek_panel;
  CefRefPtr<CefBrowserView> peek_bar_view;
  CefRefPtr<CefBrowserView> peek_page_view;
  CefRefPtr<CefOverlayController> peek_overlay;
  bool peek_open = false;
  std::string peek_url;
  std::string peek_title;
  bool peek_loading = false;
  bool peek_can_back = false;
  bool peek_can_fwd = false;

  CefRefPtr<CefBrowserView> find_view;
  CefRefPtr<CefOverlayController> find_overlay;
  bool find_open = false;
  std::string find_query;

  CefRefPtr<CefBrowserView> agent_view;
  CefRefPtr<SizedBrowserViewDelegate> agent_del;
  bool agent_open = false;

  // Sidebar live state
  bool sidebar_pinned = true;
  std::string sidebar_mode = "full";  // "full", "icons", "hidden"
  int sidebar_width = 264;
  bool sidebar_peeking = false;
  bool palette_open = false;
  std::string palette_mode = "url";  // "url", "newtab", "actions"
  std::string hover_status_url;

  // Pending page text extraction callback for AI Agent
  std::map<std::string, std::pair<CefRefPtr<CefBrowser>, int>> pending_extracts;
  int extract_seq = 1;

  // ---- Methods ----
  CefRefPtr<CefRequestContext> ContextForTab(const TabModel& tab);
  CefRefPtr<CefRequestContext> ActiveContext();
  CefRefPtr<CefBrowser> BrowserForTab(const std::string& tab_id);
  CefRefPtr<CefBrowser> FocusedPageBrowser();
  TabModel* FocusedTab();
  std::string TabIdForBrowser(CefRefPtr<CefBrowser> b);
  bool IsPeekBrowser(CefRefPtr<CefBrowser> b);
  bool OwnsBrowser(CefRefPtr<CefBrowser> b);

  void Build(CefRefPtr<CefWindow> created);
  void SyncLayout();
  void SyncViews();
  void RelayoutAll();
  void AttachChromeToolbar();
  void ApplyChromeToolbarVisibility();
  void BroadcastState();
  void BroadcastTheme();
  void BroadcastDownloads();
  void PushPageConfig(CefRefPtr<CefBrowser> b);

  CefRefPtr<CefBrowserView> EnsureViewForTab(TabModel& tab);
  void SelectTab(const std::string& tab_id, bool focus_page = true);
  std::string OpenTab(const std::string& url,
                      bool background = false,
                      bool pinned = false,
                      const std::string& folder_id = "",
                      const std::string& space_id = "");
  void CloseTab(const std::string& tab_id);
  void ReleaseAlloyView(const std::string& tab_id);
  void ParkChromeIfOwned(const std::string& tab_id);
  bool ClaimTabClose();
  void HideInsteadOfDestroy(CefRefPtr<CefWindow> window);
  void RequestUserClose();
  void NavigateTab(const std::string& tab_id, const std::string& url);
  void ToggleSplit(const std::string& other_tab_id = "");
  void SelectSpace(const std::string& space_id);

  void OpenPalette(const std::string& mode);
  void ClosePalette();
  void OpenPeek(const std::string& url);
  void ClosePeek();
  void OpenFind();
  void CloseFind();
  void FindStep(bool forward);
  void CycleSpaceTab(int delta);
  void SelectSpaceTabByNumber(int n);
  void DuplicateFocusedTab();
  void ToggleFavoriteFocusedTab();
  void CopyFocusedUrl(bool as_markdown);
  void ToggleExtBar(int force_state = -1);  // -1 toggle, 0 off, 1 on
  void ToggleAgent(int force_state = -1);
  void SetSidebarMode(const std::string& mode, bool pinned);
  void SetSidebarPeek(bool open);
  void CycleSidebar();
  void ToggleSidebarPin();
  void ReopenLastClosed();

  void HandleUiRpc(CefRefPtr<CefBrowser> sender,
                   int call_id,
                   const std::string& method,
                   const std::string& params_json);
  void HandlePageEvent(CefRefPtr<CefBrowser> sender,
                       const std::string& op,
                       const std::string& payload_json);
  bool HandleShortcut(CefRefPtr<CefBrowser> sender, int key, uint32_t mods, bool execute = true);

  std::string BuildBootstrapJson();
  std::string BuildPaletteResultsJson(const std::string& query, const std::string& mode);
  std::string BuildProfilesJson(bool refresh_inactive = false);
  std::string BuildPeekStateJson();

  void RegisterAccelerators();
  bool OnAccel(int id);
  void BeginClose();
  void OnDestroyed();

 private:
  IMPLEMENT_REFCOUNTING(QiWindow);
};

int LiveWindowCount() {
  int n = 0;
  for (auto& w : AllWindows())
    if (w && w->alive) ++n;
  return n;
}

// ---- Invisible Edge Hover Trigger (for Sidebar Peek) ------------------------
class EdgeTriggerDelegate : public CefButtonDelegate {
 public:
  explicit EdgeTriggerDelegate(QiWindow* owner) : owner_(owner) {}
  void ClearOwner() { owner_ = nullptr; }

  void OnButtonPressed(CefRefPtr<CefButton>) override {
    if (owner_ && owner_->alive && !owner_->sidebar_pinned) {
      owner_->SetSidebarPeek(true);
    }
  }
  void OnButtonStateChanged(CefRefPtr<CefButton> button) override {
    if (!owner_ || !owner_->alive || owner_->sidebar_pinned || !button) return;
    if (button->GetState() == CEF_BUTTON_STATE_HOVERED) {
      owner_->SetSidebarPeek(true);
    }
  }
  CefSize GetPreferredSize(CefRefPtr<CefView>) override { return {6, 100}; }
  CefSize GetMinimumSize(CefRefPtr<CefView>) override { return {6, 1}; }

 private:
  QiWindow* owner_;
  IMPLEMENT_REFCOUNTING(EdgeTriggerDelegate);
};

// ---- Chrome BrowserView Delegate --------------------------------------------
class ChromeHostDelegate : public CefBrowserViewDelegate {
 public:
  explicit ChromeHostDelegate(QiWindow* owner) : owner_(owner) {}
  void ClearOwner() { owner_ = nullptr; }

  cef_runtime_style_t GetBrowserRuntimeStyle() override { return CEF_RUNTIME_STYLE_CHROME; }
  ChromeToolbarType GetChromeToolbarType(CefRefPtr<CefBrowserView>) override {
    return CEF_CTT_NORMAL;
  }

  void OnWindowChanged(CefRefPtr<CefView> view, bool added) override {
    if (!added || !owner_ || !owner_->alive || !view) return;
    owner_->AttachChromeToolbar();
  }

  CefSize GetPreferredSize(CefRefPtr<CefView>) override { return {1, 1}; }
  CefSize GetMinimumSize(CefRefPtr<CefView>) override { return {1, 1}; }

  bool OnPopupBrowserViewCreated(CefRefPtr<CefBrowserView>,
                                 CefRefPtr<CefBrowserView> popup,
                                 bool) override;

 private:
  QiWindow* owner_;
  IMPLEMENT_REFCOUNTING(ChromeHostDelegate);
};

// ---- Native Popup Window Delegate (for LastPass & OAuth popups!) ------------
class NativePopupWinDelegate : public CefWindowDelegate {
 public:
  explicit NativePopupWinDelegate(CefRefPtr<CefBrowserView> view) : view_(view) {}
  void OnWindowCreated(CefRefPtr<CefWindow> window) override {
    window->AddChildView(view_);
    window->CenterWindow({460, 620});
    window->Show();
  }
  void OnWindowDestroyed(CefRefPtr<CefWindow>) override { view_ = nullptr; }
  bool CanClose(CefRefPtr<CefWindow> window) override {
    // Same Chrome destructor abort as a main window. Hide the popup.
    if (window) window->Hide();
    return false;
  }
  cef_runtime_style_t GetWindowRuntimeStyle() override { return CEF_RUNTIME_STYLE_CHROME; }
  bool GetLinuxWindowProperties(CefRefPtr<CefWindow>, CefLinuxWindowProperties& props) override {
    CefString(&props.wayland_app_id) = "qi";
    CefString(&props.wm_class_class) = "qi";
    CefString(&props.wm_class_name) = "qi";
    return true;
  }

 private:
  CefRefPtr<CefBrowserView> view_;
  IMPLEMENT_REFCOUNTING(NativePopupWinDelegate);
};

bool ChromeHostDelegate::OnPopupBrowserViewCreated(CefRefPtr<CefBrowserView>,
                                                   CefRefPtr<CefBrowserView> popup,
                                                   bool) {
  CefWindow::CreateTopLevelWindow(new NativePopupWinDelegate(popup));
  return true;
}

// ---- Main Window Delegate ---------------------------------------------------
class QiWindowDelegate : public CefWindowDelegate {
 public:
  explicit QiWindowDelegate(CefRefPtr<QiWindow> shell) : shell_(shell) {}

  void OnWindowCreated(CefRefPtr<CefWindow> window) override {
    if (shell_) shell_->Build(window);
  }
  void OnWindowBoundsChanged(CefRefPtr<CefWindow>, const CefRect&) override {
    if (shell_ && shell_->alive) shell_->SyncLayout();
  }
  void OnWindowActivationChanged(CefRefPtr<CefWindow>, bool active) override {
    if (active && shell_ && shell_->alive) g_focused_window = shell_;
  }
  bool CanClose(CefRefPtr<CefWindow> window) override {
    if (!shell_ || !shell_->alive) return false;
    // Closing an Alloy tab calls CloseBrowser, and Chrome then asks the
    // top-level window to close. That is not a user window-close.
    if (!shell_->user_requested_close_) return false;
    // Any window except the last is hidden. The last window, and quit, leave
    // through ExitQiProcess so Chrome never force-closes the browser.
    if (LiveWindowCount() > 1) {
      shell_->HideInsteadOfDestroy(window);
      return false;
    }
    shell_->BeginClose();
    ExitQiProcess();
    return false;
  }
  void OnWindowDestroyed(CefRefPtr<CefWindow>) override {
    if (shell_) {
      auto s = shell_;
      shell_ = nullptr;
      s->OnDestroyed();
    }
  }
  bool OnAccelerator(CefRefPtr<CefWindow>, int command_id) override {
    return shell_ && shell_->alive && shell_->OnAccel(command_id);
  }
  bool OnKeyEvent(CefRefPtr<CefWindow>, const CefKeyEvent& event) override {
    if (!shell_ || !shell_->alive) return false;
    if (event.type != KEYEVENT_RAWKEYDOWN) return false;
    int k = event.windows_key_code;
    if (k >= 'a' && k <= 'z') k -= ('a' - 'A');
    const bool repeat = (event.modifiers & EVENTFLAG_IS_REPEAT) != 0;
    const uint32_t mods = event.modifiers & ~static_cast<uint32_t>(EVENTFLAG_IS_REPEAT);
    return shell_->HandleShortcut(nullptr, k, mods, !repeat);
  }
  bool IsFrameless(CefRefPtr<CefWindow>) override { return true; }
  cef_runtime_style_t GetWindowRuntimeStyle() override { return CEF_RUNTIME_STYLE_CHROME; }
  bool GetLinuxWindowProperties(CefRefPtr<CefWindow>, CefLinuxWindowProperties& props) override {
    CefString(&props.wayland_app_id) = "qi";
    CefString(&props.wm_class_class) = "qi";
    CefString(&props.wm_class_name) = "qi";
    return true;
  }

 private:
  CefRefPtr<QiWindow> shell_;
  IMPLEMENT_REFCOUNTING(QiWindowDelegate);
};

// ---- Periodic auto-archive sweeper ------------------------------------------
class AutoArchiveTask : public CefTask {
 public:
  void Execute() override {
    int hours = CurrentConfig().archive_after_hours;
    if (hours > 0) {
      for (auto& w : AllWindows()) {
        if (!w || !w->alive || w->priv) continue;
        if (w->ws.SweepAutoArchive(hours) > 0) {
          w->SyncViews();
          w->BroadcastState();
        }
      }
    }
    if (!AllWindows().empty()) {
      CefPostDelayedTask(TID_UI, new AutoArchiveTask(), 5 * 60 * 1000);
    }
  }

 private:
  IMPLEMENT_REFCOUNTING(AutoArchiveTask);
};

CefRefPtr<QiWindow> WindowForBrowser(CefRefPtr<CefBrowser> browser) {
  if (browser) {
    for (auto& w : AllWindows()) {
      if (w && w->alive && w->OwnsBrowser(browser)) return w;
    }
  }
  if (g_focused_window && g_focused_window->alive) return g_focused_window;
  if (!AllWindows().empty()) return AllWindows().back();
  return nullptr;
}

// ---- QiWindow implementation ------------------------------------------------

CefRefPtr<CefRequestContext> QiWindow::ContextForTab(const TabModel& tab) {
  if (priv) return priv_ctx;
  std::string prof = initial_profile;
  if (auto* sp = ws.FindSpace(tab.space_id)) {
    if (!sp->profile_dir.empty()) prof = sp->profile_dir;
  }
  return ContextFor(prof);
}

CefRefPtr<CefRequestContext> QiWindow::ActiveContext() {
  if (priv) return priv_ctx;
  std::string prof = ws.ActiveProfileDir();
  if (prof.empty()) prof = initial_profile;
  return ContextFor(prof);
}

CefRefPtr<CefBrowser> QiWindow::BrowserForTab(const std::string& tab_id) {
  if (tab_id.empty()) return nullptr;
  if (tab_id == chrome_tab_id && chrome_view) return chrome_view->GetBrowser();
  auto it = alloy_views.find(tab_id);
  if (it != alloy_views.end() && it->second) return it->second->GetBrowser();
  return nullptr;
}

TabModel* QiWindow::FocusedTab() {
  if (focused_pane == "split" && !ws.SplitTabId().empty()) {
    if (auto* t = ws.FindTab(ws.SplitTabId())) return t;
  }
  return ws.FindTab(ws.ActiveTabId());
}

CefRefPtr<CefBrowser> QiWindow::FocusedPageBrowser() {
  if (peek_open && peek_page_view && peek_page_view->GetBrowser()) {
    return peek_page_view->GetBrowser();
  }
  if (auto* t = FocusedTab()) return BrowserForTab(t->id);
  return chrome_view ? chrome_view->GetBrowser() : nullptr;
}

std::string QiWindow::TabIdForBrowser(CefRefPtr<CefBrowser> b) {
  if (!b) return "";
  if (chrome_view && chrome_view->GetBrowser() && chrome_view->GetBrowser()->IsSame(b)) {
    return chrome_tab_id;
  }
  for (const auto& [tid, view] : alloy_views) {
    if (view && view->GetBrowser() && view->GetBrowser()->IsSame(b)) return tid;
  }
  return "";
}

bool QiWindow::IsPeekBrowser(CefRefPtr<CefBrowser> b) {
  return b && peek_page_view && peek_page_view->GetBrowser() &&
         peek_page_view->GetBrowser()->IsSame(b);
}

bool QiWindow::OwnsBrowser(CefRefPtr<CefBrowser> b) {
  if (!b) return false;
  auto match = [&](CefRefPtr<CefBrowserView> v) {
    return v && v->GetBrowser() && v->GetBrowser()->IsSame(b);
  };
  if (match(chrome_view) || match(sidebar_view) || match(palette_view) ||
      match(peek_bar_view) || match(peek_page_view) || match(find_view) || match(agent_view)) {
    return true;
  }
  for (const auto& [tid, v] : alloy_views) {
    if (match(v)) return true;
  }
  return false;
}

void QiWindow::Build(CefRefPtr<CefWindow> created) {
  window = created;
  g_focused_window = this;
  const OmarchyTheme& theme = CurrentTheme();
  const Config& cfg = CurrentConfig();
  uint32_t bg = theme.Argb("background", 0xFF1E1E2Eu);
  uint32_t bg_dark = theme.Argb("dark_background", 0xFF161622u);

  sidebar_pinned = cfg.sidebar_pinned;
  sidebar_mode = cfg.sidebar_mode;
  sidebar_width = cfg.sidebar_width;
  if (!sidebar_pinned) sidebar_mode = "hidden";

  window->SetBackgroundColor(bg);

  // Load workspace (private windows start with a clean in-memory workspace)
  if (!priv) {
    ws.Load(WorkspaceStateDir(), initial_profile, restore_window_id, preferred_space_id,
            ProfileLabel(initial_profile), IsSnapshotMode());
  } else {
    ws.LoadPrivate(initial_profile);
    ws.CreateSpace("Private", "P", "magenta", initial_profile);
  }

  // Decide initial tab URL
  std::string start_url = initial_url;
  if (ws.Tabs().empty()) {
    auto& t = ws.AddTab(ws.ActiveSpaceId(),
                        start_url.empty() ? "qi://ui/newtab.html" : start_url,
                        start_url.empty() ? "New Tab" : start_url);
    ws.SetActiveTab(t.id);
  } else if (!start_url.empty() && start_url != "qi://ui/newtab.html") {
    auto& t = ws.AddTab(ws.ActiveSpaceId(), start_url, start_url);
    ws.SetActiveTab(t.id);
  } else if (ws.ActiveTabId().empty()) {
    ws.SetActiveTab(ws.Tabs().front().id);
  }

  auto* first_tab = ws.FindTab(ws.ActiveTabId());
  if (!first_tab) first_tab = const_cast<TabModel*>(&ws.Tabs().front());
  first_tab->sleeping = false;
  chrome_tab_id = first_tab->id;

  // ---- Build CEF View Hierarchy ----
  // CRITICAL: Chrome-style BrowserView MUST be added to the window FIRST!
  CefBoxLayoutSettings hbox;
  hbox.horizontal = true;
  CefBoxLayoutSettings vbox;
  vbox.horizontal = false;

  root_panel = CefPanel::CreatePanel(nullptr);
  root_panel->SetBackgroundColor(bg);
  root_layout = root_panel->SetToBoxLayout(hbox);

  content_area = CefPanel::CreatePanel(nullptr);
  content_area->SetBackgroundColor(bg);
  content_layout = content_area->SetToBoxLayout(hbox);

  main_col = CefPanel::CreatePanel(nullptr);
  main_col->SetBackgroundColor(bg);
  main_col_layout = main_col->SetToBoxLayout(vbox);

  // Native Chrome Extensions Toolbar host (reparented from chrome_view->GetChromeToolbar())
  ext_bar_panel = CefPanel::CreatePanel(new SizedPanelDelegate(400, 46));
  ext_bar_panel->SetBackgroundColor(bg_dark);
  ext_bar_panel->SetToFillLayout();
  ext_bar_panel->SetVisible(false);

  page_area = CefPanel::CreatePanel(nullptr);
  page_area->SetBackgroundColor(bg);
  page_area_layout = page_area->SetToBoxLayout(hbox);

  primary_stack = CefPanel::CreatePanel(new SizedPanelDelegate(1, 1));
  primary_stack->SetBackgroundColor(bg);
  primary_layout = primary_stack->SetToBoxLayout(vbox);

  split_divider = CefPanel::CreatePanel(new SizedPanelDelegate(1, 1));
  split_divider->SetBackgroundColor(theme.Argb("selection", 0xFF45475Au));
  split_divider->SetVisible(false);

  split_stack = CefPanel::CreatePanel(new SizedPanelDelegate(1, 1));
  split_stack->SetBackgroundColor(bg);
  split_layout = split_stack->SetToBoxLayout(vbox);
  split_stack->SetVisible(false);

  // 1) Create & attach Chrome-style primary view FIRST
  CefBrowserSettings page_bs;
  page_bs.background_color = bg;
  auto chrome_del_raw = new ChromeHostDelegate(this);
  chrome_del = chrome_del_raw;
  chrome_view = CefBrowserView::CreateBrowserView(
      PageClient(), first_tab->url, page_bs, nullptr, ContextForTab(*first_tab), chrome_del);
  primary_stack->AddChildView(chrome_view);
  primary_layout->SetFlexForView(chrome_view, 1);

  page_area->AddChildView(primary_stack);
  page_area_layout->SetFlexForView(primary_stack, 1);
  page_area->AddChildView(split_divider);
  page_area_layout->SetFlexForView(split_divider, 0);
  page_area->AddChildView(split_stack);
  page_area_layout->SetFlexForView(split_stack, 0);

  main_col->AddChildView(ext_bar_panel);
  main_col_layout->SetFlexForView(ext_bar_panel, 0);
  main_col->AddChildView(page_area);
  main_col_layout->SetFlexForView(page_area, 1);

  content_area->AddChildView(main_col);
  content_layout->SetFlexForView(main_col, 1);

  root_panel->AddChildView(content_area);
  root_layout->SetFlexForView(content_area, 1);

  auto win_layout = window->SetToBoxLayout(vbox);
  window->AddChildView(root_panel);
  win_layout->SetFlexForView(root_panel, 1);

  // 2) Now add Gutter panel at index 0 (reserves width when sidebar is pinned)
  int initial_gutter = sidebar_pinned ? (sidebar_mode == "icons" ? 56 : sidebar_width) : 0;
  gutter_del = new SizedPanelDelegate(std::max(1, initial_gutter), 100);
  gutter_panel = CefPanel::CreatePanel(gutter_del);
  gutter_panel->SetBackgroundColor(bg_dark);
  gutter_panel->SetVisible(initial_gutter > 0);
  root_panel->AddChildViewAt(gutter_panel, 0);
  root_layout->SetFlexForView(gutter_panel, 0);

  // 3) Add collapsible right-hand AI Agent side panel (Alloy WebUI)
  CefBrowserSettings ui_bs;
  ui_bs.background_color = bg_dark;
  agent_del = new SizedBrowserViewDelegate({396, 400}, {280, 100});
  agent_view = CefBrowserView::CreateBrowserView(
      UiClient(), "qi://ui/agent.html", ui_bs, UiExtraInfo(), ActiveContext(), agent_del);
  agent_view->SetVisible(false);
  content_area->AddChildView(agent_view);
  content_layout->SetFlexForView(agent_view, 0);

  // 4) Overlays (z-order from bottom to top: edge -> sidebar -> peek -> find -> palette)
  // Completely transparent native Views hit strip for Sidebar Peek (zero painted pixels).
  auto edge_del_raw = new EdgeTriggerDelegate(this);
  edge_del = edge_del_raw;
  edge_btn = CefLabelButton::CreateLabelButton(edge_del, "");
  edge_btn->SetInkDropEnabled(false);
  edge_btn->SetBackgroundColor(0x00000000);
  edge_btn->SetFocusable(false);
  edge_overlay = window->AddOverlayView(edge_btn, CEF_DOCKING_MODE_CUSTOM, false);

  sidebar_view = CefBrowserView::CreateBrowserView(
      UiClient(), "qi://ui/sidebar.html", ui_bs, UiExtraInfo(), ActiveContext(),
      new SizedBrowserViewDelegate({sidebar_width, 400}, {56, 100}));
  side_overlay = window->AddOverlayView(sidebar_view, CEF_DOCKING_MODE_CUSTOM, true);

  // Yab Link Peek modal overlay (sleek 44px header bar + real logged-in webview)
  peek_panel = CefPanel::CreatePanel(nullptr);
  peek_panel->SetBackgroundColor(theme.Argb("accent", 0xFF89B4FAu));
  CefBoxLayoutSettings peek_box;
  peek_box.horizontal = false;
  peek_box.inside_border_insets = {2, 2, 2, 2};
  auto peek_layout = peek_panel->SetToBoxLayout(peek_box);

  peek_bar_view = CefBrowserView::CreateBrowserView(
      UiClient(), "qi://ui/peek.html", ui_bs, UiExtraInfo(), ActiveContext(),
      new SizedBrowserViewDelegate({400, 44}, {100, 44}));
  peek_panel->AddChildView(peek_bar_view);
  peek_layout->SetFlexForView(peek_bar_view, 0);

  peek_page_view = CefBrowserView::CreateBrowserView(
      PageClient(), "about:blank", page_bs, nullptr, ActiveContext(),
      new SizedBrowserViewDelegate({400, 300}, {1, 1}));
  peek_panel->AddChildView(peek_page_view);
  peek_layout->SetFlexForView(peek_page_view, 1);

  peek_overlay = window->AddOverlayView(peek_panel, CEF_DOCKING_MODE_CUSTOM, true);

  // Find-in-page overlay
  find_view = CefBrowserView::CreateBrowserView(
      UiClient(), "qi://ui/find.html", ui_bs, UiExtraInfo(), ActiveContext(),
      new SizedBrowserViewDelegate({348, 46}, {220, 46}));
  find_overlay = window->AddOverlayView(find_view, CEF_DOCKING_MODE_CUSTOM, true);

  // Arc Command Bar overlay (Ctrl+L / Ctrl+T / Ctrl+K)
  palette_view = CefBrowserView::CreateBrowserView(
      UiClient(), "qi://ui/palette.html", ui_bs, UiExtraInfo(), ActiveContext(),
      new SizedBrowserViewDelegate({680, 460}, {380, 220}));
  palette_overlay = window->AddOverlayView(palette_view, CEF_DOCKING_MODE_CUSTOM, true);

  // Show window
  window->CenterWindow({1360, 860});
  SyncViews();
  SyncLayout();
  RegisterAccelerators();
  window->Show();
  Workspace::InstallCrashHandlers();

  // Schedule auto-archive timer once
  static bool timer_started = false;
  if (!timer_started) {
    timer_started = true;
    CefPostDelayedTask(TID_UI, new AutoArchiveTask(), 60 * 1000);
  }
}

void QiWindow::AttachChromeToolbar() {
  if (!chrome_view || !ext_bar_panel || chrome_toolbar) return;
  auto bar = chrome_view->GetChromeToolbar();
  if (!bar) return;
  chrome_toolbar = bar;
  // Reparent Chrome's real ToolbarView (LastPass, Copy URL, extensions puzzle, native popups!)
  // into our top ext_bar_panel so it renders across EVERY tab (Chrome + Alloy + Split View).
  ext_bar_panel->AddChildView(chrome_toolbar);
  chrome_toolbar->SetVisible(true);
  ApplyChromeToolbarVisibility();
}

void QiWindow::ApplyChromeToolbarVisibility() {
  if (!chrome_toolbar && chrome_view) AttachChromeToolbar();
  if (ext_bar_panel) {
    ext_bar_panel->SetVisible(ext_bar_open && chrome_toolbar != nullptr);
    if (chrome_toolbar) chrome_toolbar->SetVisible(ext_bar_open);
  }
}

void QiWindow::RelayoutAll() {
  if (!window || !alive) return;
  for (CefRefPtr<CefView> v : std::initializer_list<CefRefPtr<CefView>>{
           gutter_panel, ext_bar_panel, primary_stack, split_divider, split_stack,
           page_area, main_col, agent_view, content_area, root_panel,
           peek_bar_view, peek_page_view, peek_panel}) {
    if (v) v->InvalidateLayout();
  }
  window->Layout();
  if (root_panel) root_panel->Layout();
  if (content_area) content_area->Layout();
  if (main_col) main_col->Layout();
  if (ext_bar_panel && ext_bar_panel->IsVisible()) ext_bar_panel->Layout();
  if (page_area) page_area->Layout();
  if (primary_stack) primary_stack->Layout();
  if (split_stack && split_stack->IsVisible()) split_stack->Layout();
  if (peek_panel && peek_open) peek_panel->Layout();
}

void QiWindow::SyncLayout() {
  if (!window || !alive) return;
  CefRect client = window->GetClientAreaBoundsInScreen();
  int W = client.width > 0 ? client.width : 1360;
  int H = client.height > 0 ? client.height : 860;

  int side_w = (sidebar_mode == "icons" && !sidebar_peeking) ? 56 : sidebar_width;
  side_w = std::clamp(side_w, 56, std::max(200, W / 2));

  bool show_side = sidebar_pinned || sidebar_peeking;
  int gutter_w = (sidebar_pinned && !sidebar_peeking) ? side_w : 0;
  int cw = std::max(320, W - gutter_w);

  if (gutter_del && gutter_panel) {
    gutter_del->SetSize(std::max(1, gutter_w), H);
    gutter_panel->SetVisible(gutter_w > 0);
  }

  if (side_overlay && side_overlay->IsValid()) {
    if (sidebar_peeking && !sidebar_pinned) {
      int pad = 8;
      side_overlay->SetBounds({pad, pad, side_w, std::max(120, H - pad * 2)});
    } else {
      side_overlay->SetBounds({0, 0, side_w, H});
    }
    side_overlay->SetVisible(show_side);
  }

  if (edge_overlay && edge_overlay->IsValid()) {
    edge_overlay->SetBounds({0, 0, 6, H});
    edge_overlay->SetVisible(!show_side);
  }

  if (peek_overlay && peek_overlay->IsValid()) {
    int pw = std::min(1100, std::max(420, static_cast<int>(cw * 0.86)));
    int ph = std::min(840, std::max(340, static_cast<int>(H * 0.84)));
    int px = gutter_w + (cw - pw) / 2;
    int py = (H - ph) / 2;
    peek_overlay->SetBounds({std::max(12, px), std::max(12, py), pw, ph});
    peek_overlay->SetVisible(peek_open);
  }

  if (find_overlay && find_overlay->IsValid()) {
    int fw = std::min(348, std::max(220, cw - 32));
    find_overlay->SetBounds({W - fw - 16, 14, fw, 46});
    find_overlay->SetVisible(find_open);
  }

  if (palette_overlay && palette_overlay->IsValid()) {
    int pw = std::min(680, std::max(380, cw - 64));
    int ph = std::min(460, std::max(220, H - 80));
    int px = gutter_w + (cw - pw) / 2;
    int py = std::max(28, static_cast<int>(H * 0.14));
    palette_overlay->SetBounds({std::max(12, px), py, pw, ph});
    palette_overlay->SetVisible(palette_open);
  }

  RelayoutAll();
}

CefRefPtr<CefBrowserView> QiWindow::EnsureViewForTab(TabModel& tab) {
  if (tab.id == chrome_tab_id && chrome_view) {
    tab.sleeping = false;
    return chrome_view;
  }
  auto it = alloy_views.find(tab.id);
  if (it != alloy_views.end() && it->second) {
    tab.sleeping = false;
    return it->second;
  }
  // If chrome_view is currently idle (no tab assigned) or URL needs Chrome UI (Web Store / chrome://extensions),
  // assign chrome_view!
  if (chrome_tab_id.empty() && chrome_view) {
    chrome_tab_id = tab.id;
    tab.sleeping = false;
    if (auto b = chrome_view->GetBrowser(); b && b->GetMainFrame()) {
      b->GetMainFrame()->LoadURL(tab.url);
    }
    return chrome_view;
  }

  CefBrowserSettings bs;
  bs.background_color = CurrentTheme().Argb("background", 0xFF1E1E2Eu);
  bool is_qi_page = tab.url.rfind("qi://", 0) == 0;
  auto view = CefBrowserView::CreateBrowserView(
      is_qi_page ? UiClient() : PageClient(),
      tab.url,
      bs,
      is_qi_page ? UiExtraInfo() : nullptr,
      ContextForTab(tab),
      new SizedBrowserViewDelegate());
  alloy_views[tab.id] = view;
  tab.sleeping = false;
  primary_stack->AddChildView(view);
  return view;
}

void QiWindow::SyncViews() {
  if (!alive || !primary_stack || !primary_layout) return;

  const std::string active_id = ws.ActiveTabId();
  const std::string split_id = ws.SplitTabId();

  if (auto* t = ws.FindTab(active_id)) EnsureViewForTab(*t);
  if (!split_id.empty()) {
    if (auto* st = ws.FindTab(split_id)) EnsureViewForTab(*st);
  }

  bool chrome_is_active = (!active_id.empty() && active_id == chrome_tab_id);

  if (chrome_view) {
    chrome_view->SetVisible(chrome_is_active);
    primary_layout->SetFlexForView(chrome_view, chrome_is_active ? 1 : 0);
    ApplyChromeToolbarVisibility();
  }

  // Position all Alloy tab views into primary_stack or split_stack
  bool has_split = false;
  for (auto& [tid, view] : alloy_views) {
    if (!view) continue;
    bool is_primary = (tid == active_id);
    bool is_split = (!split_id.empty() && tid == split_id && tid != active_id);

    auto parent = view->GetParentView();
    if (is_split) {
      has_split = true;
      if (!parent || !parent->IsSame(split_stack)) {
        if (parent) {
          if (auto pp = parent->AsPanel()) pp->RemoveChildView(view);
        }
        split_stack->AddChildView(view);
      }
      view->SetVisible(true);
      split_layout->SetFlexForView(view, 1);
    } else {
      if (!parent || !parent->IsSame(primary_stack)) {
        if (parent) {
          if (auto pp = parent->AsPanel()) pp->RemoveChildView(view);
        }
        primary_stack->AddChildView(view);
      }
      view->SetVisible(is_primary);
      primary_layout->SetFlexForView(view, is_primary ? 1 : 0);
    }
  }

  // If split_tab is chrome_view, swap active & split so chrome_view stays safely in primary_stack!
  if (!split_id.empty() && split_id == chrome_tab_id && active_id != chrome_tab_id) {
    ws.SetActiveTab(split_id);
    ws.SetSplitTab(active_id);
    SyncViews();
    return;
  }

  if (split_divider) split_divider->SetVisible(has_split);
  split_stack->SetVisible(has_split);
  if (has_split) {
    int left_w = std::clamp(static_cast<int>(std::round(ws.SplitRatio() * 100.0)), 20, 80);
    page_area_layout->SetFlexForView(primary_stack, left_w);
    page_area_layout->SetFlexForView(split_divider, 0);
    page_area_layout->SetFlexForView(split_stack, 100 - left_w);
  } else {
    page_area_layout->SetFlexForView(primary_stack, 1);
    page_area_layout->SetFlexForView(split_divider, 0);
    page_area_layout->SetFlexForView(split_stack, 0);
    focused_pane = "primary";
  }

  if (chrome_view) chrome_view->SetPreferAccelerators(true);
  if (sidebar_view) sidebar_view->SetPreferAccelerators(true);
  if (peek_page_view) peek_page_view->SetPreferAccelerators(true);
  for (auto& [tid, v] : alloy_views) {
    if (v) v->SetPreferAccelerators(true);
  }
  // Update window title for Hyprland bar
  if (window) {
    std::string title = "Qi";
    if (auto* t = FocusedTab(); t && !t->title.empty()) {
      title = (t->title.rfind("qi://", 0) == 0) ? FriendlyQiTitle(t->url, "New Tab") : t->title;
    }
    std::string who = priv ? "Private" : ProfileLabel(ws.ActiveProfileDir());
    window->SetTitle(title + " · Qi (" + who + ")");
    RelayoutAll();
  }
}

void QiWindow::BroadcastState() {
  if (!alive) return;
  std::string payload = BuildBootstrapJson();
  SendUiEvent(sidebar_view, "state", payload);
  auto notify_if_qi = [&](CefRefPtr<CefBrowserView> view) {
    if (!view || !view->GetBrowser() || !view->GetBrowser()->GetMainFrame()) return;
    std::string u = view->GetBrowser()->GetMainFrame()->GetURL().ToString();
    if (u.rfind("qi://ui/", 0) == 0) SendUiEvent(view, "state", payload);
  };
  notify_if_qi(chrome_view);
  for (auto& [tid, view] : alloy_views) notify_if_qi(view);
}

void QiWindow::BroadcastTheme() {
  if (!alive) return;
  const OmarchyTheme& t = CurrentTheme();
  uint32_t bg = t.Argb("background", 0xFF1E1E2Eu);
  uint32_t bg_dark = t.Argb("dark_background", 0xFF161622u);
  if (window) window->SetBackgroundColor(bg);
  if (root_panel) root_panel->SetBackgroundColor(bg);
  if (gutter_panel) gutter_panel->SetBackgroundColor(bg_dark);
  if (content_area) content_area->SetBackgroundColor(bg);
  if (main_col) main_col->SetBackgroundColor(bg);
  if (ext_bar_panel) ext_bar_panel->SetBackgroundColor(bg_dark);
  if (page_area) page_area->SetBackgroundColor(bg);
  if (primary_stack) primary_stack->SetBackgroundColor(bg);
  if (split_divider) split_divider->SetBackgroundColor(t.Argb("selection", 0xFF45475Au));
  if (split_stack) split_stack->SetBackgroundColor(bg);
  if (peek_panel) peek_panel->SetBackgroundColor(t.Argb("accent", 0xFF89B4FAu));

  std::string json = t.ToJson();
  for (auto& v : {sidebar_view, palette_view, peek_bar_view, find_view, agent_view}) {
    SendUiEvent(v, "theme", json);
  }
  auto apply_page_or_qi = [&](CefRefPtr<CefBrowserView> view) {
    if (!view || !view->GetBrowser() || !view->GetBrowser()->GetMainFrame()) return;
    std::string u = view->GetBrowser()->GetMainFrame()->GetURL().ToString();
    if (u.rfind("qi://ui/", 0) == 0) SendUiEvent(view, "theme", json);
    else PushPageConfig(view->GetBrowser());
  };
  apply_page_or_qi(chrome_view);
  for (auto& [tid, view] : alloy_views) apply_page_or_qi(view);
  if (peek_page_view && peek_page_view->GetBrowser()) PushPageConfig(peek_page_view->GetBrowser());
}

void QiWindow::BroadcastDownloads() {
  if (!alive) return;
  std::string json = DownloadsJson();
  SendUiEvent(sidebar_view, "downloads", json);
  for (auto& [tid, view] : alloy_views) {
    if (!view || !view->GetBrowser() || !view->GetBrowser()->GetMainFrame()) continue;
    std::string u = view->GetBrowser()->GetMainFrame()->GetURL().ToString();
    if (u.rfind("qi://", 0) == 0) SendUiEvent(view, "downloads", json);
  }
}

void QiWindow::PushPageConfig(CefRefPtr<CefBrowser> b) {
  if (!b || !b->GetMainFrame()) return;
  std::string url = b->GetMainFrame()->GetURL().ToString();
  if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) return;
  std::string host = Blocker::ExtractHost(url);
  auto hidden = Blocker::Instance().HiddenSelectorsFor(host);
  const OmarchyTheme& t = CurrentTheme();
  const Config& cfg = CurrentConfig();

  std::ostringstream o;
  o << "{\"peekEnabled\":" << (cfg.peek_enabled ? "true" : "false")
    << ",\"linkPreviewCards\":" << (cfg.link_preview_cards ? "true" : "false")
    << ",\"theme\":{\"bg\":\"" << JsonEscape(t.Color("background"))
    << "\",\"bgDark\":\"" << JsonEscape(t.Color("dark_background"))
    << "\",\"fg\":\"" << JsonEscape(t.Color("foreground"))
    << "\",\"muted\":\"" << JsonEscape(t.Color("dark_foreground"))
    << "\",\"accent\":\"" << JsonEscape(t.Color("accent"))
    << "\",\"selection\":\"" << JsonEscape(t.Color("selection"))
    << "\",\"font\":\"" << JsonEscape(t.font)
    << "\",\"dark\":" << (t.dark ? "true" : "false") << "}"
    << ",\"hiddenSelectors\":[";
  for (size_t i = 0; i < hidden.size(); ++i) {
    if (i) o << ",";
    o << "\"" << JsonEscape(hidden[i]) << "\"";
  }
  o << "]}";
  SendPageCmd(b, "config", o.str());
}

void QiWindow::SelectTab(const std::string& tab_id, bool focus_page) {
  auto* tab = ws.FindTab(tab_id);
  if (!tab) return;
  if (tab_id == ws.SplitTabId()) {
    focused_pane = "split";
  } else {
    ws.SetActiveTab(tab_id);
    focused_pane = "primary";
  }
  SyncViews();
  BroadcastState();
  if (focus_page) {
    if (auto it = alloy_views.find(tab_id); it != alloy_views.end() && it->second) {
      it->second->RequestFocus();
    } else if (tab_id == chrome_tab_id && chrome_view) {
      chrome_view->RequestFocus();
    }
    if (auto b = BrowserForTab(tab_id); b && b->GetHost()) b->GetHost()->SetFocus(true);
  }
}

std::string QiWindow::OpenTab(const std::string& raw_url,
                              bool background,
                              bool pinned,
                              const std::string& folder_id,
                              const std::string& space_id) {
  std::string url = raw_url.empty() ? "qi://ui/newtab.html" : raw_url;
  std::string sp = space_id.empty() ? ws.ActiveSpaceId() : space_id;
  std::string title = (url == "qi://ui/newtab.html") ? "New Tab" : url;
  if (url.rfind("qi://ui/settings.html", 0) == 0) title = "Settings";
  else if (url.rfind("qi://ui/library.html", 0) == 0) title = "Library";
  else if (url.rfind("qi://ui/profiles.html", 0) == 0) title = "Chrome Profiles";

  // Chrome Web Store & chrome://extensions get the Chrome-style view so native
  // Web Store installs and extension controls work seamlessly!
  bool needs_chrome = (url.rfind("chrome://extensions", 0) == 0 ||
                       url.find("chromewebstore.google.com") != std::string::npos);

  TabModel& t = ws.AddTab(sp, url, title, pinned, folder_id);
  std::string tid = t.id;

  if (needs_chrome && chrome_view) {
    // If another tab currently owns chrome_view, materialize an Alloy view for it
    // if it's still open, and hand chrome_view to this Web Store / extensions tab!
    if (!chrome_tab_id.empty() && chrome_tab_id != tid) {
      if (auto* prev = ws.FindTab(chrome_tab_id)) {
        prev->sleeping = true;
      }
      chrome_tab_id.clear();
    }
    chrome_tab_id = tid;
    t.sleeping = false;
    if (auto b = chrome_view->GetBrowser(); b && b->GetMainFrame()) {
      b->GetMainFrame()->LoadURL(url);
    }
    if (url.find("chromewebstore.google.com") != std::string::npos) {
      ext_bar_open = true;
    }
  } else {
    EnsureViewForTab(t);
  }

  if (!background) {
    ws.SetActiveTab(tid);
    focused_pane = "primary";
  }
  SyncViews();
  BroadcastState();
  if (!background) {
    if (auto b = BrowserForTab(tid); b && b->GetHost()) {
      b->GetHost()->SetFocus(true);
    } else if (auto it = alloy_views.find(tid); it != alloy_views.end() && it->second) {
      it->second->RequestFocus();
    } else if (tid == chrome_tab_id && chrome_view) {
      chrome_view->RequestFocus();
    }
  }
  return tid;
}

void QiWindow::ReleaseAlloyView(const std::string& tab_id) {
  auto it = alloy_views.find(tab_id);
  if (it == alloy_views.end()) return;
  auto v = it->second;
  alloy_views.erase(it);
  if (!v) return;
  // CloseBrowser finishes on a later turn. The view has to stay in the window
  // until then, or Chrome CHECKs in GetWindowWidget.
  v->SetVisible(false);
  if (auto b = v->GetBrowser(); b && b->GetHost()) {
    pending_closed_views.push_back({b->GetIdentifier(), v});
    b->GetHost()->CloseBrowser(true);
  }
}

void QiWindow::ParkChromeIfOwned(const std::string& tab_id) {
  if (chrome_tab_id != tab_id) return;
  chrome_tab_id.clear();
  if (chrome_view && chrome_view->GetBrowser() && chrome_view->GetBrowser()->GetMainFrame()) {
    chrome_view->GetBrowser()->GetMainFrame()->LoadURL("about:blank");
  }
}

bool QiWindow::ClaimTabClose() {
  // One close per key press for every window. Repeats are delivered only after
  // the previous close returns, so the gap is the close itself. A shared stamp
  // covers a hold that reaches more than one window.
  static std::chrono::steady_clock::time_point last{};
  const auto now = std::chrono::steady_clock::now();
  if (last.time_since_epoch().count() != 0 && now - last < std::chrono::milliseconds(350)) {
    last = now;
    return false;
  }
  last = now;
  return true;
}

void QiWindow::CloseTab(const std::string& tab_id) {
  auto* tab = ws.FindTab(tab_id);
  if (!tab) return;
  struct StampClose {
    QiWindow* self;
    ~StampClose() { self->last_tab_close_ = std::chrono::steady_clock::now(); }
  } stamp{this};

  // Arc / Yab behavior: closing a pinned tab unloads (sleeps) it instead of deleting it!
  if (tab->pinned) {
    ReleaseAlloyView(tab_id);
    ParkChromeIfOwned(tab_id);
    tab->sleeping = true;
    // Switch to another tab in the space if active
    if (ws.ActiveTabId() == tab_id) {
      for (const auto& other : ws.Tabs()) {
        if (other.id != tab_id && other.space_id == tab->space_id && !other.sleeping) {
          ws.SetActiveTab(other.id);
          break;
        }
      }
    }
    SyncViews();
    BroadcastState();
    return;
  }

  std::string space_id = tab->space_id;
  if (tab->url.rfind("qi://", 0) != 0 && tab->url != "about:blank") {
    ws.PushClosedTab(tab->url, tab->title, tab->space_id);
  }

  // Alloy views: close the browser first, then drop the view.
  // The Chrome-style browser is never closed. Parking it on about:blank keeps
  // the window widget alive for the next tab.
  ReleaseAlloyView(tab_id);
  ParkChromeIfOwned(tab_id);

  bool was_active = (ws.ActiveTabId() == tab_id);
  ws.RemoveTab(tab_id, true);

  // Pick next tab in same space, or open a clean New Tab if space is empty
  if (was_active || ws.ActiveTabId().empty()) {
    std::string next_id;
    for (auto rit = ws.Tabs().rbegin(); rit != ws.Tabs().rend(); ++rit) {
      if (rit->space_id == space_id) {
        next_id = rit->id;
        break;
      }
    }
    if (next_id.empty()) {
      OpenTab("qi://ui/newtab.html", false, false, "", space_id);
      return;
    }
    ws.SetActiveTab(next_id);
  }
  SyncViews();
  BroadcastState();
}

void QiWindow::NavigateTab(const std::string& tab_id, const std::string& raw_url) {
  std::string url = NormalizeInputToUrl(raw_url, CurrentConfig());
  auto* tab = ws.FindTab(tab_id);
  if (!tab) {
    OpenTab(url, false);
    return;
  }

  // If navigating from a regular web page to qi:// or vice versa on an Alloy view,
  // recreate the view so UiClient vs PageClient security boundary is strictly maintained!
  bool want_ui = (url.rfind("qi://", 0) == 0);
  bool was_ui = (tab->url.rfind("qi://", 0) == 0);
  bool needs_chrome = (url.rfind("chrome://extensions", 0) == 0 ||
                       url.find("chromewebstore.google.com") != std::string::npos);

  if (needs_chrome && tab_id != chrome_tab_id && chrome_view) {
    // Move this tab onto chrome_view so Web Store installs work natively
    ReleaseAlloyView(tab_id);
    if (!chrome_tab_id.empty()) {
      if (auto* prev = ws.FindTab(chrome_tab_id)) prev->sleeping = true;
    }
    chrome_tab_id = tab_id;
    tab->url = url;
    tab->sleeping = false;
    if (url.find("chromewebstore.google.com") != std::string::npos) ext_bar_open = true;
    if (auto b = chrome_view->GetBrowser(); b && b->GetMainFrame()) b->GetMainFrame()->LoadURL(url);
    SyncViews();
    BroadcastState();
    return;
  }

  if (want_ui != was_ui && tab_id != chrome_tab_id) {
    ReleaseAlloyView(tab_id);
    tab->url = url;
    EnsureViewForTab(*tab);
    SyncViews();
    BroadcastState();
    return;
  }

  tab->url = url;
  tab->blocked_count = 0;
  EnsureViewForTab(*tab);
  if (auto b = BrowserForTab(tab_id); b && b->GetMainFrame()) {
    b->GetMainFrame()->LoadURL(url);
  }
  ws.Save();
  SyncViews();
  BroadcastState();
}

void QiWindow::ToggleSplit(const std::string& other_tab_id) {
  if (!other_tab_id.empty()) {
    if (ws.SplitTabId() == other_tab_id) {
      ws.SetSplitTab("");
    } else if (other_tab_id != ws.ActiveTabId()) {
      ws.SetSplitTab(other_tab_id);
    }
  } else {
    if (!ws.SplitTabId().empty()) {
      ws.SetSplitTab("");
    } else {
      // Pick the next tab in the current Space
      std::string pick;
      for (const auto& t : ws.Tabs()) {
        if (t.space_id == ws.ActiveSpaceId() && t.id != ws.ActiveTabId()) {
          pick = t.id;
          break;
        }
      }
      if (pick.empty()) {
        pick = OpenTab("qi://ui/newtab.html", true);
      }
      ws.SetSplitTab(pick);
    }
  }
  SyncViews();
  BroadcastState();
}

void QiWindow::SelectSpace(const std::string& space_id) {
  if (!ws.SetActiveSpace(space_id)) return;
  ws.SetSplitTab("");
  // Find most recently active tab in that space
  std::string best;
  int64_t best_ts = -1;
  for (const auto& t : ws.Tabs()) {
    if (t.space_id == space_id && t.last_active >= best_ts) {
      best_ts = t.last_active;
      best = t.id;
    }
  }
  if (best.empty()) {
    OpenTab("qi://ui/newtab.html", false, false, "", space_id);
    return;
  }
  SelectTab(best, true);
}

void QiWindow::OpenPalette(const std::string& mode) {
  palette_open = true;
  palette_mode = mode;
  SyncLayout();
  std::string current_url;
  if (auto* t = FocusedTab()) {
    if (t->url.rfind("qi://ui/newtab.html", 0) != 0) current_url = t->url;
  }
  std::ostringstream o;
  o << "{\"mode\":\"" << JsonEscape(mode)
    << "\",\"url\":\"" << JsonEscape(current_url)
    << "\",\"theme\":" << CurrentTheme().ToJson()
    << ",\"results\":" << BuildPaletteResultsJson("", mode) << "}";
  SendUiEvent(palette_view, "open", o.str());
  if (palette_view && palette_view->GetBrowser() && palette_view->GetBrowser()->GetHost()) {
    palette_view->GetBrowser()->GetHost()->SetFocus(true);
  }
}

void QiWindow::ClosePalette() {
  if (!palette_open) return;
  palette_open = false;
  SyncLayout();
  if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->SetFocus(true);
}

void QiWindow::OpenPeek(const std::string& url) {
  if (url.empty()) return;
  peek_open = true;
  peek_url = url;
  peek_title = Blocker::ExtractHost(url);
  peek_loading = true;
  peek_can_back = false;
  peek_can_fwd = false;
  if (peek_page_view && peek_page_view->GetBrowser() && peek_page_view->GetBrowser()->GetMainFrame()) {
    peek_page_view->GetBrowser()->GetMainFrame()->LoadURL(url);
  }
  SyncLayout();
  SendUiEvent(peek_bar_view, "peek", BuildPeekStateJson());
  if (peek_page_view && peek_page_view->GetBrowser() && peek_page_view->GetBrowser()->GetHost()) {
    peek_page_view->GetBrowser()->GetHost()->SetFocus(true);
  }
}

void QiWindow::ClosePeek() {
  if (!peek_open) return;
  peek_open = false;
  peek_url.clear();
  if (peek_page_view && peek_page_view->GetBrowser() && peek_page_view->GetBrowser()->GetMainFrame()) {
    peek_page_view->GetBrowser()->GetMainFrame()->LoadURL("about:blank");
  }
  SyncLayout();
  if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->SetFocus(true);
}

void QiWindow::OpenFind() {
  find_open = true;
  SyncLayout();
  SendUiEvent(find_view, "open", "{}");
  if (find_view && find_view->GetBrowser() && find_view->GetBrowser()->GetHost()) {
    find_view->GetBrowser()->GetHost()->SetFocus(true);
  }
}

void QiWindow::CloseFind() {
  if (!find_open) return;
  find_open = false;
  find_query.clear();
  if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
    b->GetHost()->StopFinding(true);
    b->GetHost()->SetFocus(true);
  }
  SyncLayout();
}

void QiWindow::FindStep(bool forward) {
  if (find_query.empty()) {
    OpenFind();
    return;
  }
  if (!find_open) {
    find_open = true;
    SyncLayout();
  }
  if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
    b->GetHost()->Find(find_query, forward, false, true);
  }
}

void QiWindow::CycleSpaceTab(int delta) {
  // Match top-to-bottom visual sidebar order: pinned tabs first, then Today's tabs.
  std::vector<std::string> sp_tabs;
  for (const auto& t : ws.Tabs()) {
    if (t.space_id == ws.ActiveSpaceId() && t.pinned) sp_tabs.push_back(t.id);
  }
  for (const auto& t : ws.Tabs()) {
    if (t.space_id == ws.ActiveSpaceId() && !t.pinned) sp_tabs.push_back(t.id);
  }
  if (sp_tabs.size() <= 1) return;
  size_t cur = 0;
  for (size_t i = 0; i < sp_tabs.size(); ++i) {
    if (sp_tabs[i] == ws.ActiveTabId()) cur = i;
  }
  size_t n = sp_tabs.size();
  size_t next = (cur + n + static_cast<size_t>((delta % static_cast<int>(n)) + static_cast<int>(n))) % n;
  SelectTab(sp_tabs[next], true);
}

void QiWindow::SelectSpaceTabByNumber(int num) {
  if (num < 1 || num > 9) return;
  std::vector<std::string> sp_tabs;
  for (const auto& t : ws.Tabs()) {
    if (t.space_id == ws.ActiveSpaceId() && t.pinned) sp_tabs.push_back(t.id);
  }
  for (const auto& t : ws.Tabs()) {
    if (t.space_id == ws.ActiveSpaceId() && !t.pinned) sp_tabs.push_back(t.id);
  }
  if (sp_tabs.empty()) return;
  size_t idx = (num == 9) ? sp_tabs.size() - 1 : static_cast<size_t>(num - 1);
  if (idx < sp_tabs.size()) SelectTab(sp_tabs[idx], true);
}

void QiWindow::DuplicateFocusedTab() {
  if (auto* t = FocusedTab()) OpenTab(t->url);
}

void QiWindow::ToggleFavoriteFocusedTab() {
  auto* t = FocusedTab();
  if (!t || t->url.empty() || t->url.rfind("qi://", 0) == 0) return;
  for (const auto& f : ws.Favorites()) {
    if (f.url == t->url) {
      ws.RemoveFavorite(f.id);
      BroadcastState();
      return;
    }
  }
  ws.AddFavorite(t->url, t->title.empty() ? t->url : t->title, t->favicon);
  BroadcastState();
}

void QiWindow::CopyFocusedUrl(bool as_markdown) {
  auto* t = FocusedTab();
  if (!t || t->url.empty()) return;
  if (as_markdown) {
    std::string label = t->title.empty() ? t->url : t->title;
    CopyToClipboard("[" + label + "](" + t->url + ")");
  } else {
    CopyToClipboard(t->url);
  }
}

void QiWindow::ToggleExtBar(int force_state) {
  bool next = (force_state < 0) ? !ext_bar_open : (force_state != 0);
  ext_bar_open = next;
  SyncViews();
  BroadcastState();
}

void QiWindow::ToggleAgent(int force_state) {
  bool next = (force_state < 0) ? !agent_open : (force_state != 0);
  agent_open = next;
  if (agent_view) {
    agent_view->SetVisible(agent_open);
    if (content_layout) content_layout->SetFlexForView(agent_view, 0);
  }
  SyncLayout();
  BroadcastState();
  if (agent_open && agent_view && agent_view->GetBrowser() && agent_view->GetBrowser()->GetHost()) {
    Acp().EnsureConnected(CurrentConfig());
    SendUiEvent(agent_view, "opened", BuildBootstrapJson());
    SendUiEvent(agent_view, "agent.acp.state", Acp().SnapshotJson());
    agent_view->GetBrowser()->GetHost()->SetFocus(true);
  }
}

void QiWindow::SetSidebarMode(const std::string& mode, bool pinned) {
  sidebar_mode = mode;
  sidebar_pinned = pinned;
  sidebar_peeking = false;
  Config cfg = CurrentConfig();
  cfg.sidebar_mode = mode;
  cfg.sidebar_pinned = pinned;
  UpdateConfig(cfg);
  SyncLayout();
  BroadcastState();
}

void QiWindow::SetSidebarPeek(bool open) {
  if (sidebar_pinned) return;
  if (sidebar_peeking == open) return;
  sidebar_peeking = open;
  SyncLayout();
  BroadcastState();
}

void QiWindow::CycleSidebar() {
  if (!sidebar_pinned || sidebar_mode == "hidden") {
    SetSidebarMode("full", true);
  } else if (sidebar_mode == "full") {
    SetSidebarMode("icons", true);
  } else {
    SetSidebarMode("hidden", false);
  }
}

void QiWindow::ToggleSidebarPin() {
  if (sidebar_pinned) {
    SetSidebarMode("hidden", false);
  } else {
    SetSidebarMode("full", true);
  }
}

void QiWindow::ReopenLastClosed() {
  ClosedTab item;
  if (!ws.PopClosedTab(&item)) return;
  OpenTab(item.url, false, false, "", item.space_id);
}

std::string QiWindow::BuildPeekStateJson() {
  std::ostringstream o;
  o << "{\"open\":" << (peek_open ? "true" : "false")
    << ",\"url\":\"" << JsonEscape(peek_url)
    << "\",\"title\":\"" << JsonEscape(peek_title)
    << "\",\"host\":\"" << JsonEscape(Blocker::ExtractHost(peek_url))
    << "\",\"loading\":" << (peek_loading ? "true" : "false")
    << ",\"can_back\":" << (peek_can_back ? "true" : "false")
    << ",\"can_fwd\":" << (peek_can_fwd ? "true" : "false")
    << ",\"profile\":\"" << JsonEscape(ws.ActiveProfileDir()) << "\"}";
  return o.str();
}

struct CachedRootStatus {
  std::string keyring_status;
  bool portal_isolated = false;
  bool force_snapshot = false;
  std::string force_snapshot_reason;
  std::chrono::steady_clock::time_point updated_at{};
  bool valid = false;
};

std::map<std::string, CachedRootStatus>& RootStatusCache() {
  static std::map<std::string, CachedRootStatus> cache;
  return cache;
}

std::string QiWindow::BuildProfilesJson(bool refresh_inactive) {
  std::ostringstream o;
  o << "{\"active_root\":\"" << JsonEscape(ActiveRoot().id)
    << "\",\"active_root_label\":\"" << JsonEscape(ActiveRoot().label)
    << "\",\"active_data_dir\":\"" << JsonEscape(ActiveDataDir())
    << "\",\"active_profile\":\"" << JsonEscape(ws.ActiveProfileDir())
    << "\",\"snapshot\":" << (IsSnapshotMode() ? "true" : "false")
    << ",\"snapshot_reason\":\"" << JsonEscape(SnapshotReason())
    << "\",\"roots\":[";
  auto roots = KnownRoots();
  bool has_active = false;
  for (auto& r : roots)
    if (r.id == ActiveRoot().id && r.dir == ActiveRoot().dir) has_active = true;
  if (!has_active && !ActiveRoot().dir.empty()) roots.push_back(ActiveRoot());

  const char* desk_env = std::getenv("XDG_CURRENT_DESKTOP");
  const std::string desktop = desk_env ? desk_env : "";
  const auto now = std::chrono::steady_clock::now();
  auto& status_cache = RootStatusCache();

  for (size_t ri = 0; ri < roots.size(); ++ri) {
    if (ri) o << ",";
    const auto& r = roots[ri];
    bool is_act = (r.id == ActiveRoot().id && r.dir == ActiveRoot().dir);
    std::string holder = (is_act && IsSnapshotMode()) ? "" : LiveLockHolder(r.dir);
    auto profs = ProfilesIn(r);
    std::string keyring_status;
    bool portal_isolated = IsFlatpakOrSnapPath(r.dir);
    bool force_snapshot = !holder.empty() || portal_isolated;
    std::string force_snapshot_reason = !holder.empty() ? ("In use by " + holder) : "";

    if (is_act) {
      const auto& dec = CurrentLaunchDecision();
      keyring_status = dec.keyring_status;
      if (keyring_status == "portal-isolated") portal_isolated = true;
      if (dec.force_snapshot) {
        force_snapshot = true;
        if (force_snapshot_reason.empty()) force_snapshot_reason = dec.force_snapshot_reason;
      }
    } else if (r.id != "qi") {
      auto& entry = status_cache[r.dir];
      const bool stale =
          !entry.valid || (now - entry.updated_at) > std::chrono::seconds(30);
      if (refresh_inactive && stale) {
        if (IsFlatpakOrSnapPath(r.dir)) {
          entry.keyring_status = "sandboxed (snapshot only)";
          entry.portal_isolated = true;
          entry.force_snapshot = true;
          entry.force_snapshot_reason =
              r.label + " is a sandboxed Flatpak/Snap profile; opening a safe snapshot";
        } else {
          const std::string probe_prof = profs.empty() ? "Default" : profs.front().dir;
          ProfileCryptoInfo crypto = InspectProfileCrypto(r.dir, probe_prof, CHROME_VERSION_MAJOR);
          if (!crypto.has_v11 && !crypto.is_portal_isolated() && !crypto.schema_too_new) {
            int extra_checked = 0;
            for (const auto& p : profs) {
              if (p.dir == probe_prof) continue;
              if (++extra_checked > 3) break;
              ProfileCryptoInfo ex = InspectProfileCrypto(r.dir, p.dir, CHROME_VERSION_MAJOR);
              crypto.has_v11 = crypto.has_v11 || ex.has_v11;
              crypto.has_v10 = crypto.has_v10 || ex.has_v10;
              crypto.has_portal_prefix = crypto.has_portal_prefix || ex.has_portal_prefix;
              crypto.has_portal_token = crypto.has_portal_token || ex.has_portal_token;
              crypto.schema_too_new = crypto.schema_too_new || ex.schema_too_new;
              crypto.unknown = crypto.unknown || ex.unknown;
              if (crypto.has_v11 || crypto.is_portal_isolated() || crypto.schema_too_new) break;
            }
          }
          KeyringIdentity kid = KeyringIdentityForRoot(r.id, r.dir, "");
          std::string fstore = ExtractPasswordStoreFromFlagsFile(r.flags_file);
          KeyringProbeResult kprobe = ProbeKeyringStatus(kid.app_name, 200);
          LaunchDecision dec = DecideProfileLaunch(
              r.id, r.label, r.dir, "", fstore, "", desktop, crypto, kprobe, false);
          entry.keyring_status = dec.keyring_status;
          entry.portal_isolated = crypto.is_portal_isolated();
          entry.force_snapshot = dec.force_snapshot;
          entry.force_snapshot_reason = dec.force_snapshot_reason;
        }
        entry.updated_at = now;
        entry.valid = true;
      }
      if (entry.valid) {
        keyring_status = entry.keyring_status;
        portal_isolated = entry.portal_isolated;
        if (entry.force_snapshot) {
          force_snapshot = true;
          if (force_snapshot_reason.empty()) force_snapshot_reason = entry.force_snapshot_reason;
        }
      }
    }
    o << "{\"id\":\"" << JsonEscape(r.id)
      << "\",\"label\":\"" << JsonEscape(r.label)
      << "\",\"dir\":\"" << JsonEscape(r.dir)
      << "\",\"active\":" << (is_act ? "true" : "false")
      << ",\"lock_holder\":\"" << JsonEscape(holder)
      << "\",\"keyring_status\":\"" << JsonEscape(keyring_status)
      << "\",\"portal_isolated\":" << (portal_isolated ? "true" : "false")
      << ",\"force_snapshot\":" << (force_snapshot ? "true" : "false")
      << ",\"force_snapshot_reason\":\"" << JsonEscape(force_snapshot_reason)
      << "\",\"profiles\":[";
    for (size_t pi = 0; pi < profs.size(); ++pi) {
      if (pi) o << ",";
      const auto& p = profs[pi];
      char color_buf[16] = "";
      if (p.color) std::snprintf(color_buf, sizeof(color_buf), "#%06x", p.color & 0xFFFFFFu);
      o << "{\"dir\":\"" << JsonEscape(p.dir)
        << "\",\"name\":\"" << JsonEscape(p.name)
        << "\",\"gaia_name\":\"" << JsonEscape(p.gaia_name)
        << "\",\"has_picture\":" << (p.picture.empty() ? "false" : "true")
        << ",\"color\":\"" << color_buf << "\"}";
    }
    o << "]}";
  }
  o << "]}";
  return o.str();
}

std::string QiWindow::BuildBootstrapJson() {
  std::string prof = ws.ActiveProfileDir();
  std::string host;
  int blocked = 0;
  std::vector<std::string> hidden;
  bool site_allowed = false;
  if (auto* t = FocusedTab()) {
    host = Blocker::ExtractHost(t->url);
    blocked = t->blocked_count;
    hidden = Blocker::Instance().HiddenSelectorsFor(host);
    site_allowed = Blocker::Instance().IsSiteAllowed(host);
  }
  std::ostringstream o;
  o << "{"
    << "\"theme\":" << CurrentTheme().ToJson() << ","
    << "\"config\":" << CurrentConfig().ToJson() << ","
    << "\"workspace\":" << ws.ToJson() << ","
    << "\"sidebar\":{\"pinned\":" << (sidebar_pinned ? "true" : "false")
    << ",\"mode\":\"" << JsonEscape(sidebar_mode)
    << "\",\"width\":" << sidebar_width
    << ",\"peeking\":" << (sidebar_peeking ? "true" : "false") << "},"
    << "\"ext_bar_open\":" << (ext_bar_open ? "true" : "false") << ","
    << "\"agent_open\":" << (agent_open ? "true" : "false") << ","
    << "\"private\":" << (priv ? "true" : "false") << ","
    << "\"focused_pane\":\"" << focused_pane << "\","
    << "\"hover_url\":\"" << JsonEscape(hover_status_url) << "\","
    << "\"profiles\":" << BuildProfilesJson() << ","
    << "\"extensions\":" << ChromeExtensionsJson(prof) << ","
    << "\"downloads\":" << DownloadsJson() << ","
    << "\"site\":{\"host\":\"" << JsonEscape(host)
    << "\",\"blocked\":" << blocked
    << ",\"allowed\":" << (site_allowed ? "true" : "false")
    << ",\"hidden_count\":" << hidden.size() << "},"
    << "\"hidden_all\":" << Blocker::Instance().HiddenAllJson() << ","
    << "\"acp\":" << Acp().SnapshotJson()
    << "}";
  return o.str();
}

std::string QiWindow::BuildPaletteResultsJson(const std::string& raw_query,
                                              const std::string& mode) {
  std::string q = raw_query;
  bool force_actions = (mode == "actions");
  if (!q.empty() && q[0] == '>') {
    force_actions = true;
    q.erase(0, 1);
    while (!q.empty() && q.front() == ' ') q.erase(0, 1);
  }

  struct Row {
    std::string kind;   // "tab", "action", "bookmark", "history", "favorite", "url", "search"
    std::string id;
    std::string title;
    std::string subtitle;
    std::string url;
    std::string shortcut;
    std::string badge;
    int score = 0;
  };
  std::vector<Row> rows;

  struct ActionDef {
    const char* id;
    const char* title;
    const char* keys;
    const char* aliases;
  };
  static const ActionDef kActions[] = {
      {"new-tab", "New Tab", "Super+T", "open tab"},
      {"toggle-sidebar", "Toggle Sidebar", "Super+S", "sidebar hide pin"},
      {"cycle-sidebar", "Cycle Sidebar (Full / Icons / Hidden)", "Super+Shift+B", "compact rail"},
      {"toggle-ext-bar", "Toggle Chrome Extensions Bar (LastPass)", "Ctrl+Shift+E", "extensions lastpass toolbar"},
      {"split-toggle", "Toggle Split View", "Ctrl+Alt+S", "side by side"},
      {"toggle-reader", "Toggle Reading Mode", "Ctrl+Alt+R", "reader article"},
      {"start-zap", "Hide Element on Page (Boost Zap)", "Ctrl+Shift+H", "zap block hide"},
      {"toggle-agent", "Toggle AI Agent Panel", "Ctrl+Shift+A", "ai chat assistant acp harness model"},
      {"open-agent-settings", "Configure AI Agent (ACP)", "", "ai agent acp harness model effort settings"},
      {"pin-tab", "Pin / Unpin Current Tab", "Super+Shift+D", "pin tab"},
      {"toggle-favorite", "Add / Remove Favorite", "Super+D", "bookmark star favorite"},
      {"mute-tab", "Mute / Unmute Current Tab", "Super+M", "audio sound"},
      {"duplicate-tab", "Duplicate Current Tab", "Ctrl+D", "clone tab"},
      {"reopen-tab", "Reopen Closed Tab", "Super+Shift+T", "undo close"},
      {"clear-today", "Clear Today's Tabs to Archive", "", "archive clean"},
      {"copy-url", "Copy Current URL", "Super+Shift+C", "clipboard link"},
      {"copy-url-markdown", "Copy URL as Markdown", "Super+Alt+Shift+C", "clipboard markdown link"},
      {"open-extensions", "Manage Chrome Extensions", "Ctrl+Shift+X", "chrome://extensions"},
      {"open-webstore", "Open Chrome Web Store", "", "install extensions"},
      {"open-profiles", "Switch Chrome Profile", "Ctrl+Shift+M", "profiles account"},
      {"open-settings", "Open Settings", "Ctrl+,", "preferences config"},
      {"open-history", "Open History", "Super+H", "library"},
      {"open-bookmarks", "Open Bookmarks", "Ctrl+Alt+B", "library"},
      {"open-downloads", "Open Downloads", "Super+Shift+E", "library files"},
      {"open-archive", "Open Archived Tabs", "Ctrl+Alt+A", "library archive"},
      {"find-in-page", "Find in Page", "Super+F", "search text"},
      {"find-next", "Find Next Match", "Super+J", "search next"},
      {"find-prev", "Find Previous Match", "Super+K", "search previous"},
      {"devtools", "Toggle Developer Tools", "Super+Shift+I", "inspect console"},
      {"new-window", "New Window", "Super+N", "window"},
      {"private-window", "New Private Window", "Super+Shift+N", "incognito"},
      {"close-window", "Close Window", "Super+Shift+W", "window close"},
      {"reload", "Reload Page", "Super+R", "refresh"},
      {"reload-hard", "Hard Reload (Bypass Cache)", "Super+Shift+R", "refresh"},
      {"fullscreen", "Toggle Fullscreen", "F11", "screen"},
      {"print", "Print Page", "Super+P", "pdf"},
      {"view-source", "View Page Source", "Super+Alt+J", "html"},
      {"quit", "Quit Qi", "Ctrl+Q", "exit close"},
  };

  auto add_actions = [&](int base_score) {
    for (const auto& a : kActions) {
      bool match = q.empty() || ContainsI(a.title, q) || ContainsI(a.id, q) || ContainsI(a.aliases, q);
      if (!match) continue;
      int sc = base_score;
      if (!q.empty() && Lower(a.title) == Lower(q)) sc += 500;
      else if (!q.empty() && Lower(a.title).rfind(Lower(q), 0) == 0) sc += 200;
      rows.push_back({"action", a.id, a.title, "", "", a.keys, "Action", sc});
    }
  };

  if (force_actions) {
    add_actions(1000);
  }

  // Open tabs (Arc-style: most recently used first, active tab deprioritized when empty)
  std::vector<TabModel> sorted_tabs = ws.Tabs();
  std::sort(sorted_tabs.begin(), sorted_tabs.end(),
            [](const TabModel& a, const TabModel& b) { return a.last_active > b.last_active; });

  int open_added = 0;
  for (const auto& t : sorted_tabs) {
    if (q.empty() && t.id == ws.ActiveTabId()) continue;
    if (!q.empty() && !ContainsI(t.title, q) && !ContainsI(t.url, q)) continue;
    if (q.empty() && !force_actions && open_added >= 5) break;
    std::string sp_name;
    if (auto* sp = ws.FindSpace(t.space_id)) sp_name = sp->name;
    int sc = force_actions ? 400 : 900;
    if (!q.empty() && Lower(t.title).rfind(Lower(q), 0) == 0) sc += 150;
    rows.push_back({"tab", t.id, t.title.empty() ? t.url : t.title,
                    sp_name + (t.url.rfind("qi://", 0) == 0 ? "" : " · " + Blocker::ExtractHost(t.url)),
                    t.url, "", "Switch to Tab", sc});
    ++open_added;
  }

  if (!force_actions) {
    // Direct URL or search row when user has typed something
    if (!q.empty()) {
      if (LooksLikeUrl(q)) {
        std::string target = NormalizeInputToUrl(q, CurrentConfig());
        rows.push_back({"url", "", target, "Open URL", target, "Enter", "Go", 1200});
      }
      rows.push_back({"search", "", "Search for \"" + q + "\"", CurrentConfig().search,
                      NormalizeInputToUrl(q, CurrentConfig()), "Enter", "Search",
                      LooksLikeUrl(q) ? 500 : 1100});
    }

    // Matching actions (exact match always ranks above history/search, per AGENTS.md!)
    if (!q.empty()) add_actions(750);

    // Chrome Bookmarks
    std::function<void(const std::vector<BookmarkEntry>&)> walk_bm =
        [&](const std::vector<BookmarkEntry>& list) {
          for (const auto& b : list) {
            if (b.is_folder) {
              walk_bm(b.children);
            } else if (!q.empty() && (ContainsI(b.title, q) || ContainsI(b.url, q))) {
              rows.push_back({"bookmark", b.id, b.title.empty() ? b.url : b.title,
                              b.folder + " · " + Blocker::ExtractHost(b.url), b.url, "", "Bookmark", 720});
            }
          }
        };
    walk_bm(ReadChromeBookmarks(ws.ActiveProfileDir()));

    // Chrome History
    if (!priv) {
      auto hist = QueryChromeHistory(ws.ActiveProfileDir(), q, q.empty() ? 6 : 12);
      for (const auto& h : hist) {
        if (h.url.rfind("qi://", 0) == 0) continue;
        rows.push_back({"history", "", h.title.empty() ? h.url : h.title,
                        Blocker::ExtractHost(h.url), h.url, "", "History",
                        q.empty() ? 300 : 650 + std::min(h.visit_count, 80)});
      }
    }
  }

  // Deduplicate by (kind+url+id) and sort by score descending
  std::stable_sort(rows.begin(), rows.end(),
                   [](const Row& a, const Row& b) { return a.score > b.score; });

  std::vector<Row> dedup;
  std::set<std::string> seen;
  for (auto& r : rows) {
    std::string key = (r.kind == "action") ? ("a:" + r.id)
                    : (r.kind == "tab")    ? ("t:" + r.id)
                    : (r.kind == "search") ? ("s:" + r.title)
                                           : ("u:" + r.url);
    if (seen.insert(key).second) dedup.push_back(std::move(r));
    if (dedup.size() >= (force_actions ? 20u : 10u)) break;
  }

  std::ostringstream o;
  o << "[";
  for (size_t i = 0; i < dedup.size(); ++i) {
    if (i) o << ",";
    const auto& r = dedup[i];
    o << "{\"kind\":\"" << JsonEscape(r.kind)
      << "\",\"id\":\"" << JsonEscape(r.id)
      << "\",\"title\":\"" << JsonEscape(r.title)
      << "\",\"subtitle\":\"" << JsonEscape(r.subtitle)
      << "\",\"url\":\"" << JsonEscape(r.url)
      << "\",\"shortcut\":\"" << JsonEscape(r.shortcut)
      << "\",\"badge\":\"" << JsonEscape(r.badge) << "\"}";
  }
  o << "]";
  return o.str();
}

void QiWindow::HandleUiRpc(CefRefPtr<CefBrowser> sender,
                           int call_id,
                           const std::string& method,
                           const std::string& params_json) {
  auto parsed = params_json.empty() ? nullptr : CefParseJSON(params_json, JSON_PARSER_RFC);
  CefRefPtr<CefDictionaryValue> p =
      (parsed && parsed->GetType() == VTYPE_DICTIONARY) ? parsed->GetDictionary() : CefDictionaryValue::Create();

  auto ok = [&](const std::string& json = "{\"ok\":true}") { SendUiReply(sender, call_id, true, json); };
  auto fail = [&](const std::string& err) { SendUiReply(sender, call_id, false, err); };

  if (method == "app.bootstrap") { ok(BuildBootstrapJson()); return; }
  if (method == "theme.get") { ok(CurrentTheme().ToJson()); return; }

  // ---- Tabs ----
  if (method == "tab.select") { SelectTab(p->GetString("id"), true); ok(); return; }
  if (method == "tab.create") {
    std::string raw_url = p->GetString("url");
    std::string url = raw_url.empty() ? "" : NormalizeInputToUrl(raw_url, CurrentConfig());
    std::string id = OpenTab(url, p->GetBool("background"),
                             p->GetBool("pinned"), p->GetString("folder_id"), p->GetString("space_id"));
    ok("{\"id\":\"" + JsonEscape(id) + "\"}");
    return;
  }
  if (method == "tab.close") {
    std::string id = p->GetString("id");
    if (id.empty()) id = ws.ActiveTabId();
    CloseTab(id);
    ok();
    return;
  }
  if (method == "tab.navigate") {
    std::string id = p->GetString("id");
    if (id.empty()) {
      if (auto* t = FocusedTab()) id = t->id;
    }
    NavigateTab(id, p->GetString("url"));
    ok();
    return;
  }
  if (method == "tab.reload") {
    if (auto b = FocusedPageBrowser()) {
      if (p->GetBool("hard")) b->ReloadIgnoreCache();
      else b->Reload();
    }
    ok();
    return;
  }
  if (method == "tab.stop") {
    if (auto b = FocusedPageBrowser()) b->StopLoad();
    ok();
    return;
  }
  if (method == "tab.back") {
    if (auto b = FocusedPageBrowser(); b && b->CanGoBack()) b->GoBack();
    ok();
    return;
  }
  if (method == "tab.forward") {
    if (auto b = FocusedPageBrowser(); b && b->CanGoForward()) b->GoForward();
    ok();
    return;
  }
  if (method == "tab.pin") {
    std::string id = p->GetString("id");
    if (id.empty()) id = ws.ActiveTabId();
    ws.TogglePinTab(id);
    BroadcastState();
    ok();
    return;
  }
  if (method == "tab.resetPinned") {
    std::string id = p->GetString("id");
    if (auto* t = ws.FindTab(id); t && !t->pinned_url.empty()) {
      NavigateTab(id, t->pinned_url);
    }
    ok();
    return;
  }
  if (method == "tab.mute") {
    std::string id = p->GetString("id");
    if (id.empty()) id = ws.ActiveTabId();
    if (auto* t = ws.FindTab(id)) {
      t->muted = !t->muted;
      if (auto b = BrowserForTab(id); b && b->GetHost()) b->GetHost()->SetAudioMuted(t->muted);
      BroadcastState();
    }
    ok();
    return;
  }
  if (method == "tab.duplicate") {
    std::string id = p->GetString("id");
    if (id.empty()) id = ws.ActiveTabId();
    if (auto* t = ws.FindTab(id)) OpenTab(t->url, false, false, "", t->space_id);
    ok();
    return;
  }
  if (method == "tab.move") {
    ws.MoveTab(p->GetString("id"), p->GetString("space_id"), p->GetString("folder_id"),
               p->GetBool("pinned"), p->HasKey("index") ? p->GetInt("index") : -1);
    BroadcastState();
    ok();
    return;
  }
  if (method == "tab.clearToday") {
    std::string sp = p->GetString("space_id");
    if (sp.empty()) sp = ws.ActiveSpaceId();
    ws.ClearTodayTabs(sp);
    SyncViews();
    BroadcastState();
    ok();
    return;
  }
  if (method == "tab.restoreArchived") {
    if (auto* t = ws.RestoreArchived(p->GetString("id"))) SelectTab(t->id, true);
    ok();
    return;
  }
  if (method == "tab.clearArchive") {
    ws.ClearArchive();
    BroadcastState();
    ok();
    return;
  }
  if (method == "tab.reopenClosed") { ReopenLastClosed(); ok(); return; }
  if (method == "tab.copyUrl") {
    std::string u = p->GetString("url");
    if (u.empty()) {
      if (auto* t = FocusedTab()) u = t->url;
    }
    if (!u.empty()) CopyToClipboard(u);
    ok();
    return;
  }
  if (method == "tab.devtools") {
    if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
      CefWindowInfo wi;
      CefBrowserSettings bs;
      b->GetHost()->ShowDevTools(wi, nullptr, bs, {});
    }
    ok();
    return;
  }
  if (method == "tab.zoom") {
    if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
      std::string dir = p->GetString("dir");
      double cur = b->GetHost()->GetZoomLevel();
      if (dir == "in") b->GetHost()->SetZoomLevel(std::min(5.0, cur + 0.5));
      else if (dir == "out") b->GetHost()->SetZoomLevel(std::max(-5.0, cur - 0.5));
      else b->GetHost()->SetZoomLevel(0.0);
    }
    ok();
    return;
  }
  if (method == "tab.print") {
    if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->Print();
    ok();
    return;
  }
  if (method == "tab.viewSource") {
    if (auto* t = FocusedTab(); t && t->url.rfind("http", 0) == 0) {
      OpenTab("view-source:" + t->url, false);
    }
    ok();
    return;
  }
  if (method == "tab.toggleReader") {
    if (auto b = FocusedPageBrowser()) SendPageCmd(b, "toggleReader", "{}");
    ok();
    return;
  }
  if (method == "tab.startZap") {
    if (auto b = FocusedPageBrowser()) SendPageCmd(b, "startZap", "{}");
    ok();
    return;
  }
  if (method == "tab.clearHidden") {
    std::string host = p->GetString("host");
    if (host.empty()) {
      if (auto* t = FocusedTab()) host = Blocker::ExtractHost(t->url);
    }
    if (!host.empty()) {
      Blocker::Instance().ClearHiddenSelectors(host);
      if (auto b = FocusedPageBrowser()) PushPageConfig(b);
      BroadcastState();
    }
    ok();
    return;
  }
  if (method == "tab.openInChromeHost") {
    std::string id = p->GetString("id");
    if (id.empty()) id = ws.ActiveTabId();
    if (auto* t = ws.FindTab(id)) {
      std::string url = t->url;
      if (chrome_tab_id != id && chrome_view) {
        ReleaseAlloyView(id);
        if (!chrome_tab_id.empty()) {
          if (auto* prev = ws.FindTab(chrome_tab_id)) prev->sleeping = true;
        }
        chrome_tab_id = id;
        t->sleeping = false;
        if (auto b = chrome_view->GetBrowser(); b && b->GetMainFrame()) b->GetMainFrame()->LoadURL(url);
        ext_bar_open = true;
        SyncViews();
        BroadcastState();
      }
    }
    ok();
    return;
  }

  // ---- Split View ----
  if (method == "split.toggle") { ToggleSplit(p->GetString("tab_id")); ok(); return; }
  if (method == "split.close") { ws.SetSplitTab(""); SyncViews(); BroadcastState(); ok(); return; }
  if (method == "split.resize") {
    ws.SetSplitRatio(p->GetDouble("ratio"));
    SyncViews();
    ok();
    return;
  }

  // ---- Spaces ----
  if (method == "space.select") { SelectSpace(p->GetString("id")); ok(); return; }
  if (method == "space.create") {
    auto& sp = ws.CreateSpace(p->GetString("name"), p->GetString("icon"),
                              p->GetString("color_key"), p->GetString("profile"));
    SelectSpace(sp.id);
    ok("{\"id\":\"" + JsonEscape(sp.id) + "\"}");
    return;
  }
  if (method == "space.update") {
    ws.UpdateSpace(p->GetString("id"), p->GetString("name"), p->GetString("icon"),
                   p->GetString("color_key"), p->GetString("profile"));
    BroadcastState();
    ok();
    return;
  }
  if (method == "space.delete") {
    ws.DeleteSpace(p->GetString("id"));
    SelectSpace(ws.ActiveSpaceId());
    ok();
    return;
  }

  // ---- Folders ----
  if (method == "folder.create") {
    std::string sp = p->GetString("space_id");
    if (sp.empty()) sp = ws.ActiveSpaceId();
    auto& f = ws.CreateFolder(sp, p->GetString("name"), p->GetString("parent_id"));
    BroadcastState();
    ok("{\"id\":\"" + JsonEscape(f.id) + "\"}");
    return;
  }
  if (method == "folder.rename") {
    ws.RenameFolder(p->GetString("id"), p->GetString("name"));
    BroadcastState();
    ok();
    return;
  }
  if (method == "folder.toggle") {
    ws.ToggleFolder(p->GetString("id"));
    BroadcastState();
    ok();
    return;
  }
  if (method == "folder.delete") {
    ws.DeleteFolder(p->GetString("id"));
    BroadcastState();
    ok();
    return;
  }

  // ---- Favorites ----
  if (method == "fav.add") {
    std::string url = p->GetString("url");
    std::string title = p->GetString("title");
    std::string fav = p->GetString("favicon");
    if (url.empty()) {
      if (auto* t = FocusedTab()) { url = t->url; title = t->title; fav = t->favicon; }
    }
    if (!url.empty() && url.rfind("qi://", 0) != 0) {
      ws.AddFavorite(url, title, fav);
      BroadcastState();
    }
    ok();
    return;
  }
  if (method == "fav.remove") { ws.RemoveFavorite(p->GetString("id")); BroadcastState(); ok(); return; }
  if (method == "fav.reorder") {
    ws.ReorderFavorite(p->GetString("id"), p->GetInt("index"));
    BroadcastState();
    ok();
    return;
  }
  if (method == "fav.open") {
    std::string url = p->GetString("url");
    // Switch to existing tab with matching URL in active space, else open new tab
    for (const auto& t : ws.Tabs()) {
      if (t.space_id == ws.ActiveSpaceId() && t.url == url) {
        SelectTab(t.id, true);
        ok();
        return;
      }
    }
    OpenTab(url, false);
    ok();
    return;
  }

  // ---- Sidebar ----
  if (method == "sidebar.setMode") {
    SetSidebarMode(p->GetString("mode"), p->GetBool("pinned"));
    ok();
    return;
  }
  if (method == "sidebar.togglePin") { ToggleSidebarPin(); ok(); return; }
  if (method == "sidebar.cycle") { CycleSidebar(); ok(); return; }
  if (method == "sidebar.peek") { SetSidebarPeek(p->GetBool("open")); ok(); return; }
  if (method == "sidebar.resize") {
    sidebar_width = std::clamp(p->GetInt("width"), 200, 420);
    Config cfg = CurrentConfig();
    cfg.sidebar_width = sidebar_width;
    UpdateConfig(cfg);
    SyncLayout();
    ok();
    return;
  }

  // ---- Command Palette ----
  if (method == "palette.open") { OpenPalette(p->GetString("mode").empty() ? "url" : p->GetString("mode").ToString()); ok(); return; }
  if (method == "palette.close") { ClosePalette(); ok(); return; }
  if (method == "palette.query") {
    ok(BuildPaletteResultsJson(p->GetString("query"), p->GetString("mode")));
    return;
  }
  if (method == "palette.execAction") {
    std::string a = p->GetString("id");
    ClosePalette();
    if (a == "new-tab") OpenTab("qi://ui/newtab.html");
    else if (a == "toggle-sidebar") ToggleSidebarPin();
    else if (a == "cycle-sidebar") CycleSidebar();
    else if (a == "toggle-ext-bar") ToggleExtBar();
    else if (a == "split-toggle") ToggleSplit();
    else if (a == "toggle-reader") { if (auto b = FocusedPageBrowser()) SendPageCmd(b, "toggleReader", "{}"); }
    else if (a == "start-zap") { if (auto b = FocusedPageBrowser()) SendPageCmd(b, "startZap", "{}"); }
    else if (a == "toggle-agent") ToggleAgent();
    else if (a == "open-agent-settings") OpenTab("qi://ui/settings.html#agent");
    else if (a == "pin-tab") { ws.TogglePinTab(ws.ActiveTabId()); BroadcastState(); }
    else if (a == "toggle-favorite") ToggleFavoriteFocusedTab();
    else if (a == "mute-tab") {
      if (auto* t = FocusedTab()) {
        t->muted = !t->muted;
        if (auto b = BrowserForTab(t->id); b && b->GetHost()) b->GetHost()->SetAudioMuted(t->muted);
        BroadcastState();
      }
    }
    else if (a == "duplicate-tab") DuplicateFocusedTab();
    else if (a == "reopen-tab") ReopenLastClosed();
    else if (a == "clear-today") { ws.ClearTodayTabs(ws.ActiveSpaceId()); SyncViews(); BroadcastState(); }
    else if (a == "copy-url") CopyFocusedUrl(false);
    else if (a == "copy-url-markdown") CopyFocusedUrl(true);
    else if (a == "open-extensions") OpenTab("chrome://extensions/");
    else if (a == "open-webstore") OpenTab("https://chromewebstore.google.com/");
    else if (a == "open-profiles") OpenTab("qi://ui/profiles.html");
    else if (a == "open-settings") OpenTab("qi://ui/settings.html");
    else if (a == "open-history") OpenTab("qi://ui/library.html#history");
    else if (a == "open-bookmarks") OpenTab("qi://ui/library.html#bookmarks");
    else if (a == "open-downloads") OpenTab("qi://ui/library.html#downloads");
    else if (a == "open-archive") OpenTab("qi://ui/library.html#archive");
    else if (a == "find-in-page") OpenFind();
    else if (a == "find-next") FindStep(true);
    else if (a == "find-prev") FindStep(false);
    else if (a == "devtools") {
      if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
        CefWindowInfo wi; CefBrowserSettings bs;
        b->GetHost()->ShowDevTools(wi, nullptr, bs, {});
      }
    }
    else if (a == "new-window") OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", priv, "", ws.ActiveSpaceId());
    else if (a == "private-window") OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", true);
    else if (a == "close-window") RequestUserClose();
    else if (a == "reload") { if (auto b = FocusedPageBrowser()) b->Reload(); }
    else if (a == "reload-hard") { if (auto b = FocusedPageBrowser()) b->ReloadIgnoreCache(); }
    else if (a == "fullscreen") { if (window) window->SetFullscreen(!window->IsFullscreen()); }
    else if (a == "print") { if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->Print(); }
    else if (a == "view-source") { if (auto* t = FocusedTab()) OpenTab("view-source:" + t->url); }
    else if (a == "quit") CloseAllWindows();
    ok();
    return;
  }

  // ---- Link Peek ----
  if (method == "peek.open") {
    std::string raw_url = p->GetString("url");
    if (!raw_url.empty()) OpenPeek(NormalizeInputToUrl(raw_url, CurrentConfig()));
    ok();
    return;
  }
  if (method == "peek.close") { ClosePeek(); ok(); return; }
  if (method == "peek.expandToTab") {
    std::string u = peek_url;
    ClosePeek();
    if (!u.empty()) OpenTab(u, false);
    ok();
    return;
  }
  if (method == "peek.openInSplit") {
    std::string u = peek_url;
    ClosePeek();
    if (!u.empty()) {
      std::string tid = OpenTab(u, true);
      ToggleSplit(tid);
    }
    ok();
    return;
  }
  if (method == "peek.back") {
    if (peek_page_view && peek_page_view->GetBrowser() && peek_page_view->GetBrowser()->CanGoBack())
      peek_page_view->GetBrowser()->GoBack();
    ok();
    return;
  }
  if (method == "peek.forward") {
    if (peek_page_view && peek_page_view->GetBrowser() && peek_page_view->GetBrowser()->CanGoForward())
      peek_page_view->GetBrowser()->GoForward();
    ok();
    return;
  }
  if (method == "peek.reload") {
    if (peek_page_view && peek_page_view->GetBrowser()) peek_page_view->GetBrowser()->Reload();
    ok();
    return;
  }
  if (method == "peek.copyUrl") {
    if (!peek_url.empty()) CopyToClipboard(peek_url);
    ok();
    return;
  }

  // ---- Find Bar ----
  if (method == "find.query") {
    std::string text = p->GetString("text");
    bool fwd = !p->HasKey("forward") || p->GetBool("forward");
    bool next = p->GetBool("next");
    find_query = text;
    if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
      if (text.empty()) b->GetHost()->StopFinding(true);
      else b->GetHost()->Find(text, fwd, false, next);
    }
    ok();
    return;
  }
  if (method == "find.close") { CloseFind(); ok(); return; }

  // ---- Extensions & Profiles ----
  if (method == "ext.toggleBar") {
    int state = p->HasKey("open") ? (p->GetBool("open") ? 1 : 0) : -1;
    ToggleExtBar(state);
    ok();
    return;
  }
  if (method == "ext.openManager") { OpenTab("chrome://extensions/"); ok(); return; }
  if (method == "ext.openWebStore") { OpenTab("https://chromewebstore.google.com/"); ok(); return; }
  if (method == "profile.list") { ok(BuildProfilesJson(true)); return; }
  if (method == "profile.openWindow") {
    std::string root_id = p->GetString("root");
    std::string dir = p->GetString("dir");
    std::string root_dir = p->GetString("root_dir");
    const bool same_root =
        root_id.empty() ||
        (root_id == ActiveRoot().id && (root_dir.empty() || root_dir == ActiveRoot().dir));
    if (same_root) {
      OpenNewWindow(dir, "qi://ui/newtab.html", false);
    } else {
      SpawnForRoot(root_id, dir, root_dir);
    }
    ok();
    return;
  }

  // ---- Library (History, Bookmarks, Downloads) ----
  if (method == "library.history") {
    auto hist = QueryChromeHistory(ws.ActiveProfileDir(), p->GetString("query"), 150);
    std::ostringstream o;
    o << "[";
    for (size_t i = 0; i < hist.size(); ++i) {
      if (i) o << ",";
      o << "{\"url\":\"" << JsonEscape(hist[i].url)
        << "\",\"title\":\"" << JsonEscape(hist[i].title)
        << "\",\"visits\":" << hist[i].visit_count
        << ",\"last_visit\":" << hist[i].last_visit << "}";
    }
    o << "]";
    ok(o.str());
    return;
  }
  if (method == "library.bookmarks") { ok(ChromeBookmarksJson(ws.ActiveProfileDir())); return; }
  if (method == "library.downloads") { ok(DownloadsJson()); return; }
  if (method == "download.open") { OpenExternalPath(p->GetString("path")); ok(); return; }
  if (method == "download.reveal") {
    fs::path fp(p->GetString("path").ToString());
    OpenExternalPath(fp.parent_path().string());
    ok();
    return;
  }

  // ---- Config & Blocker ----
  if (method == "config.update") {
    Config cfg = CurrentConfig();
    if (p->HasKey("search")) cfg.search = p->GetString("search");
    if (p->HasKey("sidebar_pinned")) cfg.sidebar_pinned = p->GetBool("sidebar_pinned");
    if (p->HasKey("sidebar_mode")) cfg.sidebar_mode = p->GetString("sidebar_mode");
    if (p->HasKey("sidebar_width")) cfg.sidebar_width = std::clamp(p->GetInt("sidebar_width"), 200, 420);
    if (p->HasKey("peek_enabled")) cfg.peek_enabled = p->GetBool("peek_enabled");
    if (p->HasKey("peek_external_from_pinned")) cfg.peek_external_from_pinned = p->GetBool("peek_external_from_pinned");
    if (p->HasKey("link_preview_cards")) cfg.link_preview_cards = p->GetBool("link_preview_cards");
    if (p->HasKey("archive_after_hours")) cfg.archive_after_hours = std::clamp(p->GetInt("archive_after_hours"), 0, 720);
    if (p->HasKey("blocker_enabled")) cfg.blocker_enabled = p->GetBool("blocker_enabled");
    if (p->HasKey("show_sidebar_extensions")) cfg.show_sidebar_extensions = p->GetBool("show_sidebar_extensions");
    bool acp_custom_changed = false;
    if (p->HasKey("agent_acp_harness")) cfg.agent_acp_harness = p->GetString("agent_acp_harness");
    if (p->HasKey("agent_acp_model")) cfg.agent_acp_model = p->GetString("agent_acp_model");
    if (p->HasKey("agent_acp_effort")) cfg.agent_acp_effort = p->GetString("agent_acp_effort");
    if (p->HasKey("agent_acp_custom_command")) {
      cfg.agent_acp_custom_command = p->GetString("agent_acp_custom_command");
      acp_custom_changed = true;
    }
    if (p->HasKey("agent_acp_custom_args")) {
      cfg.agent_acp_custom_args = p->GetString("agent_acp_custom_args");
      acp_custom_changed = true;
    }
    if (p->HasKey("agent_endpoint")) cfg.agent_endpoint = p->GetString("agent_endpoint");
    if (p->HasKey("agent_model")) cfg.agent_model = p->GetString("agent_model");
    if (p->HasKey("agent_api_key_env")) cfg.agent_api_key_env = p->GetString("agent_api_key_env");
    if (p->HasKey("agent_max_page_chars")) cfg.agent_max_page_chars = std::clamp(p->GetInt("agent_max_page_chars"), 1000, 100000);
    UpdateConfig(cfg);
    if (acp_custom_changed) {
      Acp().RefreshHarnesses(cfg);
      BroadcastAcpEvent("agent.acp.state", Acp().SnapshotJson());
    }
    sidebar_pinned = cfg.sidebar_pinned;
    sidebar_mode = cfg.sidebar_mode;
    sidebar_width = cfg.sidebar_width;
    SyncLayout();
    BroadcastTheme();
    BroadcastState();
    ok(cfg.ToJson());
    return;
  }
  if (method == "blocker.toggleSite") {
    std::string host = p->GetString("host");
    if (host.empty()) {
      if (auto* t = FocusedTab()) host = Blocker::ExtractHost(t->url);
    }
    if (!host.empty()) {
      Blocker::Instance().SetSiteAllowed(host, !Blocker::Instance().IsSiteAllowed(host));
      BroadcastState();
    }
    ok();
    return;
  }

  // ---- AI Agent (Official ACP) ----
  if (method == "agent.toggle") {
    int state = p->HasKey("open") ? (p->GetBool("open") ? 1 : 0) : -1;
    ToggleAgent(state);
    ok();
    return;
  }
  if (method == "agent.openSettings") {
    OpenTab("qi://ui/settings.html#agent", false);
    ok();
    return;
  }
  if (method == "agent.acp.list" || method == "agent.acp.status") {
    if (p->GetBool("refresh")) {
      Acp().RefreshHarnesses(CurrentConfig());
    }
    if (p->GetBool("autoConnect")) {
      Acp().EnsureConnected(CurrentConfig());
    }
    std::string snap = Acp().SnapshotJson();
    if (p->GetBool("refresh")) {
      BroadcastAcpEvent("agent.acp.state", snap);
    }
    ok(snap);
    return;
  }
  if (method == "agent.acp.selectHarness") {
    std::string hid = p->GetString("id");
    bool force = p->GetBool("force");
    Config cfg = CurrentConfig();
    if (!hid.empty() && cfg.agent_acp_harness != hid) {
      cfg.agent_acp_harness = hid;
      UpdateConfig(cfg);
    }
    Acp().SelectHarness(hid, CurrentConfig(), force);
    std::string snap = Acp().SnapshotJson();
    BroadcastAcpEvent("agent.acp.state", snap);
    ok(snap);
    return;
  }
  if (method == "agent.acp.setModel") {
    std::string model = p->GetString("model");
    if (!model.empty()) {
      Config cfg = CurrentConfig();
      cfg.agent_acp_model = model;
      UpdateConfig(cfg);
      Acp().SetModel(model);
    }
    ok(Acp().SnapshotJson());
    return;
  }
  if (method == "agent.acp.setEffort") {
    std::string effort = p->GetString("effort");
    if (!effort.empty()) {
      Config cfg = CurrentConfig();
      cfg.agent_acp_effort = effort;
      UpdateConfig(cfg);
      Acp().SetEffort(effort);
    }
    ok(Acp().SnapshotJson());
    return;
  }
  if (method == "agent.acp.newSession") {
    Acp().NewSession(CurrentConfig());
    ok(Acp().SnapshotJson());
    return;
  }
  if (method == "agent.acp.prompt") {
    std::string req_id = p->GetString("reqId");
    std::string text = p->GetString("text");
    std::string page_ctx = p->GetString("pageContext");
    Acp().SendPrompt(req_id, text, page_ctx, CurrentConfig());
    ok();
    return;
  }
  if (method == "agent.acp.cancel") {
    Acp().CancelPrompt();
    ok();
    return;
  }
  if (method == "agent.acp.respondPermission") {
    Acp().RespondPermission(p->GetString("requestId"), p->GetString("optionId"),
                            p->GetBool("cancelled"));
    ok();
    return;
  }
  if (method == "agent.readPage") {
    if (priv) {
      ok("{\"private\":true,\"title\":\"\",\"url\":\"\",\"selection\":\"\",\"text\":\"\"}");
      return;
    }
    auto b = FocusedPageBrowser();
    if (!b || !b->GetMainFrame()) {
      ok("{\"title\":\"\",\"url\":\"\",\"selection\":\"\",\"text\":\"\"}");
      return;
    }
    std::string url = b->GetMainFrame()->GetURL().ToString();
    if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
      ok("{\"title\":\"\",\"url\":\"" + JsonEscape(url) + "\",\"selection\":\"\",\"text\":\"\"}");
      return;
    }
    std::string req_id = "ext-" + std::to_string(extract_seq++);
    pending_extracts[req_id] = {sender, call_id};
    SendPageCmd(b, "extractPage",
                "{\"reqId\":\"" + req_id + "\",\"maxChars\":" +
                    std::to_string(CurrentConfig().agent_max_page_chars) + "}");
    return;
  }
  if (method == "agent.send") {
    std::string req_id = p->GetString("reqId");
    std::string body = p->GetString("body");
    CefRefPtr<QiWindow> self(this);
    StartAgentCompletion(
        req_id, body, ActiveContext(),
        [self, req_id](const std::string& delta) {
          if (!self->alive) return;
          SendUiEvent(self->agent_view, "agent.delta",
                      "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"delta\":\"" + JsonEscape(delta) + "\"}");
        },
        [self, req_id](bool success, const std::string& err) {
          if (!self->alive) return;
          SendUiEvent(self->agent_view, "agent.done",
                      "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"ok\":" + (success ? "true" : "false") +
                          ",\"error\":\"" + JsonEscape(err) + "\"}");
        });
    ok();
    return;
  }

  // ---- Windows ----
  if (method == "window.new") { OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", priv); ok(); return; }
  if (method == "window.newPrivate") { OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", true); ok(); return; }
  if (method == "window.fullscreen") { if (window) window->SetFullscreen(!window->IsFullscreen()); ok(); return; }
  if (method == "window.close") { RequestUserClose(); ok(); return; }
  if (method == "app.quit") { CloseAllWindows(); ok(); return; }

  fail("Unknown method: " + method);
}

void QiWindow::HandlePageEvent(CefRefPtr<CefBrowser> sender,
                               const std::string& op,
                               const std::string& payload_json) {
  auto parsed = payload_json.empty() ? nullptr : CefParseJSON(payload_json, JSON_PARSER_RFC);
  auto p = (parsed && parsed->GetType() == VTYPE_DICTIONARY) ? parsed->GetDictionary()
                                                             : CefDictionaryValue::Create();
  if (op == "page.ready") {
    PushPageConfig(sender);
    return;
  }
  if (op == "page.edgeHover") {
    if (!sidebar_pinned) SetSidebarPeek(true);
    return;
  }
  if (op == "page.peek") {
    std::string url = p->GetString("url");
    auto sep = url.find("://");
    if (sep == 4 || sep == 5) {
      std::string scheme = url.substr(0, sep);
      for (char& c : scheme) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
      if ((scheme == "http" || scheme == "https") && !Blocker::ExtractHost(url).empty()) {
        OpenPeek(scheme + url.substr(sep));
      }
    }
    return;
  }
  if (op == "page.previewReq") {
    if (priv) return;  // Never prefetch links for private tabs
    int seq = p->GetInt("seq");
    std::string url = p->GetString("url");
    CefRefPtr<QiWindow> self(this);
    FetchLinkPreview(url, ActiveContext(), [self, sender, seq](const LinkPreviewData& d) {
      if (!self->alive) return;
      std::ostringstream o;
      o << "{\"seq\":" << seq
        << ",\"url\":\"" << JsonEscape(d.url)
        << "\",\"title\":\"" << JsonEscape(d.title)
        << "\",\"description\":\"" << JsonEscape(d.description)
        << "\",\"site_name\":\"" << JsonEscape(d.site_name)
        << "\",\"image\":\"" << JsonEscape(d.image)
        << "\",\"ok\":" << (d.ok ? "true" : "false") << "}";
      SendPageCmd(sender, "previewData", o.str());
    });
    return;
  }
  if (op == "page.hideElement") {
    std::string host;
    if (sender && sender->GetMainFrame()) {
      host = Blocker::ExtractHost(sender->GetMainFrame()->GetURL().ToString());
    }
    std::string sel = p->GetString("selector");
    if (!host.empty() && !sel.empty()) {
      Blocker::Instance().AddHiddenSelector(host, sel);
      PushPageConfig(sender);
      BroadcastState();
    }
    return;
  }
  if (op == "page.extracted") {
    std::string req_id = p->GetString("reqId");
    auto it = pending_extracts.find(req_id);
    if (it != pending_extracts.end()) {
      auto [ui_browser, call_id] = it->second;
      pending_extracts.erase(it);
      SendUiReply(ui_browser, call_id, true, payload_json);
    }
    return;
  }
}

bool QiWindow::HandleShortcut(CefRefPtr<CefBrowser>, int key, uint32_t mods, bool execute) {
  const bool ctrl = (mods & EVENTFLAG_CONTROL_DOWN) != 0;
  const bool shift = (mods & EVENTFLAG_SHIFT_DOWN) != 0;
  const bool alt = (mods & EVENTFLAG_ALT_DOWN) != 0;
  const bool super = (mods & EVENTFLAG_COMMAND_DOWN) != 0;
  auto go = [&](auto&& fn) -> bool {
    if (execute) fn();
    return true;
  };

  // Escape closes top-most overlay cleanly
  if (!super && !ctrl && !shift && !alt && key == 0x1B) {
    if (palette_open) return go([&] { ClosePalette(); });
    if (find_open) return go([&] { CloseFind(); });
    if (peek_open) return go([&] { ClosePeek(); });
    if (sidebar_peeking && !sidebar_pinned) return go([&] { SetSidebarPeek(false); });
    return false;
  }
  if (!super && !ctrl && !shift && !alt && key == 0x75) return go([&] { OpenPalette("url"); });  // F6
  if (!super && !ctrl && !shift && !alt && key == 0x7A) {                                        // F11
    return go([&] {
      if (window) window->SetFullscreen(!window->IsFullscreen());
    });
  }
  if (!super && !ctrl && !shift && !alt && key == 0x7B) {  // F12
    return go([&] {
      if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
        CefWindowInfo wi;
        CefBrowserSettings bs;
        b->GetHost()->ShowDevTools(wi, nullptr, bs, {});
      }
    });
  }

  // ---- Super (Cmd / macOS / Browser Keys) native chords ----
  if (super && !ctrl) {
    // Super+Alt+Shift chords
    if (alt && shift) {
      if (key == 'C') return go([&] { CopyFocusedUrl(true); });  // Copy URL as Markdown
      if (key == '0' || key == ')') {                            // Zoom reset
        return go([&] {
          if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->SetZoomLevel(0.0);
        });
      }
      return false;
    }
    // Super+Alt chords
    if (alt && !shift) {
      if (key == 0x26) return go([&] { CycleSpaceTab(-1); });  // Super+Alt+Up: Previous tab
      if (key == 0x28) return go([&] { CycleSpaceTab(1); });   // Super+Alt+Down: Next tab
      if (key == 'H') return go([&] { OpenTab("qi://ui/library.html#history"); });
      if (key == 'J') {  // View source
        return go([&] {
          if (auto* t = FocusedTab()) OpenTab("view-source:" + t->url);
        });
      }
      return false;
    }
    // Super+Shift chords
    if (shift && !alt) {
      if (key == 'T') return go([&] { ReopenLastClosed(); });
      if (key == 'R') return go([&] { if (auto b = FocusedPageBrowser()) b->ReloadIgnoreCache(); });
      if (key == 'N') return go([&] { OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", true); });
      if (key == 'W') return go([&] { RequestUserClose(); });
      if (key == 'D') return go([&] { ws.TogglePinTab(ws.ActiveTabId()); BroadcastState(); });
      if (key == 'C') return go([&] { CopyFocusedUrl(false); });
      if (key == 'E') return go([&] { OpenTab("qi://ui/library.html#downloads"); });
      if (key == 'B') return go([&] { CycleSidebar(); });
      if (key == 'I') {
        return go([&] {
          if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
            CefWindowInfo wi;
            CefBrowserSettings bs;
            b->GetHost()->ShowDevTools(wi, nullptr, bs, {});
          }
        });
      }
      return false;
    }
    // Plain Super chords
    switch (key) {
      case 'L': return go([&] { OpenPalette("url"); });
      case 'T': return go([&] { OpenPalette("newtab"); });
      case 'W':
        return go([&] {
          if (!ClaimTabClose()) return;
          if (peek_open) ClosePeek();
          else CloseTab(FocusedTab() ? FocusedTab()->id : ws.ActiveTabId());
        });
      case 'R': return go([&] { if (auto b = FocusedPageBrowser()) b->Reload(); });
      case 'N': return go([&] { OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", priv, "", ws.ActiveSpaceId()); });
      case 'M':
        return go([&] {
          if (auto* t = FocusedTab()) {
            t->muted = !t->muted;
            if (auto b = BrowserForTab(t->id); b && b->GetHost()) b->GetHost()->SetAudioMuted(t->muted);
            BroadcastState();
          }
        });
      case 'H': return go([&] { OpenTab("qi://ui/library.html#history"); });
      case 'F': return go([&] { OpenFind(); });
      case 'J': return go([&] { FindStep(true); });
      case 'K': return go([&] { FindStep(false); });
      case 'D': return go([&] { ToggleFavoriteFocusedTab(); });
      case 'P': return go([&] { if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->Print(); });
      case 'S': return go([&] { ToggleSidebarPin(); });
      case 0xDB:  // Super+[
      case '[':
        return go([&] { if (auto b = FocusedPageBrowser(); b && b->CanGoBack()) b->GoBack(); });
      case 0xDD:  // Super+]
      case ']':
        return go([&] { if (auto b = FocusedPageBrowser(); b && b->CanGoForward()) b->GoForward(); });
      case 0xBB:  // Super+=
      case '=':
      case '+':
        return go([&] {
          if (auto b = FocusedPageBrowser(); b && b->GetHost())
            b->GetHost()->SetZoomLevel(std::min(5.0, b->GetHost()->GetZoomLevel() + 0.5));
        });
      case 0xBD:  // Super+-
      case '-':
        return go([&] {
          if (auto b = FocusedPageBrowser(); b && b->GetHost())
            b->GetHost()->SetZoomLevel(std::max(-5.0, b->GetHost()->GetZoomLevel() - 0.5));
        });
      case '0':
        return go([&] { if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->SetZoomLevel(0.0); });
      default:
        if (key >= '1' && key <= '9') return go([&] { SelectSpaceTabByNumber(key - '0'); });
        return false;
    }
  }
  if (super) return false;

  // Alt chords
  if (alt && !ctrl && !shift) {
    if (key == 'D') return go([&] { OpenPalette("url"); });
    if (key == 0x25) return go([&] { if (auto b = FocusedPageBrowser(); b && b->CanGoBack()) b->GoBack(); });
    if (key == 0x27) return go([&] { if (auto b = FocusedPageBrowser(); b && b->CanGoForward()) b->GoForward(); });
    if (key >= '1' && key <= '9') return go([&] { SelectSpaceTabByNumber(key - '0'); });
  }

  // Ctrl+Alt+Shift chords
  if (ctrl && alt && shift) {
    if (key == 'C') return go([&] { CopyFocusedUrl(true); });
    return false;
  }

  // Ctrl+Alt chords (Spaces, Split View, Reading Mode, Library)
  if (ctrl && alt && !shift) {
    if (key >= '1' && key <= '9') {
      return go([&] {
        size_t idx = static_cast<size_t>(key - '1');
        if (idx < ws.Spaces().size()) SelectSpace(ws.Spaces()[idx].id);
      });
    }
    if (key == 0x25 || key == 0x27) {  // Ctrl+Alt+Left / Right
      return go([&] {
        auto& sps = ws.Spaces();
        if (sps.size() > 1) {
          size_t cur = 0;
          for (size_t i = 0; i < sps.size(); ++i)
            if (sps[i].id == ws.ActiveSpaceId()) cur = i;
          size_t next = (key == 0x27) ? (cur + 1) % sps.size() : (cur + sps.size() - 1) % sps.size();
          SelectSpace(sps[next].id);
        }
      });
    }
    if (key == 'S') return go([&] { ToggleSplit(); });
    if (key == 'R') return go([&] { if (auto b = FocusedPageBrowser()) SendPageCmd(b, "toggleReader", "{}"); });
    if (key == 'B') return go([&] { OpenTab("qi://ui/library.html#bookmarks"); });
    if (key == 'A') return go([&] { OpenTab("qi://ui/library.html#archive"); });
    if (key == 'N') {
      return go([&] {
        auto& sp = ws.CreateSpace("Space " + std::to_string(ws.Spaces().size() + 1), "", "blue",
                                  ws.ActiveProfileDir());
        SelectSpace(sp.id);
      });
    }
  }

  if (!ctrl || alt) return false;

  // Ctrl+Shift chords
  if (shift) {
    if (key == 'B' || key == 'L') return go([&] { CycleSidebar(); });
    if (key == 'E' || key == 'U') return go([&] { ToggleExtBar(); });
    if (key == 'T') return go([&] { ReopenLastClosed(); });
    if (key == 'N') return go([&] { OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", true); });
    if (key == 'W') return go([&] { RequestUserClose(); });
    if (key == 'D') return go([&] { ws.TogglePinTab(ws.ActiveTabId()); BroadcastState(); });
    if (key == 'G') return go([&] { FindStep(false); });
    if (key == 'A') return go([&] { ToggleAgent(); });
    if (key == 'H') return go([&] { if (auto b = FocusedPageBrowser()) SendPageCmd(b, "startZap", "{}"); });
    if (key == 'M') return go([&] { OpenTab("qi://ui/profiles.html"); });
    if (key == 'X') return go([&] { OpenTab("chrome://extensions/"); });
    if (key == 'J') return go([&] { OpenTab("qi://ui/library.html#downloads"); });
    if (key == 'C') return go([&] { CopyFocusedUrl(false); });
    if (key == 'R') return go([&] { if (auto b = FocusedPageBrowser()) b->ReloadIgnoreCache(); });
    if (key == 'I') {
      return go([&] {
        if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
          CefWindowInfo wi;
          CefBrowserSettings bs;
          b->GetHost()->ShowDevTools(wi, nullptr, bs, {});
        }
      });
    }
    if (key == 0x09) return go([&] { CycleSpaceTab(-1); });  // Ctrl+Shift+Tab
    return false;
  }

  // Plain Ctrl chords
  switch (key) {
    case 'L': return go([&] { OpenPalette("url"); });
    case 'T': return go([&] { OpenPalette("newtab"); });
    case 'K': return go([&] { OpenPalette("actions"); });
    case 'S': return go([&] { ToggleSidebarPin(); });
    case 'W':
      return go([&] {
        if (!ClaimTabClose()) return;
        if (peek_open) ClosePeek();
        else CloseTab(FocusedTab() ? FocusedTab()->id : ws.ActiveTabId());
      });
    case 'N': return go([&] { OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", priv); });
    case 'D': return go([&] { DuplicateFocusedTab(); });
    case 'G': return go([&] { FindStep(true); });
    case 'M':
      return go([&] {
        if (auto* t = FocusedTab()) {
          t->muted = !t->muted;
          if (auto b = BrowserForTab(t->id); b && b->GetHost()) b->GetHost()->SetAudioMuted(t->muted);
          BroadcastState();
        }
      });
    case 'F': return go([&] { OpenFind(); });
    case 'H': return go([&] { OpenTab("qi://ui/library.html#history"); });
    case 'J': return go([&] { OpenTab("qi://ui/library.html#downloads"); });
    case 'R': return go([&] { if (auto b = FocusedPageBrowser()) b->Reload(); });
    case 'U': return go([&] { if (auto* t = FocusedTab()) OpenTab("view-source:" + t->url); });
    case 'P': return go([&] { if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->Print(); });
    case 'Q': return go([&] { CloseAllWindows(); });
    case 0xBC:
    case ',':
      return go([&] { OpenTab("qi://ui/settings.html"); });
    case 0xBB:
    case '=':
    case '+':  // Ctrl+=
      return go([&] {
        if (auto b = FocusedPageBrowser(); b && b->GetHost())
          b->GetHost()->SetZoomLevel(std::min(5.0, b->GetHost()->GetZoomLevel() + 0.5));
      });
    case 0xBD:
    case '-':  // Ctrl+-
      return go([&] {
        if (auto b = FocusedPageBrowser(); b && b->GetHost())
          b->GetHost()->SetZoomLevel(std::max(-5.0, b->GetHost()->GetZoomLevel() - 0.5));
      });
    case '0':
      return go([&] { if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->SetZoomLevel(0.0); });
    case 0x09:  // Ctrl+Tab
    case 0x22:  // Ctrl+PageDown
      return go([&] { CycleSpaceTab(1); });
    case 0x21:  // Ctrl+PageUp
      return go([&] { CycleSpaceTab(-1); });
    default:
      if (key >= '1' && key <= '9') return go([&] { SelectSpaceTabByNumber(key - '0'); });
      return false;
  }
}

struct AccelBinding {
  int id;
  int key;
  bool shift;
  bool ctrl;
  bool alt;
  bool high;
};

static const AccelBinding kWindowAccels[] = {
    {4001, 'L', false, true, false, true},
    {4002, 'T', false, true, false, true},
    {4003, 'K', false, true, false, true},
    {4004, 'S', false, true, false, true},
    {4005, 'W', false, true, false, true},
    {4006, 'N', false, true, false, true},
    {4007, 'D', false, true, false, true},
    {4008, 'M', false, true, false, true},
    {4009, 'F', false, true, false, true},
    {4010, 'H', false, true, false, true},
    {4011, 'J', false, true, false, true},
    {4012, 'R', false, true, false, true},
    {4013, 'Q', false, true, false, true},
    {4014, 0xBC, false, true, false, true},  // Ctrl+,
    {4015, 'B', true, true, false, true},    // Ctrl+Shift+B
    {4016, 'E', true, true, false, true},    // Ctrl+Shift+E
    {4017, 'T', true, true, false, true},    // Ctrl+Shift+T
    {4018, 'N', true, true, false, true},    // Ctrl+Shift+N
    {4019, 'A', true, true, false, true},    // Ctrl+Shift+A
    {4020, 'H', true, true, false, true},    // Ctrl+Shift+H
    {4021, 'M', true, true, false, true},    // Ctrl+Shift+M
    {4022, 'X', true, true, false, true},    // Ctrl+Shift+X
    {4023, 'J', true, true, false, true},    // Ctrl+Shift+J
    {4024, 'C', true, true, false, true},    // Ctrl+Shift+C
    {4025, 'R', true, true, false, true},    // Ctrl+Shift+R
    {4026, 'I', true, true, false, true},    // Ctrl+Shift+I
    {4027, 'S', false, true, true, true},    // Ctrl+Alt+S (Split)
    {4028, 'R', false, true, true, true},    // Ctrl+Alt+R (Reader)
    {4029, 'B', false, true, true, true},    // Ctrl+Alt+B (Bookmarks)
    {4030, 'A', false, true, true, true},    // Ctrl+Alt+A (Archive)
    {4031, 'N', false, true, true, true},    // Ctrl+Alt+N (New Space)
    {4032, 'D', false, false, true, true},   // Alt+D
    {4033, 0x25, false, false, true, false}, // Alt+Left
    {4034, 0x27, false, false, true, false}, // Alt+Right
    {4035, 0x7A, false, false, false, true}, // F11
    {4036, 0x7B, false, false, false, true}, // F12
    {4037, 0x09, false, true, false, true},  // Ctrl+Tab
    {4038, 0x09, true, true, false, true},   // Ctrl+Shift+Tab
    {4043, 0xBB, false, true, false, true},  // Ctrl+= (VKEY_OEM_PLUS)
    {4044, 0xBD, false, true, false, true},  // Ctrl+- (VKEY_OEM_MINUS)
    {4045, '0', false, true, false, true},   // Ctrl+0
    {4046, 0x75, false, false, false, true}, // F6
    {4047, 'G', false, true, false, false},  // Ctrl+G (Find Next)
    {4048, 'G', true, true, false, false},   // Ctrl+Shift+G (Find Previous)
    {4049, 'D', true, true, false, true},    // Ctrl+Shift+D (Pin Tab)
    {4050, 'W', true, true, false, true},    // Ctrl+Shift+W (Close Window)
    {4051, 'C', true, true, true, true},     // Ctrl+Alt+Shift+C (Copy URL as Markdown)
    {4052, 'P', false, true, false, false},  // Ctrl+P (Print)
    {4053, 'U', false, true, false, false},  // Ctrl+U (View Source)
    {4054, 0x21, false, true, false, true},  // Ctrl+PageUp (Previous Tab)
    {4055, 0x22, false, true, false, true},  // Ctrl+PageDown (Next Tab)
};

void QiWindow::RegisterAccelerators() {
  if (!window) return;
  window->RemoveAllAccelerators();
  for (const auto& a : kWindowAccels) {
    window->SetAccelerator(a.id, a.key, a.shift, a.ctrl, a.alt, a.high);
  }
  for (int i = 0; i < 9; ++i) {
    window->SetAccelerator(4100 + i, '1' + i, false, true, true, true);   // Ctrl+Alt+1..9
    window->SetAccelerator(4110 + i, '1' + i, false, true, false, true);  // Ctrl+1..9
    window->SetAccelerator(4120 + i, '1' + i, false, false, true, true);  // Alt+1..9
  }
}

bool QiWindow::OnAccel(int id) {
  // Accelerators repeat for as long as the key is held, and they do not carry
  // EVENTFLAG_IS_REPEAT. CloseTab writes the session, so a repeat can land
  // more than one key-repeat interval after the previous call started. Stamp
  // the time when the call finishes so the rest of the hold is swallowed.
  const auto now = std::chrono::steady_clock::now();
  const bool swallow = id == last_accel_id_ && last_accel_at_.time_since_epoch().count() != 0 &&
                       now - last_accel_at_ < std::chrono::milliseconds(200);
  if (swallow) {
    last_accel_at_ = now;
    return true;
  }
  last_accel_id_ = id;
  bool handled = false;
  for (const auto& a : kWindowAccels) {
    if (a.id == id) {
      uint32_t mods = (a.ctrl ? EVENTFLAG_CONTROL_DOWN : 0) |
                      (a.shift ? EVENTFLAG_SHIFT_DOWN : 0) |
                      (a.alt ? EVENTFLAG_ALT_DOWN : 0);
      handled = HandleShortcut(nullptr, a.key, mods);
      break;
    }
  }
  if (!handled && id >= 4100 && id < 4109) {
    handled = HandleShortcut(nullptr, '1' + (id - 4100), EVENTFLAG_CONTROL_DOWN | EVENTFLAG_ALT_DOWN);
  } else if (!handled && id >= 4110 && id < 4119) {
    handled = HandleShortcut(nullptr, '1' + (id - 4110), EVENTFLAG_CONTROL_DOWN);
  } else if (!handled && id >= 4120 && id < 4129) {
    handled = HandleShortcut(nullptr, '1' + (id - 4120), EVENTFLAG_ALT_DOWN);
  }
  last_accel_at_ = std::chrono::steady_clock::now();
  return handled;
}

void QiWindow::RequestUserClose() {
  user_requested_close_ = true;
  if (window) window->Close();
}

void QiWindow::HideInsteadOfDestroy(CefRefPtr<CefWindow> win) {
  if (!alive) {
    if (win) win->Hide();
    return;
  }
  alive = false;
  if (!priv) ws.DropWindow();
  BeginClose();
  if (win) win->Hide();
  if (g_focused_window.get() == this) {
    g_focused_window = nullptr;
    for (auto& other : AllWindows()) {
      if (other && other->alive && other->window && other.get() != this) {
        g_focused_window = other;
        other->window->Activate();
        break;
      }
    }
  }
}

void QiWindow::BeginClose() {
  // Window close never destroys the Chrome-style browser. A non-last window is
  // hidden, and the last window exits the process. Saving here is enough if a
  // caller still reaches this.
  if (closing) return;
  closing = true;
  if (!priv) ws.Save();
}

void QiWindow::OnDestroyed() {
  alive = false;
  if (chrome_del) {
    static_cast<ChromeHostDelegate*>(chrome_del.get())->ClearOwner();
    chrome_del = nullptr;
  }
  if (edge_del) {
    static_cast<EdgeTriggerDelegate*>(edge_del.get())->ClearOwner();
    edge_del = nullptr;
  }
  side_overlay = nullptr;
  edge_overlay = nullptr;
  palette_overlay = nullptr;
  peek_overlay = nullptr;
  find_overlay = nullptr;
  sidebar_view = nullptr;
  edge_btn = nullptr;
  palette_view = nullptr;
  peek_bar_view = nullptr;
  peek_page_view = nullptr;
  peek_panel = nullptr;
  find_view = nullptr;
  agent_view = nullptr;
  agent_del = nullptr;
  chrome_toolbar = nullptr;
  ext_bar_panel = nullptr;
  main_col = nullptr;
  split_divider = nullptr;
  chrome_view = nullptr;
  alloy_views.clear();
  window = nullptr;

  if (g_focused_window.get() == this) g_focused_window = nullptr;
  auto& all = AllWindows();
  all.erase(std::remove_if(all.begin(), all.end(), [&](auto& w) { return w.get() == this; }),
            all.end());
  if (LiveWindowCount() == 0) ExitQiProcess();
}

void BroadcastAcpEvent(const std::string& event_name, const std::string& payload_json) {
  CEF_REQUIRE_UI_THREAD();
  for (auto& w : AllWindows()) {
    if (!w || !w->alive) continue;
    SendUiEvent(w->agent_view, event_name, payload_json);
    if (event_name == "agent.acp.state") {
      auto notify_settings = [&](CefRefPtr<CefBrowserView> view) {
        if (!view || !view->GetBrowser() || !view->GetBrowser()->GetMainFrame()) return;
        std::string u = view->GetBrowser()->GetMainFrame()->GetURL().ToString();
        if (u.rfind("qi://ui/settings.html", 0) == 0) SendUiEvent(view, event_name, payload_json);
      };
      notify_settings(w->chrome_view);
      for (auto& [tid, view] : w->alloy_views) notify_settings(view);
    }
  }
}

void BroadcastAcpStateAndSyncConfig(const std::string& snapshot_json) {
  CEF_REQUIRE_UI_THREAD();
  auto sess = Acp().SessionSnapshot();
  if (sess.status == "ready" && !sess.harness_id.empty()) {
    Config cfg = CurrentConfig();
    bool changed = false;
    if (cfg.agent_acp_harness != sess.harness_id) {
      cfg.agent_acp_harness = sess.harness_id;
      changed = true;
    }
    if (!sess.current_model.empty() && cfg.agent_acp_model != sess.current_model) {
      cfg.agent_acp_model = sess.current_model;
      changed = true;
    }
    if (cfg.agent_acp_effort != sess.current_effort) {
      cfg.agent_acp_effort = sess.current_effort;
      changed = true;
    }
    if (changed) {
      UpdateConfig(cfg);
    }
  }
  BroadcastAcpEvent("agent.acp.state", snapshot_json);
}

}  // namespace

// ---- Global Shell API -------------------------------------------------------

void InitShellSystem() {
  AcpCallbacks cbs;
  cbs.on_state = [](const std::string& snap) {
    PostToUi([snap]() { BroadcastAcpStateAndSyncConfig(snap); });
  };
  cbs.on_delta = [](const std::string& req_id, const std::string& delta) {
    std::string payload = "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"delta\":\"" +
                          JsonEscape(delta) + "\"}";
    PostToUi([payload]() { BroadcastAcpEvent("agent.delta", payload); });
  };
  cbs.on_thought = [](const std::string& req_id, const std::string& delta) {
    std::string payload = "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"delta\":\"" +
                          JsonEscape(delta) + "\"}";
    PostToUi([payload]() { BroadcastAcpEvent("agent.thought", payload); });
  };
  cbs.on_tool = [](const std::string& req_id, const std::string& tool_json) {
    std::string payload = "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"tool\":" + tool_json + "}";
    PostToUi([payload]() { BroadcastAcpEvent("agent.tool", payload); });
  };
  cbs.on_permission = [](const std::string& req_id, const std::string& perm_json) {
    std::string payload =
        "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"permission\":" + perm_json + "}";
    PostToUi([payload]() { BroadcastAcpEvent("agent.permission", payload); });
  };
  cbs.on_done = [](const std::string& req_id, bool ok, const std::string& stop_reason,
                   const std::string& err) {
    std::string payload = "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"ok\":" +
                          (ok ? "true" : "false") + ",\"stopReason\":\"" + JsonEscape(stop_reason) +
                          "\",\"error\":\"" + JsonEscape(err) + "\"}";
    PostToUi([payload]() { BroadcastAcpEvent("agent.done", payload); });
  };
  Acp().SetCallbacks(std::move(cbs));
  Acp().RefreshHarnesses(CurrentConfig());
}

void ShutdownShellSystem() {
  if (auto& ptr = AcpInstancePtr()) {
    ptr->Shutdown();
    ptr.reset();
  }
  AllWindows().clear();
  g_focused_window = nullptr;
}

void OpenNewWindow(const std::string& profile_dir, const std::string& url, bool priv,
                   const std::string& window_id, const std::string& preferred_space_id) {
  CEF_REQUIRE_UI_THREAD();
  auto w = new QiWindow();
  w->initial_profile = profile_dir.empty() ? StartupProfile() : profile_dir;
  w->initial_url = url;
  w->restore_window_id = window_id;
  w->preferred_space_id = preferred_space_id;
  w->priv = priv;
  if (priv) {
    CefRequestContextSettings s;
    s.persist_session_cookies = 0;
    w->priv_ctx = CefRequestContext::CreateContext(s, nullptr);
    RegisterQiSchemeHandlers(w->priv_ctx);
    ApplyTheme(w->priv_ctx);
  }
  AllWindows().push_back(w);
  CefWindow::CreateTopLevelWindow(new QiWindowDelegate(w));
}

void SpawnForRoot(const std::string& root_id,
                  const std::string& profile_dir,
                  const std::string& custom_dir) {
  // When running from an installed prefix (<prefix>/lib/qi/qi), prefer its
  // matching <prefix>/bin/qi wrapper so qi.sh crash recovery stays active;
  // for source-tree builds (build/Release/qi), spawn /proc/self/exe directly.
  std::string exe;
  const std::string ed = ExeDir();
  const std::string lib_suffix = "/lib/qi";
  if (ed.size() > lib_suffix.size() &&
      ed.compare(ed.size() - lib_suffix.size(), lib_suffix.size(), lib_suffix) == 0) {
    std::string wrapper = ed.substr(0, ed.size() - lib_suffix.size()) + "/bin/qi";
    if (access(wrapper.c_str(), X_OK) == 0) exe = wrapper;
  }
  if (exe.empty()) {
    char self_buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", self_buf, sizeof(self_buf) - 1);
    if (n > 0) {
      self_buf[n] = '\0';
      if (access(self_buf, X_OK) == 0) exe = self_buf;
    }
  }
  if (exe.empty()) {
    std::string local = ed + "/qi";
    if (access(local.c_str(), X_OK) == 0) exe = local;
  }
  if (exe.empty()) exe = HomeDir() + "/.local/bin/qi";

  std::string a1 = (root_id == "custom" && !custom_dir.empty())
                       ? ("--user-data-dir=" + custom_dir)
                       : ("--browser=" + root_id);
  std::string a2 = "--profile-directory=" + profile_dir;
  char* argv[] = {exe.data(), a1.data(), a2.data(), nullptr};

  std::vector<std::string> clean_env = BuildSpawnEnv(environ);
  std::vector<char*> envp;
  envp.reserve(clean_env.size() + 1);
  for (auto& s : clean_env) envp.push_back(s.data());
  envp.push_back(nullptr);

  pid_t pid = 0;
  int rc = posix_spawn(&pid, exe.c_str(), nullptr, nullptr, argv, envp.data());
  if (rc != 0) Tell("couldn't start " + root_id + ": " + strerror(rc));
}

void BroadcastThemeChange() {
  CEF_REQUIRE_UI_THREAD();
  for (auto& ctx : AllOpenContexts()) ApplyTheme(ctx);
  for (auto& w : AllWindows()) {
    if (w && w->alive) w->BroadcastTheme();
  }
}

void CloseAllWindows() {
  CEF_REQUIRE_UI_THREAD();
  // Quit keeps every still-open window in the session file, then exits without
  // asking Chrome to close the browser.
  ExitQiProcess();
}

void HandleCommandLine(CefRefPtr<CefCommandLine> cl) {
  CEF_REQUIRE_UI_THREAD();
  bool priv = cl->HasSwitch("private") || cl->HasSwitch("incognito") ||
              cl->HasSwitch("private-window");
  std::string dir;
  std::string requested_profile;
  bool explicit_profile = false;
  for (const char* key : {"profile-directory", "profile"}) {
    if (!explicit_profile && cl->HasSwitch(key)) {
      explicit_profile = true;
      requested_profile = cl->GetSwitchValue(key).ToString();
      dir = ResolveProfileDir(requested_profile);
    }
  }
  if (dir.empty() && cl->HasSwitch("space")) {
    dir = ResolveSpaceSwitch(cl->GetSwitchValue("space"));
    if (!dir.empty()) explicit_profile = true;
  }
  if (dir.empty()) {
    dir = StartupProfile();
    if (!requested_profile.empty()) {
      Tell("profile '" + requested_profile + "' not found in " + ActiveRoot().label +
           "; opening " + dir);
    }
  }

  std::vector<CefString> args;
  cl->GetArguments(args);
  if (cl->HasSwitch("picker")) args.push_back("qi://ui/profiles.html");
  if (cl->HasSwitch("settings")) args.push_back("qi://ui/settings.html");
  if (cl->HasSwitch("agent-settings")) args.push_back("qi://ui/settings.html#agent");
  if (cl->HasSwitch("extensions")) args.push_back("chrome://extensions/");
  if (cl->HasSwitch("install-extension")) {
    args.push_back("https://chromewebstore.google.com/detail/" +
                   cl->GetSwitchValue("install-extension").ToString());
  }
  const bool open_agent = cl->HasSwitch("agent");

  // If a window already exists and this is a relaunch with URLs, route to a
  // matching profile window (preferring focused, then most recent), or open a
  // new window if an explicit profile has no matching window yet.
  if (!AllWindows().empty() && !priv && (!args.empty() || open_agent)) {
    CefRefPtr<QiWindow> target;
    if (!explicit_profile) {
      target = (g_focused_window && g_focused_window->alive) ? g_focused_window : AllWindows().back();
    } else {
      if (g_focused_window && g_focused_window->alive &&
          g_focused_window->ws.ActiveProfileDir() == dir) {
        target = g_focused_window;
      } else {
        for (auto it = AllWindows().rbegin(); it != AllWindows().rend(); ++it) {
          if (*it && (*it)->alive && (*it)->ws.ActiveProfileDir() == dir) {
            target = *it;
            break;
          }
        }
      }
    }
    if (target) {
      for (auto& a : args) {
        target->OpenTab(NormalizeInputToUrl(a.ToString(), CurrentConfig()), false);
      }
      if (open_agent) target->ToggleAgent(1);
      if (target->window) target->window->Activate();
      return;
    }
    if (args.empty()) {
      OpenNewWindow(dir, "", false);
    } else {
      OpenNewWindow(dir, NormalizeInputToUrl(args[0].ToString(), CurrentConfig()), false);
      if (args.size() > 1 && !AllWindows().empty()) {
        auto w = AllWindows().back();
        for (size_t i = 1; i < args.size(); ++i) {
          w->OpenTab(NormalizeInputToUrl(args[i].ToString(), CurrentConfig()), true);
        }
      }
    }
    if (open_agent && !AllWindows().empty()) {
      auto w = AllWindows().back();
      PostToUi([w]() {
        if (w && w->alive) w->ToggleAgent(1);
      });
    }
    return;
  }

  std::vector<std::string> saved;
  if (AllWindows().empty() && !priv && !IsSnapshotMode()) {
    if (Workspace::PrepareSession(WorkspaceStateDir(), dir)) {
      Notify("Qi", "Qi recovered from a crash");
    }
    saved = Workspace::SessionWindowIds();
  }
  if (!saved.empty() && !priv) {
    for (const auto& id : saved) OpenNewWindow(dir, "", false, id);
    if (!args.empty() && !AllWindows().empty()) {
      auto w = AllWindows().front();
      for (auto& a : args) {
        w->OpenTab(NormalizeInputToUrl(a.ToString(), CurrentConfig()), false);
      }
    }
    if (!AllWindows().empty() && AllWindows().front()->window) AllWindows().front()->window->Activate();
  } else if (args.empty()) {
    OpenNewWindow(dir, "", priv);
  } else {
    OpenNewWindow(dir, NormalizeInputToUrl(args[0].ToString(), CurrentConfig()), priv);
    if (args.size() > 1 && !AllWindows().empty()) {
      auto w = AllWindows().back();
      for (size_t i = 1; i < args.size(); ++i) {
        w->OpenTab(NormalizeInputToUrl(args[i].ToString(), CurrentConfig()), true);
      }
    }
  }
  if (open_agent && !AllWindows().empty()) {
    auto w = AllWindows().back();
    PostToUi([w]() {
      if (w && w->alive) w->ToggleAgent(1);
    });
  }
}

// ---- Callbacks from CefClient -----------------------------------------------

bool HandlePagePopup(CefRefPtr<CefBrowser> opener,
                     const std::string& url,
                     CefLifeSpanHandler::WindowOpenDisposition disp) {
  auto w = WindowForBrowser(opener);
  if (!w) {
    OpenNewWindow(StartupProfile(), url, disp == CEF_WOD_OFF_THE_RECORD);
    return true;
  }
  if (disp == CEF_WOD_NEW_WINDOW) {
    OpenNewWindow(w->ws.ActiveProfileDir(), url, false);
    return true;
  }
  if (disp == CEF_WOD_OFF_THE_RECORD) {
    OpenNewWindow(w->ws.ActiveProfileDir(), url, true);
    return true;
  }
  // Arc/Yab feature: external-domain link from a Pinned tab opens in Link Peek!
  if (CurrentConfig().peek_enabled && CurrentConfig().peek_external_from_pinned && opener) {
    std::string tid = w->TabIdForBrowser(opener);
    if (auto* t = w->ws.FindTab(tid); t && t->pinned) {
      std::string from_host = Blocker::ExtractHost(t->url);
      std::string to_host = Blocker::ExtractHost(url);
      if (!from_host.empty() && !to_host.empty() && from_host != to_host &&
          disp == CEF_WOD_NEW_FOREGROUND_TAB) {
        w->OpenPeek(url);
        return true;
      }
    }
  }
  bool bg = (disp == CEF_WOD_NEW_BACKGROUND_TAB);
  w->OpenTab(url, bg);
  return true;
}

void OnPageCreated(CefRefPtr<CefBrowser> browser) {
  auto w = WindowForBrowser(browser);
  if (!w || !w->alive || !browser) return;
  std::string tid = w->TabIdForBrowser(browser);
  if (!tid.empty() && tid == w->ws.ActiveTabId() && !w->palette_open && !w->peek_open && !w->find_open) {
    if (auto bv = CefBrowserView::GetForBrowser(browser)) bv->RequestFocus();
    if (auto host = browser->GetHost()) host->SetFocus(true);
  }
}
void OnPageClosed(CefRefPtr<CefBrowser> browser) {
  if (!browser) return;
  const int id = browser->GetIdentifier();
  for (auto& w : AllWindows()) {
    if (!w) continue;
    auto& pending = w->pending_closed_views;
    for (auto it = pending.begin(); it != pending.end(); ++it) {
      if (it->first != id) continue;
      auto v = it->second;
      pending.erase(it);
      if (v) {
        if (auto p = v->GetParentView(); p && p->AsPanel()) p->AsPanel()->RemoveChildView(v);
      }
      return;
    }
  }
}

void OnPageTitle(CefRefPtr<CefBrowser> browser, const std::string& title) {
  auto w = WindowForBrowser(browser);
  if (!w) return;
  if (w->IsPeekBrowser(browser)) {
    w->peek_title = title;
    SendUiEvent(w->peek_bar_view, "peek", w->BuildPeekStateJson());
    return;
  }
  std::string tid = w->TabIdForBrowser(browser);
  if (auto* t = w->ws.FindTab(tid)) {
    std::string clean = (title.rfind("qi://", 0) == 0) ? FriendlyQiTitle(t->url, "New Tab") : title;
    t->title = clean;
    if (w->window && tid == w->ws.ActiveTabId()) {
      std::string who = w->priv ? "Private" : ProfileLabel(w->ws.ActiveProfileDir());
      w->window->SetTitle(clean + " · Qi (" + who + ")");
    }
    w->BroadcastState();
  }
}

void OnPageAddress(CefRefPtr<CefBrowser> browser, const std::string& url) {
  auto w = WindowForBrowser(browser);
  if (!w) return;
  if (w->IsPeekBrowser(browser)) {
    w->peek_url = url;
    SendUiEvent(w->peek_bar_view, "peek", w->BuildPeekStateJson());
    return;
  }
  std::string tid = w->TabIdForBrowser(browser);
  if (auto* t = w->ws.FindTab(tid)) {
    t->url = url;
    t->blocked_count = 0;
    if (!w->priv) w->ws.Save();
    w->BroadcastState();
  }
}

void OnPageFavicon(CefRefPtr<CefBrowser> browser, const std::string& favicon_url) {
  auto w = WindowForBrowser(browser);
  if (!w) return;
  std::string tid = w->TabIdForBrowser(browser);
  if (auto* t = w->ws.FindTab(tid)) {
    t->favicon = favicon_url;
    w->BroadcastState();
  }
}

void OnPageLoading(CefRefPtr<CefBrowser> browser, bool loading, bool can_back, bool can_fwd) {
  auto w = WindowForBrowser(browser);
  if (!w) return;
  if (w->IsPeekBrowser(browser)) {
    w->peek_loading = loading;
    w->peek_can_back = can_back;
    w->peek_can_fwd = can_fwd;
    SendUiEvent(w->peek_bar_view, "peek", w->BuildPeekStateJson());
    return;
  }
  std::string tid = w->TabIdForBrowser(browser);
  if (auto* t = w->ws.FindTab(tid)) {
    t->loading = loading;
    t->can_back = can_back;
    t->can_fwd = can_fwd;
    w->BroadcastState();
  }
}

void OnPageFindResult(CefRefPtr<CefBrowser> browser, int count, int active_idx, bool) {
  auto w = WindowForBrowser(browser);
  if (!w || !w->find_open) return;
  std::ostringstream o;
  o << "{\"count\":" << count << ",\"active\":" << active_idx << "}";
  SendUiEvent(w->find_view, "result", o.str());
}

void OnPageStatusMessage(CefRefPtr<CefBrowser> browser, const std::string& url) {
  auto w = WindowForBrowser(browser);
  if (!w) return;
  if (w->hover_status_url == url) return;
  w->hover_status_url = url;
  SendUiEvent(w->sidebar_view, "hover", "{\"url\":\"" + JsonEscape(url) + "\"}");
}

void OnPageBlockedRequest(CefRefPtr<CefBrowser> browser, const std::string&) {
  auto w = WindowForBrowser(browser);
  if (!w) return;
  std::string tid = w->TabIdForBrowser(browser);
  if (auto* t = w->ws.FindTab(tid)) {
    ++t->blocked_count;
  }
}

void OnPageDownloadUpdated(int id,
                           const std::string& filename,
                           const std::string& full_path,
                           const std::string& url,
                           int64_t received,
                           int64_t total,
                           int state) {
  auto& list = Downloads();
  bool found = false;
  int prev_state = -1;
  for (auto& d : list) {
    if (d.id == id) {
      prev_state = d.state;
      d.filename = filename;
      d.full_path = full_path;
      d.url = url;
      d.received = received;
      d.total = total;
      d.state = state;
      d.updated_at = static_cast<int64_t>(std::time(nullptr));
      found = true;
      break;
    }
  }
  if (!found) {
    list.insert(list.begin(),
                {id, filename, full_path, url, received, total, state,
                 static_cast<int64_t>(std::time(nullptr))});
    if (list.size() > 100) list.resize(100);
  }
  if (state == 1 && prev_state != 1) {
    Notify("Download complete", filename);
  } else if (state == 2 && prev_state != 2) {
    Notify("Download canceled", filename);
  }
  for (auto& w : AllWindows()) {
    if (w && w->alive) w->BroadcastDownloads();
  }
}

bool OnUiBridgeMessage(CefRefPtr<CefBrowser> browser,
                       const std::string&,
                       CefRefPtr<CefListValue> args) {
  auto w = WindowForBrowser(browser);
  if (!w || !args || args->GetSize() < 3) return false;
  w->HandleUiRpc(browser, args->GetInt(0), args->GetString(1), args->GetString(2));
  return true;
}

bool OnPageHelperMessage(CefRefPtr<CefBrowser> browser,
                         const std::string& op,
                         CefRefPtr<CefListValue> args) {
  auto w = WindowForBrowser(browser);
  if (!w || !args || args->GetSize() < 2) return false;
  w->HandlePageEvent(browser, op, args->GetString(1));
  return true;
}

bool OnGlobalShortcut(CefRefPtr<CefBrowser> browser, int key, uint32_t mods, bool execute) {
  auto w = WindowForBrowser(browser);
  return w && w->HandleShortcut(browser, key, mods, execute);
}

void CloseTabForBrowser(CefRefPtr<CefBrowser> browser) {
  auto w = WindowForBrowser(browser);
  if (!w || !w->alive) return;
  if (!w->ClaimTabClose()) return;
  std::string id = w->TabIdForBrowser(browser);
  if (id.empty()) {
    if (auto* t = w->FocusedTab()) id = t->id;
    else id = w->ws.ActiveTabId();
  }
  if (!id.empty()) w->CloseTab(id);
}

void CloseOwningWindow(CefRefPtr<CefBrowser> browser) {
  auto w = WindowForBrowser(browser);
  if (!w || !w->alive || !w->window) return;
  w->RequestUserClose();
}

}  // namespace qi
