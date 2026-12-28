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
#include "permissions.h"
#include "qi.h"
#include "scheme.h"
#include "shortcuts.h"
#include "theme.h"
#include "workspace.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <filesystem>
#include <iostream>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <vector>

#include "include/cef_app.h"
#include "include/cef_command_ids.h"
#include "include/cef_id_mappers.h"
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

// Serialized non-blocking clipboard worker (namespace-scope; safe under -fno-threadsafe-statics).
// Snapshots wl-copy binary, strict allowlist env, and cwd on the UI thread before enqueueing so
// the worker never touches environ or mutable global config off-thread.
class ClipboardWorker {
 public:
  void ResetForInit() {
    std::lock_guard<std::mutex> lock(mu_);
    cancel_flag_.store(false, std::memory_order_release);
    stopped_ = false;
    has_pending_ = false;
    pending_text_.clear();
    pending_exec_.clear();
    pending_env_.clear();
    pending_cwd_.clear();
  }

  void Enqueue(const std::string& text) {
    if (text.empty() || text.size() > kMaxClipboardTextBytes ||
        text.find('\0') != std::string::npos) {
      return;
    }
    std::string exec_path;
    std::vector<std::string> env_storage;
    std::string work_dir;
    if (!PrepareWaylandClipboardInvocation("", &exec_path, &env_storage, &work_dir)) {
      return;
    }
    std::lock_guard<std::mutex> lock(mu_);
    if (stopped_) return;
    pending_text_ = text;
    pending_exec_ = std::move(exec_path);
    pending_env_ = std::move(env_storage);
    pending_cwd_ = std::move(work_dir);
    has_pending_ = true;
    if (!worker_.joinable()) {
      worker_ = std::thread([this]() { RunLoop(); });
    }
    cv_.notify_one();
  }

  void Stop() {
    cancel_flag_.store(true, std::memory_order_release);
    std::thread to_join;
    {
      std::lock_guard<std::mutex> lock(mu_);
      stopped_ = true;
      has_pending_ = false;
      pending_text_.clear();
      pending_exec_.clear();
      pending_env_.clear();
      pending_cwd_.clear();
      if (worker_.joinable()) to_join = std::move(worker_);
    }
    cv_.notify_all();
    if (to_join.joinable()) to_join.join();
  }

 private:
  void RunLoop() {
    while (true) {
      std::string text;
      std::string exec_path;
      std::vector<std::string> env_storage;
      std::string work_dir;
      {
        std::unique_lock<std::mutex> lock(mu_);
        cv_.wait(lock, [&]() { return stopped_ || has_pending_; });
        if (stopped_) return;
        text = std::move(pending_text_);
        exec_path = std::move(pending_exec_);
        env_storage = std::move(pending_env_);
        work_dir = std::move(pending_cwd_);
        has_pending_ = false;
      }
      CopyTextToWaylandClipboardPrepared(text, exec_path, env_storage, work_dir,
                                         kDefaultClipboardTimeoutMs, &cancel_flag_);
    }
  }

  std::mutex mu_;
  std::condition_variable cv_;
  std::atomic<bool> cancel_flag_{false};
  bool stopped_ = false;
  bool has_pending_ = false;
  std::string pending_text_;
  std::string pending_exec_;
  std::vector<std::string> pending_env_;
  std::string pending_cwd_;
  std::thread worker_;
};

ClipboardWorker g_clipboard_worker;

void CopyToClipboard(const std::string& text) { g_clipboard_worker.Enqueue(text); }

bool OpenExternalPath(const std::string& path, ExternalOpenKind kind) {
  std::vector<std::string> extra_strip;
  const std::string& key_env = CurrentConfig().agent_api_key_env;
  if (!key_env.empty()) extra_strip.push_back(key_env);
  return OpenExternalPathHardened(path, kind, extra_strip);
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

bool IsChromeWebStoreUrl(const std::string& url) {
  std::string norm;
  if (!NormalizeWebUrl(url, &norm, true)) return false;
  if (norm.rfind("https://", 0) != 0) return false;
  return Blocker::ExtractHost(norm) == "chromewebstore.google.com";
}

bool NeedsChromeHost(const std::string& url) {
  if (IsChromeWebStoreUrl(url)) return true;
  if (!IsSafeChromeUrl(url)) return false;
  std::string low = Lower(url);
  auto match_host = [&](const char* host) {
    std::string prefix = std::string("chrome://") + host;
    if (low.rfind(prefix, 0) != 0) return false;
    if (low.size() == prefix.size()) return true;
    char next = low[prefix.size()];
    return next == '/' || next == '?' || next == '#';
  };
  return match_host("extensions") || match_host("settings");
}

std::string FriendlyQiTitle(const std::string& url, const std::string& fallback) {
  if (IsSafeInternalQiPage(url, "settings.html")) return "Settings";
  if (IsSafeInternalQiPage(url, "profiles.html")) return "Chrome Profiles";
  if (IsSafeInternalQiPage(url, "library.html")) return "Library";
  if (IsSafeInternalQiPage(url, "newtab.html")) return "New Tab";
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
  bool priv = false;
  std::string initial_profile;
  std::string initial_url;
  std::string restore_window_id;
  std::string preferred_space_id;
  std::chrono::steady_clock::time_point last_tab_close_{};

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
  CefRefPtr<CefView> retired_chrome_toolbar;  // kept alive/hidden alongside retired_chrome_view
  CefRefPtr<CefPanel> page_area;
  CefRefPtr<CefBoxLayout> page_area_layout;
  CefRefPtr<CefPanel> primary_stack;
  CefRefPtr<CefBoxLayout> primary_layout;
  CefRefPtr<CefPanel> split_divider;
  CefRefPtr<CefPanel> split_stack;
  CefRefPtr<CefBoxLayout> split_layout;

  // Primary Chrome-style view (hosts Web Store, chrome://extensions, chrome://settings, native toolbar!)
  CefRefPtr<CefBrowserView> chrome_view;
  CefRefPtr<CefBrowserView> retired_chrome_view;  // kept alive/hidden if chrome_view self-closed
  CefRefPtr<CefBrowserViewDelegate> chrome_del;
  std::string chrome_tab_id;       // which TabModel currently owns chrome_view
  std::string chrome_view_profile; // Chrome profile directory bound to chrome_view's RequestContext
  bool chrome_view_created = false;
  bool chrome_view_self_closing = false;
  bool ext_bar_open = false;

  // Live Alloy views keyed by tab_id
  std::map<std::string, CefRefPtr<CefBrowserView>> alloy_views;
  // Immutable lowercased qi://ui/<page>.html filename bound to each UiClient Alloy tab at creation.
  // Prevents same-origin history.replaceState("/settings.html") spoofing across qi://ui/*.html pages.
  std::map<std::string, std::string> ui_alloy_tab_pages;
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
  std::string peek_view_profile;
  CefRefPtr<CefOverlayController> peek_overlay;
  bool peek_open = false;
  std::string peek_url;
  std::string peek_title;
  bool peek_loading = false;
  bool peek_can_back = false;
  bool peek_can_fwd = false;
  bool peek_media_video = false;
  bool peek_media_audio = false;

  CefRefPtr<CefBrowserView> find_view;
  CefRefPtr<CefOverlayController> find_overlay;
  bool find_open = false;
  std::string find_query;

  CefRefPtr<CefBrowserView> permission_view;
  CefRefPtr<CefOverlayController> permission_overlay;
  struct PendingPermission {
    uint64_t req_id = 0;
    bool is_media = false;
    uint64_t cef_prompt_id = 0;
    int browser_id = 0;
    std::string tab_id;
    bool is_peek = false;
    std::string profile_dir;
    CefRefPtr<CefRequestContext> request_context;
    std::string origin;
    std::string top_origin;
    uint32_t requested_mask = 0;
    std::vector<PermType> managed_types;
    std::vector<std::string> labels;
    bool can_allow_once = false;
    bool can_remember = true;
    bool is_x11_screen_share = false;
    CefRefPtr<CefMediaAccessCallback> media_cb;
    CefRefPtr<CefPermissionPromptCallback> prompt_cb;
    bool done = false;
    bool shown = false;
  };
  std::deque<PendingPermission> pending_permissions;
  uint64_t next_perm_req_id = 1;
  uint64_t active_perm_req_id = 0;

  struct OneShotMediaGrant {
    int browser_id = 0;
    std::string origin;
    PermType type = PermType::Camera;
    std::chrono::steady_clock::time_point expires{};
  };
  std::vector<OneShotMediaGrant> one_shot_grants;

  // Private-window in-memory screen-share overrides (never written to disk; bounded to kMaxPermissionOrigins)
  PermDecision priv_screen_share_default = PermDecision::Ask;
  std::map<std::string, PermDecision> priv_screen_share_sites;
  std::set<std::string> priv_known_origins;
  CefRefPtr<CefRegistration> priv_setting_observer_reg;

  void AddPrivateKnownOrigin(const std::string& orig) {
    if (orig.empty() || priv_known_origins.count(orig) > 0) return;
    if (priv_known_origins.size() >= kMaxPermissionOrigins) return;
    priv_known_origins.insert(orig);
  }

  void SetPrivateScreenShareSite(const std::string& orig, PermDecision pd) {
    if (orig.empty()) return;
    const bool existing = (priv_screen_share_sites.count(orig) > 0);
    if (!existing && priv_known_origins.count(orig) == 0 &&
        priv_known_origins.size() >= kMaxPermissionOrigins) {
      bool evicted = false;
      for (auto it = priv_known_origins.begin(); it != priv_known_origins.end(); ++it) {
        if (priv_screen_share_sites.count(*it) == 0) {
          priv_known_origins.erase(it);
          evicted = true;
          break;
        }
      }
      if (!evicted) return;
    }
    priv_known_origins.insert(orig);
    priv_screen_share_sites[orig] = pd;
  }

  CefRefPtr<CefBrowserView> agent_view;
  CefRefPtr<SizedBrowserViewDelegate> agent_del;
  bool agent_open = false;
  uint64_t agent_owner_id = 0;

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
  std::string EffectiveProfileDir() const;
  void ResolvePermissionScope(CefRefPtr<CefBrowser> browser,
                              CefRefPtr<CefRequestContext>* out_ctx,
                              std::string* out_profile);
  CefRefPtr<CefRequestContext> ContextForTab(const TabModel& tab);
  CefRefPtr<CefRequestContext> ActiveContext();
  CefRefPtr<CefBrowser> BrowserForTab(const std::string& tab_id);
  CefRefPtr<CefBrowser> FocusedPageBrowser();
  TabModel* FocusedTab();
  std::string TabIdForBrowser(CefRefPtr<CefBrowser> b);
  bool IsPeekBrowser(CefRefPtr<CefBrowser> b);
  bool IsUiAlloyPageBrowser(CefRefPtr<CefBrowser> b, const std::string& page_filename) const;
  bool OwnsBrowser(CefRefPtr<CefBrowser> b);
  bool OwnsBrowserExact(CefRefPtr<CefBrowser> b);

  void Build(CefRefPtr<CefWindow> created);
  void SyncLayout();
  void SyncViews();
  void RelayoutAll();
  void AttachChromeToolbar();
  void ApplyChromeToolbarVisibility();
  void BroadcastState();
  void BroadcastTheme();
  void BroadcastDownloads();
  void BroadcastPermissions();
  void PushPageConfig(CefRefPtr<CefBrowser> b);

  CefRefPtr<CefBrowserView> EnsureViewForTab(TabModel& tab);
  void SelectTab(const std::string& tab_id, bool focus_page = true);
  std::string OpenTab(const std::string& url,
                      bool background = false,
                      bool pinned = false,
                      const std::string& folder_id = "",
                      const std::string& space_id = "");
  void CloseTab(const std::string& tab_id);
  void CloseTabFromDoClose(const std::string& tab_id);
  void FinishClosedView(int browser_id);
  void ClosePeekAfterDoClose();
  void HandleChromeViewDoClose();
  void HandleChromeViewSelfClose();
  void ReleaseAlloyView(const std::string& tab_id);
  void ParkChromeIfOwned(const std::string& tab_id);
  bool ClaimTabClose();
  void HideInsteadOfDestroy(CefRefPtr<CefWindow> window);
  void RequestUserClose();
  bool NavigateTab(const std::string& tab_id, const std::string& url);
  bool NavigateTabToNormalizedUrl(const std::string& tab_id, const std::string& url);
  void ToggleSplit(const std::string& other_tab_id = "");
  void SelectSpace(const std::string& space_id);

  void OpenPalette(const std::string& mode);
  void ClosePalette();
  bool OpenPeek(const std::string& url);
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
  bool ExecuteAction(const std::string& action_id);

  // Permissions & media access
  void RecordOneShotGrant(int browser_id, const std::string& origin, PermType type);
  bool HasOneShotGrant(int browser_id, const std::string& origin, PermType type);
  bool IsPermissionTargetVisible(const PendingPermission& p) const;
  std::string BuildActivePromptJson() const;
  void SyncPermissionOverlay();
  void AnswerPermission(uint64_t req_id, const std::string& decision);
  void DismissPromptByCefId(uint64_t cef_prompt_id);
  void CancelPermissionsForBrowser(int browser_id, bool media_only = false);
  void CancelAllPermissions();
  std::string BuildPermissionsJson();
  std::string BuildActiveSitePermissionsJson();

  void HandleUiRpc(CefRefPtr<CefBrowser> sender,
                   int call_id,
                   const std::string& method,
                   const std::string& params_json);
  void HandlePageEvent(CefRefPtr<CefBrowser> sender,
                       const std::string& op,
                       const std::string& payload_json);
  bool HandleShortcut(CefRefPtr<CefBrowser> sender,
                      int key,
                      uint32_t mods,
                      bool execute = true,
                      bool focus_on_editable_field = false);

  std::string BuildBootstrapJson();
  std::string BuildPaletteResultsJson(const std::string& query, const std::string& mode);
  std::string BuildProfilesJson(bool refresh_inactive = false);
  std::string BuildPeekStateJson();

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
    // Same Chrome destructor abort as a main window. Mute, blank, and hide the popup.
    if (view_ && view_->GetBrowser()) {
      if (auto h = view_->GetBrowser()->GetHost()) h->SetAudioMuted(true);
      view_->GetBrowser()->StopLoad();
      if (auto f = view_->GetBrowser()->GetMainFrame()) f->LoadURL("about:blank");
    }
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
    // Keep early !alive check: Hyprland may deliver duplicate close events per Super+Q.
    if (!shell_ || !shell_->alive) return false;
    // In Chrome runtime style, DoClose is never called for chrome_view. If a page inside
    // chrome_view called window.close(), TabStripEmpty() reaches CanClose AFTER
    // CefBrowserInfo::WebContentsDestroyed() has cleared all frames (!IsValid() / !GetMainFrame()).
    // Contrast with an alert()/confirm() dialog during a real Super+Q: there IsValid() and
    // GetMainFrame() remain true, so real user closes still hide/exit normally.
    if (shell_->chrome_view && shell_->chrome_view_created) {
      auto b = shell_->chrome_view->GetBrowser();
      if (!b || !b->IsValid() || !b->GetMainFrame()) {
        if (!shell_->chrome_view_self_closing) {
          shell_->chrome_view_self_closing = true;
          auto s = shell_;
          PostToUi([s]() {
            if (s && s->alive) s->HandleChromeViewSelfClose();
          });
        }
        return false;
      }
    }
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
  bool OnKeyEvent(CefRefPtr<CefWindow>, const CefKeyEvent& event) override {
    if (!shell_ || !shell_->alive) return false;
    if (event.type != KEYEVENT_RAWKEYDOWN) return false;
    const bool repeat = (event.modifiers & EVENTFLAG_IS_REPEAT) != 0;
    const uint32_t mods = event.modifiers & ~static_cast<uint32_t>(EVENTFLAG_IS_REPEAT);
    // CefWindowDelegate::OnKeyEvent runs after page/control handlers and does not reliably
    // populate focus_on_editable_field; pass true so editable-guarded chords (Super+Delete /
    // Super+BackSpace) never bypass OnPreKeyEvent's guard when a text field is focused.
    return shell_->HandleShortcut(nullptr, event.windows_key_code, mods, !repeat, true);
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

// ---- Per-profile permissions store & Chromium content-setting observer ------

std::map<std::string, PermissionStore>& ProfilePermissionStores() {
  static std::map<std::string, PermissionStore> stores;
  return stores;
}

// Non-persistent fallback returned when PermissionsForProfile receives an invalid profile name
// (namespace-scope; safe under -fno-threadsafe-statics; never aliases onto StartupProfile()).
PermissionStore g_invalid_permission_store;

PermissionStore& PermissionsForProfile(const std::string& raw_profile) {
  std::string prof = raw_profile.empty() ? StartupProfile() : raw_profile;
  if (!ValidateProfileFolderName(prof)) {
    g_invalid_permission_store.ResetAll();
    return g_invalid_permission_store;
  }
  auto& stores = ProfilePermissionStores();
  auto it = stores.find(prof);
  if (it != stores.end()) return it->second;
  auto& st = stores[prof];
  st.Load(WorkspaceStateDir(), prof);
  if (!ActiveDataDir().empty()) {
    st.SeedOriginsFromPreferencesFile(ActiveDataDir() + "/" + prof + "/Preferences");
  }
  return st;
}

cef_content_setting_types_t PermTypeToCefContentType(PermType t) {
  switch (t) {
    case PermType::Camera: return CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA;
    case PermType::Microphone: return CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC;
    case PermType::Notifications: return CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS;
    case PermType::ScreenShare: return CEF_CONTENT_SETTING_TYPE_NUM_VALUES;
  }
  return CEF_CONTENT_SETTING_TYPE_NUM_VALUES;
}

PermDecision PermDecisionFromCef(cef_content_setting_values_t v) {
  if (v == CEF_CONTENT_SETTING_VALUE_ALLOW) return PermDecision::Allow;
  if (v == CEF_CONTENT_SETTING_VALUE_BLOCK) return PermDecision::Block;
  return PermDecision::Ask;
}

cef_content_setting_values_t PermDecisionToCef(PermDecision d, bool reset_to_default) {
  if (d == PermDecision::Allow) return CEF_CONTENT_SETTING_VALUE_ALLOW;
  if (d == PermDecision::Block) return CEF_CONTENT_SETTING_VALUE_BLOCK;
  return reset_to_default ? CEF_CONTENT_SETTING_VALUE_DEFAULT : CEF_CONTENT_SETTING_VALUE_ASK;
}

std::vector<CefRefPtr<CefRegistration>>& SettingObserverRegs() {
  static std::vector<CefRefPtr<CefRegistration>> regs;
  return regs;
}

std::set<std::string>& ObservedContextKeys() {
  static std::set<std::string> keys;
  return keys;
}

int g_suppress_setting_observer_depth = 0;

struct ScopedSuppressSettingObserver {
  ScopedSuppressSettingObserver() { ++g_suppress_setting_observer_depth; }
  ~ScopedSuppressSettingObserver() { --g_suppress_setting_observer_depth; }
};

class QiSettingObserver : public CefSettingObserver {
 public:
  explicit QiSettingObserver(std::string profile_dir) : profile_dir_(std::move(profile_dir)) {}

  void OnSettingChanged(const CefString& requesting_url,
                        const CefString&,
                        cef_content_setting_types_t content_type) override {
    if (g_suppress_setting_observer_depth > 0) return;
    if (content_type != CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA &&
        content_type != CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC &&
        content_type != CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS) {
      return;
    }
    std::string norm = NormalizePermissionOrigin(requesting_url.ToString());
    if (!norm.empty() && !profile_dir_.empty()) {
      if (auto ctx = ContextFor(profile_dir_)) {
        auto site_val = ctx->GetContentSetting(norm, norm, content_type);
        auto def_val = ctx->GetContentSetting("", "", content_type);
        if (site_val != def_val) {
          PermissionsForProfile(profile_dir_).AddKnownOrigin(norm);
        }
      }
    }
    for (auto& w : AllWindows()) {
      if (w && w->alive) w->BroadcastPermissions();
    }
  }

 private:
  std::string profile_dir_;
  IMPLEMENT_REFCOUNTING(QiSettingObserver);
};

void EnsureSettingObserver(CefRefPtr<CefRequestContext> ctx, const std::string& profile_dir) {
  if (!ctx || profile_dir.empty()) return;
  std::string key = "prof-" + profile_dir;
  if (!ObservedContextKeys().insert(key).second) return;
  if (auto reg = ctx->AddSettingObserver(new QiSettingObserver(profile_dir))) {
    SettingObserverRegs().push_back(reg);
  }
}

CefRefPtr<QiWindow> FindExactOwnerWindow(CefRefPtr<CefBrowser> browser, bool include_hidden) {
  if (!browser) return nullptr;
  for (auto& w : AllWindows()) {
    if (!w) continue;
    if (!include_hidden && !w->alive) continue;
    if (w->OwnsBrowserExact(browser)) return w;
  }
  return nullptr;
}

CefRefPtr<QiWindow> WindowForBrowser(CefRefPtr<CefBrowser> browser) {
  if (browser) {
    if (auto w = FindExactOwnerWindow(browser, false)) return w;
    // Never fall back to g_focused_window for a browser owned by a hidden window
    // or an unowned popup/DevTools window.
    return nullptr;
  }
  if (g_focused_window && g_focused_window->alive) return g_focused_window;
  for (auto it = AllWindows().rbegin(); it != AllWindows().rend(); ++it) {
    if (*it && (*it)->alive) return *it;
  }
  return nullptr;
}

// ---- QiWindow implementation ------------------------------------------------

std::string QiWindow::EffectiveProfileDir() const {
  std::string prof = ws.ActiveProfileDir();
  if (prof.empty()) prof = initial_profile;
  if (prof.empty()) prof = StartupProfile();
  return prof;
}

void QiWindow::ResolvePermissionScope(CefRefPtr<CefBrowser> browser,
                                      CefRefPtr<CefRequestContext>* out_ctx,
                                      std::string* out_profile) {
  std::string prof;
  if (browser && chrome_view && chrome_view->GetBrowser() &&
      chrome_view->GetBrowser()->IsSame(browser)) {
    prof = chrome_view_profile;
  } else if (browser && IsPeekBrowser(browser)) {
    prof = peek_view_profile;
  } else if (browser) {
    std::string tid = TabIdForBrowser(browser);
    if (const auto* tab = ws.FindTab(tid)) {
      if (const auto* sp = ws.FindSpace(tab->space_id)) prof = sp->profile_dir;
    }
  }
  if (prof.empty()) prof = EffectiveProfileDir();

  CefRefPtr<CefRequestContext> ctx;
  if (priv) {
    ctx = priv_ctx;
  } else {
    if (browser && browser->GetHost()) ctx = browser->GetHost()->GetRequestContext();
    if (!ctx) ctx = ContextFor(prof);
    EnsureSettingObserver(ctx, prof);
  }
  if (out_ctx) *out_ctx = ctx;
  if (out_profile) *out_profile = prof;
}

CefRefPtr<CefRequestContext> QiWindow::ContextForTab(const TabModel& tab) {
  if (priv) return priv_ctx;
  std::string prof;
  if (auto* sp = ws.FindSpace(tab.space_id)) prof = sp->profile_dir;
  if (prof.empty()) prof = initial_profile;
  if (prof.empty()) prof = StartupProfile();
  auto ctx = ContextFor(prof);
  EnsureSettingObserver(ctx, prof);
  return ctx;
}

CefRefPtr<CefRequestContext> QiWindow::ActiveContext() {
  if (priv) return priv_ctx;
  std::string prof = EffectiveProfileDir();
  auto ctx = ContextFor(prof);
  EnsureSettingObserver(ctx, prof);
  return ctx;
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

bool QiWindow::IsUiAlloyPageBrowser(CefRefPtr<CefBrowser> b,
                                    const std::string& page_filename) const {
  if (!b || !b->GetMainFrame()) return false;
  std::string target = Lower(page_filename);
  if (!IsSafeInternalQiPage(b->GetMainFrame()->GetURL().ToString(), target)) return false;
  for (const auto& [tid, view] : alloy_views) {
    if (!view || !view->GetBrowser() || !view->GetBrowser()->IsSame(b)) continue;
    auto pit = ui_alloy_tab_pages.find(tid);
    return pit != ui_alloy_tab_pages.end() && pit->second == target;
  }
  return false;
}

bool QiWindow::OwnsBrowser(CefRefPtr<CefBrowser> b) {
  if (!b) return false;
  auto match = [&](CefRefPtr<CefBrowserView> v) {
    return v && v->GetBrowser() && v->GetBrowser()->IsSame(b);
  };
  if (match(chrome_view) || match(sidebar_view) || match(palette_view) ||
      match(peek_bar_view) || match(peek_page_view) || match(find_view) ||
      match(agent_view) || match(permission_view)) {
    return true;
  }
  for (const auto& [tid, v] : alloy_views) {
    if (match(v)) return true;
  }
  return false;
}

bool QiWindow::OwnsBrowserExact(CefRefPtr<CefBrowser> b) {
  if (!b) return false;
  if (OwnsBrowser(b)) return true;
  if (retired_chrome_view && retired_chrome_view->GetBrowser() &&
      retired_chrome_view->GetBrowser()->IsSame(b)) {
    return true;
  }
  const int bid = b->GetIdentifier();
  for (const auto& [id, v] : pending_closed_views) {
    if (id == bid) return true;
    if (v && v->GetBrowser() && v->GetBrowser()->IsSame(b)) return true;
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
  std::string start_url;
  if (!initial_url.empty()) {
    if (!NormalizeTabUrl(initial_url, &start_url)) {
      start_url = "qi://ui/newtab.html";
    }
  }
  if (ws.Tabs().empty()) {
    std::string u = start_url.empty() ? "qi://ui/newtab.html" : start_url;
    auto& t = ws.AddTab(ws.ActiveSpaceId(), u, FriendlyQiTitle(u, u));
    ws.SetActiveTab(t.id);
  } else if (!start_url.empty() && start_url != "qi://ui/newtab.html") {
    auto& t = ws.AddTab(ws.ActiveSpaceId(), start_url, FriendlyQiTitle(start_url, start_url));
    ws.SetActiveTab(t.id);
  } else if (ws.ActiveTabId().empty()) {
    ws.SetActiveTab(ws.Tabs().front().id);
  }

  auto* first_tab = ws.FindTab(ws.ActiveTabId());
  if (!first_tab && !ws.Tabs().empty()) {
    first_tab = ws.FindTab(ws.Tabs().front().id);
  }
  if (!first_tab) {
    auto& t = ws.AddTab(ws.ActiveSpaceId(), "qi://ui/newtab.html", "New Tab");
    ws.SetActiveTab(t.id);
    first_tab = ws.FindTab(t.id);
  }
  const bool first_needs_chrome = first_tab && NeedsChromeHost(first_tab->url);
  if (first_needs_chrome) {
    first_tab->sleeping = false;
    chrome_tab_id = first_tab->id;
  } else {
    chrome_tab_id.clear();
  }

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
  chrome_view_profile = initial_profile;
  if (first_tab) {
    if (auto* sp = ws.FindSpace(first_tab->space_id); sp && !sp->profile_dir.empty()) {
      chrome_view_profile = sp->profile_dir;
    }
  }
  if (chrome_view_profile.empty()) chrome_view_profile = StartupProfile();
  chrome_view = CefBrowserView::CreateBrowserView(
      PageClient(), (first_needs_chrome && first_tab) ? first_tab->url : "about:blank",
      page_bs, nullptr, first_tab ? ContextForTab(*first_tab) : ActiveContext(), chrome_del);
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

  peek_view_profile = EffectiveProfileDir();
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

  // Permission prompt overlay (above peek/find, below command palette; does not request focus on show)
  permission_view = CefBrowserView::CreateBrowserView(
      UiClient(), "qi://ui/permission.html", ui_bs, UiExtraInfo(), ActiveContext(),
      new SizedBrowserViewDelegate({440, 146}, {320, 116}));
  permission_overlay = window->AddOverlayView(permission_view, CEF_DOCKING_MODE_CUSTOM, true);

  // Arc Command Bar overlay (Super+L / Super+T / Super+K)
  palette_view = CefBrowserView::CreateBrowserView(
      UiClient(), "qi://ui/palette.html", ui_bs, UiExtraInfo(), ActiveContext(),
      new SizedBrowserViewDelegate({680, 460}, {380, 220}));
  palette_overlay = window->AddOverlayView(palette_view, CEF_DOCKING_MODE_CUSTOM, true);

  // Show window
  window->CenterWindow({1360, 860});
  SyncViews();
  SyncLayout();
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

  if (permission_overlay && permission_overlay->IsValid()) {
    int pw = std::min(460, std::max(320, cw - 48));
    int ph = 154;
    int px = gutter_w + (cw - pw) / 2;
    int py = 14;
    permission_overlay->SetBounds({std::max(12, px), py, pw, ph});
    permission_overlay->SetVisible(active_perm_req_id != 0);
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

  std::string safe_url;
  if (!NormalizeTabUrl(tab.url, &safe_url)) {
    safe_url = "qi://ui/newtab.html";
  }
  tab.url = safe_url;

  CefBrowserSettings bs;
  bs.background_color = CurrentTheme().Argb("background", 0xFF1E1E2Eu);
  std::string qi_page = ExtractInternalQiPageName(tab.url);
  bool is_qi_page = !qi_page.empty();
  auto view = CefBrowserView::CreateBrowserView(
      is_qi_page ? UiClient() : PageClient(),
      tab.url,
      bs,
      is_qi_page ? UiExtraInfo() : nullptr,
      ContextForTab(tab),
      new SizedBrowserViewDelegate());
  alloy_views[tab.id] = view;
  if (is_qi_page) ui_alloy_tab_pages[tab.id] = qi_page;
  else ui_alloy_tab_pages.erase(tab.id);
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
  }
  ApplyChromeToolbarVisibility();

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

  if (chrome_view) chrome_view->SetPreferAccelerators(false);
  if (sidebar_view) sidebar_view->SetPreferAccelerators(false);
  if (peek_page_view) peek_page_view->SetPreferAccelerators(false);
  if (permission_view) permission_view->SetPreferAccelerators(false);
  for (auto& [tid, v] : alloy_views) {
    if (v) v->SetPreferAccelerators(false);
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
  SyncPermissionOverlay();
}

void QiWindow::BroadcastState() {
  if (!alive) return;
  std::string payload = BuildBootstrapJson();
  SendUiEvent(sidebar_view, "state", payload);
  auto notify_if_qi = [&](CefRefPtr<CefBrowserView> view) {
    if (!view || !view->GetBrowser() || !view->GetBrowser()->GetMainFrame()) return;
    std::string u = view->GetBrowser()->GetMainFrame()->GetURL().ToString();
    if (IsSafeInternalQiUrl(u)) SendUiEvent(view, "state", payload);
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
  for (auto& v : {sidebar_view, palette_view, peek_bar_view, find_view, agent_view, permission_view}) {
    SendUiEvent(v, "theme", json);
  }
  auto apply_page_or_qi = [&](CefRefPtr<CefBrowserView> view) {
    if (!view || !view->GetBrowser() || !view->GetBrowser()->GetMainFrame()) return;
    std::string u = view->GetBrowser()->GetMainFrame()->GetURL().ToString();
    if (IsSafeInternalQiUrl(u)) SendUiEvent(view, "theme", json);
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
    if (IsSafeInternalQiUrl(u)) SendUiEvent(view, "downloads", json);
  }
}

void QiWindow::BroadcastPermissions() {
  if (!alive) return;
  std::string json = BuildPermissionsJson();
  auto notify_if_settings = [&](CefRefPtr<CefBrowserView> view) {
    if (!view || !view->GetBrowser() || !view->GetBrowser()->GetMainFrame()) return;
    std::string u = view->GetBrowser()->GetMainFrame()->GetURL().ToString();
    if (IsSafeInternalQiPage(u, "settings.html")) SendUiEvent(view, "permissions", json);
  };
  notify_if_settings(chrome_view);
  for (auto& [tid, view] : alloy_views) notify_if_settings(view);
  BroadcastState();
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
  std::string url;
  if (raw_url.empty()) {
    url = "qi://ui/newtab.html";
  } else if (!NormalizeTabUrl(raw_url, &url)) {
    return "";
  }
  std::string sp = space_id.empty() ? ws.ActiveSpaceId() : space_id;
  std::string title = FriendlyQiTitle(url, url);

  // Chrome Web Store, chrome://extensions, and chrome://settings get the
  // Chrome-style view so native WebUI and extension controls work seamlessly!
  bool needs_chrome = NeedsChromeHost(url);

  TabModel& t = ws.AddTab(sp, url, title, pinned, folder_id);
  if (t.id.empty()) return "";
  std::string tid = t.id;

  if (needs_chrome && chrome_view) {
    // If another tab currently owns chrome_view, materialize an Alloy view for it
    // if it's still open, and hand chrome_view to this Web Store / extensions tab!
    if (!chrome_tab_id.empty() && chrome_tab_id != tid) {
      if (auto* prev = ws.FindTab(chrome_tab_id)) {
        prev->sleeping = true;
        prev->media_video = false;
        prev->media_audio = false;
      }
      chrome_tab_id.clear();
    }
    chrome_tab_id = tid;
    t.sleeping = false;
    if (auto b = chrome_view->GetBrowser(); b && b->GetMainFrame()) {
      b->GetMainFrame()->LoadURL(url);
    }
    if (IsChromeWebStoreUrl(url)) {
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
  ui_alloy_tab_pages.erase(tab_id);
  auto it = alloy_views.find(tab_id);
  if (it == alloy_views.end()) return;
  auto v = it->second;
  alloy_views.erase(it);
  if (auto* tab = ws.FindTab(tab_id)) {
    tab->media_video = false;
    tab->media_audio = false;
  }
  if (!v) return;
  // CloseBrowser finishes on a later turn. The view stays in pending_closed_views
  // until DoClose posts FinishClosedView (or OnPageClosed cleans up).
  v->SetVisible(false);
  if (auto b = v->GetBrowser(); b && b->GetHost()) {
    CancelPermissionsForBrowser(b->GetIdentifier());
    b->GetHost()->SetAudioMuted(true);
    pending_closed_views.push_back({b->GetIdentifier(), v});
    b->GetHost()->CloseBrowser(true);
  } else if (auto p = v->GetParentView(); p && p->AsPanel()) {
    p->AsPanel()->RemoveChildView(v);
  }
}

void QiWindow::FinishClosedView(int browser_id) {
  for (auto it = pending_closed_views.begin(); it != pending_closed_views.end(); ++it) {
    if (it->first != browser_id) continue;
    auto v = it->second;
    pending_closed_views.erase(it);
    if (v) {
      if (auto p = v->GetParentView(); p && p->AsPanel()) p->AsPanel()->RemoveChildView(v);
    }
    return;
  }
}

void QiWindow::CloseTabFromDoClose(const std::string& tab_id) {
  ui_alloy_tab_pages.erase(tab_id);
  auto it = alloy_views.find(tab_id);
  CefRefPtr<CefBrowserView> v;
  int bid = 0;
  if (it != alloy_views.end()) {
    v = it->second;
    alloy_views.erase(it);
    if (v && v->GetBrowser()) {
      bid = v->GetBrowser()->GetIdentifier();
      CancelPermissionsForBrowser(bid);
      if (auto h = v->GetBrowser()->GetHost()) h->SetAudioMuted(true);
    }
  }
  if (auto* tab = ws.FindTab(tab_id)) {
    tab->media_video = false;
    tab->media_audio = false;
    if (tab->pinned) {
      tab->sleeping = true;
      if (ws.ActiveTabId() == tab_id) {
        for (const auto& other : ws.Tabs()) {
          if (other.id != tab_id && other.space_id == tab->space_id && !other.sleeping) {
            ws.SetActiveTab(other.id);
            break;
          }
        }
      }
    } else {
      std::string space_id = tab->space_id;
      if (tab->url.rfind("qi://", 0) != 0 && tab->url != "about:blank") {
        ws.PushClosedTab(tab->url, tab->title, tab->space_id);
      }
      bool was_active = (ws.ActiveTabId() == tab_id);
      ws.RemoveTab(tab_id, true);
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
        } else {
          ws.SetActiveTab(next_id);
        }
      }
    }
  }
  if (v) {
    v->SetVisible(false);
    if (auto p = v->GetParentView(); p && p->AsPanel()) p->AsPanel()->RemoveChildView(v);
  }
  if (alive) {
    SyncViews();
    BroadcastState();
  }
}

void QiWindow::ClosePeekAfterDoClose() {
  if (peek_page_view && peek_page_view->GetBrowser()) {
    CancelPermissionsForBrowser(peek_page_view->GetBrowser()->GetIdentifier());
  }
  peek_open = false;
  peek_url.clear();
  peek_media_video = false;
  peek_media_audio = false;
  if (peek_page_view) {
    if (auto p = peek_page_view->GetParentView(); p && p->AsPanel()) {
      p->AsPanel()->RemoveChildView(peek_page_view);
    }
    peek_page_view = nullptr;
  }
  if (alive) {
    SyncLayout();
    SyncPermissionOverlay();
    if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->SetFocus(true);
  }
}

void QiWindow::HandleChromeViewDoClose() {
  if (!chrome_tab_id.empty()) {
    std::string tid = chrome_tab_id;
    CloseTab(tid);
  } else {
    ParkChromeIfOwned("");
  }
}

void QiWindow::HandleChromeViewSelfClose() {
  if (!alive || !primary_stack || !primary_layout) return;
  auto old_view = chrome_view;
  auto old_del = chrome_del;
  std::string old_tid = chrome_tab_id;
  int old_bid = (old_view && old_view->GetBrowser()) ? old_view->GetBrowser()->GetIdentifier() : 0;

  chrome_view_self_closing = false;
  chrome_view_created = false;
  chrome_tab_id.clear();
  chrome_view = nullptr;
  chrome_del = nullptr;

  if (old_del) static_cast<ChromeHostDelegate*>(old_del.get())->ClearOwner();
  ext_bar_open = false;
  if (chrome_toolbar) {
    // Keep the toolbar alive (hidden) alongside retired_chrome_view so
    // BrowserView::toolbar_ never dangles before OnDestroyed().
    chrome_toolbar->SetVisible(false);
    retired_chrome_toolbar = chrome_toolbar;
    chrome_toolbar = nullptr;
  }
  ApplyChromeToolbarVisibility();
  if (old_bid != 0) CancelPermissionsForBrowser(old_bid);
  if (old_view && old_view->GetBrowser() && old_view->GetBrowser()->GetHost()) {
    old_view->GetBrowser()->GetHost()->SetAudioMuted(true);
  }
  if (old_view) {
    // CEF Chrome-runtime invariant: a Chrome-style CefWindow hosts at most one
    // Chrome-style CefBrowserView, and destroying it while the window stays open
    // risks ChromeBrowserWidget UAF/CHECK abort. Keep it hidden until OnDestroyed().
    old_view->SetVisible(false);
    primary_layout->SetFlexForView(old_view, 0);
    retired_chrome_view = old_view;
  }

  if (!old_tid.empty()) {
    if (auto* t = ws.FindTab(old_tid)) {
      t->media_video = false;
      t->media_audio = false;
    }
    CloseTab(old_tid);
  } else {
    SyncViews();
    BroadcastState();
  }
  SyncLayout();
}

void QiWindow::ParkChromeIfOwned(const std::string& tab_id) {
  if (!tab_id.empty() && chrome_tab_id != tab_id) return;
  if (!tab_id.empty()) {
    if (auto* tab = ws.FindTab(tab_id)) {
      tab->media_video = false;
      tab->media_audio = false;
    }
  }
  chrome_tab_id.clear();
  if (chrome_view && chrome_view->GetBrowser()) {
    CancelPermissionsForBrowser(chrome_view->GetBrowser()->GetIdentifier());
    if (chrome_view->GetBrowser()->GetMainFrame()) {
      chrome_view->GetBrowser()->GetMainFrame()->LoadURL("about:blank");
    }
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

bool QiWindow::NavigateTab(const std::string& tab_id, const std::string& raw_url) {
  std::string url = NormalizeInputToUrl(raw_url, CurrentConfig());
  return NavigateTabToNormalizedUrl(tab_id, url);
}

bool QiWindow::NavigateTabToNormalizedUrl(const std::string& tab_id, const std::string& raw_url) {
  std::string url;
  if (!NormalizeTabUrl(raw_url, &url)) return false;
  auto* tab = ws.FindTab(tab_id);
  if (!tab) {
    return !OpenTab(url, false).empty();
  }

  // Strictly maintain the UiClient vs PageClient security boundary across
  // Alloy views, per-page qi://ui/<page>.html isolation, AND when transitioning off chrome_view!
  std::string want_qi_page = ExtractInternalQiPageName(url);
  bool want_ui = !want_qi_page.empty();
  auto pit = ui_alloy_tab_pages.find(tab_id);
  std::string cur_qi_page = (pit != ui_alloy_tab_pages.end()) ? pit->second : "";
  bool was_ui = !cur_qi_page.empty();
  bool needs_chrome = NeedsChromeHost(url);

  if (needs_chrome && tab_id != chrome_tab_id && chrome_view) {
    // Move this tab onto chrome_view so Web Store installs work natively
    ReleaseAlloyView(tab_id);
    if (!chrome_tab_id.empty()) {
      if (auto* prev = ws.FindTab(chrome_tab_id)) {
        prev->sleeping = true;
        prev->media_video = false;
        prev->media_audio = false;
      }
    }
    chrome_tab_id = tab_id;
    tab->url = url;
    tab->blocked_count = 0;
    tab->sleeping = false;
    if (IsChromeWebStoreUrl(url)) ext_bar_open = true;
    if (auto b = chrome_view->GetBrowser(); b && b->GetMainFrame()) b->GetMainFrame()->LoadURL(url);
    ws.Save();
    SyncViews();
    BroadcastState();
    return true;
  }

  if (want_ui && tab_id == chrome_tab_id) {
    // Never load a privileged qi:// UI page inside chrome_view (which uses PageClient).
    ParkChromeIfOwned(tab_id);
    tab->url = url;
    tab->blocked_count = 0;
    EnsureViewForTab(*tab);
    ws.Save();
    SyncViews();
    BroadcastState();
    return true;
  }

  if ((want_ui != was_ui || (want_ui && want_qi_page != cur_qi_page)) &&
      tab_id != chrome_tab_id) {
    ReleaseAlloyView(tab_id);
    tab->url = url;
    tab->blocked_count = 0;
    EnsureViewForTab(*tab);
    ws.Save();
    SyncViews();
    BroadcastState();
    return true;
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
  return true;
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

bool QiWindow::OpenPeek(const std::string& raw_url) {
  std::string url;
  if (!NormalizeWebUrl(raw_url, &url, false)) return false;
  if (!peek_page_view && peek_panel) {
    CefBrowserSettings page_bs;
    page_bs.background_color = CurrentTheme().Argb("background", 0xFF1E1E2Eu);
    peek_view_profile = EffectiveProfileDir();
    peek_page_view = CefBrowserView::CreateBrowserView(
        PageClient(), url, page_bs, nullptr, ActiveContext(),
        new SizedBrowserViewDelegate({400, 300}, {1, 1}));
    peek_page_view->SetPreferAccelerators(false);
    peek_panel->AddChildView(peek_page_view);
    if (auto layout = peek_panel->GetLayout(); layout && layout->AsBoxLayout()) {
      layout->AsBoxLayout()->SetFlexForView(peek_page_view, 1);
    }
  }
  peek_open = true;
  peek_url = url;
  peek_title = Blocker::ExtractHost(url);
  peek_loading = true;
  peek_can_back = false;
  peek_can_fwd = false;
  peek_media_video = false;
  peek_media_audio = false;
  if (peek_page_view && peek_page_view->GetBrowser() && peek_page_view->GetBrowser()->GetMainFrame()) {
    peek_page_view->GetBrowser()->GetMainFrame()->LoadURL(url);
  }
  SyncLayout();
  SyncPermissionOverlay();
  SendUiEvent(peek_bar_view, "peek", BuildPeekStateJson());
  if (peek_page_view && peek_page_view->GetBrowser() && peek_page_view->GetBrowser()->GetHost()) {
    peek_page_view->GetBrowser()->GetHost()->SetFocus(true);
  }
  return true;
}

void QiWindow::ClosePeek() {
  if (!peek_open) return;
  peek_open = false;
  peek_url.clear();
  peek_media_video = false;
  peek_media_audio = false;
  if (peek_page_view && peek_page_view->GetBrowser()) {
    CancelPermissionsForBrowser(peek_page_view->GetBrowser()->GetIdentifier());
    if (peek_page_view->GetBrowser()->GetMainFrame()) {
      peek_page_view->GetBrowser()->GetMainFrame()->LoadURL("about:blank");
    }
  }
  SyncLayout();
  SyncPermissionOverlay();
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
  std::vector<std::string> sp_tabs = ws.VisibleSpaceTabIds(ws.ActiveSpaceId());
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
  std::vector<std::string> sp_tabs = ws.VisibleSpaceTabIds(ws.ActiveSpaceId());
  if (sp_tabs.empty()) return;
  size_t idx = (num == 9) ? sp_tabs.size() - 1 : static_cast<size_t>(num - 1);
  if (idx < sp_tabs.size()) SelectTab(sp_tabs[idx], true);
}

void QiWindow::DuplicateFocusedTab() {
  if (auto* t = FocusedTab()) OpenTab(t->url);
}

void QiWindow::ToggleFavoriteFocusedTab() {
  auto* t = FocusedTab();
  if (!t) return;
  std::string norm_url;
  if (!NormalizeWebUrl(t->url, &norm_url, false)) return;
  for (const auto& f : ws.Favorites()) {
    if (f.url == norm_url) {
      ws.RemoveFavorite(f.id);
      BroadcastState();
      return;
    }
  }
  std::string safe_fav = SanitizeFaviconUrl(t->favicon);
  ws.AddFavorite(norm_url, t->title.empty() ? norm_url : t->title, safe_fav);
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
  if (!chrome_view && !chrome_toolbar) {
    ext_bar_open = false;
  } else {
    bool next = (force_state < 0) ? !ext_bar_open : (force_state != 0);
    ext_bar_open = next;
  }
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
    if (agent_view->GetBrowser()->GetMainFrame() &&
        IsSafeInternalQiPage(agent_view->GetBrowser()->GetMainFrame()->GetURL().ToString(),
                             "agent.html")) {
      SendUiEvent(agent_view, "opened", BuildBootstrapJson());
      SendUiEvent(agent_view, "agent.acp.state", Acp().SnapshotJson());
    }
    agent_view->GetBrowser()->GetHost()->SetFocus(true);
  }
}

void QiWindow::SetSidebarMode(const std::string& mode, bool pinned) {
  if (!IsValidSidebarMode(mode)) return;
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
  while (ws.PopClosedTab(&item)) {
    std::string safe_url;
    if (!NormalizeTabUrl(item.url, &safe_url)) continue;
    if (!OpenTab(safe_url, false, false, "", item.space_id).empty()) return;
  }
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
  std::string origin;
  int blocked = 0;
  std::vector<std::string> hidden;
  bool site_allowed = false;
  bool site_media_video = false;
  bool site_media_audio = false;
  if (auto* t = FocusedTab()) {
    host = Blocker::ExtractHost(t->url);
    origin = NormalizePermissionOrigin(t->url);
    blocked = t->blocked_count;
    hidden = Blocker::Instance().HiddenSelectorsFor(host);
    site_allowed = Blocker::Instance().IsSiteAllowed(host);
    site_media_video = t->media_video;
    site_media_audio = t->media_audio;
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
    << "\"wayland\":" << (IsWaylandSession() ? "true" : "false") << ","
    << "\"focused_pane\":\"" << focused_pane << "\","
    << "\"hover_url\":\"" << JsonEscape(hover_status_url) << "\","
    << "\"profiles\":" << BuildProfilesJson() << ","
    << "\"extensions\":" << ChromeExtensionsJson(prof) << ","
    << "\"downloads\":" << DownloadsJson() << ","
    << "\"site\":{\"host\":\"" << JsonEscape(host)
    << "\",\"origin\":\"" << JsonEscape(origin)
    << "\",\"blocked\":" << blocked
    << ",\"allowed\":" << (site_allowed ? "true" : "false")
    << ",\"hidden_count\":" << hidden.size()
    << ",\"media_video\":" << (site_media_video ? "true" : "false")
    << ",\"media_audio\":" << (site_media_audio ? "true" : "false")
    << ",\"permissions\":" << BuildActiveSitePermissionsJson() << "},"
    << "\"hidden_all\":" << Blocker::Instance().HiddenAllJson() << ","
    << "\"shortcuts\":" << ShortcutsBootstrapJson() << ","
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

  auto add_actions = [&](int base_score) {
    for (const auto& a : AllUiShortcuts()) {
      if (!a.show_in_palette) continue;
      bool match = q.empty() || ContainsI(a.label, q) || ContainsI(a.action_id, q) || ContainsI(a.aliases, q);
      if (!match) continue;
      int sc = base_score;
      if (!q.empty() && Lower(a.label) == Lower(q)) sc += 500;
      else if (!q.empty() && Lower(a.label).rfind(Lower(q), 0) == 0) sc += 200;
      rows.push_back({"action", a.action_id, a.label, "", "", a.keys, "Action", sc});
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
  auto ok = [&](const std::string& json = "{\"ok\":true}") { SendUiReply(sender, call_id, true, json); };
  auto fail = [&](const std::string& err) { SendUiReply(sender, call_id, false, err); };

  if (!alive || closing) {
    fail("Window is closing");
    return;
  }

  // Enforce pre-parse payload bounds before invoking CefParseJSON on the UI thread.
  static constexpr size_t kMaxUiRpcParamsBytes = 2 * 1024 * 1024;
  static constexpr size_t kMaxAcpControlParamsBytes = 64 * 1024;
  if (params_json.size() > kMaxUiRpcParamsBytes) {
    fail("IPC payload exceeds maximum size");
    return;
  }
  if (method.rfind("agent.acp.", 0) == 0 && method != "agent.acp.prompt" &&
      params_json.size() > kMaxAcpControlParamsBytes) {
    fail("ACP IPC payload exceeds maximum size");
    return;
  }
  if (method == "agent.send" && params_json.size() > kMaxAgentSendParamsBytes) {
    fail("agent.send payload exceeds maximum size");
    return;
  }

  CefRefPtr<CefDictionaryValue> p;
  if (params_json.empty()) {
    p = CefDictionaryValue::Create();
  } else {
    auto parsed = CefParseJSON(params_json, JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) {
      fail("Invalid IPC parameters");
      return;
    }
    p = parsed->GetDictionary();
  }

  // Classify the verified WebUI sender once and enforce centralized method->page authorization.
  const std::string sender_url =
      (sender && sender->GetMainFrame()) ? sender->GetMainFrame()->GetURL().ToString() : "";
  UiSenderKind sender_kind = UiSenderKind::Other;
  if (sender && sidebar_view && sidebar_view->GetBrowser() &&
      sidebar_view->GetBrowser()->IsSame(sender) &&
      IsSafeInternalQiPage(sender_url, "sidebar.html")) {
    sender_kind = UiSenderKind::Sidebar;
  } else if (sender && peek_bar_view && peek_bar_view->GetBrowser() &&
             peek_bar_view->GetBrowser()->IsSame(sender) &&
             IsSafeInternalQiPage(sender_url, "peek.html")) {
    sender_kind = UiSenderKind::PeekBar;
  } else if (sender && permission_view && permission_view->GetBrowser() &&
             permission_view->GetBrowser()->IsSame(sender) &&
             IsSafeInternalQiPage(sender_url, "permission.html")) {
    sender_kind = UiSenderKind::Permission;
  } else if (sender && agent_view && agent_view->GetBrowser() &&
             agent_view->GetBrowser()->IsSame(sender) &&
             IsSafeInternalQiPage(sender_url, "agent.html")) {
    sender_kind = UiSenderKind::Agent;
  } else if (IsUiAlloyPageBrowser(sender, "settings.html")) {
    sender_kind = UiSenderKind::SettingsTab;
  } else if (IsUiAlloyPageBrowser(sender, "profiles.html")) {
    sender_kind = UiSenderKind::ProfilesTab;
  } else if (IsUiAlloyPageBrowser(sender, "library.html")) {
    sender_kind = UiSenderKind::LibraryTab;
  } else if (IsUiAlloyPageBrowser(sender, "newtab.html")) {
    sender_kind = UiSenderKind::NewtabTab;
  }

  if (!IsUiRpcAuthorized(method, sender_kind)) {
    fail("Unauthorized");
    return;
  }

  auto opt_string_valid = [&](const char* key) -> bool {
    return !p->HasKey(key) || p->GetType(key) == VTYPE_STRING;
  };
  auto req_string_valid = [&](const char* key) -> bool {
    return p->HasKey(key) && p->GetType(key) == VTYPE_STRING;
  };

  if (method == "app.bootstrap") { ok(BuildBootstrapJson()); return; }
  if (method == "theme.get") { ok(CurrentTheme().ToJson()); return; }

  // ---- Tabs ----
  if (method == "tab.select") { SelectTab(p->GetString("id"), true); ok(); return; }
  if (method == "tab.create") {
    std::string raw_url = p->GetString("url");
    std::string url = raw_url.empty() ? "" : NormalizeInputToUrl(raw_url, CurrentConfig());
    std::string id = OpenTab(url, p->GetBool("background"),
                             p->GetBool("pinned"), p->GetString("folder_id"), p->GetString("space_id"));
    if (id.empty()) { fail("Invalid tab URL"); return; }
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
    if (!NavigateTab(id, p->GetString("url"))) {
      fail("Invalid navigation URL");
      return;
    }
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
      std::string safe_url;
      if (!NormalizeTabUrl(t->pinned_url, &safe_url) ||
          !NavigateTabToNormalizedUrl(id, safe_url)) {
        fail("Invalid pinned URL");
        return;
      }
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
    if (auto* t = ws.FindTab(id)) {
      if (OpenTab(t->url, false, false, "", t->space_id).empty()) {
        fail("Invalid tab URL");
        return;
      }
    }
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
    auto* t = ws.RestoreArchived(p->GetString("id"));
    if (!t) { fail("Unable to restore archived tab"); return; }
    SelectTab(t->id, true);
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
    if (!opt_string_valid("url")) {
      fail("Invalid URL");
      return;
    }
    std::string u = p->GetString("url").ToString();
    if (u.empty()) {
      if (auto* t = FocusedTab()) u = t->url;
    }
    if (u.size() > kMaxWebUrlBytesLimit || HasControlOrInvisibleUnicode(u)) {
      fail("Invalid URL");
      return;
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
    auto* t = FocusedTab();
    std::string safe_url;
    if (!t || !NormalizeWebUrl(t->url, &safe_url, true)) {
      fail("View source is only available for HTTP/HTTPS pages");
      return;
    }
    if (OpenTab("view-source:" + safe_url, false).empty()) {
      fail("Invalid source URL");
      return;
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
      std::string url;
      if (!NormalizeTabUrl(t->url, &url) || IsSafeInternalQiUrl(url)) {
        fail("URL cannot be opened in Chrome host");
        return;
      }
      if (chrome_tab_id != id && chrome_view) {
        ReleaseAlloyView(id);
        if (!chrome_tab_id.empty()) {
          if (auto* prev = ws.FindTab(chrome_tab_id)) {
            prev->sleeping = true;
            prev->media_video = false;
            prev->media_audio = false;
          }
        }
        chrome_tab_id = id;
        t->url = url;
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
  if (method == "space.select") {
    if (!req_string_valid("id")) { fail("Invalid space id"); return; }
    SelectSpace(p->GetString("id"));
    ok();
    return;
  }
  if (method == "space.create") {
    if (!opt_string_valid("name") || !opt_string_valid("icon") ||
        !opt_string_valid("color_key") || !opt_string_valid("profile")) {
      fail("Invalid space parameters");
      return;
    }
    std::string prof = p->GetString("profile").ToString();
    if (!prof.empty() &&
        (!ValidateProfileFolderName(prof) ||
         (!KnownProfileFolder(ActiveRoot(), prof) && !(priv && prof == initial_profile)))) {
      fail("Invalid profile directory");
      return;
    }
    auto& sp = ws.CreateSpace(p->GetString("name"), p->GetString("icon"),
                              p->GetString("color_key"), prof);
    SelectSpace(sp.id);
    ok("{\"id\":\"" + JsonEscape(sp.id) + "\"}");
    return;
  }
  if (method == "space.update") {
    if (!req_string_valid("id") || !opt_string_valid("name") || !opt_string_valid("icon") ||
        !opt_string_valid("color_key") || !opt_string_valid("profile")) {
      fail("Invalid space parameters");
      return;
    }
    std::string prof = p->GetString("profile").ToString();
    if (!prof.empty() &&
        (!ValidateProfileFolderName(prof) ||
         (!KnownProfileFolder(ActiveRoot(), prof) && !(priv && prof == initial_profile)))) {
      fail("Invalid profile directory");
      return;
    }
    ws.UpdateSpace(p->GetString("id"), p->GetString("name"), p->GetString("icon"),
                   p->GetString("color_key"), prof);
    BroadcastState();
    ok();
    return;
  }
  if (method == "space.delete") {
    if (!req_string_valid("id")) { fail("Invalid space id"); return; }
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
      if (auto* t = FocusedTab()) {
        url = t->url;
        if (title.empty()) title = t->title;
        if (fav.empty()) fav = t->favicon;
      }
    }
    std::string norm_url;
    if (!NormalizeWebUrl(url, &norm_url, false)) {
      fail("Invalid favorite URL");
      return;
    }
    std::string safe_fav = SanitizeFaviconUrl(fav);
    auto& added = ws.AddFavorite(norm_url, title, safe_fav);
    if (added.id.empty()) {
      fail("Invalid favorite URL");
      return;
    }
    BroadcastState();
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
    std::string norm_url;
    std::string existing_tab_id;
    if (!ws.ResolveFavoriteOpenUrl(p->GetString("url").ToString(), &norm_url, &existing_tab_id)) {
      fail("Invalid favorite URL");
      return;
    }
    if (!existing_tab_id.empty()) {
      SelectTab(existing_tab_id, true);
      ok();
      return;
    }
    if (OpenTab(norm_url, false).empty()) {
      fail("Invalid favorite URL");
      return;
    }
    ok();
    return;
  }

  // ---- Sidebar ----
  if (method == "sidebar.setMode") {
    std::string mode = p->GetString("mode").ToString();
    if (!IsValidSidebarMode(mode)) {
      fail("Invalid sidebar mode");
      return;
    }
    SetSidebarMode(mode, p->GetBool("pinned"));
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
    ExecuteAction(a);
    ok();
    return;
  }

  // ---- Link Peek ----
  if (method == "peek.open") {
    std::string raw_url = p->GetString("url");
    if (raw_url.empty()) {
      fail("Invalid peek URL");
      return;
    }
    if (!OpenPeek(NormalizeInputToUrl(raw_url, CurrentConfig()))) {
      fail("Invalid peek URL");
      return;
    }
    ok();
    return;
  }
  if (method == "peek.close") { ClosePeek(); ok(); return; }
  if (method == "peek.expandToTab") {
    std::string u = peek_url;
    ClosePeek();
    if (!u.empty() && OpenTab(u, false).empty()) {
      fail("Invalid peek URL");
      return;
    }
    ok();
    return;
  }
  if (method == "peek.openInSplit") {
    std::string u = peek_url;
    ClosePeek();
    if (!u.empty()) {
      std::string tid = OpenTab(u, true);
      if (tid.empty()) {
        fail("Invalid peek URL");
        return;
      }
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
    if (!opt_string_valid("root") || !opt_string_valid("dir") || !opt_string_valid("root_dir")) {
      fail("Invalid profile parameters");
      return;
    }
    std::string root_id = p->GetString("root").ToString();
    std::string dir = p->GetString("dir").ToString();
    std::string root_dir = p->GetString("root_dir").ToString();
    if (!dir.empty() && !ValidateProfileFolderName(dir)) {
      fail("Invalid profile directory");
      return;
    }
    const bool same_root =
        root_id.empty() ||
        (root_id == ActiveRoot().id && (root_dir.empty() || root_dir == ActiveRoot().dir));
    if (same_root) {
      if (!root_dir.empty() && root_dir != ActiveRoot().dir) {
        fail("Invalid browser root directory");
        return;
      }
      if (!dir.empty() && !KnownProfileFolder(ActiveRoot(), dir)) {
        fail("Unknown profile directory");
        return;
      }
      OpenNewWindow(dir, "qi://ui/newtab.html", false);
    } else {
      if (root_id == "custom" || dir.empty()) {
        fail("Invalid profile or browser root");
        return;
      }
      ChromeRoot target = RootById(root_id);
      if (target.id.empty() || target.dir.empty()) {
        fail("Unknown browser root");
        return;
      }
      if (!root_dir.empty() && root_dir != target.dir) {
        fail("Invalid browser root directory");
        return;
      }
      if (!KnownProfileFolder(target, dir)) {
        fail("Unknown profile directory");
        return;
      }
      SpawnForRoot(target.id, dir, "");
    }
    ok();
    return;
  }

  // ---- Library (History, Bookmarks, Downloads) ----
  if (method == "library.history") {
    if (!opt_string_valid("query")) {
      fail("Invalid query");
      return;
    }
    if (priv) {
      ok("[]");
      return;
    }
    auto hist = QueryChromeHistory(ws.ActiveProfileDir(), p->GetString("query").ToString(), 150);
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
  if (method == "download.open" || method == "download.reveal") {
    if (!req_string_valid("path")) {
      fail("Invalid download path");
      return;
    }
    std::vector<std::string> completed_paths;
    for (const auto& d : Downloads()) {
      if (d.state == 1 && !d.full_path.empty()) completed_paths.push_back(d.full_path);
    }
    std::string matched;
    if (!IsAllowedTrackedPath(p->GetString("path").ToString(), completed_paths, &matched)) {
      fail("Download path is not an active completed download");
      return;
    }
    if (method == "download.open") {
      if (!OpenExternalPath(matched, ExternalOpenKind::FileOnly)) {
        fail("Failed to open download");
        return;
      }
    } else {
      std::string parent = fs::path(matched).parent_path().string();
      if (parent.empty() || parent == "/" ||
          !OpenExternalPath(parent, ExternalOpenKind::DirectoryOnly)) {
        fail("Failed to reveal download");
        return;
      }
    }
    ok();
    return;
  }

  // ---- Config & Blocker ----
  auto is_agent_view_sender = [&]() -> bool {
    return sender && sender->GetMainFrame() && agent_view && agent_view->GetBrowser() &&
           agent_view->GetBrowser()->IsSame(sender) &&
           IsSafeInternalQiPage(sender->GetMainFrame()->GetURL().ToString(), "agent.html");
  };
  auto is_settings_ui_sender = [&]() -> bool {
    return IsUiAlloyPageBrowser(sender, "settings.html");
  };

  if (method == "config.update") {
    if (!is_settings_ui_sender()) {
      fail("Unauthorized");
      return;
    }
    Config cfg;
    std::string err;
    bool acp_custom_changed = false;
    if (!ApplyConfigUpdateJson(CurrentConfig(), params_json, &cfg, &err, &acp_custom_changed)) {
      fail(err.empty() ? "Invalid config update" : err);
      return;
    }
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
    if (!is_agent_view_sender() && !is_settings_ui_sender()) {
      fail("Unauthorized");
      return;
    }
    if ((p->HasKey("refresh") && p->GetType("refresh") != VTYPE_BOOL) ||
        (p->HasKey("autoConnect") && p->GetType("autoConnect") != VTYPE_BOOL)) {
      fail("Invalid ACP status parameters");
      return;
    }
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
    if (!is_agent_view_sender() && !is_settings_ui_sender()) {
      fail("Unauthorized");
      return;
    }
    if (!p->HasKey("id") || p->GetType("id") != VTYPE_STRING ||
        (p->HasKey("force") && p->GetType("force") != VTYPE_BOOL)) {
      fail("Invalid harness selection parameters");
      return;
    }
    std::string hid = p->GetString("id").ToString();
    bool force = p->GetBool("force");
    std::string err;
    if (!Acp().SelectHarness(hid, CurrentConfig(), force, &err)) {
      fail(err.empty() ? "Failed to select ACP harness" : err);
      return;
    }
    Config cfg = CurrentConfig();
    if (cfg.agent_acp_harness != hid) {
      cfg.agent_acp_harness = hid;
      UpdateConfig(cfg);
    }
    std::string snap = Acp().SnapshotJson();
    BroadcastAcpEvent("agent.acp.state", snap);
    ok(snap);
    return;
  }
  if (method == "agent.acp.setModel") {
    if (!is_agent_view_sender() && !is_settings_ui_sender()) {
      fail("Unauthorized");
      return;
    }
    if (!p->HasKey("model") || p->GetType("model") != VTYPE_STRING) {
      fail("Invalid model identifier");
      return;
    }
    std::string model = p->GetString("model").ToString();
    std::string err;
    if (!Acp().SetModel(model, &err)) {
      fail(err.empty() ? "Invalid model identifier" : err);
      return;
    }
    ok(Acp().SnapshotJson());
    return;
  }
  if (method == "agent.acp.setEffort") {
    if (!is_agent_view_sender() && !is_settings_ui_sender()) {
      fail("Unauthorized");
      return;
    }
    if (!p->HasKey("effort") || p->GetType("effort") != VTYPE_STRING) {
      fail("Invalid effort identifier");
      return;
    }
    std::string effort = p->GetString("effort").ToString();
    std::string err;
    if (!Acp().SetEffort(effort, &err)) {
      fail(err.empty() ? "Invalid effort identifier" : err);
      return;
    }
    ok(Acp().SnapshotJson());
    return;
  }
  if (method == "agent.acp.newSession") {
    if (!is_agent_view_sender()) {
      fail("Unauthorized");
      return;
    }
    std::string err;
    if (!Acp().NewSession(CurrentConfig(), &err)) {
      fail(err.empty() ? "Failed to start new ACP session" : err);
      return;
    }
    ok(Acp().SnapshotJson());
    return;
  }
  if (method == "agent.acp.prompt") {
    if (!is_agent_view_sender()) {
      fail("Unauthorized");
      return;
    }
    if (!p->HasKey("reqId") || p->GetType("reqId") != VTYPE_STRING ||
        !p->HasKey("text") || p->GetType("text") != VTYPE_STRING ||
        (p->HasKey("pageContext") && p->GetType("pageContext") != VTYPE_STRING)) {
      fail("Invalid ACP prompt parameters");
      return;
    }
    std::string req_id = p->GetString("reqId").ToString();
    std::string text = p->GetString("text").ToString();
    std::string page_ctx = p->HasKey("pageContext") ? p->GetString("pageContext").ToString() : "";
    std::string err;
    if (!Acp().SendPrompt(req_id, text, page_ctx, CurrentConfig(), &err)) {
      fail(err.empty() ? "Failed to send ACP prompt" : err);
      return;
    }
    ok();
    return;
  }
  if (method == "agent.acp.cancel") {
    if (!is_agent_view_sender()) {
      fail("Unauthorized");
      return;
    }
    Acp().CancelPrompt();
    ok();
    return;
  }
  if (method == "agent.acp.respondPermission") {
    if (!is_agent_view_sender()) {
      fail("Unauthorized");
      return;
    }
    if (!p->HasKey("requestId") || p->GetType("requestId") != VTYPE_STRING ||
        (p->HasKey("optionId") && p->GetType("optionId") != VTYPE_STRING) ||
        (p->HasKey("cancelled") && p->GetType("cancelled") != VTYPE_BOOL)) {
      fail("Invalid permission response parameters");
      return;
    }
    std::string req_id = p->GetString("requestId").ToString();
    std::string opt_id = p->HasKey("optionId") ? p->GetString("optionId").ToString() : "";
    bool cancelled = p->HasKey("cancelled") ? p->GetBool("cancelled") : false;
    std::string err;
    if (!Acp().RespondPermission(req_id, opt_id, cancelled, &err)) {
      fail(err.empty() ? "Invalid permission response" : err);
      return;
    }
    ok();
    return;
  }
  if (method == "agent.readPage") {
    if (!is_agent_view_sender()) {
      fail("Unauthorized");
      return;
    }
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
    if (!alive || closing) {
      fail("Window is closing");
      return;
    }
    if (!is_agent_view_sender()) {
      fail("Unauthorized");
      return;
    }
    if (!p->HasKey("reqId") || p->GetType("reqId") != VTYPE_STRING ||
        !p->HasKey("body") || p->GetType("body") != VTYPE_STRING) {
      fail("Invalid agent.send parameters");
      return;
    }
    std::string req_id = p->GetString("reqId").ToString();
    std::string body = p->GetString("body").ToString();
    std::string val_err;
    if (!ValidateAgentSendRequest(req_id, body, &val_err)) {
      fail(val_err.empty() ? "Invalid or oversized agent.send payload" : val_err);
      return;
    }
    CefRefPtr<QiWindow> self(this);
    std::string start_err;
    bool started = StartAgentCompletion(
        agent_owner_id, req_id, body, ActiveContext(),
        [self, req_id](const std::string& delta) {
          if (!self->alive || self->closing || !self->agent_view ||
              !self->agent_view->GetBrowser() || !self->agent_view->GetBrowser()->GetMainFrame() ||
              !IsSafeInternalQiPage(self->agent_view->GetBrowser()->GetMainFrame()->GetURL().ToString(),
                                    "agent.html")) {
            return;
          }
          SendUiEvent(self->agent_view, "agent.delta",
                      "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"delta\":\"" + JsonEscape(delta) + "\"}");
        },
        [self, req_id](bool success, const std::string& err) {
          if (!self->alive || self->closing || !self->agent_view ||
              !self->agent_view->GetBrowser() || !self->agent_view->GetBrowser()->GetMainFrame() ||
              !IsSafeInternalQiPage(self->agent_view->GetBrowser()->GetMainFrame()->GetURL().ToString(),
                                    "agent.html")) {
            return;
          }
          SendUiEvent(self->agent_view, "agent.done",
                      "{\"reqId\":\"" + JsonEscape(req_id) + "\",\"ok\":" + (success ? "true" : "false") +
                          ",\"error\":\"" + JsonEscape(err) + "\"}");
        },
        &start_err);
    if (!started) {
      fail(start_err.empty() ? "Failed to start agent completion" : start_err);
      return;
    }
    ok();
    return;
  }

  // ---- Permissions & Privacy ----
  if (method == "permission.current") {
    ok(BuildActivePromptJson());
    return;
  }
  if (method == "permission.respond") {
    if (!p->HasKey("reqId") || p->GetType("reqId") != VTYPE_INT || p->GetInt("reqId") <= 0 ||
        !req_string_valid("decision")) {
      fail("Invalid permission response parameters");
      return;
    }
    uint64_t req_id = static_cast<uint64_t>(p->GetInt("reqId"));
    std::string decision = p->GetString("decision").ToString();
    if (decision != "allow" && decision != "allow_once" && decision != "block" &&
        decision != "dismiss") {
      fail("Invalid permission decision");
      return;
    }
    if (req_id == 0 || req_id != active_perm_req_id) { fail("Stale permission request"); return; }
    AnswerPermission(req_id, decision);
    ok();
    return;
  }
  if (method == "permissions.list") {
    ok(BuildPermissionsJson());
    return;
  }
  if (method == "permissions.setDefault") {
    if (!req_string_valid("type") || !req_string_valid("value")) {
      fail("Invalid permission type or value");
      return;
    }
    PermType pt;
    PermDecision pd;
    if (!ParsePermType(p->GetString("type").ToString(), &pt) ||
        !ParsePermDecision(p->GetString("value").ToString(), &pd)) {
      fail("Invalid permission type or value");
      return;
    }
    if (pt == PermType::ScreenShare) {
      if (!IsWaylandSession() && pd == PermDecision::Allow) pd = PermDecision::Ask;
      if (priv) priv_screen_share_default = pd;
      else PermissionsForProfile(EffectiveProfileDir()).SetScreenShareDefault(pd);
    } else if (!priv) {
      if (auto ctx = ActiveContext()) {
        ctx->SetContentSetting("", "", PermTypeToCefContentType(pt), PermDecisionToCef(pd, false));
      }
    }
    BroadcastPermissions();
    ok(BuildPermissionsJson());
    return;
  }
  if (method == "permissions.setSite") {
    if (!req_string_valid("origin") || !req_string_valid("type") || !req_string_valid("value")) {
      fail("Invalid origin, type, or value");
      return;
    }
    std::string orig = NormalizePermissionOrigin(p->GetString("origin").ToString());
    PermType pt;
    PermDecision pd;
    if (orig.empty() || !ParsePermType(p->GetString("type").ToString(), &pt) ||
        !ParsePermDecision(p->GetString("value").ToString(), &pd)) {
      fail("Invalid origin, type, or value");
      return;
    }
    if (pt == PermType::ScreenShare) {
      if (!IsWaylandSession() && pd == PermDecision::Allow) pd = PermDecision::Ask;
      if (priv) {
        SetPrivateScreenShareSite(orig, pd);
      } else {
        PermissionsForProfile(EffectiveProfileDir()).SetSiteScreenShare(orig, pd);
      }
    } else {
      if (auto ctx = ActiveContext()) {
        ctx->SetContentSetting(orig, orig, PermTypeToCefContentType(pt),
                               PermDecisionToCef(pd, false));
      }
      if (priv) AddPrivateKnownOrigin(orig);
      else PermissionsForProfile(EffectiveProfileDir()).AddKnownOrigin(orig);
    }
    BroadcastPermissions();
    ok(BuildPermissionsJson());
    return;
  }
  if (method == "permissions.resetSite") {
    if (!req_string_valid("origin")) { fail("Invalid origin"); return; }
    std::string orig = NormalizePermissionOrigin(p->GetString("origin").ToString());
    if (orig.empty()) { fail("Invalid origin"); return; }
    {
      ScopedSuppressSettingObserver guard;
      if (auto ctx = ActiveContext()) {
        ctx->SetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
        ctx->SetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
        ctx->SetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
      }
    }
    if (priv) {
      priv_screen_share_sites.erase(orig);
      priv_known_origins.erase(orig);
    } else {
      PermissionsForProfile(EffectiveProfileDir()).RemoveKnownOrigin(orig);
    }
    BroadcastPermissions();
    ok(BuildPermissionsJson());
    return;
  }
  if (method == "permissions.resetAll") {
    auto ctx = ActiveContext();
    std::vector<std::string> origins;
    if (priv) {
      origins.assign(priv_known_origins.begin(), priv_known_origins.end());
      priv_screen_share_default = PermDecision::Ask;
      priv_screen_share_sites.clear();
      priv_known_origins.clear();
    } else {
      auto& store = PermissionsForProfile(EffectiveProfileDir());
      origins = store.KnownOrigins();
      store.ResetAll();
    }
    if (ctx) {
      ScopedSuppressSettingObserver guard;
      for (const auto& orig : origins) {
        ctx->SetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
        ctx->SetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
        ctx->SetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
      }
      if (!priv) {
        ctx->SetContentSetting("", "", CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
        ctx->SetContentSetting("", "", CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
        ctx->SetContentSetting("", "", CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS,
                               CEF_CONTENT_SETTING_VALUE_DEFAULT);
      }
    }
    BroadcastPermissions();
    ok(BuildPermissionsJson());
    return;
  }
  if (method == "permissions.openChromeSettings") {
    if (!req_string_valid("page")) { fail("Unknown Chrome settings page"); return; }
    std::string page = p->GetString("page").ToString();
    if (page == "privacy") OpenTab("chrome://settings/privacy", false);
    else if (page == "content") OpenTab("chrome://settings/content", false);
    else { fail("Unknown Chrome settings page"); return; }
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
    std::string url;
    if (NormalizeWebUrl(p->GetString("url").ToString(), &url, false)) {
      OpenPeek(url);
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

bool QiWindow::ExecuteAction(const std::string& a) {
  if (a == "focus-address") { OpenPalette("url"); return true; }
  if (a == "new-tab") { OpenPalette("newtab"); return true; }
  if (a == "open-actions") { OpenPalette("actions"); return true; }
  if (a == "close-tab") {
    if (!ClaimTabClose()) return true;
    if (peek_open) ClosePeek();
    else CloseTab(FocusedTab() ? FocusedTab()->id : ws.ActiveTabId());
    return true;
  }
  if (a == "toggle-sidebar") { ToggleSidebarPin(); return true; }
  if (a == "cycle-sidebar") { CycleSidebar(); return true; }
  if (a == "toggle-ext-bar") { ToggleExtBar(); return true; }
  if (a == "split-toggle") { ToggleSplit(); return true; }
  if (a == "toggle-reader") {
    if (auto b = FocusedPageBrowser()) SendPageCmd(b, "toggleReader", "{}");
    return true;
  }
  if (a == "start-zap") {
    if (auto b = FocusedPageBrowser()) SendPageCmd(b, "startZap", "{}");
    return true;
  }
  if (a == "toggle-agent") { ToggleAgent(); return true; }
  if (a == "open-agent-settings") { OpenTab("qi://ui/settings.html#agent"); return true; }
  if (a == "open-privacy-settings") { OpenTab("qi://ui/settings.html#privacy"); return true; }
  if (a == "pin-tab") { ws.TogglePinTab(ws.ActiveTabId()); BroadcastState(); return true; }
  if (a == "toggle-favorite") { ToggleFavoriteFocusedTab(); return true; }
  if (a == "mute-tab") {
    if (auto* t = FocusedTab()) {
      t->muted = !t->muted;
      if (auto b = BrowserForTab(t->id); b && b->GetHost()) b->GetHost()->SetAudioMuted(t->muted);
      BroadcastState();
    }
    return true;
  }
  if (a == "duplicate-tab") { DuplicateFocusedTab(); return true; }
  if (a == "reopen-tab") { ReopenLastClosed(); return true; }
  if (a == "clear-today") { ws.ClearTodayTabs(ws.ActiveSpaceId()); SyncViews(); BroadcastState(); return true; }
  if (a == "copy-url") { CopyFocusedUrl(false); return true; }
  if (a == "copy-url-markdown") { CopyFocusedUrl(true); return true; }
  if (a == "next-tab") { CycleSpaceTab(1); return true; }
  if (a == "prev-tab") { CycleSpaceTab(-1); return true; }
  if (a == "next-space" || a == "prev-space") {
    auto& sps = ws.Spaces();
    if (sps.size() > 1) {
      size_t cur = 0;
      for (size_t i = 0; i < sps.size(); ++i)
        if (sps[i].id == ws.ActiveSpaceId()) cur = i;
      size_t next = (a == "next-space") ? (cur + 1) % sps.size() : (cur + sps.size() - 1) % sps.size();
      SelectSpace(sps[next].id);
    }
    return true;
  }
  if (a == "new-space") {
    auto& sp = ws.CreateSpace("Space " + std::to_string(ws.Spaces().size() + 1), "", "blue",
                              ws.ActiveProfileDir());
    SelectSpace(sp.id);
    return true;
  }
  if (a == "nav-back") {
    if (auto b = FocusedPageBrowser(); b && b->CanGoBack()) b->GoBack();
    return true;
  }
  if (a == "nav-forward") {
    if (auto b = FocusedPageBrowser(); b && b->CanGoForward()) b->GoForward();
    return true;
  }
  if (a == "open-extensions") { OpenTab("chrome://extensions/"); return true; }
  if (a == "open-webstore") { OpenTab("https://chromewebstore.google.com/"); return true; }
  if (a == "open-profiles") { OpenTab("qi://ui/profiles.html"); return true; }
  if (a == "open-settings") { OpenTab("qi://ui/settings.html"); return true; }
  if (a == "open-history") { OpenTab("qi://ui/library.html#history"); return true; }
  if (a == "open-bookmarks") { OpenTab("qi://ui/library.html#bookmarks"); return true; }
  if (a == "open-downloads") { OpenTab("qi://ui/library.html#downloads"); return true; }
  if (a == "open-archive") { OpenTab("qi://ui/library.html#archive"); return true; }
  if (a == "find-in-page") { OpenFind(); return true; }
  if (a == "find-next") { FindStep(true); return true; }
  if (a == "find-prev") { FindStep(false); return true; }
  if (a == "devtools") {
    if (auto b = FocusedPageBrowser(); b && b->GetHost()) {
      CefWindowInfo wi;
      CefBrowserSettings bs;
      b->GetHost()->ShowDevTools(wi, nullptr, bs, {});
    }
    return true;
  }
  if (a == "new-window") {
    OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", priv, "", ws.ActiveSpaceId());
    return true;
  }
  if (a == "private-window") {
    OpenNewWindow(ws.ActiveProfileDir(), "qi://ui/newtab.html", true);
    return true;
  }
  if (a == "close-window") { RequestUserClose(); return true; }
  if (a == "reload") { if (auto b = FocusedPageBrowser()) b->Reload(); return true; }
  if (a == "reload-hard") { if (auto b = FocusedPageBrowser()) b->ReloadIgnoreCache(); return true; }
  if (a == "fullscreen") { if (window) window->SetFullscreen(!window->IsFullscreen()); return true; }
  if (a == "print") { if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->Print(); return true; }
  if (a == "view-source") {
    std::string safe_url;
    if (auto* t = FocusedTab(); t && NormalizeWebUrl(t->url, &safe_url, true)) {
      OpenTab("view-source:" + safe_url);
    }
    return true;
  }
  if (a == "zoom-in") {
    if (auto b = FocusedPageBrowser(); b && b->GetHost())
      b->GetHost()->SetZoomLevel(std::min(5.0, b->GetHost()->GetZoomLevel() + 0.5));
    return true;
  }
  if (a == "zoom-out") {
    if (auto b = FocusedPageBrowser(); b && b->GetHost())
      b->GetHost()->SetZoomLevel(std::max(-5.0, b->GetHost()->GetZoomLevel() - 0.5));
    return true;
  }
  if (a == "zoom-reset") {
    if (auto b = FocusedPageBrowser(); b && b->GetHost()) b->GetHost()->SetZoomLevel(0.0);
    return true;
  }
  if (a == "quit") { CloseAllWindows(); return true; }
  if (a.size() == 5 && a.rfind("tab-", 0) == 0 && a[4] >= '1' && a[4] <= '9') {
    SelectSpaceTabByNumber(a[4] - '0');
    return true;
  }
  return false;
}

bool QiWindow::HandleShortcut(CefRefPtr<CefBrowser> sender,
                              int key,
                              uint32_t mods,
                              bool execute,
                              bool focus_on_editable_field) {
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
    if (active_perm_req_id != 0 && sender && permission_view && permission_view->GetBrowser() &&
        permission_view->GetBrowser()->IsSame(sender)) {
      uint64_t rid = active_perm_req_id;
      return go([&, rid] { AnswerPermission(rid, "dismiss"); });
    }
    if (sidebar_peeking && !sidebar_pinned) return go([&] { SetSidebarPeek(false); });
    return false;
  }

  const bool in_ui_overlay =
      palette_open || find_open ||
      (sender && agent_view && agent_view->GetBrowser() && agent_view->GetBrowser()->IsSame(sender)) ||
      (sender && sidebar_view && sidebar_view->GetBrowser() && sidebar_view->GetBrowser()->IsSame(sender));
  const bool effective_editable = focus_on_editable_field || in_ui_overlay;

  const ShortcutDef* def = MatchShortcut(key, super, ctrl, alt, shift, effective_editable);
  if (!def) return false;
  if (execute) ExecuteAction(def->action_id);
  return true;
}

// ---- Permissions & Media Access ---------------------------------------------

void QiWindow::RecordOneShotGrant(int browser_id, const std::string& origin, PermType type) {
  const auto now = std::chrono::steady_clock::now();
  one_shot_grants.erase(
      std::remove_if(one_shot_grants.begin(), one_shot_grants.end(),
                     [&](const OneShotMediaGrant& g) { return g.expires <= now; }),
      one_shot_grants.end());
  one_shot_grants.push_back({browser_id, origin, type, now + std::chrono::seconds(15)});
}

bool QiWindow::HasOneShotGrant(int browser_id, const std::string& origin, PermType type) {
  const auto now = std::chrono::steady_clock::now();
  for (const auto& g : one_shot_grants) {
    if (g.expires > now && g.browser_id == browser_id && g.origin == origin && g.type == type) {
      return true;
    }
  }
  return false;
}

bool QiWindow::IsPermissionTargetVisible(const PendingPermission& p) const {
  if (p.done) return false;
  if (p.is_peek) return peek_open;
  if (p.tab_id.empty()) return false;
  if (p.tab_id == ws.ActiveTabId()) return true;
  if (!ws.SplitTabId().empty() && p.tab_id == ws.SplitTabId()) return true;
  return false;
}

std::string QiWindow::BuildActivePromptJson() const {
  for (const auto& p : pending_permissions) {
    if (p.req_id != active_perm_req_id || p.done) continue;
    std::ostringstream o;
    o << "{\"open\":true,\"reqId\":" << p.req_id
      << ",\"origin\":\"" << JsonEscape(p.origin)
      << "\",\"topOrigin\":\"" << JsonEscape(p.top_origin)
      << "\",\"isMedia\":" << (p.is_media ? "true" : "false")
      << ",\"canAllowOnce\":" << (p.can_allow_once ? "true" : "false")
      << ",\"canRemember\":" << (p.can_remember ? "true" : "false")
      << ",\"isX11ScreenShare\":" << (p.is_x11_screen_share ? "true" : "false")
      << ",\"labels\":[";
    for (size_t i = 0; i < p.labels.size(); ++i) {
      if (i) o << ",";
      o << "\"" << JsonEscape(p.labels[i]) << "\"";
    }
    o << "]}";
    return o.str();
  }
  return "{\"open\":false}";
}

void QiWindow::SyncPermissionOverlay() {
  if (!alive) return;
  uint64_t next_id = 0;
  for (auto& p : pending_permissions) {
    if (IsPermissionTargetVisible(p)) {
      p.shown = true;
      next_id = p.req_id;
      break;
    }
  }
  const bool changed = (next_id != active_perm_req_id);
  active_perm_req_id = next_id;
  if (permission_overlay && permission_overlay->IsValid()) {
    permission_overlay->SetVisible(active_perm_req_id != 0);
  }
  if (changed || active_perm_req_id != 0) {
    if (permission_view && permission_view->GetBrowser() &&
        permission_view->GetBrowser()->GetMainFrame() &&
        IsSafeInternalQiPage(permission_view->GetBrowser()->GetMainFrame()->GetURL().ToString(),
                             "permission.html")) {
      SendUiEvent(permission_view, "prompt", BuildActivePromptJson());
    }
  }
  if (changed) SyncLayout();
}

void QiWindow::AnswerPermission(uint64_t req_id, const std::string& decision) {
  auto it = std::find_if(pending_permissions.begin(), pending_permissions.end(),
                         [&](const PendingPermission& p) { return p.req_id == req_id; });
  if (it == pending_permissions.end()) return;
  PendingPermission item = std::move(*it);
  pending_permissions.erase(it);
  if (item.done) {
    SyncPermissionOverlay();
    return;
  }
  item.done = true;

  auto ctx = item.request_context ? item.request_context : ActiveContext();
  const std::string prof = item.profile_dir.empty() ? EffectiveProfileDir() : item.profile_dir;
  const bool allow_persist = (decision == "allow");
  const bool allow_once = (decision == "allow_once");
  const bool block = (decision == "block");

  if (item.is_media) {
    if (allow_persist || block) {
      const PermDecision pd = allow_persist ? PermDecision::Allow : PermDecision::Block;
      for (PermType pt : item.managed_types) {
        if (pt == PermType::ScreenShare) {
          // On X11 never persist Allow (only Block or Ask).
          if (allow_persist && !IsWaylandSession()) continue;
          if (priv) {
            SetPrivateScreenShareSite(item.origin, pd);
          } else {
            PermissionsForProfile(prof).SetSiteScreenShare(item.origin, pd);
          }
        } else {
          if (ctx) {
            ctx->SetContentSetting(item.origin, item.origin, PermTypeToCefContentType(pt),
                                   PermDecisionToCef(pd, false));
          }
          if (priv) AddPrivateKnownOrigin(item.origin);
          else PermissionsForProfile(prof).AddKnownOrigin(item.origin);
        }
      }
      BroadcastPermissions();
    } else if (allow_once) {
      for (PermType pt : item.managed_types) {
        if (pt == PermType::Camera || pt == PermType::Microphone) {
          RecordOneShotGrant(item.browser_id, item.origin, pt);
        }
      }
    }
    if (item.media_cb) {
      if (allow_persist || allow_once) item.media_cb->Continue(item.requested_mask);
      else item.media_cb->Cancel();
    }
  } else {
    if (allow_persist || block) {
      const PermDecision pd = allow_persist ? PermDecision::Allow : PermDecision::Block;
      for (PermType pt : item.managed_types) {
        if (pt == PermType::ScreenShare) continue;
        if (ctx) {
          ctx->SetContentSetting(item.origin, item.origin, PermTypeToCefContentType(pt),
                                 PermDecisionToCef(pd, false));
        }
        if (priv) AddPrivateKnownOrigin(item.origin);
        else PermissionsForProfile(prof).AddKnownOrigin(item.origin);
      }
      if (!item.managed_types.empty()) BroadcastPermissions();
    }
    if (item.prompt_cb) {
      if (allow_persist || allow_once) item.prompt_cb->Continue(CEF_PERMISSION_RESULT_ACCEPT);
      else if (block) item.prompt_cb->Continue(CEF_PERMISSION_RESULT_DENY);
      else item.prompt_cb->Continue(CEF_PERMISSION_RESULT_DISMISS);
    }
  }

  SyncPermissionOverlay();
}

void QiWindow::DismissPromptByCefId(uint64_t cef_prompt_id) {
  auto it = std::find_if(pending_permissions.begin(), pending_permissions.end(),
                         [&](const PendingPermission& p) {
                           return !p.is_media && p.cef_prompt_id == cef_prompt_id;
                         });
  if (it == pending_permissions.end()) return;
  // Do NOT re-invoke prompt_cb on OnDismissPermissionPrompt.
  it->done = true;
  it->prompt_cb = nullptr;
  pending_permissions.erase(it);
  SyncPermissionOverlay();
}

void QiWindow::CancelPermissionsForBrowser(int browser_id, bool media_only) {
  // Move matching entries out of pending_permissions BEFORE invoking CEF callbacks,
  // because prompt_cb->Continue(...) synchronously invokes OnDismissPermissionPrompt
  // -> DismissPromptByCefId -> pending_permissions.erase(...).
  std::vector<PendingPermission> to_cancel;
  for (auto it = pending_permissions.begin(); it != pending_permissions.end();) {
    if (it->browser_id == browser_id && (!media_only || it->is_media)) {
      to_cancel.push_back(std::move(*it));
      it = pending_permissions.erase(it);
    } else {
      ++it;
    }
  }
  one_shot_grants.erase(
      std::remove_if(one_shot_grants.begin(), one_shot_grants.end(),
                     [&](const OneShotMediaGrant& g) { return g.browser_id == browser_id; }),
      one_shot_grants.end());
  if (!to_cancel.empty()) SyncPermissionOverlay();
  for (auto& p : to_cancel) {
    if (p.done) continue;
    p.done = true;
    if (p.is_media && p.media_cb) p.media_cb->Cancel();
    else if (!p.is_media && p.prompt_cb) p.prompt_cb->Continue(CEF_PERMISSION_RESULT_IGNORE);
  }
}

void QiWindow::CancelAllPermissions() {
  std::deque<PendingPermission> to_cancel;
  to_cancel.swap(pending_permissions);
  one_shot_grants.clear();
  active_perm_req_id = 0;
  if (permission_overlay && permission_overlay->IsValid()) permission_overlay->SetVisible(false);
  for (auto& p : to_cancel) {
    if (p.done) continue;
    p.done = true;
    if (p.is_media && p.media_cb) p.media_cb->Cancel();
    else if (!p.is_media && p.prompt_cb) p.prompt_cb->Continue(CEF_PERMISSION_RESULT_IGNORE);
  }
}

std::string QiWindow::BuildActiveSitePermissionsJson() {
  std::string orig;
  CefRefPtr<CefRequestContext> ctx;
  std::string prof = EffectiveProfileDir();
  if (auto* t = FocusedTab()) {
    orig = NormalizePermissionOrigin(t->url);
    if (auto b = BrowserForTab(t->id)) {
      ResolvePermissionScope(b, &ctx, &prof);
    } else {
      ctx = ContextForTab(*t);
      if (const auto* sp = ws.FindSpace(t->space_id); sp && !sp->profile_dir.empty()) {
        prof = sp->profile_dir;
      }
    }
  }
  if (orig.empty()) return "null";
  if (!ctx) ctx = ActiveContext();
  PermDecision cam = PermDecision::Ask;
  PermDecision mic = PermDecision::Ask;
  PermDecision notif = PermDecision::Ask;
  if (ctx) {
    cam = PermDecisionFromCef(
        ctx->GetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA));
    mic = PermDecisionFromCef(
        ctx->GetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC));
    notif = PermDecisionFromCef(
        ctx->GetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS));
  }
  PermDecision ss = PermDecision::Ask;
  if (priv) {
    ss = priv_screen_share_default;
    if (auto it = priv_screen_share_sites.find(orig); it != priv_screen_share_sites.end()) {
      ss = it->second;
    }
    if (!IsWaylandSession() && ss == PermDecision::Allow) ss = PermDecision::Ask;
  } else {
    ss = PermissionsForProfile(prof).EffectiveScreenShare(orig, IsWaylandSession());
  }
  std::ostringstream o;
  o << "{\"origin\":\"" << JsonEscape(orig)
    << "\",\"camera\":\"" << PermDecisionKey(cam)
    << "\",\"microphone\":\"" << PermDecisionKey(mic)
    << "\",\"notifications\":\"" << PermDecisionKey(notif)
    << "\",\"screen_share\":\"" << PermDecisionKey(ss) << "\"}";
  return o.str();
}

std::string QiWindow::BuildPermissionsJson() {
  auto ctx = ActiveContext();
  const std::string prof = EffectiveProfileDir();
  PermDecision def_cam = PermDecision::Ask;
  PermDecision def_mic = PermDecision::Ask;
  PermDecision def_notif = PermDecision::Ask;
  if (ctx) {
    def_cam = PermDecisionFromCef(
        ctx->GetContentSetting("", "", CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA));
    def_mic = PermDecisionFromCef(
        ctx->GetContentSetting("", "", CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC));
    def_notif = PermDecisionFromCef(
        ctx->GetContentSetting("", "", CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS));
  }
  PermDecision def_ss = priv ? priv_screen_share_default
                             : PermissionsForProfile(prof).ScreenShareDefault();
  if (!IsWaylandSession() && def_ss == PermDecision::Allow) def_ss = PermDecision::Ask;

  std::vector<std::string> origins =
      priv ? std::vector<std::string>(priv_known_origins.begin(), priv_known_origins.end())
           : PermissionsForProfile(prof).KnownOrigins();

  std::ostringstream o;
  o << "{\"profile\":\"" << JsonEscape(prof)
    << "\",\"private\":" << (priv ? "true" : "false")
    << ",\"snapshot\":" << (IsSnapshotMode() ? "true" : "false")
    << ",\"wayland\":" << (IsWaylandSession() ? "true" : "false")
    << ",\"defaults\":{\"camera\":\"" << PermDecisionKey(def_cam)
    << "\",\"microphone\":\"" << PermDecisionKey(def_mic)
    << "\",\"notifications\":\"" << PermDecisionKey(def_notif)
    << "\",\"screen_share\":\"" << PermDecisionKey(def_ss)
    << "\"},\"sites\":[";
  bool first = true;
  for (const auto& orig : origins) {
    PermDecision cam = PermDecision::Ask;
    PermDecision mic = PermDecision::Ask;
    PermDecision notif = PermDecision::Ask;
    if (ctx) {
      cam = PermDecisionFromCef(
          ctx->GetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA));
      mic = PermDecisionFromCef(
          ctx->GetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC));
      notif = PermDecisionFromCef(
          ctx->GetContentSetting(orig, orig, CEF_CONTENT_SETTING_TYPE_NOTIFICATIONS));
    }
    PermDecision ss = def_ss;
    if (priv) {
      if (auto it = priv_screen_share_sites.find(orig); it != priv_screen_share_sites.end()) {
        ss = it->second;
      }
      if (!IsWaylandSession() && ss == PermDecision::Allow) ss = PermDecision::Ask;
    } else {
      ss = PermissionsForProfile(prof).EffectiveScreenShare(orig, IsWaylandSession());
    }
    if (!first) o << ",";
    first = false;
    o << "{\"origin\":\"" << JsonEscape(orig)
      << "\",\"camera\":\"" << PermDecisionKey(cam)
      << "\",\"microphone\":\"" << PermDecisionKey(mic)
      << "\",\"notifications\":\"" << PermDecisionKey(notif)
      << "\",\"screen_share\":\"" << PermDecisionKey(ss) << "\"}";
  }
  o << "]}";
  return o.str();
}

void QiWindow::RequestUserClose() {
  if (window) window->Close();
}

void QiWindow::HideInsteadOfDestroy(CefRefPtr<CefWindow> win) {
  if (!alive) {
    if (win) win->Hide();
    return;
  }
  alive = false;
  bool other_normal = false;
  for (auto& other : AllWindows()) {
    if (other && other->alive && !other->priv && other.get() != this) {
      other_normal = true;
      break;
    }
  }
  if (!priv && other_normal) ws.DropWindow();
  BeginClose();
  CancelAgentCompletionsForOwner(agent_owner_id);
  CancelAllPermissions();
  if (peek_open) {
    peek_open = false;
    peek_url.clear();
    peek_media_video = false;
    peek_media_audio = false;
    if (peek_page_view && peek_page_view->GetBrowser()) {
      if (auto h = peek_page_view->GetBrowser()->GetHost()) h->SetAudioMuted(true);
      peek_page_view->GetBrowser()->StopLoad();
      if (auto f = peek_page_view->GetBrowser()->GetMainFrame()) f->LoadURL("about:blank");
    }
  }
  std::vector<std::string> alloy_ids;
  alloy_ids.reserve(alloy_views.size());
  for (const auto& [tid, v] : alloy_views) alloy_ids.push_back(tid);
  for (const auto& tid : alloy_ids) ReleaseAlloyView(tid);
  chrome_tab_id.clear();
  if (chrome_view && chrome_view->GetBrowser()) {
    if (auto h = chrome_view->GetBrowser()->GetHost()) h->SetAudioMuted(true);
    chrome_view->GetBrowser()->StopLoad();
    if (auto f = chrome_view->GetBrowser()->GetMainFrame()) f->LoadURL("about:blank");
  }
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
  CancelAgentCompletionsForOwner(agent_owner_id);
  CancelAllPermissions();
  if (!priv) ws.Save();
}

void QiWindow::OnDestroyed() {
  alive = false;
  CancelAgentCompletionsForOwner(agent_owner_id);
  CancelAllPermissions();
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
  permission_overlay = nullptr;
  sidebar_view = nullptr;
  edge_btn = nullptr;
  palette_view = nullptr;
  peek_bar_view = nullptr;
  peek_page_view = nullptr;
  peek_panel = nullptr;
  find_view = nullptr;
  permission_view = nullptr;
  agent_view = nullptr;
  agent_del = nullptr;
  chrome_toolbar = nullptr;
  retired_chrome_toolbar = nullptr;
  ext_bar_panel = nullptr;
  main_col = nullptr;
  split_divider = nullptr;
  chrome_view = nullptr;
  retired_chrome_view = nullptr;
  alloy_views.clear();
  ui_alloy_tab_pages.clear();
  pending_closed_views.clear();
  priv_setting_observer_reg = nullptr;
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
    if (w->agent_view && w->agent_view->GetBrowser() &&
        w->agent_view->GetBrowser()->GetMainFrame() &&
        IsSafeInternalQiPage(w->agent_view->GetBrowser()->GetMainFrame()->GetURL().ToString(),
                             "agent.html")) {
      SendUiEvent(w->agent_view, event_name, payload_json);
    }
    if (event_name == "agent.acp.state") {
      // Never send ACP state to PageClient/chrome_view or non-settings UiClient tabs.
      for (auto& [tid, view] : w->alloy_views) {
        if (!view || !view->GetBrowser() || !view->GetBrowser()->GetMainFrame()) continue;
        auto pit = w->ui_alloy_tab_pages.find(tid);
        if (pit == w->ui_alloy_tab_pages.end() || pit->second != "settings.html") continue;
        std::string u = view->GetBrowser()->GetMainFrame()->GetURL().ToString();
        if (IsSafeInternalQiPage(u, "settings.html")) SendUiEvent(view, event_name, payload_json);
      }
    }
  }
}

void BroadcastAcpStateAndSyncConfig(const std::string& snapshot_json) {
  CEF_REQUIRE_UI_THREAD();
  if (!AcpInstancePtr()) return;
  auto sess = Acp().SessionSnapshot();
  if (sess.status == "ready" && IsValidAcpIdentifier(sess.harness_id, kMaxAcpIdBytes)) {
    Config cfg = CurrentConfig();
    bool changed = false;
    if (cfg.agent_acp_harness != sess.harness_id) {
      cfg.agent_acp_harness = sess.harness_id;
      changed = true;
    }
    if (!sess.current_model.empty() && IsValidAcpModelId(sess.current_model) &&
        cfg.agent_acp_model != sess.current_model) {
      cfg.agent_acp_model = sess.current_model;
      changed = true;
    }
    if ((sess.current_effort.empty() || IsValidAcpEffort(sess.current_effort)) &&
        cfg.agent_acp_effort != sess.current_effort) {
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
  g_clipboard_worker.ResetForInit();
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
  g_clipboard_worker.Stop();
  CancelAllAgentCompletions();
  if (auto& ptr = AcpInstancePtr()) {
    // Clear callbacks before Shutdown so no PostToUi callback can resurrect AcpManager during CefShutdown.
    ptr->SetCallbacks({});
    ptr->Shutdown();
    ptr.reset();
  }
  SettingObserverRegs().clear();
  ObservedContextKeys().clear();
  AllWindows().clear();
  g_focused_window = nullptr;
}

void OpenNewWindow(const std::string& profile_dir, const std::string& url, bool priv,
                   const std::string& window_id, const std::string& preferred_space_id) {
  CEF_REQUIRE_UI_THREAD();
  static uint64_t next_agent_owner_id = 1;
  auto w = new QiWindow();
  w->agent_owner_id = next_agent_owner_id++;
  w->initial_profile = (profile_dir.empty() || !ValidateProfileFolderName(profile_dir))
                           ? StartupProfile()
                           : profile_dir;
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
    if (w->priv_ctx) {
      w->priv_setting_observer_reg = w->priv_ctx->AddSettingObserver(new QiSettingObserver(""));
    }
  }
  AllWindows().push_back(w);
  CefWindow::CreateTopLevelWindow(new QiWindowDelegate(w));
}

void SpawnForRoot(const std::string& root_id,
                  const std::string& profile_dir,
                  const std::string& custom_dir) {
  if (!profile_dir.empty() && !ValidateProfileFolderName(profile_dir)) {
    Tell("invalid profile directory");
    return;
  }

  std::string target_arg;
  if (root_id == "custom") {
    if (custom_dir.empty() || custom_dir.size() > 4096 || custom_dir[0] != '/' ||
        (custom_dir.size() > 1 && custom_dir.back() == '/') || HasUnsafePathChars(custom_dir) ||
        HasDotOrDotDotComponent(custom_dir) || custom_dir == "/" || custom_dir == "/tmp" ||
        custom_dir == "/var/tmp") {
      Tell("invalid custom user data directory");
      return;
    }
    struct stat cst {};
    if (::lstat(custom_dir.c_str(), &cst) == 0 && (S_ISLNK(cst.st_mode) || !S_ISDIR(cst.st_mode))) {
      Tell("invalid custom user data directory");
      return;
    }
    target_arg = "--user-data-dir=" + custom_dir;
  } else {
    ChromeRoot target = RootById(root_id);
    if (target.id.empty() || target.dir.empty()) {
      Tell("unknown browser root");
      return;
    }
    target_arg = "--browser=" + target.id;
  }

  // When running from an installed prefix (<prefix>/lib/qi/qi), prefer its
  // matching <prefix>/bin/qi wrapper so qi.sh crash recovery stays active;
  // for source-tree builds (build/Release/qi), spawn /proc/self/exe directly.
  std::string exe;
  const std::string ed = ExeDir();
  const std::string lib_suffix = "/lib/qi";
  if (ed.size() > lib_suffix.size() &&
      ed.compare(ed.size() - lib_suffix.size(), lib_suffix.size(), lib_suffix) == 0) {
    std::string wrapper = ed.substr(0, ed.size() - lib_suffix.size()) + "/bin/qi";
    if (IsExecutablePathSafe(wrapper)) exe = std::move(wrapper);
  }
  if (exe.empty()) {
    char self_buf[4096];
    ssize_t n = ::readlink("/proc/self/exe", self_buf, sizeof(self_buf) - 1);
    if (n > 0) {
      self_buf[n] = '\0';
      std::string self_path(self_buf);
      if (IsExecutablePathSafe(self_path)) exe = std::move(self_path);
    }
  }
  if (exe.empty()) {
    std::string local = ed + "/qi";
    if (IsExecutablePathSafe(local)) exe = std::move(local);
  }
  if (exe.empty()) {
    const std::string home = HomeDir();
    if (IsSafeHomeDir(home)) {
      std::string home_bin = home + "/.local/bin/qi";
      if (IsExecutablePathSafe(home_bin)) exe = std::move(home_bin);
    }
  }
  if (exe.empty()) {
    Tell("couldn't locate Qi executable");
    return;
  }

  std::vector<std::string> argv = {exe, target_arg};
  if (!profile_dir.empty()) {
    argv.push_back("--profile-directory=" + profile_dir);
  }

  const std::string clean_path = BuildCleanBinarySearchPath();
  std::vector<std::string> clean_env = BuildSanitizedChildEnv(environ, clean_path);
  int spawn_err = 0;
  if (!SpawnDetachedProcess(exe, argv, clean_env, HomeDir(), kDefaultExternalOpenTimeoutMs,
                            &spawn_err)) {
    Tell("couldn't start " + root_id + ": " +
         (spawn_err > 0 ? std::string(::strerror(spawn_err)) : std::string("spawn failed")));
  }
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
    std::string ext_id = cl->GetSwitchValue("install-extension").ToString();
    bool valid_ext = (ext_id.size() == 32);
    for (char& c : ext_id) {
      if (c >= 'A' && c <= 'P') c = static_cast<char>(c - 'A' + 'a');
      else if (!(c >= 'a' && c <= 'p')) {
        valid_ext = false;
        break;
      }
    }
    if (valid_ext) {
      args.push_back("https://chromewebstore.google.com/detail/" + ext_id);
    }
  }
  const bool open_agent = cl->HasSwitch("agent");

  // If a window already exists and this is a relaunch with URLs, route to a
  // matching profile window (preferring focused, then most recent), or open a
  // new window if an explicit profile has no matching window yet.
  if (!AllWindows().empty() && !priv && (!args.empty() || open_agent)) {
    CefRefPtr<QiWindow> target;
    if (!explicit_profile) {
      if (g_focused_window && g_focused_window->alive) {
        target = g_focused_window;
      } else {
        for (auto it = AllWindows().rbegin(); it != AllWindows().rend(); ++it) {
          if (*it && (*it)->alive) {
            target = *it;
            break;
          }
        }
      }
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
  std::string safe_url;
  if (!NormalizePopupUrl(url, &safe_url)) {
    return true;  // Fail closed: cancel disallowed popup schemes
  }
  auto w = WindowForBrowser(opener);
  if (!w) {
    OpenNewWindow(StartupProfile(), safe_url, disp == CEF_WOD_OFF_THE_RECORD);
    return true;
  }
  if (disp == CEF_WOD_NEW_WINDOW) {
    OpenNewWindow(w->ws.ActiveProfileDir(), safe_url, false);
    return true;
  }
  if (disp == CEF_WOD_OFF_THE_RECORD) {
    OpenNewWindow(w->ws.ActiveProfileDir(), safe_url, true);
    return true;
  }
  // Arc/Yab feature: external-domain link from a Pinned tab opens in Link Peek!
  if (CurrentConfig().peek_enabled && CurrentConfig().peek_external_from_pinned && opener) {
    std::string tid = w->TabIdForBrowser(opener);
    if (auto* t = w->ws.FindTab(tid); t && t->pinned) {
      std::string peek_url_norm;
      std::string from_host = Blocker::ExtractHost(t->url);
      if (NormalizeWebUrl(safe_url, &peek_url_norm, false)) {
        std::string to_host = Blocker::ExtractHost(peek_url_norm);
        if (!from_host.empty() && !to_host.empty() && from_host != to_host &&
            disp == CEF_WOD_NEW_FOREGROUND_TAB) {
          w->OpenPeek(peek_url_norm);
          return true;
        }
      }
    }
  }
  bool bg = (disp == CEF_WOD_NEW_BACKGROUND_TAB);
  w->OpenTab(safe_url, bg);
  return true;
}

void OnPageCreated(CefRefPtr<CefBrowser> browser) {
  auto w = WindowForBrowser(browser);
  if (!w || !w->alive || !browser) return;
  if (w->chrome_view && w->chrome_view->GetBrowser() &&
      w->chrome_view->GetBrowser()->IsSame(browser)) {
    w->chrome_view_created = true;
  }
  std::string tid = w->TabIdForBrowser(browser);
  if (!tid.empty() && tid == w->ws.ActiveTabId() && !w->palette_open && !w->peek_open && !w->find_open) {
    if (auto bv = CefBrowserView::GetForBrowser(browser)) bv->RequestFocus();
    if (auto host = browser->GetHost()) host->SetFocus(true);
  }
}
bool OnPageDoClose(CefRefPtr<CefBrowser> browser) {
  if (!browser) return false;
  auto w = FindExactOwnerWindow(browser, true);
  if (!w) return false;

  const int bid = browser->GetIdentifier();
  for (const auto& [id, v] : w->pending_closed_views) {
    if (id == bid || (v && v->GetBrowser() && v->GetBrowser()->IsSame(browser))) {
      PostToUi([w, bid]() { w->FinishClosedView(bid); });
      return true;
    }
  }
  for (const auto& [tid, v] : w->alloy_views) {
    if (v && v->GetBrowser() && v->GetBrowser()->IsSame(browser)) {
      std::string tab_id = tid;
      PostToUi([w, tab_id]() {
        if (w) w->CloseTabFromDoClose(tab_id);
      });
      return true;
    }
  }
  if (w->peek_page_view && w->peek_page_view->GetBrowser() &&
      w->peek_page_view->GetBrowser()->IsSame(browser)) {
    PostToUi([w]() {
      if (w) w->ClosePeekAfterDoClose();
    });
    return true;
  }
  if (w->chrome_view && w->chrome_view->GetBrowser() &&
      w->chrome_view->GetBrowser()->IsSame(browser)) {
    PostToUi([w]() {
      if (w && w->alive) w->HandleChromeViewDoClose();
    });
    return true;
  }
  // Never let internal UI overlays close the top-level window.
  auto match = [&](CefRefPtr<CefBrowserView> v) {
    return v && v->GetBrowser() && v->GetBrowser()->IsSame(browser);
  };
  if (match(w->sidebar_view) || match(w->palette_view) || match(w->peek_bar_view) ||
      match(w->find_view) || match(w->agent_view) || match(w->permission_view)) {
    return true;
  }
  return false;
}

void OnPageClosed(CefRefPtr<CefBrowser> browser) {
  if (!browser) return;
  const int id = browser->GetIdentifier();
  for (auto& w : AllWindows()) {
    if (!w) continue;
    w->CancelPermissionsForBrowser(id);
    w->FinishClosedView(id);
  }
}

void OnPageLoadStart(CefRefPtr<CefBrowser> browser, bool is_main) {
  if (!browser || !is_main) return;
  auto w = FindExactOwnerWindow(browser, false);
  if (!w) return;
  w->CancelPermissionsForBrowser(browser->GetIdentifier(), true);
  if (w->IsPeekBrowser(browser)) {
    w->peek_media_video = false;
    w->peek_media_audio = false;
    return;
  }
  std::string tid = w->TabIdForBrowser(browser);
  if (auto* t = w->ws.FindTab(tid)) {
    if (t->media_video || t->media_audio) {
      t->media_video = false;
      t->media_audio = false;
      w->BroadcastState();
    }
  }
}

void OnPageMediaAccessChange(CefRefPtr<CefBrowser> browser, bool has_video, bool has_audio) {
  auto w = FindExactOwnerWindow(browser, false);
  if (!w) return;
  if (w->IsPeekBrowser(browser)) {
    w->peek_media_video = has_video;
    w->peek_media_audio = has_audio;
    return;
  }
  std::string tid = w->TabIdForBrowser(browser);
  if (auto* t = w->ws.FindTab(tid)) {
    if (t->media_video != has_video || t->media_audio != has_audio) {
      t->media_video = has_video;
      t->media_audio = has_audio;
      w->BroadcastState();
    }
  }
}

bool OnPageRequestMediaAccess(CefRefPtr<CefBrowser> browser,
                              CefRefPtr<CefFrame>,
                              const std::string& requesting_origin,
                              uint32_t requested_permissions,
                              CefRefPtr<CefMediaAccessCallback> callback) {
  if (!browser || !callback) return false;
  auto w = FindExactOwnerWindow(browser, false);
  if (!w) return false;  // Unowned popups/DevTools use Chrome's default handling.

  std::string orig = NormalizePermissionOrigin(requesting_origin);
  if (orig.empty() && browser->GetMainFrame()) {
    orig = NormalizePermissionOrigin(browser->GetMainFrame()->GetURL().ToString());
  }
  if (orig.empty()) {
    callback->Cancel();
    return true;
  }
  std::string top_orig;
  if (browser->GetMainFrame()) {
    std::string main_orig = NormalizePermissionOrigin(browser->GetMainFrame()->GetURL().ToString());
    if (!main_orig.empty() && main_orig != orig) top_orig = main_orig;
  }

  const bool req_audio = (requested_permissions & CEF_MEDIA_PERMISSION_DEVICE_AUDIO_CAPTURE) != 0;
  const bool req_video = (requested_permissions & CEF_MEDIA_PERMISSION_DEVICE_VIDEO_CAPTURE) != 0;
  const bool req_desk_video =
      (requested_permissions & CEF_MEDIA_PERMISSION_DESKTOP_VIDEO_CAPTURE) != 0;
  const bool req_desk_audio =
      (requested_permissions & CEF_MEDIA_PERMISSION_DESKTOP_AUDIO_CAPTURE) != 0;
  const bool is_screen = req_desk_video || req_desk_audio;
  const bool is_gum = req_audio || req_video;

  if (!is_gum && !is_screen) {
    callback->Cancel();
    return true;
  }

  CefRefPtr<CefRequestContext> ctx;
  std::string prof;
  w->ResolvePermissionScope(browser, &ctx, &prof);
  if (!w->priv) PermissionsForProfile(prof).AddKnownOrigin(orig);
  else w->AddPrivateKnownOrigin(orig);

  std::vector<PermType> types;
  std::vector<std::string> labels;
  bool any_block = false;
  bool any_ask = false;

  if (req_video) {
    types.push_back(PermType::Camera);
    labels.push_back("Camera");
    PermDecision d = ctx ? PermDecisionFromCef(ctx->GetContentSetting(
                               orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_CAMERA))
                         : PermDecision::Ask;
    if (d == PermDecision::Block) any_block = true;
    else if (d != PermDecision::Allow && !w->HasOneShotGrant(browser->GetIdentifier(), orig, PermType::Camera))
      any_ask = true;
  }
  if (req_audio) {
    types.push_back(PermType::Microphone);
    labels.push_back("Microphone");
    PermDecision d = ctx ? PermDecisionFromCef(ctx->GetContentSetting(
                               orig, orig, CEF_CONTENT_SETTING_TYPE_MEDIASTREAM_MIC))
                         : PermDecision::Ask;
    if (d == PermDecision::Block) any_block = true;
    else if (d != PermDecision::Allow && !w->HasOneShotGrant(browser->GetIdentifier(), orig, PermType::Microphone))
      any_ask = true;
  }
  if (is_screen) {
    types.push_back(PermType::ScreenShare);
    labels.push_back(IsWaylandSession() ? "Screen Share (choose window or screen next)"
                                        : "Share Entire Screen");
    PermDecision d = PermDecision::Ask;
    if (w->priv) {
      d = w->priv_screen_share_default;
      if (auto it = w->priv_screen_share_sites.find(orig); it != w->priv_screen_share_sites.end()) {
        d = it->second;
      }
      if (!IsWaylandSession() && d == PermDecision::Allow) d = PermDecision::Ask;
    } else {
      d = PermissionsForProfile(prof).EffectiveScreenShare(orig, IsWaylandSession());
    }
    if (d == PermDecision::Block) any_block = true;
    else if (d != PermDecision::Allow) any_ask = true;
  }

  if (any_block) {
    callback->Cancel();
    return true;
  }
  if (!any_ask) {
    callback->Continue(requested_permissions);
    return true;
  }

  QiWindow::PendingPermission req;
  req.req_id = w->next_perm_req_id++;
  req.is_media = true;
  req.browser_id = browser->GetIdentifier();
  req.is_peek = w->IsPeekBrowser(browser);
  req.tab_id = req.is_peek ? "" : w->TabIdForBrowser(browser);
  req.profile_dir = prof;
  req.request_context = ctx;
  req.origin = orig;
  req.top_origin = top_orig;
  req.requested_mask = requested_permissions;
  req.managed_types = std::move(types);
  req.labels = std::move(labels);
  req.can_allow_once = true;
  req.can_remember = !(is_screen && !IsWaylandSession());
  req.is_x11_screen_share = is_screen && !IsWaylandSession();
  req.media_cb = callback;
  w->pending_permissions.push_back(std::move(req));
  w->SyncPermissionOverlay();
  return true;
}

bool OnPageShowPermissionPrompt(CefRefPtr<CefBrowser> browser,
                                uint64_t prompt_id,
                                const std::string& requesting_origin,
                                uint32_t requested_permissions,
                                CefRefPtr<CefPermissionPromptCallback> callback) {
  if (!browser || !callback) return false;
  auto w = FindExactOwnerWindow(browser, false);
  if (!w) return false;

  std::string orig = NormalizePermissionOrigin(requesting_origin);
  if (orig.empty() && browser->GetMainFrame()) {
    orig = NormalizePermissionOrigin(browser->GetMainFrame()->GetURL().ToString());
  }
  if (orig.empty()) {
    callback->Continue(CEF_PERMISSION_RESULT_DENY);
    return true;
  }
  std::string top_orig;
  if (browser->GetMainFrame()) {
    std::string main_orig = NormalizePermissionOrigin(browser->GetMainFrame()->GetURL().ToString());
    if (!main_orig.empty() && main_orig != orig) top_orig = main_orig;
  }

  CefRefPtr<CefRequestContext> ctx;
  std::string prof;
  w->ResolvePermissionScope(browser, &ctx, &prof);
  std::vector<PermType> managed;
  std::vector<std::string> labels;
  bool any_block = false;
  bool any_ask = false;

  auto check_managed = [&](PermType pt, const char* label) {
    managed.push_back(pt);
    labels.push_back(label);
    if (!w->priv) PermissionsForProfile(prof).AddKnownOrigin(orig);
    else w->AddPrivateKnownOrigin(orig);
    PermDecision d = ctx ? PermDecisionFromCef(ctx->GetContentSetting(
                               orig, orig, PermTypeToCefContentType(pt)))
                         : PermDecision::Ask;
    if (d == PermDecision::Block) any_block = true;
    else if (d != PermDecision::Allow && !w->HasOneShotGrant(browser->GetIdentifier(), orig, pt))
      any_ask = true;
  };

  if (requested_permissions & CEF_PERMISSION_TYPE_CAMERA_STREAM) check_managed(PermType::Camera, "Camera");
  if (requested_permissions & CEF_PERMISSION_TYPE_MIC_STREAM) check_managed(PermType::Microphone, "Microphone");
  if (requested_permissions & CEF_PERMISSION_TYPE_NOTIFICATIONS) {
    check_managed(PermType::Notifications, "Notifications");
  }
  if (requested_permissions & CEF_PERMISSION_TYPE_GEOLOCATION) {
    labels.push_back("Location");
    any_ask = true;
  }
  if (requested_permissions & CEF_PERMISSION_TYPE_CLIPBOARD) {
    labels.push_back("Clipboard");
    any_ask = true;
  }
  if (requested_permissions & CEF_PERMISSION_TYPE_POINTER_LOCK) {
    labels.push_back("Pointer Lock");
    any_ask = true;
  }
  if (requested_permissions & CEF_PERMISSION_TYPE_KEYBOARD_LOCK) {
    labels.push_back("Keyboard Lock");
    any_ask = true;
  }
  if (requested_permissions & CEF_PERMISSION_TYPE_MIDI_SYSEX) {
    labels.push_back("MIDI Devices");
    any_ask = true;
  }
  if (requested_permissions & CEF_PERMISSION_TYPE_WINDOW_MANAGEMENT) {
    labels.push_back("Window Management");
    any_ask = true;
  }
  if (labels.empty()) {
    labels.push_back("Site Permission");
    any_ask = true;
  }

  if (any_block) {
    callback->Continue(CEF_PERMISSION_RESULT_DENY);
    return true;
  }
  if (!any_ask && !managed.empty()) {
    callback->Continue(CEF_PERMISSION_RESULT_ACCEPT);
    return true;
  }

  QiWindow::PendingPermission req;
  req.req_id = w->next_perm_req_id++;
  req.is_media = false;
  req.cef_prompt_id = prompt_id;
  req.browser_id = browser->GetIdentifier();
  req.is_peek = w->IsPeekBrowser(browser);
  req.tab_id = req.is_peek ? "" : w->TabIdForBrowser(browser);
  req.profile_dir = prof;
  req.request_context = ctx;
  req.origin = orig;
  req.top_origin = top_orig;
  req.requested_mask = requested_permissions;
  req.managed_types = std::move(managed);
  req.labels = std::move(labels);
  req.can_allow_once = false;
  req.can_remember = true;
  req.prompt_cb = callback;
  w->pending_permissions.push_back(std::move(req));
  w->SyncPermissionOverlay();
  return true;
}

void OnPageDismissPermissionPrompt(CefRefPtr<CefBrowser> browser,
                                   uint64_t prompt_id,
                                   cef_permission_request_result_t) {
  auto w = FindExactOwnerWindow(browser, true);
  if (!w) return;
  w->DismissPromptByCefId(prompt_id);
}

bool OnPageBeforeUnload(CefRefPtr<CefBrowser> browser, CefRefPtr<CefJSDialogCallback> callback) {
  auto w = FindExactOwnerWindow(browser, true);
  if (w && !w->alive && callback) {
    callback->Continue(true, "");
    return true;
  }
  return false;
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
    std::string norm;
    if (url == "about:blank") {
      w->peek_url = "about:blank";
    } else if (NormalizeWebUrl(url, &norm, true)) {
      w->peek_url = norm;
    } else {
      return;
    }
    SendUiEvent(w->peek_bar_view, "peek", w->BuildPeekStateJson());
    return;
  }
  std::string tid = w->TabIdForBrowser(browser);
  if (auto* t = w->ws.FindTab(tid)) {
    std::string norm;
    if (NormalizeTabUrl(url, &norm)) {
      t->url = norm;
    } else if (IsSafeChromeExtensionUrl(url)) {
      t->url = url;
    } else {
      return;
    }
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
    t->favicon = SanitizeFaviconUrl(favicon_url);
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
  if (!browser || !browser->GetMainFrame() ||
      !IsSafeInternalQiUrl(browser->GetMainFrame()->GetURL().ToString())) {
    return false;
  }
  auto w = WindowForBrowser(browser);
  if (!w || !args || args->GetSize() < 3) return false;
  if (args->GetType(0) != VTYPE_INT || args->GetType(1) != VTYPE_STRING ||
      args->GetType(2) != VTYPE_STRING) {
    return false;
  }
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

bool OnGlobalShortcut(CefRefPtr<CefBrowser> browser,
                      int key,
                      uint32_t mods,
                      bool execute,
                      bool focus_on_editable_field) {
  auto w = WindowForBrowser(browser);
  return w && w->HandleShortcut(browser, key, mods, execute, focus_on_editable_field);
}

bool OnChromeCommandAction(CefRefPtr<CefBrowser> browser, int command_id) {
  auto w = FindExactOwnerWindow(browser, false);
  const int close_tab = cef_id_for_command_id_name("IDC_CLOSE_TAB");
  const int close_window = cef_id_for_command_id_name("IDC_CLOSE_WINDOW");
  const int exit_cmd = cef_id_for_command_id_name("IDC_EXIT");

  if (!w) {
    // Unowned popup window: close/hide that popup itself, never a Qi main tab.
    if (command_id == close_tab || command_id == close_window) {
      if (browser) {
        if (auto bv = CefBrowserView::GetForBrowser(browser); bv && bv->GetWindow()) {
          bv->GetWindow()->Close();
          return true;
        }
      }
    }
    return false;
  }

  if (command_id == close_tab) { CloseTabForBrowser(browser); return true; }
  if (command_id == close_window) { w->RequestUserClose(); return true; }
  if (command_id == exit_cmd) { return true; }
  if (command_id == cef_id_for_command_id_name("IDC_NEW_TAB")) { w->ExecuteAction("new-tab"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_NEW_WINDOW")) { w->ExecuteAction("new-window"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_NEW_INCOGNITO_WINDOW")) { w->ExecuteAction("private-window"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_RESTORE_TAB")) { w->ExecuteAction("reopen-tab"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_DUPLICATE_TAB")) { w->ExecuteAction("duplicate-tab"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_SHOW_HISTORY")) { w->ExecuteAction("open-history"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_SHOW_DOWNLOADS")) { w->ExecuteAction("open-downloads"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_SHOW_BOOKMARK_MANAGER")) { w->ExecuteAction("open-bookmarks"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_BOOKMARK_THIS_TAB")) { w->ExecuteAction("toggle-favorite"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_OPTIONS")) { w->ExecuteAction("open-settings"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_FIND")) { w->ExecuteAction("find-in-page"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_FIND_NEXT")) { w->ExecuteAction("find-next"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_FIND_PREVIOUS")) { w->ExecuteAction("find-prev"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_FULLSCREEN")) { w->ExecuteAction("fullscreen"); return true; }
  if (command_id == cef_id_for_command_id_name("IDC_FOCUS_LOCATION") ||
      command_id == cef_id_for_command_id_name("IDC_FOCUS_SEARCH") ||
      command_id == cef_id_for_command_id_name("IDC_SEARCH")) {
    w->ExecuteAction("focus-address");
    return true;
  }
  if (command_id == cef_id_for_command_id_name("IDC_SELECT_NEXT_TAB") ||
      command_id == cef_id_for_command_id_name("IDC_CYCLE_TO_NEXT_TAB")) {
    w->ExecuteAction("next-tab");
    return true;
  }
  if (command_id == cef_id_for_command_id_name("IDC_SELECT_PREVIOUS_TAB") ||
      command_id == cef_id_for_command_id_name("IDC_CYCLE_TO_PREV_TAB")) {
    w->ExecuteAction("prev-tab");
    return true;
  }
  // Leave IDC_BACK, IDC_FORWARD, IDC_RELOAD*, IDC_PRINT, IDC_VIEW_SOURCE,
  // IDC_SAVE_PAGE, IDC_DEV_TOOLS, editing, and extension commands untouched.
  return false;
}

void CloseTabForBrowser(CefRefPtr<CefBrowser> browser) {
  auto w = FindExactOwnerWindow(browser, false);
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
  auto w = FindExactOwnerWindow(browser, false);
  if (!w || !w->alive || !w->window) return;
  w->RequestUserClose();
}

}  // namespace qi
