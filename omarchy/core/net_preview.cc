// Native Chromium CefURLRequest client for Link Preview Cards & AI Agent streaming.
#include "net_preview.h"
#include "blocker.h"
#include "config.h"
#include "theme.h"

#include <algorithm>
#include <cctype>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <sstream>

#include "include/cef_parser.h"
#include "include/cef_request.h"
#include "include/cef_urlrequest.h"
#include "include/cef_values.h"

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

class AgentClient : public CefURLRequestClient {
 public:
  AgentClient(std::function<void(const std::string&)> on_delta,
              std::function<void(bool, const std::string&)> on_done)
      : on_delta_(std::move(on_delta)), on_done_(std::move(on_done)) {}

  void OnDownloadData(CefRefPtr<CefURLRequest>, const void* data, size_t len) override {
    if (!data || len == 0) return;
    const char* bytes = static_cast<const char*>(data);
    if (raw_.size() < kMaxRawBytes) {
      size_t take = std::min(len, kMaxRawBytes - raw_.size());
      raw_.append(bytes, take);
    }

    // Stream SSE lines with bounded per-line buffer (1 MiB) so malformed streams cannot OOM.
    size_t pos = 0;
    while (pos < len) {
      const char* nl_ptr = static_cast<const char*>(std::memchr(bytes + pos, '\n', len - pos));
      if (discarding_line_) {
        if (!nl_ptr) return;
        pos = static_cast<size_t>(nl_ptr - bytes) + 1;
        discarding_line_ = false;
        buf_.clear();
        continue;
      }
      if (!nl_ptr) {
        size_t rem = len - pos;
        if (rem > kMaxSseLineBytes - buf_.size()) {
          buf_.clear();
          discarding_line_ = true;
        } else {
          buf_.append(bytes + pos, rem);
        }
        return;
      }
      size_t seg = static_cast<size_t>(nl_ptr - (bytes + pos));
      if (seg > kMaxSseLineBytes - buf_.size()) {
        buf_.clear();
        pos = static_cast<size_t>(nl_ptr - bytes) + 1;
        continue;
      }
      buf_.append(bytes + pos, seg);
      pos = static_cast<size_t>(nl_ptr - bytes) + 1;
      std::string line = std::move(buf_);
      buf_.clear();
      ProcessSseLine(std::move(line));
    }
  }

  void OnRequestComplete(CefRefPtr<CefURLRequest> req) override {
    auto st = req ? req->GetRequestStatus() : UR_FAILED;
    auto resp = req ? req->GetResponse() : nullptr;
    int code = resp ? resp->GetStatus() : 0;
    if (st != UR_SUCCESS || code < 200 || code >= 300) {
      std::string msg = "HTTP " + std::to_string(code);
      if (!raw_.empty()) {
        auto parsed = CefParseJSON(raw_, JSON_PARSER_RFC);
        if (parsed && parsed->GetType() == VTYPE_DICTIONARY) {
          if (auto err = parsed->GetDictionary()->GetDictionary("error")) {
            std::string em = err->GetString("message");
            if (!em.empty()) msg = em;
          }
        }
      }
      if (on_done_) on_done_(false, msg);
      return;
    }
    // Non-streaming fallback if server returned plain JSON completion
    if (!got_stream_ && !raw_.empty()) {
      auto parsed = CefParseJSON(raw_, JSON_PARSER_RFC);
      if (parsed && parsed->GetType() == VTYPE_DICTIONARY) {
        auto choices = parsed->GetDictionary()->GetList("choices");
        if (choices && choices->GetSize() > 0) {
          auto c0 = choices->GetDictionary(0);
          if (c0) {
            auto msg = c0->GetDictionary("message");
            if (msg && msg->HasKey("content")) {
              std::string content = msg->GetString("content");
              if (!content.empty() && on_delta_) on_delta_(content);
            }
          }
        }
      }
    }
    if (on_done_) on_done_(true, "");
  }

  void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&,
                          CefRefPtr<CefAuthCallback>) override {
    return false;
  }

 private:
  static constexpr size_t kMaxRawBytes = 1024 * 1024;
  static constexpr size_t kMaxSseLineBytes = 1024 * 1024;

  void ProcessSseLine(std::string line) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    if (line.rfind("data:", 0) != 0) return;
    std::string payload = line.substr(5);
    while (!payload.empty() && payload.front() == ' ') payload.erase(0, 1);
    if (payload.empty() || payload == "[DONE]") return;
    auto parsed = CefParseJSON(payload, JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return;
    auto choices = parsed->GetDictionary()->GetList("choices");
    if (!choices || choices->GetSize() == 0) return;
    auto c0 = choices->GetDictionary(0);
    if (!c0) return;
    auto delta = c0->GetDictionary("delta");
    if (delta && delta->HasKey("content")) {
      std::string chunk = delta->GetString("content");
      if (!chunk.empty()) {
        got_stream_ = true;
        if (on_delta_) on_delta_(chunk);
      }
    }
  }

  std::string buf_;
  std::string raw_;
  bool discarding_line_ = false;
  bool got_stream_ = false;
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

void StartAgentCompletion(const std::string&,
                          const std::string& body_json,
                          CefRefPtr<CefRequestContext> ctx,
                          std::function<void(const std::string& delta)> on_delta,
                          std::function<void(bool ok, const std::string& error)> on_done) {
  const Config& cfg = CurrentConfig();
  std::string endpoint = cfg.agent_endpoint;
  while (!endpoint.empty() && endpoint.back() == '/') endpoint.pop_back();
  std::string url = endpoint + "/chat/completions";

  std::string key = ResolveAgentApiKey(cfg);
  std::string ep_host = Blocker::ExtractHost(endpoint);
  bool is_local = (ep_host == "localhost" || ep_host == "127.0.0.1" || ep_host == "[::1]");
  if (key.empty() && !is_local) {
    if (on_done) {
      on_done(false, "No API key found. Export " +
                         (cfg.agent_api_key_env.empty() ? "QI_AGENT_API_KEY" : cfg.agent_api_key_env) +
                         " or point agent.endpoint to a local Ollama / llama.cpp server in Settings.");
    }
    return;
  }

  auto req = CefRequest::Create();
  req->SetURL(url);
  req->SetMethod("POST");
  CefRequest::HeaderMap headers;
  headers.insert({"Content-Type", "application/json"});
  headers.insert({"Accept", "text/event-stream, application/json"});
  if (!key.empty()) headers.insert({"Authorization", "Bearer " + key});
  req->SetHeaderMap(headers);

  auto post = CefPostData::Create();
  auto elem = CefPostDataElement::Create();
  elem->SetToBytes(body_json.size(), body_json.data());
  post->AddElement(elem);
  req->SetPostData(post);

  CefURLRequest::Create(req, new AgentClient(std::move(on_delta), std::move(on_done)), ctx);
}

}  // namespace qi
