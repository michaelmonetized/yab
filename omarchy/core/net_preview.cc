// Native Chromium CefURLRequest client for Link Preview Cards & AI Agent streaming.
#include "net_preview.h"
#include "blocker.h"
#include "config.h"
#include "theme.h"

#include <algorithm>
#include <cctype>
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

std::string DecodeHtmlEntities(std::string s) {
  static const std::pair<const char*, const char*> kEnt[] = {
      {"&amp;", "&"},   {"&lt;", "<"},     {"&gt;", ">"},     {"&quot;", "\""},
      {"&#39;", "'"},   {"&apos;", "'"},   {"&nbsp;", " "},   {"&#x27;", "'"},
      {"&mdash;", "-"}, {"&ndash;", "-"},  {"&hellip;", "..."},
  };
  for (auto& [from, to] : kEnt) {
    size_t pos = 0;
    size_t flen = std::char_traits<char>::length(from);
    while ((pos = s.find(from, pos)) != std::string::npos) {
      s.replace(pos, flen, to);
      pos += std::char_traits<char>::length(to);
    }
  }
  // Collapse whitespace
  std::string out;
  bool ws = false;
  for (char c : s) {
    if (std::isspace(static_cast<unsigned char>(c))) {
      if (!ws && !out.empty()) out.push_back(' ');
      ws = true;
    } else {
      out.push_back(c);
      ws = false;
    }
  }
  if (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string ExtractAttr(const std::string& tag, const std::string& attr_name) {
  std::string low = Lower(tag);
  std::string key = Lower(attr_name) + "=";
  size_t pos = low.find(key);
  if (pos == std::string::npos) return "";
  pos += key.size();
  while (pos < tag.size() && std::isspace(static_cast<unsigned char>(tag[pos]))) ++pos;
  if (pos >= tag.size()) return "";
  char quote = tag[pos];
  if (quote == '"' || quote == '\'') {
    ++pos;
    size_t end = tag.find(quote, pos);
    if (end == std::string::npos) return "";
    return DecodeHtmlEntities(tag.substr(pos, end - pos));
  }
  size_t end = tag.find_first_of(" \t\r\n>", pos);
  return DecodeHtmlEntities(tag.substr(pos, end - pos));
}

LinkPreviewData ParseHtmlMetadata(const std::string& url, const std::string& html) {
  LinkPreviewData d;
  d.url = url;
  d.site_name = Blocker::ExtractHost(url);
  d.ok = true;

  std::string low = Lower(html);

  // <title>...</title>
  auto ts = low.find("<title");
  if (ts != std::string::npos) {
    auto gt = low.find('>', ts);
    auto te = gt == std::string::npos ? std::string::npos : low.find("</title>", gt);
    if (gt != std::string::npos && te != std::string::npos && te > gt + 1) {
      d.title = DecodeHtmlEntities(html.substr(gt + 1, te - gt - 1));
    }
  }

  // <meta ...> tags
  size_t pos = 0;
  std::string og_title, og_desc, meta_desc, og_site, og_img;
  while ((pos = low.find("<meta", pos)) != std::string::npos) {
    size_t end = html.find('>', pos);
    if (end == std::string::npos) break;
    std::string tag = html.substr(pos, end - pos + 1);
    std::string prop = Lower(ExtractAttr(tag, "property"));
    std::string name = Lower(ExtractAttr(tag, "name"));
    std::string content = ExtractAttr(tag, "content");
    if (!content.empty()) {
      if (prop == "og:title" || name == "twitter:title") {
        if (og_title.empty()) og_title = content;
      } else if (prop == "og:description" || name == "twitter:description") {
        if (og_desc.empty()) og_desc = content;
      } else if (name == "description") {
        if (meta_desc.empty()) meta_desc = content;
      } else if (prop == "og:site_name") {
        if (og_site.empty()) og_site = content;
      } else if (prop == "og:image" || name == "twitter:image") {
        if (og_img.empty()) og_img = content;
      }
    }
    pos = end + 1;
  }

  if (!og_title.empty()) d.title = og_title;
  if (d.title.empty()) d.title = d.site_name;
  d.description = !og_desc.empty() ? og_desc : meta_desc;
  if (d.description.size() > 260) {
    d.description.resize(257);
    d.description += "...";
  }
  if (!og_site.empty()) d.site_name = og_site;
  if (og_img.rfind("http://", 0) == 0 || og_img.rfind("https://", 0) == 0) {
    d.image = og_img;
  }
  return d;
}

std::mutex g_preview_mu;
std::map<std::string, LinkPreviewData> g_preview_cache;
std::deque<std::string> g_preview_lru;

class PreviewClient : public CefURLRequestClient {
 public:
  PreviewClient(std::string url, std::function<void(const LinkPreviewData&)> cb)
      : url_(std::move(url)), cb_(std::move(cb)) {}

  void OnDownloadData(CefRefPtr<CefURLRequest> req, const void* data, size_t len) override {
    if (done_ || !data || len == 0) return;
    size_t take = std::min(len, kMaxBytes - buf_.size());
    buf_.append(static_cast<const char*>(data), take);
    if (buf_.size() >= kMaxBytes || Lower(buf_).find("</head>") != std::string::npos) {
      Finish(true);
      req->Cancel();
    }
  }

  void OnRequestComplete(CefRefPtr<CefURLRequest> req) override {
    if (done_) return;
    auto st = req->GetRequestStatus();
    auto resp = req->GetResponse();
    bool ok = (st == UR_SUCCESS && resp && resp->GetStatus() >= 200 && resp->GetStatus() < 400);
    Finish(ok || !buf_.empty());
  }

  void OnUploadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  void OnDownloadProgress(CefRefPtr<CefURLRequest>, int64_t, int64_t) override {}
  bool GetAuthCredentials(bool, const CefString&, int, const CefString&, const CefString&,
                          CefRefPtr<CefAuthCallback>) override {
    return false;
  }

 private:
  static constexpr size_t kMaxBytes = 65536;

  void Finish(bool ok) {
    if (done_) return;
    done_ = true;
    LinkPreviewData out;
    if (ok && !buf_.empty()) {
      out = ParseHtmlMetadata(url_, buf_);
      std::lock_guard<std::mutex> lock(g_preview_mu);
      g_preview_cache[url_] = out;
      g_preview_lru.push_back(url_);
      while (g_preview_lru.size() > 64) {
        g_preview_cache.erase(g_preview_lru.front());
        g_preview_lru.pop_front();
      }
    } else {
      out.url = url_;
      out.site_name = Blocker::ExtractHost(url_);
      out.title = out.site_name;
      out.ok = false;
    }
    if (cb_) cb_(out);
  }

  std::string url_;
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
    raw_.append(static_cast<const char*>(data), len);
    buf_.append(static_cast<const char*>(data), len);
    // Process SSE lines ("data: {...}\n")
    size_t nl;
    while ((nl = buf_.find('\n')) != std::string::npos) {
      std::string line = buf_.substr(0, nl);
      buf_.erase(0, nl + 1);
      if (!line.empty() && line.back() == '\r') line.pop_back();
      if (line.rfind("data:", 0) != 0) continue;
      std::string payload = line.substr(5);
      while (!payload.empty() && payload.front() == ' ') payload.erase(0, 1);
      if (payload.empty() || payload == "[DONE]") continue;
      auto parsed = CefParseJSON(payload, JSON_PARSER_RFC);
      if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) continue;
      auto choices = parsed->GetDictionary()->GetList("choices");
      if (!choices || choices->GetSize() == 0) continue;
      auto c0 = choices->GetDictionary(0);
      if (!c0) continue;
      auto delta = c0->GetDictionary("delta");
      if (delta && delta->HasKey("content")) {
        std::string chunk = delta->GetString("content");
        if (!chunk.empty()) {
          got_stream_ = true;
          if (on_delta_) on_delta_(chunk);
        }
      }
    }
  }

  void OnRequestComplete(CefRefPtr<CefURLRequest> req) override {
    auto st = req->GetRequestStatus();
    auto resp = req->GetResponse();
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
          auto msg = choices->GetDictionary(0)->GetDictionary("message");
          if (msg && msg->HasKey("content")) {
            std::string content = msg->GetString("content");
            if (!content.empty() && on_delta_) on_delta_(content);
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
  std::string buf_;
  std::string raw_;
  bool got_stream_ = false;
  std::function<void(const std::string&)> on_delta_;
  std::function<void(bool, const std::string&)> on_done_;
  IMPLEMENT_REFCOUNTING(AgentClient);
};

}  // namespace

std::string LinkPreviewData::ToJson() const {
  std::ostringstream o;
  o << "{\"url\":\"" << JsonEscape(url)
    << "\",\"title\":\"" << JsonEscape(title)
    << "\",\"description\":\"" << JsonEscape(description)
    << "\",\"site_name\":\"" << JsonEscape(site_name)
    << "\",\"image\":\"" << JsonEscape(image)
    << "\",\"ok\":" << (ok ? "true" : "false") << "}";
  return o.str();
}

void FetchLinkPreview(const std::string& url,
                      CefRefPtr<CefRequestContext> ctx,
                      std::function<void(const LinkPreviewData&)> callback) {
  if (url.rfind("http://", 0) != 0 && url.rfind("https://", 0) != 0) {
    LinkPreviewData d;
    d.url = url;
    d.title = url;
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
  auto req = CefRequest::Create();
  req->SetURL(url);
  req->SetMethod("GET");
  req->SetFlags(UR_FLAG_ALLOW_STORED_CREDENTIALS | UR_FLAG_SKIP_CACHE);
  CefRequest::HeaderMap headers;
  headers.insert({"Accept", "text/html,application/xhtml+xml;q=0.9,*/*;q=0.1"});
  req->SetHeaderMap(headers);
  CefURLRequest::Create(req, new PreviewClient(url, std::move(callback)), ctx);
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
  bool is_local = (endpoint.find("localhost") != std::string::npos ||
                   endpoint.find("127.0.0.1") != std::string::npos);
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
