// Comment-preserving TOML configuration for Qi (~/.config/qi/config.toml)
// plus pure C++ URL-scheme, favicon, config, and tracked-path validators.
#include "config.h"
#include "blocker.h"
#include "mini_json.h"
#include "paths.h"
#include "theme.h"

#include <arpa/inet.h>
#include <sys/stat.h>

#include <algorithm>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <map>
#include <set>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace qi {

bool HasControlOrInvisibleUnicode(const std::string& s) {
  const size_t n = s.size();
  for (size_t i = 0; i < n; ++i) {
    unsigned char b0 = static_cast<unsigned char>(s[i]);
    if (b0 < 0x20 || b0 == 0x7f) return true;
    if (b0 == 0xC2 && i + 1 < n) {
      unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      if ((b1 >= 0x80 && b1 <= 0x9F) || b1 == 0xA0 || b1 == 0xAD) return true;
    } else if (b0 == 0xE1 && i + 2 < n) {
      unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
      if (b1 == 0x9A && b2 == 0x80) return true;  // U+1680
    } else if (b0 == 0xE2 && i + 2 < n) {
      unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
      if (b1 == 0x80 && ((b2 >= 0x80 && b2 <= 0x8F) || (b2 >= 0xA8 && b2 <= 0xAF))) {
        return true;
      }
      if (b1 == 0x81 && (b2 == 0x9F || (b2 >= 0xA0 && b2 <= 0xA9))) {
        return true;
      }
    } else if (b0 == 0xE3 && i + 2 < n) {
      unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
      if (b1 == 0x80 && b2 == 0x80) return true;  // U+3000
    } else if (b0 == 0xEF && i + 2 < n) {
      unsigned char b1 = static_cast<unsigned char>(s[i + 1]);
      unsigned char b2 = static_cast<unsigned char>(s[i + 2]);
      if (b1 == 0xBB && b2 == 0xBF) return true;  // U+FEFF BOM
    }
  }
  return false;
}

bool HasDotOrDotDotComponent(const std::string& path) {
  size_t pos = 0;
  while (pos < path.size()) {
    size_t slash = path.find('/', pos);
    size_t len = (slash == std::string::npos) ? (path.size() - pos) : (slash - pos);
    if ((len == 1 && path[pos] == '.') ||
        (len == 2 && path[pos] == '.' && path[pos + 1] == '.')) {
      return true;
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return false;
}

namespace {

constexpr const char* kDefaultSearchTemplate = "https://duckduckgo.com/?q={}";
constexpr const char* kDefaultAgentEndpoint = "https://api.openai.com/v1";
constexpr const char* kDefaultAgentApiKeyEnv = "QI_AGENT_API_KEY";
constexpr size_t kMaxWebUrlBytes = 32768;
constexpr size_t kMaxConfigUrlBytes = 2048;
constexpr size_t kMaxImageDataUrlBytes = 512 * 1024;

// Locale-independent ASCII character helpers (immune to LC_CTYPE changes).
bool IsAsciiAlpha(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool IsAsciiDigit(unsigned char c) { return c >= '0' && c <= '9'; }

bool IsAsciiAlnum(unsigned char c) { return IsAsciiAlpha(c) || IsAsciiDigit(c); }

bool IsAsciiSpace(unsigned char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

char AsciiLowerChar(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
  return static_cast<char>(c);
}

std::string Lower(std::string s) {
  for (char& c : s) c = AsciiLowerChar(static_cast<unsigned char>(c));
  return s;
}

bool HasControlChars(const std::string& s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

bool HasAnyWhitespace(const std::string& s) {
  for (unsigned char c : s) {
    if (IsAsciiSpace(c)) return true;
  }
  return false;
}

std::string Trim(std::string s) {
  auto ok = [](unsigned char c) { return !IsAsciiSpace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), ok));
  s.erase(std::find_if(s.rbegin(), s.rend(), ok).base(), s.end());
  return s;
}

std::string TrimAsciiSpaces(std::string s) {
  size_t b = 0;
  size_t e = s.size();
  while (b < e && s[b] == ' ') ++b;
  while (e > b && s[e - 1] == ' ') --e;
  return s.substr(b, e - b);
}

bool HasRawTraversalMarkers(const std::string& raw) {
  std::string lo = Lower(raw);
  return lo.find("..") != std::string::npos || lo.find("%2e") != std::string::npos ||
         lo.find('\\') != std::string::npos || lo.find("%5c") != std::string::npos ||
         lo.find("%00") != std::string::npos || lo.find("%2f") != std::string::npos;
}

bool IsBlockedInternalHost(const std::string& lower_host) {
  static const std::set<std::string> kBlocked = {
      "crash",
      "kill",
      "hang",
      "shorthang",
      "gpucrash",
      "gpuhang",
      "gpuclean",
      "crashdump",
      "crashrust",
      "badcastcrash",
      "checkcrash",
      "inducebrowsercrashforrealz",
      "inducebrowserdcheckforrealz",
      "memory-exhaust",
      "memory-pressure-critical",
      "memory-pressure-moderate",
      "quit",
      "restart",
      "srcdoc",
  };
  return kBlocked.count(lower_host) > 0;
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

void AppendUtf8(std::string* out, uint32_t cp) {
  if (cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
  if (cp == 0) {
    out->push_back('\0');
    return;
  }
  if (cp <= 0x7F) {
    out->push_back(static_cast<char>(cp));
  } else if (cp <= 0x7FF) {
    out->push_back(static_cast<char>(0xC0 | (cp >> 6)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else if (cp <= 0xFFFF) {
    out->push_back(static_cast<char>(0xE0 | (cp >> 12)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  } else {
    out->push_back(static_cast<char>(0xF0 | (cp >> 18)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
    out->push_back(static_cast<char>(0x80 | (cp & 0x3F)));
  }
}

std::string Unquote(const std::string& raw) {
  std::string t = Trim(raw);
  if (t.empty()) return "";
  if (t.front() == '"') {
    std::string out;
    for (size_t i = 1; i < t.size(); ++i) {
      char c = t[i];
      if (c == '\\' && i + 1 < t.size()) {
        char n = t[++i];
        switch (n) {
          case '"': out.push_back('"'); break;
          case '\\': out.push_back('\\'); break;
          case 'n': out.push_back('\n'); break;
          case 'r': out.push_back('\r'); break;
          case 't': out.push_back('\t'); break;
          case 'b': out.push_back('\b'); break;
          case 'f': out.push_back('\f'); break;
          case 'u': {
            if (i + 4 < t.size()) {
              uint32_t cp = 0;
              bool ok = true;
              for (int k = 1; k <= 4; ++k) {
                int d = HexDigit(t[i + static_cast<size_t>(k)]);
                if (d < 0) { ok = false; break; }
                cp = (cp << 4) | static_cast<uint32_t>(d);
              }
              if (ok) {
                AppendUtf8(&out, cp);
                i += 4;
              } else {
                out.push_back('u');
              }
            }
            break;
          }
          default:
            out.push_back(n);
            break;
        }
        continue;
      }
      if (c == '"') break;
      out.push_back(c);
    }
    return out;
  }
  if (t.front() == '\'') {
    auto close = t.find('\'', 1);
    return close == std::string::npos ? t.substr(1) : t.substr(1, close - 1);
  }
  auto hash = t.find('#');
  if (hash != std::string::npos) t.resize(hash);
  return Trim(std::move(t));
}

bool ParseBool(const std::string& s, bool fb) {
  std::string v = Unquote(s);
  if (v == "true" || v == "1") return true;
  if (v == "false" || v == "0") return false;
  return fb;
}

int ParseInt(const std::string& s, int fb, int lo, int hi) {
  std::string v = Unquote(s);
  if (v.empty() || HasControlChars(v)) return fb;
  errno = 0;
  char* end = nullptr;
  long n = std::strtol(v.c_str(), &end, 10);
  if (errno == ERANGE || end != v.c_str() + v.size()) return fb;
  return static_cast<int>(std::clamp<long>(n, static_cast<long>(lo), static_cast<long>(hi)));
}

std::string QuoteToml(const std::string& s) {
  std::string out = "\"";
  for (unsigned char c : s) {
    switch (c) {
      case '\\': out += "\\\\"; break;
      case '"': out += "\\\""; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      default:
        if (c < 0x20 || c == 0x7f) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", static_cast<unsigned int>(c));
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
        break;
    }
  }
  out.push_back('"');
  return out;
}

bool IsValidSchemeName(const std::string& scheme) {
  if (scheme.empty() || !IsAsciiAlpha(static_cast<unsigned char>(scheme[0]))) return false;
  for (size_t i = 1; i < scheme.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(scheme[i]);
    if (!IsAsciiAlnum(c) && c != '+' && c != '-' && c != '.') return false;
  }
  return true;
}

bool IsValidPort(const std::string& port, bool allow_empty) {
  if (port.empty()) return allow_empty;
  if (port.size() > 5) return false;
  unsigned int val = 0;
  for (unsigned char c : port) {
    if (!IsAsciiDigit(c)) return false;
    val = val * 10 + static_cast<unsigned int>(c - '0');
  }
  return val >= 1 && val <= 65535;
}

bool ParseStrictIpv4(const std::string& host, uint32_t* out_host_order) {
  int parts = 0;
  uint32_t ip = 0;
  size_t pos = 0;
  while (pos <= host.size()) {
    size_t dot = host.find('.', pos);
    std::string seg = host.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
    if (seg.empty() || seg.size() > 3) return false;
    if (seg.size() > 1 && seg[0] == '0') return false;
    unsigned int val = 0;
    for (unsigned char c : seg) {
      if (!IsAsciiDigit(c)) return false;
      val = val * 10 + static_cast<unsigned int>(c - '0');
    }
    if (val > 255) return false;
    ip = (ip << 8) | val;
    ++parts;
    if (dot == std::string::npos) break;
    pos = dot + 1;
  }
  if (parts != 4) return false;
  if (out_host_order) *out_host_order = ip;
  return true;
}

bool LooksNumericOrHexLabel(const std::string& label) {
  if (label.empty()) return false;
  bool all_dec = std::all_of(label.begin(), label.end(),
                             [](unsigned char c) { return IsAsciiDigit(c); });
  if (all_dec) return true;
  if (label.size() > 2 && label[0] == '0' && (label[1] == 'x' || label[1] == 'X')) {
    return std::all_of(label.begin() + 2, label.end(),
                       [](unsigned char c) { return HexDigit(static_cast<char>(c)) >= 0; });
  }
  return false;
}

bool IsValidDomainLabel(const std::string& label) {
  if (label.empty() || label.size() > 63) return false;
  if (label.front() == '-' || label.back() == '-') return false;
  for (unsigned char c : label) {
    if (!IsAsciiAlnum(c) && c != '-') return false;
  }
  return true;
}

bool IsValidBareTld(const std::string& label) {
  if (label.size() >= 2) {
    bool all_alpha = true;
    for (unsigned char c : label) {
      if (!IsAsciiAlpha(c)) {
        all_alpha = false;
        break;
      }
    }
    if (all_alpha) return true;
  }
  std::string lo = Lower(label);
  if (lo.size() >= 6 && lo.rfind("xn--", 0) == 0 && IsValidDomainLabel(lo)) return true;
  return false;
}

bool IsLoopbackOrUnspecIpv6(const struct in6_addr& a) {
  bool all_zero = true;
  for (int i = 0; i < 15; ++i) {
    if (a.s6_addr[i] != 0) {
      all_zero = false;
      break;
    }
  }
  return all_zero && (a.s6_addr[15] == 0 || a.s6_addr[15] == 1);
}

bool ValidateAuthority(std::string auth,
                       bool allow_userinfo,
                       bool allow_single_label,
                       bool* is_loopback) {
  if (is_loopback) *is_loopback = false;
  if (auth.empty() || HasControlOrInvisibleUnicode(auth) || HasAnyWhitespace(auth)) return false;

  auto at = auth.rfind('@');
  if (at != std::string::npos) {
    if (!allow_userinfo) return false;
    auth = auth.substr(at + 1);
    if (auth.empty()) return false;
  }

  if (auth.front() == '[') {
    auto close = auth.find(']');
    if (close == std::string::npos || close <= 1) return false;
    std::string inner = auth.substr(1, close - 1);
    std::string rest = auth.substr(close + 1);
    if (!rest.empty()) {
      if (rest[0] != ':' || !IsValidPort(rest.substr(1), allow_single_label)) return false;
    }
    if (inner.find('%') != std::string::npos) return false;
    struct in6_addr addr6 {};
    if (::inet_pton(AF_INET6, inner.c_str(), &addr6) != 1) return false;
    if (is_loopback) *is_loopback = IsLoopbackOrUnspecIpv6(addr6);
    return true;
  }

  auto colon = auth.find(':');
  if (colon != std::string::npos) {
    if (auth.find(':', colon + 1) != std::string::npos) return false;
    if (!IsValidPort(auth.substr(colon + 1), allow_single_label)) return false;
    auth.resize(colon);
  }
  if (auth.empty()) return false;

  std::string host = Lower(std::move(auth));
  if (host.back() == '.') host.pop_back();
  if (host.empty() || host.front() == '.' || host.back() == '.' ||
      host.find("..") != std::string::npos) {
    return false;
  }

  uint32_t ip4 = 0;
  if (ParseStrictIpv4(host, &ip4)) {
    if (is_loopback) {
      uint32_t first = ip4 >> 24;
      *is_loopback = (first == 127 || first == 0);
    }
    return true;
  }

  // Reject non-canonical / hex / octal / shorthand IPv4 obfuscations (e.g. 0x7f000001, 127.1, 0177.0.0.1).
  struct in_addr in4 {};
  if (::inet_aton(host.c_str(), &in4) != 0) return false;

  std::vector<std::string> labels;
  size_t pos = 0;
  while (pos <= host.size()) {
    size_t dot = host.find('.', pos);
    std::string lab = host.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
    if (!IsValidDomainLabel(lab)) return false;
    labels.push_back(std::move(lab));
    if (dot == std::string::npos) break;
    pos = dot + 1;
  }
  if (labels.empty()) return false;

  if (labels.back() == "localhost") {
    if (is_loopback) *is_loopback = true;
    return true;
  }

  if (labels.size() == 1) {
    if (!allow_single_label) return false;
    return !LooksNumericOrHexLabel(labels[0]);
  }

  if (!allow_single_label) {
    return IsValidBareTld(labels.back());
  }
  return !LooksNumericOrHexLabel(labels.back());
}

bool LooksLikeBareHostPort(const std::string& s, size_t colon) {
  if (colon + 1 >= s.size()) return false;
  if (!IsAsciiDigit(static_cast<unsigned char>(s[colon + 1]))) return false;
  size_t auth_end = s.find_first_of("/?#\\");
  std::string auth = s.substr(0, auth_end);
  bool loopback = false;
  return ValidateAuthority(auth, false, false, &loopback);
}

bool NormalizeInternalQiUrl(const std::string& raw, std::string* out) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.size() < 14 || s.size() > kMaxConfigUrlBytes || HasAnyWhitespace(s)) return false;
  if (s.find('@') != std::string::npos || HasRawTraversalMarkers(s)) return false;
  if (Lower(s.substr(0, 8)) != "qi://ui/") return false;

  std::string rest = s.substr(8);
  size_t end_page = rest.find_first_of("?#");
  std::string page = rest.substr(0, end_page);
  if (page.size() <= 5 || page.size() > 128) return false;
  if (Lower(page.substr(page.size() - 5)) != ".html") return false;
  for (size_t i = 0; i + 5 < page.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(page[i]);
    if (!IsAsciiAlnum(c) && c != '_' && c != '-') return false;
  }
  if (out) *out = "qi://ui/" + rest;
  return true;
}

bool NormalizeChromeUrl(const std::string& raw, std::string* out) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.size() <= 9 || s.size() > kMaxConfigUrlBytes || HasAnyWhitespace(s)) return false;
  if (s.find('\\') != std::string::npos) return false;
  if (Lower(s).find("%00") != std::string::npos) return false;
  if (Lower(s.substr(0, 9)) != "chrome://") return false;

  std::string rest = s.substr(9);
  size_t host_end = rest.find_first_of("/?#");
  std::string host = rest.substr(0, host_end);
  if (host.empty() || host.size() > 64) return false;
  if (!IsAsciiAlnum(static_cast<unsigned char>(host.front()))) return false;
  if (host.back() == '.' || host.find("..") != std::string::npos) return false;
  for (unsigned char c : host) {
    if (!IsAsciiAlnum(c) && c != '.' && c != '-' && c != '_') return false;
  }
  if (IsBlockedInternalHost(Lower(host))) return false;
  if (host_end != std::string::npos && rest[host_end] == '/') {
    std::string tail = rest.substr(host_end);
    size_t qh = tail.find_first_of("?#");
    std::string path_part = tail.substr(0, qh);
    if (HasRawTraversalMarkers(path_part)) return false;
  }
  if (out) *out = "chrome://" + rest;
  return true;
}

bool NormalizeAboutUrl(const std::string& raw, std::string* out) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.size() <= 6 || s.size() > 128 || HasAnyWhitespace(s)) return false;
  if (Lower(s.substr(0, 6)) != "about:") return false;

  std::string token = s.substr(6);
  if (token.empty() || token.size() > 64 || token.rfind("//", 0) == 0) return false;
  if (token.back() == '.') return false;
  for (unsigned char c : token) {
    if (!IsAsciiAlnum(c) && c != '.' && c != '-' && c != '_') return false;
  }
  if (IsBlockedInternalHost(Lower(token))) return false;
  if (out) *out = "about:" + token;
  return true;
}

bool NormalizeLocalFileUrl(const std::string& raw, bool allow_spaces, std::string* out) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.size() <= 7 || s.size() > kMaxWebUrlBytes) return false;
  if (s.find('\\') != std::string::npos) return false;
  if (!allow_spaces && HasAnyWhitespace(s)) return false;
  if (Lower(s.substr(0, 7)) != "file://") return false;

  std::string rest = s.substr(7);
  if (rest.empty()) return false;
  if (rest[0] == '/') {
    if (rest.size() >= 2 && (rest[1] == '/' || rest[1] == '\\')) return false;
    if (out) *out = "file://" + rest;
    return true;
  }
  if (rest.size() >= 10 && Lower(rest.substr(0, 9)) == "localhost" && rest[9] == '/') {
    if (rest.size() >= 11 && (rest[10] == '/' || rest[10] == '\\')) return false;
    if (out) *out = "file://localhost" + rest.substr(9);
    return true;
  }
  return false;
}

bool TryNormalizeAllowedUrl(const std::string& s, bool allow_file_spaces, std::string* out_url) {
  if (s.empty() || HasControlOrInvisibleUnicode(s)) return false;
  if (s.find('\\') != std::string::npos) return false;

  // Inspect whether s begins with a scheme prefix before any authority/path delimiter.
  size_t first_delim = s.find_first_of(":/?#");
  if (first_delim != std::string::npos && s[first_delim] == ':') {
    std::string prefix = s.substr(0, first_delim);
    if (IsValidSchemeName(prefix) && !LooksLikeBareHostPort(s, first_delim)) {
      std::string scheme = Lower(prefix);
      if (scheme == "http" || scheme == "https") {
        return NormalizeWebUrl(s, out_url, /*allow_userinfo=*/true);
      }
      if (scheme == "qi") {
        return NormalizeInternalQiUrl(s, out_url);
      }
      if (scheme == "chrome") {
        return NormalizeChromeUrl(s, out_url);
      }
      if (scheme == "about") {
        return NormalizeAboutUrl(s, out_url);
      }
      if (scheme == "file") {
        return NormalizeLocalFileUrl(s, allow_file_spaces, out_url);
      }
      // Default-deny all other schemes (javascript:, vbscript:, data:, blob:, smb:, view-source:, etc.).
      return false;
    }
  }

  // Scheme-less bare host/IP/IPv6 input.
  if (HasAnyWhitespace(s)) return false;
  size_t auth_end = s.find_first_of("/?#");
  std::string auth = s.substr(0, auth_end);
  bool loopback = false;
  if (!ValidateAuthority(auth, false, false, &loopback)) return false;
  if (out_url) *out_url = (loopback ? "http://" : "https://") + s;
  return true;
}

bool IsSafeRasterDataMime(const std::string& lower_mime) {
  return lower_mime == "image/png" || lower_mime == "image/jpeg" || lower_mime == "image/jpg" ||
         lower_mime == "image/gif" || lower_mime == "image/webp" || lower_mime == "image/avif" ||
         lower_mime == "image/bmp" || lower_mime == "image/x-icon" ||
         lower_mime == "image/vnd.microsoft.icon";
}

bool IsValidBase64Payload(const std::string& payload) {
  if (payload.empty()) return false;
  if (payload.size() % 4 == 1) return false;
  size_t pad_start = payload.find('=');
  if (pad_start != std::string::npos) {
    if (pad_start == 0) return false;
    size_t pad_len = payload.size() - pad_start;
    if (pad_len > 2) return false;
    if (payload.size() % 4 != 0) return false;
    for (size_t i = pad_start; i < payload.size(); ++i) {
      if (payload[i] != '=') return false;
    }
  }
  const size_t data_end = (pad_start == std::string::npos) ? payload.size() : pad_start;
  for (size_t i = 0; i < data_end; ++i) {
    unsigned char c = static_cast<unsigned char>(payload[i]);
    if (!IsAsciiAlnum(c) && c != '+' && c != '/') return false;
  }
  return true;
}

bool ExtractFiniteInt64(const JsonValue& v, int64_t* out) {
  if (!v.IsNumber() || !out) return false;
  if (v.is_int) {
    *out = v.int_val;
    return true;
  }
  if (!std::isfinite(v.num_val)) return false;
  if (v.num_val < -9223372036854775808.0 || v.num_val >= 9223372036854775808.0) return false;
  if (std::floor(v.num_val) != v.num_val) return false;
  *out = static_cast<int64_t>(v.num_val);
  return true;
}

bool HasDotDotComponent(const std::string& path) {
  size_t pos = 0;
  while (pos < path.size()) {
    size_t slash = path.find('/', pos);
    size_t len = (slash == std::string::npos) ? (path.size() - pos) : (slash - pos);
    if (len == 2 && path[pos] == '.' && path[pos + 1] == '.') return true;
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }
  return false;
}

Config SanitizeConfig(Config cfg) {
  std::string norm;
  if (NormalizeSearchTemplateUrl(cfg.search, &norm)) {
    cfg.search = std::move(norm);
  } else {
    cfg.search = kDefaultSearchTemplate;
  }
  if (!IsValidSidebarMode(cfg.sidebar_mode)) {
    cfg.sidebar_mode = "full";
  }
  cfg.sidebar_width = std::clamp(cfg.sidebar_width, 190, 440);
  cfg.archive_after_hours = std::clamp(cfg.archive_after_hours, 0, 720);
  cfg.agent_max_page_chars = std::clamp(cfg.agent_max_page_chars, 1000, 100000);
  if (!cfg.agent_endpoint.empty()) {
    if (NormalizeAgentEndpointUrl(cfg.agent_endpoint, &norm)) {
      cfg.agent_endpoint = std::move(norm);
    } else {
      cfg.agent_endpoint = kDefaultAgentEndpoint;
    }
  }
  if (!cfg.agent_api_key_env.empty() && !IsValidEnvVarName(cfg.agent_api_key_env)) {
    cfg.agent_api_key_env = kDefaultAgentApiKeyEnv;
  }
  if (!cfg.agent_acp_harness.empty() &&
      !IsValidAcpIdentifier(cfg.agent_acp_harness, kMaxAcpIdBytes)) {
    cfg.agent_acp_harness.clear();
  }
  if (!cfg.agent_acp_model.empty() && !IsValidAcpModelId(cfg.agent_acp_model)) {
    cfg.agent_acp_model.clear();
  }
  if (!cfg.agent_acp_effort.empty() && !IsValidAcpEffort(cfg.agent_acp_effort)) {
    cfg.agent_acp_effort.clear();
  }
  if (!cfg.agent_acp_custom_command.empty()) {
    if (NormalizeAcpCustomCommand(cfg.agent_acp_custom_command, &norm)) {
      cfg.agent_acp_custom_command = std::move(norm);
    } else {
      cfg.agent_acp_custom_command.clear();
    }
  }
  if (!cfg.agent_acp_custom_args.empty() && !IsValidAcpCustomArgs(cfg.agent_acp_custom_args)) {
    cfg.agent_acp_custom_args.clear();
  }
  return cfg;
}

Config g_config;
bool g_config_loaded = false;

}  // namespace

void ResetConfigForTest() {
  g_config = Config{};
  g_config_loaded = false;
}

bool IsValidSidebarMode(const std::string& mode) {
  return mode == "full" || mode == "icons" || mode == "hidden";
}

bool IsValidEnvVarName(const std::string& name) {
  if (name.empty() || name.size() > 128) return false;
  unsigned char first = static_cast<unsigned char>(name[0]);
  if (!IsAsciiAlpha(first) && first != '_') return false;
  for (size_t i = 1; i < name.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(name[i]);
    if (!IsAsciiAlnum(c) && c != '_') return false;
  }
  return true;
}

bool NormalizeWebUrl(const std::string& raw, std::string* out, bool allow_userinfo) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.size() < 8 || s.size() > kMaxWebUrlBytes) return false;
  if (HasAnyWhitespace(s) || s.find('\\') != std::string::npos) return false;

  auto sep = s.find("://");
  if (sep != 4 && sep != 5) return false;
  std::string scheme = Lower(s.substr(0, sep));
  if (scheme != "http" && scheme != "https") return false;

  std::string rest = s.substr(sep + 3);
  if (rest.empty()) return false;
  size_t auth_end = rest.find_first_of("/?#");
  std::string auth = rest.substr(0, auth_end);
  if (!ValidateAuthority(auth, allow_userinfo, /*allow_single_label=*/true, nullptr)) {
    return false;
  }
  if (out) *out = scheme + "://" + rest;
  return true;
}

bool IsSafeWebUrl(const std::string& raw, bool allow_userinfo) {
  return NormalizeWebUrl(raw, nullptr, allow_userinfo);
}

std::string SanitizeFaviconUrl(const std::string& raw) {
  if (raw.empty() || raw.size() > kMaxImageDataUrlBytes) return "";
  if (HasControlOrInvisibleUnicode(raw)) return "";
  std::string s = TrimAsciiSpaces(raw);
  if (s.empty() || s.size() > kMaxImageDataUrlBytes || HasAnyWhitespace(s)) return "";

  if (s.size() >= 5 && Lower(s.substr(0, 5)) == "data:") {
    auto comma = s.find(',');
    if (comma == std::string::npos || comma <= 5) return "";
    std::string meta = Lower(s.substr(5, comma - 5));
    const std::string b64_suffix = ";base64";
    if (meta.size() <= b64_suffix.size() ||
        meta.compare(meta.size() - b64_suffix.size(), b64_suffix.size(), b64_suffix) != 0) {
      return "";
    }
    std::string mime = meta.substr(0, meta.size() - b64_suffix.size());
    if (!IsSafeRasterDataMime(mime)) return "";
    std::string payload = s.substr(comma + 1);
    if (!IsValidBase64Payload(payload)) return "";
    return "data:" + mime + ";base64," + payload;
  }

  std::string norm;
  if (NormalizeWebUrl(s, &norm, /*allow_userinfo=*/false)) return norm;
  return "";
}

bool NormalizeSearchTemplateUrl(const std::string& raw, std::string* out) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.size() < 9 || s.size() > kMaxConfigUrlBytes) return false;
  if (HasAnyWhitespace(s) || s.find('\\') != std::string::npos) return false;

  auto sep = s.find("://");
  if (sep != 4 && sep != 5) return false;
  std::string scheme = Lower(s.substr(0, sep));
  if (scheme != "http" && scheme != "https") return false;

  std::string after_scheme = s.substr(sep + 3);
  size_t auth_end = after_scheme.find_first_of("/?#");
  std::string authority = after_scheme.substr(0, auth_end);
  std::string tail = (auth_end == std::string::npos) ? "" : after_scheme.substr(auth_end);

  if (authority.empty()) return false;
  if (authority.find('{') != std::string::npos || authority.find('}') != std::string::npos ||
      authority.find('@') != std::string::npos) {
    return false;
  }
  if (!ValidateAuthority(authority, /*allow_userinfo=*/false, /*allow_single_label=*/true,
                         nullptr)) {
    return false;
  }

  const bool has_placeholder = (tail.find("{}") != std::string::npos);
  if (!has_placeholder) {
    // Prefix mode: disallow fragments and require a query or trailing path/param delimiter
    // so queries never concatenate directly onto the hostname or into a fragment.
    if (tail.empty() || tail.find('#') != std::string::npos ||
        (tail.find('?') == std::string::npos && tail.back() != '/' && tail.back() != '=')) {
      return false;
    }
  }

  if (out) *out = scheme + "://" + after_scheme;
  return true;
}

bool IsSafeSearchTemplateUrl(const std::string& raw) {
  return NormalizeSearchTemplateUrl(raw, nullptr);
}

bool NormalizeAgentEndpointUrl(const std::string& raw, std::string* out) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.empty() || s.size() > kMaxConfigUrlBytes) return false;
  if (s.find('?') != std::string::npos || s.find('#') != std::string::npos) return false;
  std::string norm;
  if (!NormalizeWebUrl(s, &norm, /*allow_userinfo=*/false)) return false;
  if (out) *out = std::move(norm);
  return true;
}

bool IsSafeAgentEndpointUrl(const std::string& raw) {
  return NormalizeAgentEndpointUrl(raw, nullptr);
}

std::string BuildAgentCompletionsUrl(const std::string& raw_endpoint) {
  std::string endpoint;
  if (!NormalizeAgentEndpointUrl(raw_endpoint, &endpoint)) return "";
  auto sep = endpoint.find("://");
  size_t first_slash = endpoint.find('/', sep + 3);
  if (first_slash != std::string::npos) {
    while (endpoint.size() > first_slash && endpoint.back() == '/') {
      endpoint.pop_back();
    }
  }
  const std::string suffix = "/chat/completions";
  if (endpoint.size() >= suffix.size() &&
      endpoint.compare(endpoint.size() - suffix.size(), suffix.size(), suffix) == 0) {
    return endpoint;
  }
  return endpoint + suffix;
}

bool IsSafeInternalQiUrl(const std::string& raw) { return NormalizeInternalQiUrl(raw, nullptr); }

bool IsSafeInternalQiPage(const std::string& raw, const std::string& page_filename) {
  std::string page = ExtractInternalQiPageName(raw);
  return !page.empty() && page == Lower(page_filename);
}

std::string ExtractInternalQiPageName(const std::string& raw) {
  std::string norm;
  if (!NormalizeInternalQiUrl(raw, &norm)) return "";
  std::string rest = norm.substr(8);  // after "qi://ui/"
  size_t end_page = rest.find_first_of("?#");
  return Lower(rest.substr(0, end_page));
}

bool IsValidAcpIdentifier(const std::string& raw, size_t max_len) {
  if (raw.empty() || raw.size() > max_len) return false;
  if (HasControlOrInvisibleUnicode(raw) || HasAnyWhitespace(raw)) return false;
  if (raw.find('/') != std::string::npos || raw.find('\\') != std::string::npos ||
      raw.find("..") != std::string::npos) {
    return false;
  }
  return true;
}

bool IsValidAcpModelId(const std::string& raw) {
  if (raw.empty() || raw.size() > kMaxAcpModelIdBytes) return false;
  if (HasControlOrInvisibleUnicode(raw)) return false;
  if (IsAsciiSpace(static_cast<unsigned char>(raw.front())) ||
      IsAsciiSpace(static_cast<unsigned char>(raw.back()))) {
    return false;
  }
  if (raw.find('\\') != std::string::npos || raw.find("..") != std::string::npos) {
    return false;
  }
  return true;
}

bool IsValidAcpEffort(const std::string& raw) {
  if (raw.empty() || raw.size() > kMaxAcpEffortBytes) return false;
  if (raw.find("..") != std::string::npos) return false;
  for (size_t i = 0; i < raw.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(raw[i]);
    if (!IsAsciiAlnum(c) && c != '.' && c != '_' && c != ':' && c != '-') return false;
  }
  return true;
}

bool IsDisallowedCustomAcpBinaryName(const std::string& name) {
  if (name.empty()) return true;
  std::string lo = Lower(name);
  static const std::set<std::string> kExactBlocked = {
      "sh",         "bash",      "dash",      "zsh",           "fish",      "ksh",
      "mksh",       "pdksh",     "oksh",      "csh",           "tcsh",      "ash",
      "yash",       "rbash",     "rksh",      "rzsh",          "nu",        "nushell",
      "pwsh",       "elvish",    "xonsh",     "busybox",       "toybox",    "coreutils",
      "ld.so",      "env",       "sudo",      "su",            "doas",      "pkexec",
      "run0",       "systemd-run", "bwrap",   "firejail",      "flatpak-spawn",
      "nohup",      "setsid",    "stdbuf",    "timeout",       "nice",      "ionice",
      "chrt",       "taskset",   "numactl",   "prlimit",       "unshare",   "nsenter",
      "chroot",     "xargs",     "script",    "flock",         "time",      "watch",
      "strace",     "ltrace",    "gdb",       "lldb",          "expect",    "find",
      "awk",        "gawk",      "mawk",      "nawk",
  };
  if (kExactBlocked.count(lo) > 0) return true;
  // Block dynamic linkers (e.g. ld-linux-x86-64.so.2, ld.so.1, ld-musl-x86_64.so.1).
  if (lo.rfind("ld.so.", 0) == 0 || lo.rfind("ld-linux", 0) == 0 ||
      lo.rfind("ld-musl", 0) == 0) {
    return true;
  }
  // Block versioned shell/utility hardlinks (e.g. zsh-5.9.2, bash5, gawk-5.3.0, busybox-static)
  // without false-positiving legitimate custom binaries like super-acp or shell-acp.
  static const char* kVersionedBases[] = {
      "bash", "zsh", "fish", "ksh", "mksh", "dash", "csh", "tcsh",
      "yash", "pwsh", "awk", "gawk", "mawk", "nawk", "gdb", "lldb",
  };
  for (const char* base : kVersionedBases) {
    size_t blen = std::strlen(base);
    if (lo.size() > blen && lo.compare(0, blen, base) == 0) {
      unsigned char next = static_cast<unsigned char>(lo[blen]);
      if (IsAsciiDigit(next)) return true;
      if ((next == '-' || next == '.') && blen + 1 < lo.size() &&
          IsAsciiDigit(static_cast<unsigned char>(lo[blen + 1]))) {
        return true;
      }
    }
  }
  for (const char* multi : {"busybox", "toybox"}) {
    size_t mlen = std::strlen(multi);
    if (lo.size() > mlen && lo.compare(0, mlen, multi) == 0) {
      unsigned char next = static_cast<unsigned char>(lo[mlen]);
      if (next == '-' || next == '.' || IsAsciiDigit(next)) return true;
    }
  }
  return false;
}

bool NormalizeAcpCustomCommand(const std::string& raw,
                               std::string* normalized_out,
                               std::string* error_out) {
  auto fail = [&](const std::string& msg) {
    if (error_out) *error_out = msg;
    return false;
  };
  if (HasControlOrInvisibleUnicode(raw)) {
    return fail("Custom ACP command contains invalid control characters");
  }
  if (raw.empty()) {
    if (normalized_out) normalized_out->clear();
    return true;
  }
  std::string s = TrimAsciiSpaces(raw);
  if (s.empty()) {
    return fail("Custom ACP command cannot be whitespace-only");
  }
  if (s.size() > kMaxAcpCustomCommandBytes) {
    return fail("Custom ACP command is too long");
  }
  if (HasAnyWhitespace(s)) {
    return fail("Custom ACP command must be a single executable path or name");
  }
  if (s.front() == '-' || s.back() == '/' || s == "." || s == "..") {
    return fail("Invalid custom ACP command");
  }
  if (s.find('\\') != std::string::npos || s.find("//") != std::string::npos) {
    return fail("Custom ACP command contains disallowed path syntax");
  }
  static const char* kDisallowedMeta = ";|&$`<>()'\"";
  if (s.find_first_of(kDisallowedMeta) != std::string::npos) {
    return fail("Custom ACP command contains disallowed shell characters");
  }
  size_t slash = s.find('/');
  std::string base = s;
  if (slash != std::string::npos) {
    if (s.front() != '/') {
      return fail("Custom ACP command with '/' must be an absolute path");
    }
    if (HasDotOrDotDotComponent(s)) {
      return fail("Custom ACP command must not contain '.' or '..' path segments");
    }
    base = s.substr(s.find_last_of('/') + 1);
  }
  if (base.empty() || IsDisallowedCustomAcpBinaryName(base)) {
    return fail("Custom ACP command cannot invoke a shell or command wrapper directly");
  }
  if (normalized_out) *normalized_out = std::move(s);
  return true;
}

bool IsValidAcpCustomCommand(const std::string& raw) {
  return NormalizeAcpCustomCommand(raw, nullptr, nullptr);
}

bool ParseAcpCustomArgs(const std::string& raw,
                        std::vector<std::string>* args_out,
                        std::string* error_out) {
  if (args_out) args_out->clear();
  auto fail = [&](const std::string& msg) {
    if (args_out) args_out->clear();
    if (error_out) *error_out = msg;
    return false;
  };
  if (raw.size() > kMaxAcpCustomArgsBytes) {
    return fail("Custom ACP arguments exceed maximum length");
  }
  if (HasControlOrInvisibleUnicode(raw)) {
    return fail("Custom ACP arguments contain invalid control characters");
  }

  std::vector<std::string> out;
  std::string cur;
  bool in_sq = false;
  bool in_dq = false;
  bool esc = false;
  bool in_token = false;

  for (size_t i = 0; i < raw.size(); ++i) {
    char c = raw[i];
    if (esc) {
      if (cur.size() >= kMaxAcpCustomArgItemBytes) {
        return fail("Custom ACP argument exceeds maximum token length");
      }
      cur.push_back(c);
      esc = false;
      in_token = true;
      continue;
    }
    if (c == '\\' && !in_sq) {
      esc = true;
      in_token = true;
      continue;
    }
    if (c == '\'' && !in_dq) {
      in_sq = !in_sq;
      in_token = true;
      continue;
    }
    if (c == '"' && !in_sq) {
      in_dq = !in_dq;
      in_token = true;
      continue;
    }
    if (!in_sq && !in_dq && c == ' ') {
      if (in_token) {
        if (out.size() >= kMaxAcpCustomArgsCount) {
          return fail("Too many custom ACP arguments");
        }
        out.push_back(std::move(cur));
        cur.clear();
        in_token = false;
      }
      continue;
    }
    if (cur.size() >= kMaxAcpCustomArgItemBytes) {
      return fail("Custom ACP argument exceeds maximum token length");
    }
    cur.push_back(c);
    in_token = true;
  }

  if (esc || in_sq || in_dq) {
    return fail("Unterminated quote or trailing escape in custom ACP arguments");
  }
  if (in_token) {
    if (out.size() >= kMaxAcpCustomArgsCount) {
      return fail("Too many custom ACP arguments");
    }
    out.push_back(std::move(cur));
  }
  if (args_out) *args_out = std::move(out);
  return true;
}

bool IsValidAcpCustomArgs(const std::string& raw) {
  return ParseAcpCustomArgs(raw, nullptr, nullptr);
}

bool IsSafeChromeUrl(const std::string& raw) { return NormalizeChromeUrl(raw, nullptr); }

bool IsSafeAboutUrl(const std::string& raw) { return NormalizeAboutUrl(raw, nullptr); }

bool IsSafeLocalFileUrl(const std::string& raw, bool allow_spaces) {
  return NormalizeLocalFileUrl(raw, allow_spaces, nullptr);
}

bool IsSafeChromeExtensionUrl(const std::string& raw) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.size() < 19 + 32 || s.size() > kMaxConfigUrlBytes) return false;
  if (HasAnyWhitespace(s) || s.find('\\') != std::string::npos ||
      s.find('@') != std::string::npos) {
    return false;
  }
  if (Lower(s.substr(0, 19)) != "chrome-extension://") return false;
  std::string rest = s.substr(19);
  size_t host_end = rest.find_first_of("/?#");
  std::string host = rest.substr(0, host_end);
  if (host.size() != 32) return false;
  for (unsigned char c : host) {
    char lo = AsciiLowerChar(c);
    if (lo < 'a' || lo > 'p') return false;
  }
  if (host_end != std::string::npos) {
    std::string tail = rest.substr(host_end);
    size_t qh = tail.find_first_of("?#");
    std::string path_part = tail.substr(0, qh);
    if (HasRawTraversalMarkers(path_part)) return false;
  }
  return true;
}

bool NormalizeTabUrl(const std::string& raw, std::string* out) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.empty() || s.size() > kMaxWebUrlBytes) return false;

  if (s.size() >= 12 && Lower(s.substr(0, 12)) == "view-source:") {
    if (HasAnyWhitespace(s) || s.find('\\') != std::string::npos) return false;
    std::string inner;
    if (!NormalizeWebUrl(s.substr(12), &inner, /*allow_userinfo=*/true)) return false;
    if (out) *out = "view-source:" + inner;
    return true;
  }

  if (NormalizeWebUrl(s, out, /*allow_userinfo=*/true)) return true;
  if (NormalizeInternalQiUrl(s, out)) return true;
  if (NormalizeChromeUrl(s, out)) return true;
  if (NormalizeAboutUrl(s, out)) return true;
  if (NormalizeLocalFileUrl(s, /*allow_spaces=*/true, out)) return true;
  return false;
}

bool NormalizePopupUrl(const std::string& raw, std::string* out) {
  if (HasControlOrInvisibleUnicode(raw)) return false;
  std::string s = TrimAsciiSpaces(raw);
  if (s.empty() || Lower(s) == "about:blank") {
    if (out) *out = "about:blank";
    return true;
  }
  return NormalizeWebUrl(s, out, /*allow_userinfo=*/true);
}

bool ApplyConfigUpdateJson(const Config& base,
                           const std::string& patch_json,
                           Config* out,
                           std::string* error,
                           bool* acp_custom_changed) {
  if (acp_custom_changed) *acp_custom_changed = false;
  auto fail = [&](const std::string& msg) {
    if (error) *error = msg;
    return false;
  };
  if (!out) return fail("Invalid output config");
  if (patch_json.empty()) return fail("Invalid config update JSON");

  JsonValue root;
  std::string parse_err;
  if (!ParseJson(patch_json, &root, &parse_err) || !root.IsObject()) {
    return fail("Invalid config update JSON");
  }

  if (root.Has("agent_api_key_command")) {
    return fail("agent_api_key_command cannot be updated over IPC");
  }

  Config next = SanitizeConfig(base);
  bool custom_changed = false;

  auto get_bool = [&](const char* key, bool* dst) -> bool {
    const JsonValue* v = root.Find(key);
    if (!v) return true;
    if (!v->IsBool()) return fail(std::string("Invalid boolean for ") + key);
    *dst = v->bool_val;
    return true;
  };

  auto get_clamped_int = [&](const char* key, int lo, int hi, int* dst) -> bool {
    const JsonValue* v = root.Find(key);
    if (!v) return true;
    int64_t val = 0;
    if (!ExtractFiniteInt64(*v, &val)) {
      return fail(std::string("Invalid integer for ") + key);
    }
    *dst = static_cast<int>(
        std::clamp<int64_t>(val, static_cast<int64_t>(lo), static_cast<int64_t>(hi)));
    return true;
  };

  auto get_clean_string = [&](const char* key, std::string* dst, bool* touched = nullptr) -> bool {
    const JsonValue* v = root.Find(key);
    if (!v) return true;
    if (!v->IsString() || HasControlChars(v->str_val)) {
      return fail(std::string("Invalid string for ") + key);
    }
    *dst = v->str_val;
    if (touched) *touched = true;
    return true;
  };

  if (const JsonValue* v = root.Find("search")) {
    if (!v->IsString()) return fail("Invalid search URL template");
    std::string norm;
    if (!NormalizeSearchTemplateUrl(v->str_val, &norm)) {
      return fail("Invalid search URL template");
    }
    next.search = std::move(norm);
  }

  if (const JsonValue* v = root.Find("sidebar_mode")) {
    if (!v->IsString() || !IsValidSidebarMode(v->str_val)) {
      return fail("Invalid sidebar mode");
    }
    next.sidebar_mode = v->str_val;
  }

  if (const JsonValue* v = root.Find("agent_endpoint")) {
    if (!v->IsString() || HasControlOrInvisibleUnicode(v->str_val)) {
      return fail("Invalid agent endpoint URL");
    }
    std::string trimmed = TrimAsciiSpaces(v->str_val);
    if (trimmed.empty()) {
      next.agent_endpoint.clear();
    } else {
      std::string norm;
      if (!NormalizeAgentEndpointUrl(trimmed, &norm)) {
        return fail("Invalid agent endpoint URL");
      }
      next.agent_endpoint = std::move(norm);
    }
  }

  if (const JsonValue* v = root.Find("agent_api_key_env")) {
    if (!v->IsString() || HasControlChars(v->str_val)) {
      return fail("Invalid agent API key env var");
    }
    std::string trimmed = TrimAsciiSpaces(v->str_val);
    if (trimmed.empty()) {
      next.agent_api_key_env.clear();
    } else if (!IsValidEnvVarName(trimmed)) {
      return fail("Invalid agent API key env var");
    } else {
      next.agent_api_key_env = std::move(trimmed);
    }
  }

  if (!get_bool("sidebar_pinned", &next.sidebar_pinned)) return false;
  if (!get_clamped_int("sidebar_width", 200, 420, &next.sidebar_width)) return false;
  if (!get_bool("peek_enabled", &next.peek_enabled)) return false;
  if (!get_bool("peek_external_from_pinned", &next.peek_external_from_pinned)) return false;
  if (!get_bool("link_preview_cards", &next.link_preview_cards)) return false;
  if (!get_clamped_int("archive_after_hours", 0, 720, &next.archive_after_hours)) return false;
  if (!get_bool("blocker_enabled", &next.blocker_enabled)) return false;
  if (!get_bool("show_sidebar_extensions", &next.show_sidebar_extensions)) return false;

  if (const JsonValue* v = root.Find("agent_acp_harness")) {
    if (!v->IsString() || (!v->str_val.empty() && !IsValidAcpIdentifier(v->str_val, kMaxAcpIdBytes))) {
      return fail("Invalid agent_acp_harness");
    }
    next.agent_acp_harness = v->str_val;
  }
  if (const JsonValue* v = root.Find("agent_acp_model")) {
    if (!v->IsString() || (!v->str_val.empty() && !IsValidAcpModelId(v->str_val))) {
      return fail("Invalid agent_acp_model");
    }
    next.agent_acp_model = v->str_val;
  }
  if (const JsonValue* v = root.Find("agent_acp_effort")) {
    if (!v->IsString() || (!v->str_val.empty() && !IsValidAcpEffort(v->str_val))) {
      return fail("Invalid agent_acp_effort");
    }
    next.agent_acp_effort = v->str_val;
  }
  if (const JsonValue* v = root.Find("agent_acp_custom_command")) {
    if (!v->IsString()) return fail("Invalid string for agent_acp_custom_command");
    std::string norm;
    std::string cmd_err;
    if (!NormalizeAcpCustomCommand(v->str_val, &norm, &cmd_err)) {
      return fail(cmd_err.empty() ? "Invalid agent_acp_custom_command" : cmd_err);
    }
    if (norm != next.agent_acp_custom_command) custom_changed = true;
    next.agent_acp_custom_command = std::move(norm);
  }
  if (const JsonValue* v = root.Find("agent_acp_custom_args")) {
    if (!v->IsString()) return fail("Invalid string for agent_acp_custom_args");
    std::string args_err;
    if (!ParseAcpCustomArgs(v->str_val, nullptr, &args_err)) {
      return fail(args_err.empty() ? "Invalid agent_acp_custom_args" : args_err);
    }
    if (v->str_val != next.agent_acp_custom_args) custom_changed = true;
    next.agent_acp_custom_args = v->str_val;
  }
  if (!get_clean_string("agent_model", &next.agent_model)) return false;
  if (!get_clamped_int("agent_max_page_chars", 1000, 100000, &next.agent_max_page_chars)) {
    return false;
  }

  *out = std::move(next);
  if (acp_custom_changed) *acp_custom_changed = custom_changed;
  return true;
}

bool IsAllowedTrackedPath(const std::string& requested_path,
                          const std::vector<std::string>& tracked_paths,
                          std::string* matched_canonical_out) {
  if (matched_canonical_out) matched_canonical_out->clear();
  if (requested_path.empty() || requested_path[0] != '/' || HasControlChars(requested_path)) {
    return false;
  }
  if (HasDotDotComponent(requested_path)) return false;

  struct stat req_st {};
  if (::lstat(requested_path.c_str(), &req_st) != 0 || S_ISLNK(req_st.st_mode) ||
      !S_ISREG(req_st.st_mode)) {
    return false;
  }
  std::error_code ec;
  fs::path req_canon = fs::canonical(fs::path(requested_path), ec);
  if (ec || req_canon.empty()) return false;
  std::string req_canon_str = req_canon.string();

  for (const auto& cand : tracked_paths) {
    if (cand.empty() || cand[0] != '/' || HasControlChars(cand) || HasDotDotComponent(cand)) {
      continue;
    }
    struct stat cand_st {};
    if (::lstat(cand.c_str(), &cand_st) != 0 || S_ISLNK(cand_st.st_mode) ||
        !S_ISREG(cand_st.st_mode)) {
      continue;
    }
    std::error_code cec;
    fs::path cand_canon = fs::canonical(fs::path(cand), cec);
    if (!cec && cand_canon.string() == req_canon_str) {
      if (matched_canonical_out) *matched_canonical_out = cand_canon.string();
      return true;
    }
  }
  return false;
}

std::string ConfigFilePath() {
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  if (xdg && *xdg) return std::string(xdg) + "/qi/config.toml";
  const char* home = std::getenv("HOME");
  return std::string(home && *home ? home : "/tmp") + "/.config/qi/config.toml";
}

Config LoadConfig(const std::string& custom_path) {
  Config cfg;
  std::string path = custom_path.empty() ? ConfigFilePath() : custom_path;
  std::string raw;
  bool existed = false;
  if (!ReadRegularFileNoFollow(path, &raw, &existed) || !existed) return cfg;

  std::istringstream in(raw);
  std::string section;
  std::string line;
  while (std::getline(in, line)) {
    std::string t = Trim(line);
    if (t.empty() || t[0] == '#') continue;
    if (t.front() == '[' && t.back() == ']') {
      section = Trim(t.substr(1, t.size() - 2));
      continue;
    }
    auto eq = t.find('=');
    if (eq == std::string::npos) continue;
    std::string key = Trim(t.substr(0, eq));
    std::string val = t.substr(eq + 1);
    std::string full = section.empty() ? key : (section + "." + key);

    if (full == "search") {
      std::string u = Unquote(val);
      std::string norm;
      if (NormalizeSearchTemplateUrl(u, &norm)) cfg.search = std::move(norm);
    } else if (full == "sidebar_pinned" || full == "pin_sidebar") {
      cfg.sidebar_pinned = ParseBool(val, cfg.sidebar_pinned);
    } else if (full == "sidebar_mode" || full == "sidebar") {
      std::string m = Unquote(val);
      if (IsValidSidebarMode(m)) cfg.sidebar_mode = m;
    } else if (full == "sidebar_width") {
      cfg.sidebar_width = ParseInt(val, cfg.sidebar_width, 190, 440);
    } else if (full == "peek_enabled" || full == "peek") {
      cfg.peek_enabled = ParseBool(val, cfg.peek_enabled);
    } else if (full == "peek_external_from_pinned") {
      cfg.peek_external_from_pinned = ParseBool(val, cfg.peek_external_from_pinned);
    } else if (full == "link_preview_cards") {
      cfg.link_preview_cards = ParseBool(val, cfg.link_preview_cards);
    } else if (full == "archive_after_hours") {
      cfg.archive_after_hours = ParseInt(val, cfg.archive_after_hours, 0, 720);
    } else if (full == "blocker_enabled") {
      cfg.blocker_enabled = ParseBool(val, cfg.blocker_enabled);
    } else if (full == "show_sidebar_extensions") {
      cfg.show_sidebar_extensions = ParseBool(val, cfg.show_sidebar_extensions);
    } else if (full == "agent.acp_harness") {
      std::string v = Unquote(val);
      if (v.empty() || IsValidAcpIdentifier(v, kMaxAcpIdBytes)) cfg.agent_acp_harness = std::move(v);
    } else if (full == "agent.acp_model") {
      std::string v = Unquote(val);
      if (v.empty() || IsValidAcpModelId(v)) cfg.agent_acp_model = std::move(v);
    } else if (full == "agent.acp_effort") {
      std::string v = Unquote(val);
      if (v.empty() || IsValidAcpEffort(v)) cfg.agent_acp_effort = std::move(v);
    } else if (full == "agent.acp_custom_command") {
      std::string v = Unquote(val);
      std::string norm;
      if (NormalizeAcpCustomCommand(v, &norm)) cfg.agent_acp_custom_command = std::move(norm);
    } else if (full == "agent.acp_custom_args") {
      std::string v = Unquote(val);
      if (IsValidAcpCustomArgs(v)) cfg.agent_acp_custom_args = std::move(v);
    } else if (full == "agent.endpoint") {
      std::string u = Unquote(val);
      if (u.empty()) {
        cfg.agent_endpoint.clear();
      } else {
        std::string norm;
        if (NormalizeAgentEndpointUrl(u, &norm)) cfg.agent_endpoint = std::move(norm);
      }
    } else if (full == "agent.model") {
      std::string m = Unquote(val);
      if (!m.empty() && !HasControlChars(m)) cfg.agent_model = std::move(m);
    } else if (full == "agent.api_key_env") {
      std::string env_name = Unquote(val);
      if (env_name.empty()) {
        cfg.agent_api_key_env.clear();
      } else if (IsValidEnvVarName(env_name)) {
        cfg.agent_api_key_env = std::move(env_name);
      }
    } else if (full == "agent.api_key_command") {
      cfg.agent_api_key_command = Unquote(val);
    } else if (full == "agent.max_page_chars") {
      cfg.agent_max_page_chars = ParseInt(val, cfg.agent_max_page_chars, 1000, 100000);
    }
  }
  return cfg;
}

bool SaveConfig(const Config& raw_cfg, const std::string& custom_path) {
  std::string path = custom_path.empty() ? ConfigFilePath() : custom_path;

  // Refuse symlinked target or parent BEFORE reading existing contents.
  std::string existing;
  bool existed = false;
  if (!ReadRegularFileNoFollow(path, &existing, &existed)) return false;

  Config cfg = SanitizeConfig(raw_cfg);

  std::map<std::string, std::string> root_vals = {
      {"search", QuoteToml(cfg.search)},
      {"sidebar_pinned", cfg.sidebar_pinned ? "true" : "false"},
      {"sidebar_mode", QuoteToml(cfg.sidebar_mode)},
      {"sidebar_width", std::to_string(cfg.sidebar_width)},
      {"peek_enabled", cfg.peek_enabled ? "true" : "false"},
      {"peek_external_from_pinned", cfg.peek_external_from_pinned ? "true" : "false"},
      {"link_preview_cards", cfg.link_preview_cards ? "true" : "false"},
      {"archive_after_hours", std::to_string(cfg.archive_after_hours)},
      {"blocker_enabled", cfg.blocker_enabled ? "true" : "false"},
      {"show_sidebar_extensions", cfg.show_sidebar_extensions ? "true" : "false"},
  };
  std::map<std::string, std::string> agent_vals = {
      {"acp_harness", QuoteToml(cfg.agent_acp_harness)},
      {"acp_model", QuoteToml(cfg.agent_acp_model)},
      {"acp_effort", QuoteToml(cfg.agent_acp_effort)},
      {"endpoint", QuoteToml(cfg.agent_endpoint)},
      {"api_key_env", QuoteToml(cfg.agent_api_key_env)},
      {"max_page_chars", std::to_string(cfg.agent_max_page_chars)},
  };
  if (!cfg.agent_acp_custom_command.empty()) {
    agent_vals["acp_custom_command"] = QuoteToml(cfg.agent_acp_custom_command);
  }
  if (!cfg.agent_acp_custom_args.empty()) {
    agent_vals["acp_custom_args"] = QuoteToml(cfg.agent_acp_custom_args);
  }
  if (!cfg.agent_model.empty()) {
    agent_vals["model"] = QuoteToml(cfg.agent_model);
  }
  if (!cfg.agent_api_key_command.empty()) {
    agent_vals["api_key_command"] = QuoteToml(cfg.agent_api_key_command);
  }

  std::map<std::string, bool> wrote_root, wrote_agent;
  std::vector<std::string> lines;
  bool saw_agent_section = false;
  std::string section;

  auto flush_missing_root = [&]() {
    for (auto& [k, v] : root_vals) {
      if (!wrote_root[k]) {
        lines.push_back(k + " = " + v);
        wrote_root[k] = true;
      }
    }
  };
  auto flush_missing_agent = [&]() {
    for (auto& [k, v] : agent_vals) {
      if (!wrote_agent[k]) {
        lines.push_back(k + " = " + v);
        wrote_agent[k] = true;
      }
    }
  };

  if (existed) {
    std::istringstream in(existing);
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty() && line.back() == '\r') line.pop_back();
      std::string t = Trim(line);
      if (!t.empty() && t.front() == '[' && t.back() == ']') {
        if (section.empty()) {
          flush_missing_root();
        } else if (section == "agent") {
          flush_missing_agent();
        }
        section = Trim(t.substr(1, t.size() - 2));
        if (section == "agent") saw_agent_section = true;
        lines.push_back(line);
        continue;
      }
      if (!t.empty() && t[0] != '#') {
        auto eq = t.find('=');
        if (eq != std::string::npos) {
          std::string key = Trim(t.substr(0, eq));
          if (section.empty() && root_vals.count(key)) {
            if (!wrote_root[key]) {
              lines.push_back(key + " = " + root_vals[key]);
              wrote_root[key] = true;
            }
            continue;
          }
          if (section == "agent" && agent_vals.count(key)) {
            if (!wrote_agent[key]) {
              lines.push_back(key + " = " + agent_vals[key]);
              wrote_agent[key] = true;
            }
            continue;
          }
          if (section == "agent" &&
              (key == "acp_custom_command" || key == "acp_custom_args" || key == "endpoint")) {
            continue;
          }
        }
      }
      lines.push_back(line);
    }
  } else {
    lines.push_back("# Qi configuration");
  }

  flush_missing_root();
  if (!saw_agent_section) {
    lines.push_back("");
    lines.push_back("[agent]");
  }
  flush_missing_agent();

  std::ostringstream out;
  for (const auto& l : lines) out << l << "\n";
  return WriteFileAtomicPrivate(path, out.str());
}

const Config& CurrentConfig() {
  if (!g_config_loaded) {
    g_config = LoadConfig();
    g_config_loaded = true;
  }
  return g_config;
}

void UpdateConfig(const Config& cfg) {
  g_config = SanitizeConfig(cfg);
  g_config_loaded = true;
  SaveConfig(g_config);
}

std::string Config::ToJson() const {
  std::ostringstream o;
  o << "{"
    << "\"search\":\"" << JsonEscape(search) << "\","
    << "\"sidebar_pinned\":" << (sidebar_pinned ? "true" : "false") << ","
    << "\"sidebar_mode\":\"" << JsonEscape(sidebar_mode) << "\","
    << "\"sidebar_width\":" << sidebar_width << ","
    << "\"peek_enabled\":" << (peek_enabled ? "true" : "false") << ","
    << "\"peek_external_from_pinned\":" << (peek_external_from_pinned ? "true" : "false") << ","
    << "\"link_preview_cards\":" << (link_preview_cards ? "true" : "false") << ","
    << "\"archive_after_hours\":" << archive_after_hours << ","
    << "\"blocker_enabled\":" << (blocker_enabled ? "true" : "false") << ","
    << "\"show_sidebar_extensions\":" << (show_sidebar_extensions ? "true" : "false") << ","
    << "\"agent_acp_harness\":\"" << JsonEscape(agent_acp_harness) << "\","
    << "\"agent_acp_model\":\"" << JsonEscape(agent_acp_model) << "\","
    << "\"agent_acp_effort\":\"" << JsonEscape(agent_acp_effort) << "\","
    << "\"agent_acp_custom_command\":\"" << JsonEscape(agent_acp_custom_command) << "\","
    << "\"agent_acp_custom_args\":\"" << JsonEscape(agent_acp_custom_args) << "\","
    << "\"agent_endpoint\":\"" << JsonEscape(agent_endpoint) << "\","
    << "\"agent_model\":\"" << JsonEscape(agent_model) << "\","
    << "\"agent_api_key_env\":\"" << JsonEscape(agent_api_key_env) << "\","
    << "\"agent_max_page_chars\":" << agent_max_page_chars << ","
    << "\"agent_has_key\":" << (HasAgentApiKey(*this) ? "true" : "false")
    << "}";
  return o.str();
}

std::string UrlEncode(const std::string& s) {
  std::ostringstream out;
  for (unsigned char c : s) {
    if (IsAsciiAlnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
      out << static_cast<char>(c);
    } else if (c == ' ') {
      out << '+';
    } else {
      char buf[4];
      std::snprintf(buf, sizeof(buf), "%%%02X", c);
      out << buf;
    }
  }
  return out.str();
}

bool LooksLikeUrl(const std::string& input) {
  if (HasControlOrInvisibleUnicode(input)) return false;
  std::string s = TrimAsciiSpaces(input);
  if (s.empty() || HasAnyWhitespace(s)) return false;
  return TryNormalizeAllowedUrl(s, false, nullptr);
}

std::string NormalizeInputToUrl(const std::string& raw, const Config& cfg) {
  auto make_search = [&](const std::string& q) {
    std::string tmpl;
    if (!NormalizeSearchTemplateUrl(cfg.search, &tmpl)) {
      tmpl = kDefaultSearchTemplate;
    }
    std::string enc = UrlEncode(q);
    auto at = tmpl.find("{}");
    if (at == std::string::npos) return tmpl + enc;
    tmpl.replace(at, 2, enc);
    return tmpl;
  };

  if (HasControlChars(raw)) {
    std::string cleaned = raw;
    for (char& c : cleaned) {
      unsigned char uc = static_cast<unsigned char>(c);
      if (uc < 0x20 || uc == 0x7f) c = ' ';
    }
    cleaned = TrimAsciiSpaces(cleaned);
    if (cleaned.empty()) return "qi://ui/newtab.html";
    return make_search(cleaned);
  }

  std::string s = TrimAsciiSpaces(raw);
  if (s.empty()) return "qi://ui/newtab.html";

  if (HasControlOrInvisibleUnicode(s)) {
    return make_search(s);
  }

  if (s[0] == '/') {
    if ((s.size() >= 2 && (s[1] == '/' || s[1] == '\\')) || s.find('\\') != std::string::npos) {
      return make_search(s);
    }
    return "file://" + s;
  }

  std::string normalized;
  if (TryNormalizeAllowedUrl(s, true, &normalized)) {
    return normalized;
  }
  return make_search(s);
}

std::string ResolveAgentApiKey(const Config& cfg) {
  std::vector<std::string> vars;
  if (!cfg.agent_api_key_env.empty() && IsValidEnvVarName(cfg.agent_api_key_env)) {
    vars.push_back(cfg.agent_api_key_env);
  }
  vars.push_back("QI_AGENT_API_KEY");
  vars.push_back("OMAWEB_AGENT_API_KEY");
  vars.push_back("OPENAI_API_KEY");
  vars.push_back("XAI_API_KEY");
  for (const auto& name : vars) {
    const char* v = std::getenv(name.c_str());
    if (v && *v) {
      std::string t = Trim(v);
      if (!t.empty()) return t;
    }
  }
  if (!cfg.agent_api_key_command.empty()) {
    FILE* p = popen(cfg.agent_api_key_command.c_str(), "re");
    if (p) {
      static constexpr size_t kMaxApiKeyOutputBytes = 4096;
      char buf[512];
      std::string out;
      while (out.size() < kMaxApiKeyOutputBytes && fgets(buf, sizeof(buf), p)) {
        size_t len = std::strlen(buf);
        size_t take = std::min(len, kMaxApiKeyOutputBytes - out.size());
        out.append(buf, take);
      }
      pclose(p);
      out = Trim(out);
      if (!out.empty() && !HasControlChars(out)) return out;
    }
  }
  return "";
}

bool HasAgentApiKey(const Config& cfg) {
  std::string ep;
  if (!NormalizeAgentEndpointUrl(cfg.agent_endpoint, &ep)) return false;
  std::string host = Blocker::ExtractHost(ep);
  if (host == "localhost" || host == "127.0.0.1" || host == "[::1]") {
    return true;  // local Ollama / llama.cpp needs no key
  }
  return !ResolveAgentApiKey(cfg).empty();
}

}  // namespace qi
