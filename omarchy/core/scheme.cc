// Custom qi:// scheme handler serving WebUI assets, Chrome favicons, extension icons & avatars.
#include "scheme.h"
#include "chrome_data.h"
#include "qi.h"

#include <cstring>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "include/cef_parser.h"
#include "include/cef_resource_handler.h"
#include "include/cef_scheme.h"

namespace fs = std::filesystem;

namespace qi {
namespace {

std::string MimeForPath(const std::string& path) {
  auto dot = path.find_last_of('.');
  std::string ext = dot == std::string::npos ? "" : path.substr(dot);
  if (ext == ".html") return "text/html";
  if (ext == ".js" || ext == ".mjs") return "application/javascript";
  if (ext == ".css") return "text/css";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".webp") return "image/webp";
  if (ext == ".ico") return "image/x-icon";
  if (ext == ".json") return "application/json";
  return "application/octet-stream";
}

std::string ReadBinaryFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return "";
  return std::string(std::istreambuf_iterator<char>(in), std::istreambuf_iterator<char>());
}

std::string QueryParam(const std::string& query, const std::string& key) {
  size_t pos = 0;
  while (pos < query.size()) {
    size_t amp = query.find('&', pos);
    std::string pair = query.substr(pos, amp == std::string::npos ? std::string::npos : amp - pos);
    auto eq = pair.find('=');
    if (eq != std::string::npos && pair.substr(0, eq) == key) {
      return CefURIDecode(pair.substr(eq + 1), true,
                          static_cast<cef_uri_unescape_rule_t>(
                              UU_SPACES | UU_URL_SPECIAL_CHARS_EXCEPT_PATH_SEPARATORS |
                              UU_PATH_SEPARATORS | UU_REPLACE_PLUS_WITH_SPACE))
          .ToString();
    }
    if (amp == std::string::npos) break;
    pos = amp + 1;
  }
  return "";
}

class MemoryResourceHandler : public CefResourceHandler {
 public:
  MemoryResourceHandler(std::string data, std::string mime, int status = 200)
      : data_(std::move(data)), mime_(std::move(mime)), status_(status) {}

  bool Open(CefRefPtr<CefRequest>, bool& handle_request, CefRefPtr<CefCallback>) override {
    handle_request = true;
    return true;
  }

  void GetResponseHeaders(CefRefPtr<CefResponse> resp,
                          int64_t& response_length,
                          CefString&) override {
    resp->SetStatus(status_);
    resp->SetStatusText(status_ == 200 ? "OK" : "Not Found");
    resp->SetMimeType(mime_);
    if (mime_.rfind("text/", 0) == 0 || mime_ == "application/javascript" ||
        mime_ == "application/json" || mime_ == "image/svg+xml") {
      resp->SetCharset("utf-8");
    }
    CefResponse::HeaderMap hdrs;
    hdrs.insert({"Cache-Control", "no-store"});
    hdrs.insert({"Access-Control-Allow-Origin", "*"});
    resp->SetHeaderMap(hdrs);
    response_length = static_cast<int64_t>(data_.size());
  }

  bool Read(void* data_out,
            int bytes_to_read,
            int& bytes_read,
            CefRefPtr<CefResourceReadCallback>) override {
    if (offset_ >= data_.size()) {
      bytes_read = 0;
      return false;
    }
    size_t avail = data_.size() - offset_;
    size_t n = std::min(avail, static_cast<size_t>(bytes_to_read));
    std::memcpy(data_out, data_.data() + offset_, n);
    offset_ += n;
    bytes_read = static_cast<int>(n);
    return true;
  }

  void Cancel() override {}

 private:
  std::string data_;
  std::string mime_;
  int status_;
  size_t offset_ = 0;
  IMPLEMENT_REFCOUNTING(MemoryResourceHandler);
};

class QiSchemeFactory : public CefSchemeHandlerFactory {
 public:
  CefRefPtr<CefResourceHandler> Create(CefRefPtr<CefBrowser>,
                                       CefRefPtr<CefFrame>,
                                       const CefString&,
                                       CefRefPtr<CefRequest> request) override {
    CefURLParts parts;
    if (!CefParseURL(request->GetURL(), parts)) {
      return new MemoryResourceHandler("Bad URL", "text/plain", 400);
    }
    std::string host = CefString(&parts.host).ToString();
    std::string path = CefString(&parts.path).ToString();
    std::string query = CefString(&parts.query).ToString();
    while (!path.empty() && path.front() == '/') path.erase(0, 1);

    if (host == "ui") {
      // Strict path traversal guard
      if (path.empty() || path.find("..") != std::string::npos || path.find('\\') != std::string::npos) {
        return new MemoryResourceHandler("Not Found", "text/plain", 404);
      }
      std::string full = ExeDir() + "/ui/" + path;
      std::string bytes = ReadBinaryFile(full);
      if (bytes.empty() && !Exists(full)) {
        return new MemoryResourceHandler("Not Found: " + path, "text/plain", 404);
      }
      return new MemoryResourceHandler(std::move(bytes), MimeForPath(full), 200);
    }

    if (host == "favicon") {
      std::string prof = QueryParam(query, "p");
      std::string u = QueryParam(query, "u");
      if (prof.empty()) prof = StartupProfile();
      std::string bytes, mime;
      if (ReadChromeFaviconBytes(prof, u, &bytes, &mime)) {
        return new MemoryResourceHandler(std::move(bytes), std::move(mime), 200);
      }
      return new MemoryResourceHandler("", "image/png", 404);
    }

    if (host == "ext-icon") {
      auto slash = path.find('/');
      if (slash != std::string::npos) {
        std::string prof = CefURIDecode(path.substr(0, slash), true,
                                        static_cast<cef_uri_unescape_rule_t>(UU_SPACES | UU_REPLACE_PLUS_WITH_SPACE))
                               .ToString();
        std::string ext_id = path.substr(slash + 1);
        std::string icon = ExtensionIconPath(prof, ext_id);
        if (!icon.empty()) {
          std::string bytes = ReadBinaryFile(icon);
          if (!bytes.empty()) {
            return new MemoryResourceHandler(std::move(bytes), MimeForPath(icon), 200);
          }
        }
      }
      return new MemoryResourceHandler("", "image/png", 404);
    }

    if (host == "avatar") {
      auto slash = path.find('/');
      if (slash != std::string::npos) {
        std::string root_id = path.substr(0, slash);
        std::string prof = CefURIDecode(path.substr(slash + 1), true,
                                        static_cast<cef_uri_unescape_rule_t>(UU_SPACES | UU_REPLACE_PLUS_WITH_SPACE))
                               .ToString();
        ChromeRoot root = root_id == ActiveRoot().id ? ActiveRoot() : RootById(root_id);
        for (const auto& p : ProfilesIn(root)) {
          if (p.dir == prof && !p.picture.empty()) {
            std::string bytes = ReadBinaryFile(p.picture);
            if (!bytes.empty()) {
              return new MemoryResourceHandler(std::move(bytes), "image/png", 200);
            }
          }
        }
      }
      return new MemoryResourceHandler("", "image/png", 404);
    }

    return new MemoryResourceHandler("Not Found", "text/plain", 404);
  }

 private:
  IMPLEMENT_REFCOUNTING(QiSchemeFactory);
};

}  // namespace

void RegisterQiSchemeHandlers(CefRefPtr<CefRequestContext> ctx) {
  if (!ctx) return;
  ctx->RegisterSchemeHandlerFactory("qi", "", new QiSchemeFactory());
}

}  // namespace qi
