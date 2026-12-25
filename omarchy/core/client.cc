// CefClient implementations: PageClient (web tabs + ad blocker + permissions + downloads + shortcuts)
// and UiClient (trusted qi:// WebUI panels + IPC bridge).
#include "blocker.h"
#include "config.h"
#include "qi.h"
#include "shortcuts.h"

#include <cctype>
#include <filesystem>

#include "include/cef_client.h"
#include "include/cef_command_handler.h"
#include "include/cef_download_handler.h"
#include "include/cef_find_handler.h"
#if __has_include("include/cef_input_handler.h")
#define QI_HAS_INPUT_HANDLER 1
#include "include/cef_input_handler.h"
#else
#define QI_HAS_INPUT_HANDLER 0
#endif
#include "include/cef_jsdialog_handler.h"
#include "include/cef_keyboard_handler.h"
#include "include/cef_permission_handler.h"
#include "include/cef_request_handler.h"
#include "include/cef_resource_request_handler.h"

namespace fs = std::filesystem;

namespace qi {
namespace {

bool DispatchShortcut(CefRefPtr<CefBrowser> browser,
                      int type,
                      int key,
                      uint32_t mods,
                      bool focus_on_editable_field) {
  if (type != KEYEVENT_RAWKEYDOWN) return false;
  const bool repeat = (mods & EVENTFLAG_IS_REPEAT) != 0;
  const uint32_t clean = mods & ~static_cast<uint32_t>(EVENTFLAG_IS_REPEAT);
  // A repeat of a chord Qi owns is swallowed and not run again. Anything else
  // still repeats, so text fields keep working.
  if (OnGlobalShortcut(browser, key, clean, !repeat, focus_on_editable_field)) return true;
  // Swallow Chrome's PreHandleKeyboardEvent reserved Ctrl browser chords
  // (Ctrl+W/T/N/Q/F4/Tab/PageUp/PageDown) before Chrome turns them into
  // IDC_CLOSE_TAB / IDC_NEW_TAB / IDC_EXIT.
  const bool super = (clean & EVENTFLAG_COMMAND_DOWN) != 0;
  const bool ctrl = (clean & EVENTFLAG_CONTROL_DOWN) != 0;
  const bool alt = (clean & EVENTFLAG_ALT_DOWN) != 0;
  const bool shift = (clean & EVENTFLAG_SHIFT_DOWN) != 0;
  return IsReservedChromeCtrlChord(key, super, ctrl, alt, shift);
}

bool FilterUnhandledCtrlKey(const CefKeyEvent& event) {
  if (event.type != KEYEVENT_RAWKEYDOWN && event.type != KEYEVENT_KEYDOWN) return false;
  const bool super = (event.modifiers & EVENTFLAG_COMMAND_DOWN) != 0;
  const bool ctrl = (event.modifiers & EVENTFLAG_CONTROL_DOWN) != 0;
  const bool alt = (event.modifiers & EVENTFLAG_ALT_DOWN) != 0;
  const bool shift = (event.modifiers & EVENTFLAG_SHIFT_DOWN) != 0;
  return ShouldSwallowUnhandledCtrlChord(event.windows_key_code, super, ctrl, alt, shift);
}

std::string LowerAscii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

std::string SanitizeDownloadFilename(const std::string& raw) {
  size_t sep = raw.find_last_of("/\\");
  std::string base = (sep == std::string::npos) ? raw : raw.substr(sep + 1);
  std::string clean;
  clean.reserve(base.size());
  for (unsigned char c : base) {
    if (c < 0x20 || c == 0x7f || c == '/' || c == '\\') continue;
    clean.push_back(static_cast<char>(c));
  }
  while (!clean.empty() && clean.front() == ' ') clean.erase(clean.begin());
  while (!clean.empty() && clean.back() == ' ') clean.pop_back();
  if (clean.empty() || clean == "." || clean == "..") {
    return "download";
  }
  return clean;
}

class BlockerResourceHandler : public CefResourceRequestHandler {
 public:
  explicit BlockerResourceHandler(std::string page_host) : page_host_(std::move(page_host)) {}

  ReturnValue OnBeforeResourceLoad(CefRefPtr<CefBrowser> browser,
                                   CefRefPtr<CefFrame> frame,
                                   CefRefPtr<CefRequest> request,
                                   CefRefPtr<CefCallback>) override {
    if (!CurrentConfig().blocker_enabled || !request) return RV_CONTINUE;
    // Never block top-level main-frame navigations.
    if (request->GetResourceType() == RT_MAIN_FRAME) return RV_CONTINUE;
    std::string url = request->GetURL().ToString();
    if (Blocker::Instance().ShouldBlock(url, page_host_)) {
      OnPageBlockedRequest(browser, url);
      return RV_CANCEL;
    }
    return RV_CONTINUE;
  }

 private:
  std::string page_host_;
  IMPLEMENT_REFCOUNTING(BlockerResourceHandler);
};

class PageClientImpl : public CefClient,
                       public CefDisplayHandler,
                       public CefLoadHandler,
                       public CefLifeSpanHandler,
                       public CefRequestHandler,
                       public CefDownloadHandler,
                       public CefFindHandler,
                       public CefKeyboardHandler,
#if QI_HAS_INPUT_HANDLER
                       public CefInputHandler,
#endif
                       public CefCommandHandler,
                       public CefPermissionHandler,
                       public CefJSDialogHandler {
 public:
  CefRefPtr<CefDisplayHandler> GetDisplayHandler() override { return this; }
  CefRefPtr<CefLoadHandler> GetLoadHandler() override { return this; }
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
  CefRefPtr<CefDownloadHandler> GetDownloadHandler() override { return this; }
  CefRefPtr<CefFindHandler> GetFindHandler() override { return this; }
  CefRefPtr<CefKeyboardHandler> GetKeyboardHandler() override { return this; }
#if QI_HAS_INPUT_HANDLER
  CefRefPtr<CefInputHandler> GetInputHandler() override { return this; }
#endif
  CefRefPtr<CefCommandHandler> GetCommandHandler() override { return this; }
  CefRefPtr<CefPermissionHandler> GetPermissionHandler() override { return this; }
  CefRefPtr<CefJSDialogHandler> GetJSDialogHandler() override { return this; }

  bool OnChromeCommand(CefRefPtr<CefBrowser> browser,
                       int command_id,
                       cef_window_open_disposition_t) override {
    return OnChromeCommandAction(browser, command_id);
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override { OnPageCreated(browser); }
  bool DoClose(CefRefPtr<CefBrowser> browser) override { return OnPageDoClose(browser); }
  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override { OnPageClosed(browser); }

  void OnLoadStart(CefRefPtr<CefBrowser> browser,
                   CefRefPtr<CefFrame> frame,
                   TransitionType) override {
    if (frame && frame->IsMain()) OnPageLoadStart(browser, true);
  }

  void OnTitleChange(CefRefPtr<CefBrowser> browser, const CefString& title) override {
    OnPageTitle(browser, title.ToString());
  }

  void OnAddressChange(CefRefPtr<CefBrowser> browser,
                       CefRefPtr<CefFrame> frame,
                       const CefString& url) override {
    if (!frame || !frame->IsMain()) return;
    OnPageAddress(browser, url.ToString());
  }

  void OnFaviconURLChange(CefRefPtr<CefBrowser> browser,
                          const std::vector<CefString>& icon_urls) override {
    std::string best;
    for (const auto& u : icon_urls) {
      std::string safe = SanitizeFaviconUrl(u.ToString());
      if (!safe.empty()) {
        best = std::move(safe);
        break;
      }
    }
    OnPageFavicon(browser, best);
  }

  void OnStatusMessage(CefRefPtr<CefBrowser> browser, const CefString& value) override {
    OnPageStatusMessage(browser, value.ToString());
  }

  void OnMediaAccessChange(CefRefPtr<CefBrowser> browser,
                           bool has_video_access,
                           bool has_audio_access) override {
    OnPageMediaAccessChange(browser, has_video_access, has_audio_access);
  }

  void OnLoadingStateChange(CefRefPtr<CefBrowser> browser,
                            bool isLoading,
                            bool canGoBack,
                            bool canGoForward) override {
    OnPageLoading(browser, isLoading, canGoBack, canGoForward);
  }

  void OnFindResult(CefRefPtr<CefBrowser> browser,
                    int,
                    int count,
                    const CefRect&,
                    int activeMatchOrdinal,
                    bool finalUpdate) override {
    OnPageFindResult(browser, count, activeMatchOrdinal, finalUpdate);
  }

  bool OnRequestMediaAccessPermission(
      CefRefPtr<CefBrowser> browser,
      CefRefPtr<CefFrame> frame,
      const CefString& requesting_origin,
      uint32_t requested_permissions,
      CefRefPtr<CefMediaAccessCallback> callback) override {
    return OnPageRequestMediaAccess(browser, frame, requesting_origin.ToString(),
                                    requested_permissions, callback);
  }

  bool OnShowPermissionPrompt(
      CefRefPtr<CefBrowser> browser,
      uint64_t prompt_id,
      const CefString& requesting_origin,
      uint32_t requested_permissions,
      CefRefPtr<CefPermissionPromptCallback> callback) override {
    return OnPageShowPermissionPrompt(browser, prompt_id, requesting_origin.ToString(),
                                      requested_permissions, callback);
  }

  void OnDismissPermissionPrompt(
      CefRefPtr<CefBrowser> browser,
      uint64_t prompt_id,
      cef_permission_request_result_t result) override {
    OnPageDismissPermissionPrompt(browser, prompt_id, result);
  }

  bool OnBeforeUnloadDialog(CefRefPtr<CefBrowser> browser,
                            const CefString&,
                            bool,
                            CefRefPtr<CefJSDialogCallback> callback) override {
    return OnPageBeforeUnload(browser, callback);
  }

  bool OnBeforeBrowse(CefRefPtr<CefBrowser>,
                      CefRefPtr<CefFrame> frame,
                      CefRefPtr<CefRequest> request,
                      bool,
                      bool) override {
    if (!request) return false;
    std::string url = request->GetURL().ToString();
    std::string lo = LowerAscii(url);
    // PageClient never hosts privileged qi:// pages (neither main frame nor subframes).
    if (lo.rfind("qi:", 0) == 0) return true;
    // Block navigation to Chromium debug/crash chrome:// or about: hosts in both
    // main frames and subframes while keeping normal subframe <iframe srcdoc> and
    // <iframe src="about:blank"> working.
    const bool is_subframe = (frame && !frame->IsMain());
    if (lo.rfind("chrome://", 0) == 0 && !IsSafeChromeUrl(url)) return true;
    if (lo.rfind("about:", 0) == 0) {
      if (!(is_subframe && (lo == "about:srcdoc" || lo == "about:blank")) && !IsSafeAboutUrl(url)) {
        return true;
      }
    }
    return false;
  }

  CefRefPtr<CefResourceRequestHandler> GetResourceRequestHandler(
      CefRefPtr<CefBrowser> browser,
      CefRefPtr<CefFrame>,
      CefRefPtr<CefRequest>,
      bool,
      bool,
      const CefString&,
      bool&) override {
    if (!CurrentConfig().blocker_enabled) return nullptr;
    std::string page_host;
    if (browser && browser->GetMainFrame()) {
      page_host = Blocker::ExtractHost(browser->GetMainFrame()->GetURL().ToString());
    }
    return new BlockerResourceHandler(std::move(page_host));
  }

  bool OnBeforeDownload(CefRefPtr<CefBrowser>,
                        CefRefPtr<CefDownloadItem>,
                        const CefString& suggested_name,
                        CefRefPtr<CefBeforeDownloadCallback> callback) override {
    std::string dir = HomeDir() + "/Downloads";
    MakeDirs(dir);
    std::string name = SanitizeDownloadFilename(suggested_name.ToString());
    // Avoid overwriting existing file
    fs::path p = fs::path(dir) / name;
    std::error_code ec;
    if (fs::exists(p, ec)) {
      std::string stem = p.stem().string();
      std::string ext = p.extension().string();
      for (int i = 1; i < 1000; ++i) {
        fs::path cand = fs::path(dir) / (stem + " (" + std::to_string(i) + ")" + ext);
        ec.clear();
        if (!fs::exists(cand, ec)) { p = cand; break; }
      }
    }
    callback->Continue(p.string(), false);
    return true;
  }

  void OnDownloadUpdated(CefRefPtr<CefBrowser>,
                         CefRefPtr<CefDownloadItem> item,
                         CefRefPtr<CefDownloadItemCallback>) override {
    if (!item || !item->IsValid()) return;
    int state = 0;
    if (item->IsComplete()) state = 1;
    else if (item->IsCanceled()) state = 2;
    std::string path = item->GetFullPath().ToString();
    std::string fname = fs::path(path).filename().string();
    if (fname.empty()) fname = item->GetSuggestedFileName().ToString();
    OnPageDownloadUpdated(static_cast<int>(item->GetId()), fname, path,
                          item->GetURL().ToString(), item->GetReceivedBytes(),
                          item->GetTotalBytes(), state);
  }

  bool OnBeforePopup(CefRefPtr<CefBrowser> browser,
                     CefRefPtr<CefFrame>,
                     int,
                     const CefString& target_url,
                     const CefString&,
                     CefLifeSpanHandler::WindowOpenDisposition disposition,
                     bool,
                     const CefPopupFeatures&,
                     CefWindowInfo&,
                     CefRefPtr<CefClient>&,
                     CefBrowserSettings&,
                     CefRefPtr<CefDictionaryValue>&,
                     bool*) override {
    std::string url = target_url.ToString();
    // Always let Chrome handle strictly validated extension popups (LastPass!) natively.
    if (IsSafeChromeExtensionUrl(url)) {
      return false;
    }
    // For modal JS popups, allow native handling ONLY for empty/about:blank/http(s) URLs;
    // cancel disallowed schemes (qi://, chrome://, file://, javascript:, data:, etc.).
    if (disposition == CEF_WOD_NEW_POPUP) {
      std::string norm;
      if (url.empty() || NormalizePopupUrl(url, &norm)) return false;
      return true;
    }
    return HandlePagePopup(browser, url, disposition);
  }

  bool OnPreKeyEvent(CefRefPtr<CefBrowser> browser,
                     const CefKeyEvent& event,
                     CefEventHandle,
                     bool*) override {
    return DispatchShortcut(browser, event.type, event.windows_key_code, event.modifiers,
                            event.focus_on_editable_field != 0);
  }

  bool OnKeyEvent(CefRefPtr<CefBrowser>,
                  const CefKeyEvent& event,
                  CefEventHandle) override {
    return FilterUnhandledCtrlKey(event);
  }

#if QI_HAS_INPUT_HANDLER
  bool OnPreKeyboardEvent(CefRefPtr<CefBrowser> browser,
                          const CefKeyboardInputEvent& event,
                          const CefInputEventContext&,
                          bool*) override {
    int t = (event.type == CEF_KEY_EVENT_RAWKEYDOWN) ? KEYEVENT_RAWKEYDOWN : KEYEVENT_KEYUP;
    // Fail safe: assume editable when CefKeyboardInputEvent does not carry focus_on_editable_field.
    return DispatchShortcut(browser, t, event.windows_key_code, event.modifiers, true);
  }
#endif

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                CefProcessId,
                                CefRefPtr<CefProcessMessage> message) override {
    if (!message || !frame || !frame->IsMain()) return false;
    std::string mname = message->GetName().ToString();
    if (mname == "qi.page.event") {
      return OnPageHelperMessage(browser, message->GetArgumentList()->GetString(0),
                                 message->GetArgumentList());
    }
    // PageClient never serves privileged qi:// WebUI; unconditionally reject qi.ui.invoke.
    return false;
  }

 private:
  IMPLEMENT_REFCOUNTING(PageClientImpl);
};

class UiClientImpl : public CefClient,
                     public CefKeyboardHandler,
#if QI_HAS_INPUT_HANDLER
                     public CefInputHandler,
#endif
                     public CefLifeSpanHandler,
                     public CefRequestHandler,
                     public CefCommandHandler {
 public:
  CefRefPtr<CefKeyboardHandler> GetKeyboardHandler() override { return this; }
#if QI_HAS_INPUT_HANDLER
  CefRefPtr<CefInputHandler> GetInputHandler() override { return this; }
#endif
  CefRefPtr<CefLifeSpanHandler> GetLifeSpanHandler() override { return this; }
  CefRefPtr<CefRequestHandler> GetRequestHandler() override { return this; }
  CefRefPtr<CefCommandHandler> GetCommandHandler() override { return this; }

  bool OnBeforeBrowse(CefRefPtr<CefBrowser>,
                      CefRefPtr<CefFrame>,
                      CefRefPtr<CefRequest> request,
                      bool,
                      bool) override {
    if (!request) return true;
    return !IsSafeInternalQiUrl(request->GetURL().ToString());
  }

  bool OnChromeCommand(CefRefPtr<CefBrowser> browser,
                       int command_id,
                       cef_window_open_disposition_t) override {
    return OnChromeCommandAction(browser, command_id);
  }

  void OnAfterCreated(CefRefPtr<CefBrowser> browser) override { OnPageCreated(browser); }
  bool DoClose(CefRefPtr<CefBrowser> browser) override { return OnPageDoClose(browser); }
  void OnBeforeClose(CefRefPtr<CefBrowser> browser) override { OnPageClosed(browser); }

  bool OnPreKeyEvent(CefRefPtr<CefBrowser> browser,
                     const CefKeyEvent& event,
                     CefEventHandle,
                     bool*) override {
    return DispatchShortcut(browser, event.type, event.windows_key_code, event.modifiers,
                            event.focus_on_editable_field != 0);
  }

  bool OnKeyEvent(CefRefPtr<CefBrowser>,
                  const CefKeyEvent& event,
                  CefEventHandle) override {
    return FilterUnhandledCtrlKey(event);
  }

#if QI_HAS_INPUT_HANDLER
  bool OnPreKeyboardEvent(CefRefPtr<CefBrowser> browser,
                          const CefKeyboardInputEvent& event,
                          const CefInputEventContext&,
                          bool*) override {
    int t = (event.type == CEF_KEY_EVENT_RAWKEYDOWN) ? KEYEVENT_RAWKEYDOWN : KEYEVENT_KEYUP;
    return DispatchShortcut(browser, t, event.windows_key_code, event.modifiers, true);
  }
#endif

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                CefProcessId,
                                CefRefPtr<CefProcessMessage> message) override {
    if (!message || !frame || !frame->IsMain()) return false;
    if (message->GetName().ToString() == "qi.ui.invoke" &&
        IsSafeInternalQiUrl(frame->GetURL().ToString())) {
      return OnUiBridgeMessage(browser, "invoke", message->GetArgumentList());
    }
    return false;
  }

 private:
  IMPLEMENT_REFCOUNTING(UiClientImpl);
};

}  // namespace

CefRefPtr<CefClient> PageClient() {
  static CefRefPtr<CefClient> c = new PageClientImpl();
  return c;
}

CefRefPtr<CefClient> UiClient() {
  static CefRefPtr<CefClient> c = new UiClientImpl();
  return c;
}

}  // namespace qi
