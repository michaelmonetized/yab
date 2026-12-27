// Native Chromium CefURLRequest client for Link Preview Cards & AI Agent streaming.
#include "net_preview.h"
#include "blocker.h"
#include "config.h"
#include "theme.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstring>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <sstream>

#include "include/cef_parser.h"
#include "include/cef_request.h"
#include "include/cef_task.h"
#include "include/cef_urlrequest.h"
#include "include/cef_values.h"
#include "include/wrapper/cef_helpers.h"

namespace qi {
namespace {

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool IsHtmlOrEmptyMime(const std::string& mime) {
  if (mime.empty()) return true;
  std::string m = Lower(mime);
  auto semi = m.find(';');
  if (semi != std::string::npos) m.resize(semi);
  while (!m.empty() && std::isspace(static_cast<unsigned char>(m.back()))) m.pop_back();
  return m.empty() || m == "text/html" || m == "application/xhtml+xml";
}

bool IsRedirectStatus(int status) {
  return status == 301 || status == 302 || status == 303 || status == 307 || status == 308;
}

std::mutex g_preview_mu;
std::map<std::string, LinkPreviewData> g_preview_cache;
std::deque<std::string> g_preview_lru;

class PreviewClient : public CefURLRequestClient {
 public:
  PreviewClient(std::string initial_url,
                std::string current_url,
                CefRefPtr<CefRequestContext> ctx,
                int redirects_left,
                std::function<void(const LinkPreviewData&)> cb)
      : initial_url_(std::move(initial_url)),
        current_url_(std::move(current_url)),
        ctx_(std::move(ctx)),
        redirects_left_(redirects_left),
        cb_(std::move(cb)) {}

  void OnDownloadData(CefRefPtr<CefURLRequest> req, const void* data, size_t len) override {
    if (done_ || !req || !data || len == 0) return;
    auto resp = req->GetResponse();
    if (resp) {
      int status = resp->GetStatus();
      // Do NOT buffer or finish early on 3xx redirect bodies; let OnRequestComplete
      // validate Location and follow safe hops.
      if (IsRedirectStatus(status)) return;
      if (status < 200 || status >= 300) {
        Finish(false);
        req->Cancel();
        return;
      }
      std::string final_url = resp->GetURL().ToString();
      if (!final_url.empty()) {
        if (!IsSafeLinkPreviewUrl(final_url)) {
          Finish(false);
          req->Cancel();
          return;
        }
        current_url_ = final_url;
      }
      if (!IsHtmlOrEmptyMime(resp->GetMimeType().ToString())) {
        Finish(false);
        req->Cancel();
        return;
      }
    }
    if (buf_.size() < kMaxBytes) {
      size_t take = std::min(len, kMaxBytes - buf_.size());
      buf_.append(static_cast<const char*>(data), take);
    }
    if (buf_.size() >= kMaxBytes || Lower(buf_).find("</head>") != std::string::npos) {
      Finish(true);
      req->Cancel();
    }
  }

  void OnRequestComplete(CefRefPtr<CefURLRequest> req) override {
    if (done_) return;
    auto st = req ? req->GetRequestStatus() : UR_FAILED;
    auto resp = req ? req->GetResponse() : nullptr;
    int status = resp ? resp->GetStatus() : 0;

    // With UR_FLAG_STOP_ON_REDIRECT, CEF stops on 3xx (status UR_SUCCESS or UR_CANCELED).
    if (resp && IsRedirectStatus(status) && (st == UR_SUCCESS || st == UR_CANCELED)) {
      if (redirects_left_ > 0) {
        std::string loc = resp->GetHeaderByName("Location").ToString();
        std::string next_url = ResolveRedirectUrl(current_url_, loc);
        if (!next_url.empty() && IsSafeLinkPreviewUrl(next_url)) {
          done_ = true;
          StartHop(initial_url_, next_url, ctx_, redirects_left_ - 1, std::move(cb_));
          return;
        }
      }
      Finish(false);
      return;
    }

    if (st != UR_SUCCESS || !resp || status < 200 || status >= 300) {
      Finish(false);
      return;
    }
    std::string final_url = resp->GetURL().ToString();
    if (!final_url.empty()) {
      if (!IsSafeLinkPreviewUrl(final_url)) {
        Finish(false);
        return;
      }
      current_url_ = final_url;
    }
    if (!IsHtmlOrEmptyMime(resp->GetMimeType().ToString())) {
      Finish(false);
      return;
    }
    Finish(!buf_.empty());
  }

  void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&,
                          CefRefPtr<CefAuthCallback>) override {
    return false;
  }

  static void StartHop(const std::string& initial_url,
                       const std::string& target_url,
                       CefRefPtr<CefRequestContext> ctx,
                       int redirects_left,
                       std::function<void(const LinkPreviewData&)> cb) {
    auto req = CefRequest::Create();
    req->SetURL(target_url);
    req->SetMethod("GET");
    // Uncredentialed + stop-on-redirect so Shift+Hover never sends user cookies or
    // follows 3xx redirects to internal/loopback/metadata endpoints.
    req->SetFlags(UR_FLAG_SKIP_CACHE | UR_FLAG_STOP_ON_REDIRECT);
    CefRequest::HeaderMap headers;
    headers.insert({"Accept", "text/html,application/xhtml+xml;q=0.9,*/*;q=0.1"});
    req->SetHeaderMap(headers);
    CefURLRequest::Create(
        req,
        new PreviewClient(initial_url, target_url, ctx, redirects_left, std::move(cb)),
        ctx);
  }

 private:
  static constexpr size_t kMaxBytes = 65536;

  void Finish(bool ok) {
    if (done_) return;
    done_ = true;
    LinkPreviewData out;
    if (ok && !buf_.empty()) {
      out = ParseHtmlMetadata(current_url_, buf_);
      // Preserve initial_url_ so page_helper's `data.url === previewUrl` matches after redirects.
      out.url = initial_url_;
      std::lock_guard<std::mutex> lock(g_preview_mu);
      g_preview_cache[initial_url_] = out;
      g_preview_lru.push_back(initial_url_);
      while (g_preview_lru.size() > 64) {
        g_preview_cache.erase(g_preview_lru.front());
        g_preview_lru.pop_front();
      }
    } else {
      out.url = initial_url_;
      out.site_name = Blocker::ExtractHost(initial_url_);
      out.title = out.site_name;
      out.ok = false;
    }
    if (cb_) cb_(out);
  }

  std::string initial_url_;
  std::string current_url_;
  CefRefPtr<CefRequestContext> ctx_;
  int redirects_left_ = 0;
  std::string buf_;
  bool done_ = false;
  std::function<void(const LinkPreviewData&)> cb_;
  IMPLEMENT_REFCOUNTING(PreviewClient);
};

class LambdaNetTask : public CefTask {
 public:
  explicit LambdaNetTask(std::function<void()> fn) : fn_(std::move(fn)) {}
  void Execute() override {
    if (fn_) fn_();
  }

 private:
  std::function<void()> fn_;
  IMPLEMENT_REFCOUNTING(LambdaNetTask);
};

AgentCompletionRegistry g_agent_completions(kMaxConcurrentAgentCompletions);

class AgentClient : public CefURLRequestClient {
 public:
  AgentClient(std::string target_url,
              std::string body_json,
              CefRefPtr<CefRequestContext> ctx,
              std::shared_ptr<std::atomic<bool>> cancel_flag,
              std::function<void(const std::string&)> on_delta,
              std::function<void(bool, const std::string&)> on_done)
      : target_url_(std::move(target_url)),
        body_json_(std::move(body_json)),
        ctx_(std::move(ctx)),
        cancel_flag_(std::move(cancel_flag)),
        started_at_(std::chrono::steady_clock::now()),
        last_activity_at_(started_at_),
        on_delta_(std::move(on_delta)),
        on_done_(std::move(on_done)) {}

  ~AgentClient() override {
    secret_key_.Clear();
    parser_.Reset();
  }

  void SetRegistryToken(uint64_t token) { registry_token_ = token; }

  bool IsDone() const {
    return done_ || (cancel_flag_ && cancel_flag_->load(std::memory_order_acquire));
  }

  void StartHttpRequest(SecretString resolved_key, bool allow_empty_key) {
    CEF_REQUIRE_UI_THREAD();
    if (IsDone()) {
      FinishInternal(false, "", /*emit_done=*/false);
      return;
    }

    if (!resolved_key.empty()) {
      std::string validated;
      if (!NormalizeAndValidateAgentApiKey(resolved_key.value, &validated)) {
        resolved_key.Clear();
        FinishInternal(false, "Resolved API key is invalid", /*emit_done=*/true);
        return;
      }
      secret_key_ = SecretString(std::move(validated));
    } else if (!allow_empty_key) {
      FinishInternal(false, "Failed to resolve API key from configured command", /*emit_done=*/true);
      return;
    }
    resolved_key.Clear();

    auto req = CefRequest::Create();
    req->SetURL(target_url_);
    req->SetMethod("POST");
    // Uncredentialed (no UR_FLAG_ALLOW_STORED_CREDENTIALS), no cache read/write,
    // no automatic 5xx retry, and hard stop on any 3xx redirect.
    req->SetFlags(UR_FLAG_SKIP_CACHE | UR_FLAG_DISABLE_CACHE | UR_FLAG_NO_RETRY_ON_5XX |
                  UR_FLAG_STOP_ON_REDIRECT);

    CefRequest::HeaderMap headers;
    headers.insert({"Content-Type", "application/json"});
    headers.insert({"Accept", "text/event-stream, application/json"});
    if (!secret_key_.empty()) {
      std::string auth_val = "Bearer " + secret_key_.value;
      headers.insert({"Authorization", auth_val});
      SecureZeroString(&auth_val);
    }
    req->SetHeaderMap(headers);

    auto post = CefPostData::Create();
    auto elem = CefPostDataElement::Create();
    elem->SetToBytes(body_json_.size(), body_json_.data());
    post->AddElement(elem);
    req->SetPostData(post);

    // Free request body buffer once copied into CefPostDataElement.
    body_json_.clear();
    body_json_.shrink_to_fit();

    auto ctx = std::move(ctx_);
    ctx_ = nullptr;

    started_at_ = std::chrono::steady_clock::now();
    last_activity_at_ = started_at_;
    ScheduleWatchdog();

    CefRefPtr<CefURLRequest> url_req = CefURLRequest::Create(req, this, ctx);
    if (!url_req) {
      FinishInternal(false, "Failed to start agent HTTP request", /*emit_done=*/true);
      return;
    }
    AttachRequest(url_req);
  }

  void CancelFromRegistry() {
    if (cancel_flag_) cancel_flag_->store(true, std::memory_order_release);
    if (CefCurrentlyOn(TID_UI)) {
      FinishInternal(false, "", /*emit_done=*/false);
    } else {
      CefRefPtr<AgentClient> self(this);
      CefPostTask(TID_UI, new LambdaNetTask([self]() {
                    self->FinishInternal(false, "", /*emit_done=*/false);
                  }));
    }
  }

  void OnDownloadData(CefRefPtr<CefURLRequest> req, const void* data, size_t len) override {
    if (done_ || !req) return;
    last_activity_at_ = std::chrono::steady_clock::now();

    auto resp = req->GetResponse();
    int status = resp ? resp->GetStatus() : 0;
    if (!resp || status <= 0) {
      FinishInternal(false, "Invalid HTTP response from agent endpoint", /*emit_done=*/true);
      return;
    }
    std::string mime = resp->GetMimeType().ToString();

    if (status >= 300 && status < 400) {
      FinishInternal(false, "Agent endpoint redirected; redirects are disabled", /*emit_done=*/true);
      return;
    }

    if (status >= 200 && status < 300) {
      // CefResponse::GetURL() is empty on normal unredirected responses (only populated on
      // redirect/HSTS changes), so always verify req->GetRequest()->GetURL() plus non-empty resp->GetURL().
      std::string req_url = req->GetRequest() ? req->GetRequest()->GetURL().ToString() : "";
      std::string resp_url = resp->GetURL().ToString();
      if (req_url != target_url_ || (!resp_url.empty() && resp_url != target_url_)) {
        FinishInternal(false, "Agent endpoint URL changed unexpectedly", /*emit_done=*/true);
        return;
      }
    }

    std::string err;
    auto res = parser_.Feed(status, mime, data, len, on_delta_, &err);
    if (res == AgentSseStreamParser::FeedResult::RedirectRejected ||
        res == AgentSseStreamParser::FeedResult::LimitExceeded) {
      FinishInternal(false, err, /*emit_done=*/true);
      return;
    }
    if (res == AgentSseStreamParser::FeedResult::ErrorBodyCapped) {
      // Stop downloading oversized error bodies early while preserving HTTP error reporting.
      error_capped_status_ = status;
      req->Cancel();
    }
  }

  void OnRequestComplete(CefRefPtr<CefURLRequest> req) override {
    if (done_) return;
    auto st = req ? req->GetRequestStatus() : UR_FAILED;
    auto resp = req ? req->GetResponse() : nullptr;
    int code = resp ? resp->GetStatus() : 0;
    if (code == 0 && error_capped_status_ != 0) code = error_capped_status_;

    int net_err = req ? static_cast<int>(req->GetRequestError()) : 0;
    if (net_err == 0 && resp) net_err = static_cast<int>(resp->GetError());

    if (code >= 300 && code < 400) {
      FinishInternal(false, "Agent endpoint redirected; redirects are disabled", /*emit_done=*/true);
      return;
    }

    const bool req_ok = (st == UR_SUCCESS);
    if (req_ok && code >= 200 && code < 300) {
      std::string req_url = (req && req->GetRequest()) ? req->GetRequest()->GetURL().ToString() : "";
      std::string resp_url = resp ? resp->GetURL().ToString() : "";
      if (req_url != target_url_ || (!resp_url.empty() && resp_url != target_url_)) {
        FinishInternal(false, "Agent endpoint URL changed unexpectedly", /*emit_done=*/true);
        return;
      }
    }

    std::string err;
    bool ok = parser_.Finish(code, net_err, req_ok, secret_key_.value, on_delta_, &err);
    FinishInternal(ok, err, /*emit_done=*/true);
  }

  void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {
    if (!done_) last_activity_at_ = std::chrono::steady_clock::now();
  }
  void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {
    if (!done_) last_activity_at_ = std::chrono::steady_clock::now();
  }
  bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&,
                          CefRefPtr<CefAuthCallback>) override {
    return false;
  }

 private:
  void AttachRequest(CefRefPtr<CefURLRequest> url_req) {
    if (!url_req) return;
    if (done_) {
      url_req->Cancel();
      return;
    }
    req_ = std::move(url_req);
  }

  void ScheduleWatchdog() {
    if (done_ || watchdog_scheduled_) return;
    auto now = std::chrono::steady_clock::now();
    auto total_deadline = started_at_ + std::chrono::milliseconds(kAgentCompletionTotalTimeoutMs);
    auto idle_deadline = last_activity_at_ + std::chrono::milliseconds(kAgentCompletionIdleTimeoutMs);
    auto next_deadline = std::min(total_deadline, idle_deadline);
    if (now >= next_deadline) {
      FinishInternal(false, "Agent request timed out", /*emit_done=*/true);
      return;
    }
    int64_t delay_ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(next_deadline - now).count();
    if (delay_ms < 50) delay_ms = 50;
    watchdog_scheduled_ = true;
    CefRefPtr<AgentClient> self(this);
    CefPostDelayedTask(TID_UI, new LambdaNetTask([self]() { self->OnWatchdogTick(); }), delay_ms);
  }

  void OnWatchdogTick() {
    watchdog_scheduled_ = false;
    if (done_) return;
    auto now = std::chrono::steady_clock::now();
    auto total_deadline = started_at_ + std::chrono::milliseconds(kAgentCompletionTotalTimeoutMs);
    auto idle_deadline = last_activity_at_ + std::chrono::milliseconds(kAgentCompletionIdleTimeoutMs);
    if (now >= total_deadline || now >= idle_deadline) {
      FinishInternal(false, "Agent request timed out", /*emit_done=*/true);
      return;
    }
    ScheduleWatchdog();
  }

  void FinishInternal(bool ok, const std::string& error, bool emit_done) {
    if (done_) return;
    done_ = true;
    if (cancel_flag_) cancel_flag_->store(true, std::memory_order_release);

    uint64_t tok = registry_token_;
    registry_token_ = 0;
    if (tok != 0) g_agent_completions.Unregister(tok);

    // Move out and clear ALL member references/buffers BEFORE calling req->Cancel() or on_done()
    // so there is zero CefRefPtr cycle, zero QiWindow pinning, and zero secret retention.
    CefRefPtr<CefURLRequest> local_req = std::move(req_);
    req_ = nullptr;
    ctx_ = nullptr;
    body_json_.clear();
    body_json_.shrink_to_fit();
    auto local_done = std::move(on_done_);
    on_done_ = nullptr;
    on_delta_ = nullptr;
    parser_.Reset();
    secret_key_.Clear();

    if (local_req) local_req->Cancel();
    if (emit_done && local_done) local_done(ok, error);
  }

  std::string target_url_;
  std::string body_json_;
  CefRefPtr<CefRequestContext> ctx_;
  std::shared_ptr<std::atomic<bool>> cancel_flag_;
  SecretString secret_key_;
  AgentSseStreamParser parser_;
  CefRefPtr<CefURLRequest> req_;
  uint64_t registry_token_ = 0;
  int error_capped_status_ = 0;
  std::chrono::steady_clock::time_point started_at_;
  std::chrono::steady_clock::time_point last_activity_at_;
  bool watchdog_scheduled_ = false;
  bool done_ = false;
  std::function<void(const std::string&)> on_delta_;
  std::function<void(bool, const std::string&)> on_done_;
  IMPLEMENT_REFCOUNTING(AgentClient);
};

}  // namespace

void FetchLinkPreview(const std::string& url,
                      CefRefPtr<CefRequestContext> ctx,
                      std::function<void(const LinkPreviewData&)> callback) {
  if (!IsSafeLinkPreviewUrl(url)) {
    LinkPreviewData d;
    d.url = url;
    d.site_name = Blocker::ExtractHost(url);
    d.title = d.site_name.empty() ? url : d.site_name;
    d.ok = false;
    if (callback) callback(d);
    return;
  }
  {
    std::lock_guard<std::mutex> lock(g_preview_mu);
    auto it = g_preview_cache.find(url);
    if (it != g_preview_cache.end()) {
      if (callback) callback(it->second);
      return;
    }
  }
  PreviewClient::StartHop(url, url, std::move(ctx), /*redirects_left=*/5, std::move(callback));
}

bool StartAgentCompletion(uint64_t owner_id,
                          const std::string& request_id,
                          const std::string& body_json,
                          CefRefPtr<CefRequestContext> ctx,
                          std::function<void(const std::string& delta)> on_delta,
                          std::function<void(bool ok, const std::string& error)> on_done,
                          std::string* sync_error_out) {
  CEF_REQUIRE_UI_THREAD();
  auto sync_fail = [&](const std::string& msg) {
    if (sync_error_out) *sync_error_out = msg;
    return false;
  };

  std::string val_err;
  if (!ValidateAgentSendRequest(request_id, body_json, &val_err)) {
    return sync_fail(val_err.empty() ? "Invalid agent.send payload" : val_err);
  }

  const Config cfg = CurrentConfig();
  std::string url = BuildAgentCompletionsUrl(cfg.agent_endpoint);
  if (url.empty()) {
    return sync_fail("Invalid agent endpoint URL");
  }

  const bool is_local = IsLoopbackAgentEndpointUrl(url);
  const bool plaintext_loopback = (is_local && url.rfind("http://", 0) == 0);

  SecretString env_key;
  AgentEnvKeyLookup env_res = ResolveAgentApiKeyFromEnv(cfg, plaintext_loopback, &env_key.value);
  if (env_res == AgentEnvKeyLookup::Invalid) {
    return sync_fail("Configured agent API key environment variable is invalid");
  }

  const bool has_key_cmd =
      !cfg.agent_api_key_command.empty() && IsValidAgentApiKeyCommand(cfg.agent_api_key_command);
  if (env_res == AgentEnvKeyLookup::NotSet && !has_key_cmd && !is_local) {
    return sync_fail(
        "No API key found. Export " +
        (cfg.agent_api_key_env.empty() ? "QI_AGENT_API_KEY" : cfg.agent_api_key_env) +
        " or point agent.endpoint to a local Ollama / llama.cpp server in Settings.");
  }

  auto cancel_flag = std::make_shared<std::atomic<bool>>(false);
  CefRefPtr<AgentClient> client = new AgentClient(
      url, body_json, std::move(ctx), cancel_flag, std::move(on_delta), std::move(on_done));

  std::string reg_err;
  uint64_t token = g_agent_completions.TryRegister(
      owner_id, request_id, [client]() { client->CancelFromRegistry(); }, &reg_err);
  if (token == 0) {
    return sync_fail(reg_err.empty() ? "Too many concurrent agent requests" : reg_err);
  }
  client->SetRegistryToken(token);

  if (env_res == AgentEnvKeyLookup::NotSet && has_key_cmd) {
    // Execute agent_api_key_command off the CEF UI thread so slow/locked secret managers never
    // freeze browser UI; wrap resolved secret in RAII SecretString across the TID_UI hop.
    std::string cmd = cfg.agent_api_key_command;
    bool posted = CefPostTask(
        TID_FILE_USER_BLOCKING,
        new LambdaNetTask([client, cmd = std::move(cmd), cancel_flag, is_local]() {
          auto resolved = std::make_shared<SecretString>(
              ResolveAgentApiKeyCommand(cmd, kDefaultAgentApiKeyTimeoutMs, cancel_flag.get()));
          if (cancel_flag->load(std::memory_order_acquire)) {
            resolved->Clear();
            return;
          }
          CefPostTask(TID_UI, new LambdaNetTask([client, resolved, is_local]() {
                        SecretString owned = std::move(*resolved);
                        client->StartHttpRequest(std::move(owned), /*allow_empty_key=*/is_local);
                      }));
        }));
    if (!posted) {
      client->CancelFromRegistry();
      return sync_fail("Failed to dispatch API key command");
    }
    return true;
  }

  client->StartHttpRequest(std::move(env_key), /*allow_empty_key=*/is_local);
  return true;
}

void CancelAgentCompletionsForOwner(uint64_t owner_id) {
  g_agent_completions.CancelOwner(owner_id);
}

void CancelAllAgentCompletions() {
  g_agent_completions.CancelAll();
}

}  // namespace qi
