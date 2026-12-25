// CefApp: both BrowserProcessHandler and RenderProcessHandler.
// Handles custom qi:// scheme registration, Wayland & Chrome flags forwarding,
// live Omarchy theme watcher startup, and the trusted window.qi V8 IPC bridge.
#include "blocker.h"
#include "config.h"
#include "page_helper.h"
#include "profile_compat.h"
#include "qi.h"
#include "qi_features.h"
#include "scheme.h"

#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <vector>

#include "include/cef_app.h"
#include "include/cef_browser_process_handler.h"
#include "include/cef_render_process_handler.h"
#include "include/cef_scheme.h"
#include "include/cef_v8.h"

namespace qi {
namespace {

void ForwardFlagsFile(const std::string& path,
                      CefRefPtr<CefCommandLine> cl,
                      std::map<std::string, std::string>* lists) {
  if (path.empty()) return;
  std::ifstream f(path);
  if (!f) return;
  std::stringstream ss;
  ss << f.rdbuf();
  for (const auto& pf : ParseFlagsFileText(ss.str())) {
    if (!IsAllowedBrowserFlag(pf.key)) continue;
    if (lists->count(pf.key)) {
      (*lists)[pf.key] = MergeCommaFeatureList((*lists)[pf.key], pf.value);
      continue;
    }
    if (cl->HasSwitch(pf.key)) continue;
    if (!pf.has_value) cl->AppendSwitch(pf.key);
    else cl->AppendSwitchWithValue(pf.key, pf.value);
  }
}

std::vector<std::string> SplitComma(const std::string& s) {
  std::vector<std::string> out;
  size_t pos = 0;
  while (pos < s.size()) {
    size_t c = s.find(',', pos);
    std::string part = s.substr(pos, c == std::string::npos ? std::string::npos : c - pos);
    if (!part.empty()) out.push_back(std::move(part));
    if (c == std::string::npos) break;
    pos = c + 1;
  }
  return out;
}

// ---- Renderer-side V8 bridge for trusted qi:// UI views ---------------------
struct PendingCall {
  CefRefPtr<CefV8Context> context;
  CefRefPtr<CefV8Value> resolve;
  CefRefPtr<CefV8Value> reject;
};

struct UiFrameState {
  CefRefPtr<CefV8Context> context;
  CefRefPtr<CefV8Value> dispatch_fn;
};

std::set<int> g_ui_browsers;
std::map<int, UiFrameState> g_ui_frames;
std::map<int, PendingCall> g_pending_calls;
int g_next_call_id = 1;

class QiUiV8Handler : public CefV8Handler {
 public:
  explicit QiUiV8Handler(CefRefPtr<CefBrowser> browser) : browser_(browser) {}

  bool Execute(const CefString& name,
               CefRefPtr<CefV8Value>,
               const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& retval,
               CefString& exception) override {
    if (!browser_ || !browser_->GetMainFrame()) {
      exception = "Browser unavailable";
      return true;
    }
    std::string fn = name.ToString();
    if (fn == "__qiInvoke") {
      if (args.size() < 4 || !args[0]->IsString() || !args[1]->IsString() ||
          !args[2]->IsFunction() || !args[3]->IsFunction()) {
        exception = "Invalid __qiInvoke arguments";
        return true;
      }
      int id = g_next_call_id++;
      g_pending_calls[id] = {CefV8Context::GetCurrentContext(), args[2], args[3]};
      auto msg = CefProcessMessage::Create("qi.ui.invoke");
      auto list = msg->GetArgumentList();
      list->SetInt(0, id);
      list->SetString(1, args[0]->GetStringValue());
      list->SetString(2, args[1]->GetStringValue());
      browser_->GetMainFrame()->SendProcessMessage(PID_BROWSER, msg);
      retval = CefV8Value::CreateInt(id);
      return true;
    }
    if (fn == "__qiRegisterDispatch") {
      if (args.size() >= 1 && args[0]->IsFunction()) {
        g_ui_frames[browser_->GetIdentifier()] = {CefV8Context::GetCurrentContext(), args[0]};
      }
      retval = CefV8Value::CreateBool(true);
      return true;
    }
    return false;
  }

 private:
  CefRefPtr<CefBrowser> browser_;
  IMPLEMENT_REFCOUNTING(QiUiV8Handler);
};

// Private renderer callback passed ONLY into kPageHelperBootstrap's closure.
class PageSendHandler : public CefV8Handler {
 public:
  explicit PageSendHandler(CefRefPtr<CefBrowser> browser) : browser_(browser) {}

  bool Execute(const CefString&,
               CefRefPtr<CefV8Value>,
               const CefV8ValueList& args,
               CefRefPtr<CefV8Value>& retval,
               CefString&) override {
    if (!browser_ || !browser_->GetMainFrame() || args.size() < 2) return false;
    auto msg = CefProcessMessage::Create("qi.page.event");
    auto list = msg->GetArgumentList();
    list->SetString(0, args[0]->GetStringValue());
    list->SetString(1, args[1]->GetStringValue());
    browser_->GetMainFrame()->SendProcessMessage(PID_BROWSER, msg);
    retval = CefV8Value::CreateUndefined();
    return true;
  }

 private:
  CefRefPtr<CefBrowser> browser_;
  IMPLEMENT_REFCOUNTING(PageSendHandler);
};

class QiApp : public CefApp,
              public CefBrowserProcessHandler,
              public CefRenderProcessHandler {
 public:
  CefRefPtr<CefBrowserProcessHandler> GetBrowserProcessHandler() override { return this; }
  CefRefPtr<CefRenderProcessHandler> GetRenderProcessHandler() override { return this; }

  void OnRegisterCustomSchemes(CefRawPtr<CefSchemeRegistrar> registrar) override {
    registrar->AddCustomScheme(
        "qi",
        CEF_SCHEME_OPTION_STANDARD | CEF_SCHEME_OPTION_LOCAL | CEF_SCHEME_OPTION_SECURE |
            CEF_SCHEME_OPTION_CORS_ENABLED | CEF_SCHEME_OPTION_FETCH_ENABLED);
  }

  void OnBeforeCommandLineProcessing(const CefString& process_type,
                                     CefRefPtr<CefCommandLine> cl) override {
    if (!process_type.empty()) return;
    // Always normalize --profile-directory to the resolved StartupProfile()
    // folder so it matches CefSettings.cache_path even if a display name was passed.
    cl->RemoveSwitch("profile-directory");
    cl->AppendSwitchWithValue("profile-directory", StartupProfile());
    if (!cl->HasSwitch("no-startup-window")) cl->AppendSwitch("no-startup-window");

    // Merge comma-separated flags ONCE (duplicating --disable-features crashes Chromium).
    std::map<std::string, std::string> lists;
    for (const char* key : {"enable-features", "disable-features", "load-extension"}) {
      lists[key] = cl->HasSwitch(key) ? cl->GetSwitchValue(key).ToString() : "";
    }
    ForwardFlagsFile(ActiveRoot().flags_file, cl, &lists);

    const bool has_wayland = std::getenv("WAYLAND_DISPLAY") != nullptr &&
                             std::getenv("WAYLAND_DISPLAY")[0] != '\0';
    const bool force_x11 = std::getenv("QI_X11") != nullptr && std::getenv("QI_X11")[0] != '\0';
    const std::string explicit_ozone =
        cl->HasSwitch("ozone-platform") ? cl->GetSwitchValue("ozone-platform").ToString() : "";
    const std::string resolved_ozone =
        ResolveOzonePlatform(explicit_ozone, has_wayland, force_x11);
    const bool is_wayland = (resolved_ozone == "wayland");
    SetWaylandSession(is_wayland);
    if (is_wayland && !cl->HasSwitch("ozone-platform")) {
      cl->AppendSwitchWithValue("ozone-platform", "wayland");
    }

    const LaunchDecision& decision = CurrentLaunchDecision();
    if (!decision.effective_password_store.empty()) {
      cl->RemoveSwitch("password-store");
      cl->AppendSwitchWithValue("password-store", decision.effective_password_store);
    }
    if (decision.disable_secret_portal_encryption) {
      lists["disable-features"] = MergeCommaFeatureList(
          lists["disable-features"], "DbusSecretPortal,SecretPortalKeyProviderUseForEncryption");
    }

    lists["enable-features"] = WithOverlayScrollbars(lists["enable-features"]);
    lists["enable-features"] =
        WithWaylandMediaFeatures(lists["enable-features"], lists["disable-features"], is_wayland);
    SetUnpackedExtensionDirs(SplitComma(lists["load-extension"]));

    for (auto& [key, value] : lists) {
      if (value.empty()) continue;
      if (cl->HasSwitch(key) && cl->GetSwitchValue(key).ToString() == value) continue;
      cl->RemoveSwitch(key);
      cl->AppendSwitchWithValue(key, value);
    }
  }

  void OnContextInitialized() override {
    auto global_ctx = CefRequestContext::GetGlobalContext();
    RegisterQiSchemeHandlers(global_ctx);
    ApplyTheme(global_ctx);
    Blocker::Instance().Load(DataDir());
    InitShellSystem();
    StartThemeWatcher([]() { BroadcastThemeChange(); });
    HandleCommandLine(CefCommandLine::GetGlobalCommandLine());
  }

  CefRefPtr<CefClient> GetDefaultClient() override { return PageClient(); }

  bool OnAlreadyRunningAppRelaunch(CefRefPtr<CefCommandLine> cl, const CefString&) override {
    HandleCommandLine(cl);
    return true;
  }

  // ---- Renderer process callbacks -------------------------------------------
  void OnBrowserCreated(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefDictionaryValue> extra_info) override {
    if (browser && extra_info && extra_info->GetBool("qi_ui")) {
      g_ui_browsers.insert(browser->GetIdentifier());
    }
  }

  void OnBrowserDestroyed(CefRefPtr<CefBrowser> browser) override {
    if (!browser) return;
    int bid = browser->GetIdentifier();
    g_ui_browsers.erase(bid);
    g_ui_frames.erase(bid);
  }

  void OnContextCreated(CefRefPtr<CefBrowser> browser,
                        CefRefPtr<CefFrame> frame,
                        CefRefPtr<CefV8Context> context) override {
    if (!browser || !frame || !frame->IsMain() || !context) return;
    std::string url = frame->GetURL().ToString();

    if (IsSafeInternalQiUrl(url)) {
      auto global = context->GetGlobal();
      auto handler = new QiUiV8Handler(browser);
      global->SetValue("__qiInvoke", CefV8Value::CreateFunction("__qiInvoke", handler),
                       V8_PROPERTY_ATTRIBUTE_DONTENUM);
      global->SetValue("__qiRegisterDispatch",
                       CefV8Value::CreateFunction("__qiRegisterDispatch", handler),
                       V8_PROPERTY_ATTRIBUTE_DONTENUM);
      // Install clean async window.qi wrapper
      const char* shim = R"JS(
        (function() {
          const listeners = new Map();
          __qiRegisterDispatch(function(evName, payloadJson) {
            let data = {};
            try { data = payloadJson ? JSON.parse(payloadJson) : {}; } catch (_) {}
            const set = listeners.get(evName);
            if (set) { for (const cb of set) { try { cb(data); } catch (e) { console.error(e); } } }
          });
          window.qi = {
            invoke(method, params) {
              return new Promise((resolve, reject) => {
                __qiInvoke(String(method), JSON.stringify(params || {}), (resJson) => {
                  try { resolve(resJson ? JSON.parse(resJson) : null); } catch (_) { resolve(resJson); }
                }, (err) => reject(new Error(err || 'Qi RPC error')));
              });
            },
            on(eventName, cb) {
              if (!listeners.has(eventName)) listeners.set(eventName, new Set());
              listeners.get(eventName).add(cb);
              return () => listeners.get(eventName)?.delete(cb);
            }
          };
        })();
      )JS";
      frame->ExecuteJavaScript(shim, url, 0);
      return;
    }

    // Normal web page: inject isolated Shift+Click Peek / Link Preview / Zap / Reader helper
    if (!g_ui_browsers.count(browser->GetIdentifier()) &&
        (url.rfind("http://", 0) == 0 || url.rfind("https://", 0) == 0)) {
      CefRefPtr<CefV8Value> fn_val;
      CefRefPtr<CefV8Exception> exc;
      if (context->Eval(kPageHelperBootstrap, "qi://internal/page-helper.js", 1, fn_val, exc) &&
          fn_val && fn_val->IsFunction()) {
        CefV8ValueList call_args;
        call_args.push_back(CefV8Value::CreateFunction("send", new PageSendHandler(browser)));
        fn_val->ExecuteFunction(nullptr, call_args);
      }
    }
  }

  void OnContextReleased(CefRefPtr<CefBrowser> browser,
                         CefRefPtr<CefFrame> frame,
                         CefRefPtr<CefV8Context> context) override {
    if (!browser || !frame || !frame->IsMain()) return;
    g_ui_frames.erase(browser->GetIdentifier());
    for (auto it = g_pending_calls.begin(); it != g_pending_calls.end();) {
      if (it->second.context && it->second.context->IsSame(context)) {
        it = g_pending_calls.erase(it);
      } else {
        ++it;
      }
    }
  }

  bool OnProcessMessageReceived(CefRefPtr<CefBrowser> browser,
                                CefRefPtr<CefFrame> frame,
                                CefProcessId,
                                CefRefPtr<CefProcessMessage> message) override {
    if (!browser || !message) return false;
    std::string name = message->GetName().ToString();
    auto args = message->GetArgumentList();

    if (name == "qi.ui.reply") {
      int id = args->GetInt(0);
      bool ok = args->GetBool(1);
      std::string payload = args->GetString(2);
      auto it = g_pending_calls.find(id);
      if (it != g_pending_calls.end()) {
        auto call = std::move(it->second);
        g_pending_calls.erase(it);
        if (call.context && call.context->Enter()) {
          CefV8ValueList vargs;
          vargs.push_back(CefV8Value::CreateString(payload));
          auto fn = ok ? call.resolve : call.reject;
          if (fn && fn->IsFunction()) fn->ExecuteFunction(nullptr, vargs);
          call.context->Exit();
        }
      }
      return true;
    }

    if (name == "qi.ui.event") {
      auto it = g_ui_frames.find(browser->GetIdentifier());
      if (it != g_ui_frames.end() && it->second.context && it->second.dispatch_fn) {
        if (it->second.context->Enter()) {
          CefV8ValueList vargs;
          vargs.push_back(CefV8Value::CreateString(args->GetString(0)));
          vargs.push_back(CefV8Value::CreateString(args->GetString(1)));
          it->second.dispatch_fn->ExecuteFunction(nullptr, vargs);
          it->second.context->Exit();
        }
      }
      return true;
    }

    if (name == "qi.page.cmd" && frame && frame->IsMain()) {
      auto ctx = frame->GetV8Context();
      if (ctx && ctx->Enter()) {
        auto global = ctx->GetGlobal();
        auto fn = global->GetValue("__qiPageCmd");
        if (fn && fn->IsFunction()) {
          CefV8ValueList vargs;
          vargs.push_back(CefV8Value::CreateString(args->GetString(0)));
          vargs.push_back(CefV8Value::CreateString(args->GetString(1)));
          fn->ExecuteFunction(nullptr, vargs);
        }
        ctx->Exit();
      }
      return true;
    }

    return false;
  }

 private:
  IMPLEMENT_REFCOUNTING(QiApp);
};

}  // namespace

CefRefPtr<CefApp> CreateApp() { return new QiApp(); }

}  // namespace qi
