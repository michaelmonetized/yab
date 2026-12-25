// Custom qi:// scheme handler serving WebUI assets, Chrome favicons, extension icons & avatars.
#include "scheme.h"
#include "chrome_data.h"
#include "config.h"
#include "paths.h"
#include "profile_compat.h"
#include "qi.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cerrno>
#include <cstring>
#include <filesystem>
#include <sstream>

#include "include/cef_parser.h"
#include "include/cef_resource_handler.h"
#include "include/cef_scheme.h"

namespace fs = std::filesystem;

namespace qi {
namespace {

constexpr size_t kMaxUiAssetBytes = 8 * 1024 * 1024;
constexpr size_t kMaxIconAssetBytes = 2 * 1024 * 1024;

std::string LowerAscii(std::string s) {
  for (char& c : s) {
    if (c >= 'A' && c <= 'Z') c = static_cast<char>(c - 'A' + 'a');
  }
  return s;
}

bool HasControlChars(const std::string& s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

bool HasRawEncodedTraversal(const std::string& s) {
  std::string lo = LowerAscii(s);
  return lo.find("..") != std::string::npos || lo.find("%2e") != std::string::npos ||
         lo.find("%2f") != std::string::npos || lo.find("%5c") != std::string::npos ||
         lo.find("%00") != std::string::npos || lo.find('\\') != std::string::npos ||
         lo.find('+') != std::string::npos;
}

std::string MimeForPath(const std::string& path) {
  auto dot = path.find_last_of('.');
  std::string ext = dot == std::string::npos ? "" : LowerAscii(path.substr(dot));
  if (ext == ".html") return "text/html";
  if (ext == ".js" || ext == ".mjs") return "application/javascript";
  if (ext == ".css") return "text/css";
  if (ext == ".svg") return "image/svg+xml";
  if (ext == ".png") return "image/png";
  if (ext == ".jpg" || ext == ".jpeg") return "image/jpeg";
  if (ext == ".webp") return "image/webp";
  if (ext == ".gif") return "image/gif";
  if (ext == ".bmp") return "image/bmp";
  if (ext == ".ico") return "image/x-icon";
  if (ext == ".json") return "application/json";
  return "application/octet-stream";
}

bool IsRasterImageMime(const std::string& mime) {
  return mime == "image/png" || mime == "image/jpeg" || mime == "image/webp" ||
         mime == "image/gif" || mime == "image/bmp" || mime == "image/x-icon";
}

// Bounded TOCTOU-safe read for regular files (allows developer-symlinked --load-extension
// dirs once chrome_data.cc has verified canonical containment inside ext_dir).
bool ReadRegularFileBounded(const std::string& path, std::string* out, size_t max_bytes) {
  if (!out || path.empty()) return false;
  out->clear();
  int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size <= 0 ||
      static_cast<uint64_t>(st.st_size) > max_bytes) {
    ::close(fd);
    return false;
  }
  std::string buf;
  buf.reserve(static_cast<size_t>(st.st_size));
  char chunk[16384];
  while (true) {
    ssize_t n = ::read(fd, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return false;
    }
    if (n == 0) break;
    if (buf.size() + static_cast<size_t>(n) > max_bytes) {
      ::close(fd);
      return false;
    }
    buf.append(chunk, static_cast<size_t>(n));
  }
  ::close(fd);
  if (buf.empty()) return false;
  *out = std::move(buf);
  return true;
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
                              UU_PATH_SEPARATORS))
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
    resp->SetStatusText(status_ == 200 ? "OK" : (status_ == 400 ? "Bad Request" : "Not Found"));
    resp->SetMimeType(mime_);
    if (mime_.rfind("text/", 0) == 0 || mime_ == "application/javascript" ||
        mime_ == "application/json" || mime_ == "image/svg+xml") {
      resp->SetCharset("utf-8");
    }
    CefResponse::HeaderMap hdrs;
    hdrs.insert({"Cache-Control", "no-store"});
    hdrs.insert({"X-Content-Type-Options", "nosniff"});
    resp->SetHeaderMap(hdrs);
    response_length = static_cast<int64_t>(data_.size());
  }

  bool Read(void* data_out,
            int bytes_to_read,
            int& bytes_read,
            CefRefPtr<CefResourceReadCallback>) override {
    if (!data_out || bytes_to_read <= 0 || offset_ >= data_.size()) {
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
    if (!request) return new MemoryResourceHandler("Bad Request", "text/plain", 400);
    CefURLParts parts;
    if (!CefParseURL(request->GetURL(), parts)) {
      return new MemoryResourceHandler("Bad URL", "text/plain", 400);
    }
    if (parts.username.length > 0 || parts.password.length > 0 || parts.port.length > 0) {
      return new MemoryResourceHandler("Bad URL", "text/plain", 400);
    }
    std::string host = LowerAscii(CefString(&parts.host).ToString());
    std::string path = CefString(&parts.path).ToString();
    std::string query = CefString(&parts.query).ToString();
    while (!path.empty() && path.front() == '/') path.erase(0, 1);

    if (host == "ui") {
      // Strict flat-directory asset guard under ExeDir()/ui/ (no traversal, symlinks, or subdirs).
      if (path.empty() || path.size() > 128 || HasControlChars(path) ||
          path.find('/') != std::string::npos || path.find('\\') != std::string::npos ||
          path.find("..") != std::string::npos || path.find('%') != std::string::npos) {
        return new MemoryResourceHandler("Not Found", "text/plain", 404);
      }
      std::string full = ExeDir() + "/ui/" + path;
      std::string bytes;
      bool existed = false;
      if (!ReadRegularFileNoFollow(full, &bytes, &existed, kMaxUiAssetBytes) || !existed) {
        return new MemoryResourceHandler("Not Found", "text/plain", 404);
      }
      return new MemoryResourceHandler(std::move(bytes), MimeForPath(full), 200);
    }

    if (host == "favicon") {
      if (!path.empty()) {
        return new MemoryResourceHandler("", "image/png", 404);
      }
      std::string prof = QueryParam(query, "p");
      std::string u = QueryParam(query, "u");
      if (prof.empty()) prof = StartupProfile();
      std::string norm_u;
      if (!ValidateProfileFolderName(prof) ||
          !NormalizeWebUrl(u, &norm_u, /*allow_userinfo=*/true)) {
        return new MemoryResourceHandler("", "image/png", 404);
      }
      std::string bytes, mime;
      if (ReadChromeFaviconBytes(prof, norm_u, &bytes, &mime)) {
        return new MemoryResourceHandler(std::move(bytes), std::move(mime), 200);
      }
      return new MemoryResourceHandler("", "image/png", 404);
    }

    if (host == "ext-icon") {
      if (HasControlChars(path) || HasRawEncodedTraversal(path)) {
        return new MemoryResourceHandler("", "image/png", 404);
      }
      auto slash = path.find('/');
      if (slash != std::string::npos && path.find('/', slash + 1) == std::string::npos) {
        std::string prof = CefURIDecode(path.substr(0, slash), true,
                                        static_cast<cef_uri_unescape_rule_t>(UU_SPACES))
                               .ToString();
        std::string ext_id = CefURIDecode(path.substr(slash + 1), true,
                                          static_cast<cef_uri_unescape_rule_t>(UU_SPACES))
                                 .ToString();
        if (ValidateProfileFolderName(prof) && ValidateProfileFolderName(ext_id)) {
          std::string icon = ExtensionIconPath(prof, ext_id);
          std::string mime = MimeForPath(icon);
          if (!icon.empty() && IsRasterImageMime(mime)) {
            std::string bytes;
            if (ReadRegularFileBounded(icon, &bytes, kMaxIconAssetBytes)) {
              return new MemoryResourceHandler(std::move(bytes), std::move(mime), 200);
            }
          }
        }
      }
      return new MemoryResourceHandler("", "image/png", 404);
    }

    if (host == "avatar") {
      if (HasControlChars(path) || HasRawEncodedTraversal(path)) {
        return new MemoryResourceHandler("", "image/png", 404);
      }
      auto slash = path.find('/');
      if (slash != std::string::npos && path.find('/', slash + 1) == std::string::npos) {
        std::string root_id = CefURIDecode(path.substr(0, slash), true,
                                           static_cast<cef_uri_unescape_rule_t>(UU_SPACES))
                                  .ToString();
        std::string prof = CefURIDecode(path.substr(slash + 1), true,
                                        static_cast<cef_uri_unescape_rule_t>(UU_SPACES))
                               .ToString();
        if (ValidateProfileFolderName(root_id) && ValidateProfileFolderName(prof)) {
          ChromeRoot root = root_id == ActiveRoot().id ? ActiveRoot() : RootById(root_id);
          if (!root.id.empty() && !root.dir.empty()) {
            for (const auto& p : ProfilesIn(root)) {
              if (p.dir == prof && !p.picture.empty()) {
                std::string bytes;
                bool existed = false;
                if (ReadRegularFileNoFollow(p.picture, &bytes, &existed, kMaxIconAssetBytes) &&
                    existed && !bytes.empty()) {
                  return new MemoryResourceHandler(std::move(bytes), "image/png", 200);
                }
              }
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
