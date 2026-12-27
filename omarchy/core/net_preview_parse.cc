// Pure CEF-free HTML metadata parsing, SSRF-safe URL validation, and non-ACP Agent HTTP
// payload/SSE/concurrency helpers.
#include "net_preview_parse.h"
#include "blocker.h"
#include "config.h"
#include "mini_json.h"
#include "theme.h"

#include <arpa/inet.h>
#include <netinet/in.h>

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <utility>
#include <vector>

namespace qi {
namespace {

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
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
    if (std::isspace(c)) return true;
  }
  return false;
}

bool IsValidPort(const std::string& port, bool allow_empty) {
  if (port.empty()) return allow_empty;
  if (port.size() > 5) return false;
  unsigned int val = 0;
  for (unsigned char c : port) {
    if (!std::isdigit(c)) return false;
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
      if (!std::isdigit(c)) return false;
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

bool IsUnsafeIpv4(uint32_t ip) {
  const uint32_t first = ip >> 24;
  if (first == 0) return true;                               // 0.0.0.0/8 unspecified
  if (first == 10) return true;                              // 10.0.0.0/8 RFC 1918
  if ((ip & 0xFFC00000u) == 0x64400000u) return true;        // 100.64.0.0/10 CGNAT / Tailscale
  if (first == 127) return true;                             // 127.0.0.0/8 loopback
  if ((ip >> 16) == 0xA9FEu) return true;                    // 169.254.0.0/16 link-local / IMDS
  if ((ip & 0xFFF00000u) == 0xAC100000u) return true;        // 172.16.0.0/12 RFC 1918
  if ((ip >> 16) == 0xC0A8u) return true;                    // 192.168.0.0/16 RFC 1918
  if (first >= 224) return true;                             // 224.0.0.0/4 multicast + 240.0.0.0/4 reserved
  return false;
}

bool IsUnsafeIpv6(const struct in6_addr& addr6) {
  const unsigned char* b = addr6.s6_addr;
  auto bytes_zero = [&](int from, int to) {
    for (int i = from; i < to; ++i) {
      if (b[i] != 0) return false;
    }
    return true;
  };
  auto tail_ipv4 = [&]() -> uint32_t {
    return (static_cast<uint32_t>(b[12]) << 24) |
           (static_cast<uint32_t>(b[13]) << 16) |
           (static_cast<uint32_t>(b[14]) << 8) |
           static_cast<uint32_t>(b[15]);
  };

  // ::/96 covers unspecified ::, loopback ::1, and deprecated IPv4-compatible ::w.x.y.z
  if (bytes_zero(0, 12)) return true;
  // IPv4-mapped ::ffff:0:0/96
  if (bytes_zero(0, 10) && b[10] == 0xff && b[11] == 0xff) {
    return IsUnsafeIpv4(tail_ipv4());
  }
  // IPv4-translated ::ffff:0:0:0/96
  if (bytes_zero(0, 8) && b[8] == 0xff && b[9] == 0xff && b[10] == 0 && b[11] == 0) {
    return true;
  }
  // NAT64 well-known prefix 64:ff9b::/96 and local-use 64:ff9b:1::/48
  if (b[0] == 0x00 && b[1] == 0x64 && b[2] == 0xff && b[3] == 0x9b) {
    if (bytes_zero(4, 12)) return true;
    if (b[4] == 0x00 && b[5] == 0x01) return true;
  }
  // ULA fc00::/7 (includes AWS IMDSv2 [fd00:ec2::254])
  if ((b[0] & 0xfe) == 0xfc) return true;
  // Link-local fe80::/10 and deprecated site-local fec0::/10
  if (b[0] == 0xfe && (b[1] & 0x80) == 0x80) return true;
  // Multicast ff00::/8
  if (b[0] == 0xff) return true;
  return false;
}

bool IsValidDomainLabel(const std::string& label) {
  if (label.empty() || label.size() > 63) return false;
  if (label.front() == '-' || label.back() == '-') return false;
  for (unsigned char c : label) {
    if (!std::isalnum(c) && c != '-') return false;
  }
  return true;
}

bool LooksNumericOrHexLabel(const std::string& label) {
  if (label.empty()) return false;
  bool all_dec = std::all_of(label.begin(), label.end(),
                             [](unsigned char c) { return std::isdigit(c); });
  if (all_dec) return true;
  if (label.size() > 2 && label[0] == '0' && (label[1] == 'x' || label[1] == 'X')) {
    return std::all_of(label.begin() + 2, label.end(),
                       [](unsigned char c) { return std::isxdigit(c); });
  }
  return false;
}

void AppendSafeUtf8Codepoint(std::string* out, uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
  if (cp < 0x20 || cp == 0x7F || (cp >= 0x80 && cp <= 0x9F)) {
    if (cp == '\t' || cp == '\n' || cp == '\r') out->push_back(' ');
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

bool DecodeSingleEntity(const std::string& ent, std::string* out) {
  if (ent.empty()) return false;
  if (ent[0] == '#') {
    uint32_t cp = 0;
    if (ent.size() >= 2 && (ent[1] == 'x' || ent[1] == 'X')) {
      if (ent.size() < 3 || ent.size() > 9) return false;
      for (size_t i = 2; i < ent.size(); ++i) {
        char c = ent[i];
        uint32_t d = 0;
        if (c >= '0' && c <= '9') d = static_cast<uint32_t>(c - '0');
        else if (c >= 'a' && c <= 'f') d = 10u + static_cast<uint32_t>(c - 'a');
        else if (c >= 'A' && c <= 'F') d = 10u + static_cast<uint32_t>(c - 'A');
        else return false;
        if (cp > 0x10FFFFu / 16u) return true;  // consumed, drop out-of-range
        cp = (cp << 4) | d;
      }
    } else {
      if (ent.size() < 2 || ent.size() > 10) return false;
      for (size_t i = 1; i < ent.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(ent[i]);
        if (!std::isdigit(c)) return false;
        uint32_t d = static_cast<uint32_t>(c - '0');
        if (cp > (0x10FFFFu - d) / 10u) return true;  // consumed, drop out-of-range
        cp = cp * 10u + d;
      }
    }
    AppendSafeUtf8Codepoint(out, cp);
    return true;
  }

  std::string lo = Lower(ent);
  static const std::pair<const char*, const char*> kNamed[] = {
      {"amp", "&"},   {"lt", "<"},     {"gt", ">"},     {"quot", "\""},
      {"apos", "'"},  {"nbsp", " "},   {"mdash", "-"},  {"ndash", "-"},
      {"hellip", "..."}, {"lsquo", "'"}, {"rsquo", "'"}, {"ldquo", "\""},
      {"rdquo", "\""},
  };
  for (const auto& [name, val] : kNamed) {
    if (lo == name) {
      *out += val;
      return true;
    }
  }
  return false;
}

// Sequential HTML attribute tokenizer for a single <meta ...> tag.
// Never matches "name=" inside a content="..." attribute value.
void ParseTagAttributes(const std::string& tag,
                        std::string* out_property,
                        std::string* out_name,
                        std::string* out_content) {
  size_t i = 0;
  // Skip opening '<' and tag name
  if (i < tag.size() && tag[i] == '<') ++i;
  while (i < tag.size() && !std::isspace(static_cast<unsigned char>(tag[i])) &&
         tag[i] != '>' && tag[i] != '/') {
    ++i;
  }

  while (i < tag.size()) {
    while (i < tag.size() &&
           (std::isspace(static_cast<unsigned char>(tag[i])) || tag[i] == '/')) {
      ++i;
    }
    if (i >= tag.size() || tag[i] == '>') break;

    size_t name_start = i;
    while (i < tag.size() && !std::isspace(static_cast<unsigned char>(tag[i])) &&
           tag[i] != '=' && tag[i] != '>' && tag[i] != '/') {
      ++i;
    }
    std::string attr_name = Lower(tag.substr(name_start, i - name_start));

    while (i < tag.size() && std::isspace(static_cast<unsigned char>(tag[i]))) ++i;
    std::string attr_val;
    if (i < tag.size() && tag[i] == '=') {
      ++i;
      while (i < tag.size() && std::isspace(static_cast<unsigned char>(tag[i]))) ++i;
      if (i < tag.size() && (tag[i] == '"' || tag[i] == '\'')) {
        char q = tag[i++];
        size_t vs = i;
        while (i < tag.size() && tag[i] != q) ++i;
        attr_val = DecodeHtmlEntities(tag.substr(vs, i - vs));
        if (i < tag.size() && tag[i] == q) ++i;
      } else {
        size_t vs = i;
        while (i < tag.size() && !std::isspace(static_cast<unsigned char>(tag[i])) &&
               tag[i] != '>') {
          ++i;
        }
        attr_val = DecodeHtmlEntities(tag.substr(vs, i - vs));
      }
    }

    if (attr_name == "property" && out_property->empty()) {
      *out_property = Lower(std::move(attr_val));
    } else if (attr_name == "name" && out_name->empty()) {
      *out_name = Lower(std::move(attr_val));
    } else if (attr_name == "content" && out_content->empty()) {
      *out_content = std::move(attr_val);
    }
  }
}

size_t FindTagEndQuoteAware(const std::string& html, size_t start, size_t max_scan) {
  size_t limit = std::min(html.size(), start + max_scan);
  char quote = 0;
  for (size_t i = start; i < limit; ++i) {
    char c = html[i];
    if (quote) {
      if (c == quote) quote = 0;
    } else {
      if (c == '"' || c == '\'') quote = c;
      else if (c == '>') return i;
    }
  }
  return std::string::npos;
}

bool IsTagBoundary(const std::string& s, size_t pos_after_name) {
  if (pos_after_name >= s.size()) return false;
  unsigned char c = static_cast<unsigned char>(s[pos_after_name]);
  return std::isspace(c) || c == '>' || c == '/';
}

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

bool IsSafeLinkPreviewUrl(const std::string& url) {
  if (url.size() < 8 || url.size() > 4096) return false;
  if (HasControlChars(url) || HasAnyWhitespace(url)) return false;
  if (url.find('\\') != std::string::npos) return false;

  auto scheme_end = url.find("://");
  if (scheme_end != 4 && scheme_end != 5) return false;
  std::string scheme = Lower(url.substr(0, scheme_end));
  if (scheme != "http" && scheme != "https") return false;

  size_t start = scheme_end + 3;
  size_t auth_end = url.find_first_of("/?#", start);
  std::string auth = url.substr(start, auth_end == std::string::npos ? std::string::npos : auth_end - start);
  if (auth.empty()) return false;
  // Reject userinfo strictly inside authority (allows https://youtube.com/@channel).
  if (auth.find('@') != std::string::npos) return false;

  if (auth.front() == '[') {
    auto close = auth.find(']');
    if (close == std::string::npos || close <= 1) return false;
    std::string inner = auth.substr(1, close - 1);
    std::string rest = auth.substr(close + 1);
    if (!rest.empty()) {
      if (rest[0] != ':' || !IsValidPort(rest.substr(1), true)) return false;
    }
    if (inner.find('%') != std::string::npos) return false;
    struct in6_addr addr6 {};
    if (::inet_pton(AF_INET6, inner.c_str(), &addr6) != 1) return false;
    return !IsUnsafeIpv6(addr6);
  }

  auto colon = auth.find(':');
  if (colon != std::string::npos) {
    if (auth.find(':', colon + 1) != std::string::npos) return false;
    if (!IsValidPort(auth.substr(colon + 1), true)) return false;
    auth.resize(colon);
  }
  if (auth.empty()) return false;

  std::string host = Lower(std::move(auth));
  if (host.back() == '.') host.pop_back();
  if (host.empty() || host.front() == '.' || host.back() == '.' ||
      host.find("..") != std::string::npos) {
    return false;
  }

  // Reject single-label hosts (blocks localhost, metadata, 2130706433, 0x7f000001).
  auto last_dot = host.rfind('.');
  if (last_dot == std::string::npos) return false;

  // Reject reserved local/internal/metadata suffixes.
  std::string last_label = host.substr(last_dot + 1);
  if (last_label == "localhost" || last_label == "local" || last_label == "internal" ||
      last_label == "localdomain") {
    return false;
  }
  auto has_suffix_or_exact = [&](const char* dom) -> bool {
    size_t dlen = std::strlen(dom);
    if (host.size() == dlen) return host == dom;
    return host.size() > dlen &&
           host.compare(host.size() - dlen, dlen, dom) == 0 &&
           host[host.size() - dlen - 1] == '.';
  };
  if (has_suffix_or_exact("metadata.goog") || has_suffix_or_exact("home.arpa")) {
    return false;
  }

  // Check IPv4 and WHATWG numeric/hex/octal IPv4 obfuscation forms.
  struct in_addr in4 {};
  bool parsed_aton = (::inet_aton(host.c_str(), &in4) != 0);
  if (parsed_aton || LooksNumericOrHexLabel(last_label)) {
    uint32_t strict_ip = 0;
    if (!ParseStrictIpv4(host, &strict_ip)) return false;
    return !IsUnsafeIpv4(strict_ip);
  }

  // Validate standard multi-label DNS hostnames.
  size_t pos = 0;
  while (pos <= host.size()) {
    size_t dot = host.find('.', pos);
    std::string lab = host.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
    if (!IsValidDomainLabel(lab)) return false;
    if (dot == std::string::npos) break;
    pos = dot + 1;
  }
  return true;
}

std::string ResolveRedirectUrl(const std::string& base_url, const std::string& location) {
  if (location.empty() || HasControlChars(location)) return "";
  // Trim leading/trailing spaces on Location header value.
  size_t b = 0;
  size_t e = location.size();
  while (b < e && location[b] == ' ') ++b;
  while (e > b && location[e - 1] == ' ') --e;
  if (b == e) return "";
  std::string loc = location.substr(b, e - b);
  if (HasAnyWhitespace(loc) || loc.find('\\') != std::string::npos) return "";

  auto base_scheme_end = base_url.find("://");
  if (base_scheme_end == std::string::npos) return "";
  std::string base_scheme = Lower(base_url.substr(0, base_scheme_end));
  if (base_scheme != "http" && base_scheme != "https") return "";

  // Absolute URL with scheme?
  size_t first_delim = loc.find_first_of(":/?#");
  if (first_delim != std::string::npos && loc[first_delim] == ':' && first_delim > 0) {
    bool valid_scheme = std::isalpha(static_cast<unsigned char>(loc[0])) != 0;
    for (size_t i = 1; valid_scheme && i < first_delim; ++i) {
      unsigned char c = static_cast<unsigned char>(loc[i]);
      if (!std::isalnum(c) && c != '+' && c != '-' && c != '.') valid_scheme = false;
    }
    if (valid_scheme) return loc;
  }

  // Protocol-relative //host/path
  if (loc.rfind("//", 0) == 0) {
    return base_scheme + ":" + loc;
  }

  // Extract origin from base_url
  size_t auth_start = base_scheme_end + 3;
  size_t path_start = base_url.find_first_of("/?#", auth_start);
  std::string origin = base_url.substr(0, path_start);

  if (loc[0] == '/') {
    return origin + loc;
  }
  if (loc[0] == '?') {
    size_t q_or_h = base_url.find_first_of("?#", auth_start);
    std::string without_q = base_url.substr(0, q_or_h);
    if (path_start == std::string::npos) without_q += "/";
    return without_q + loc;
  }
  if (loc[0] == '#') {
    size_t h = base_url.find('#', auth_start);
    return base_url.substr(0, h) + loc;
  }

  // Relative path against base directory
  std::string base_path = "/";
  if (path_start != std::string::npos && base_url[path_start] == '/') {
    size_t path_end = base_url.find_first_of("?#", path_start);
    base_path = base_url.substr(path_start, path_end == std::string::npos ? std::string::npos : path_end - path_start);
    auto last_slash = base_path.rfind('/');
    if (last_slash != std::string::npos) base_path.resize(last_slash + 1);
  }
  return origin + base_path + loc;
}

std::string DecodeHtmlEntities(const std::string& s) {
  std::string decoded;
  decoded.reserve(s.size());
  for (size_t i = 0; i < s.size();) {
    if (s[i] == '&') {
      size_t semi = s.find(';', i + 1);
      if (semi != std::string::npos && semi > i + 1 && semi - i <= 12) {
        std::string ent = s.substr(i + 1, semi - i - 1);
        if (DecodeSingleEntity(ent, &decoded)) {
          i = semi + 1;
          continue;
        }
      }
    }
    unsigned char uc = static_cast<unsigned char>(s[i]);
    if (uc < 0x20 || uc == 0x7f) {
      if (uc == '\t' || uc == '\n' || uc == '\r') decoded.push_back(' ');
    } else {
      decoded.push_back(s[i]);
    }
    ++i;
  }

  // Collapse ASCII whitespace
  std::string out;
  out.reserve(decoded.size());
  bool ws = false;
  for (unsigned char c : decoded) {
    if (std::isspace(c)) {
      if (!ws && !out.empty()) out.push_back(' ');
      ws = true;
    } else {
      out.push_back(static_cast<char>(c));
      ws = false;
    }
  }
  if (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string TruncateUtf8(const std::string& s, size_t max_bytes, const std::string& suffix) {
  if (s.size() <= max_bytes) return s;
  if (max_bytes == 0) return "";
  const bool use_suffix = !suffix.empty() && max_bytes >= suffix.size();
  const size_t limit = use_suffix ? (max_bytes - suffix.size()) : max_bytes;

  size_t pos = 0;
  size_t safe_end = 0;
  while (pos < s.size()) {
    unsigned char c = static_cast<unsigned char>(s[pos]);
    size_t seq_len = 1;
    if (c < 0x80) {
      seq_len = 1;
    } else if ((c & 0xE0) == 0xC0) {
      seq_len = 2;
    } else if ((c & 0xF0) == 0xE0) {
      seq_len = 3;
    } else if ((c & 0xF8) == 0xF0) {
      seq_len = 4;
    } else {
      // Stray continuation or invalid byte: stop before corrupt bytes if over limit, else skip safely.
      break;
    }
    if (pos + seq_len > s.size()) break;
    bool valid_cont = true;
    for (size_t k = 1; k < seq_len; ++k) {
      if ((static_cast<unsigned char>(s[pos + k]) & 0xC0) != 0x80) {
        valid_cont = false;
        break;
      }
    }
    if (!valid_cont) break;
    if (pos + seq_len > limit) break;
    pos += seq_len;
    safe_end = pos;
  }

  std::string out = s.substr(0, safe_end);
  if (use_suffix) out += suffix;
  return out;
}

LinkPreviewData ParseHtmlMetadata(const std::string& url, const std::string& html) {
  LinkPreviewData d;
  d.url = url;
  d.site_name = Blocker::ExtractHost(url);
  d.ok = true;

  std::string low = Lower(html);

  // <title ...>...</title> (verify tag boundary so <titlebar> does not match)
  size_t tpos = 0;
  while ((tpos = low.find("<title", tpos)) != std::string::npos) {
    if (!IsTagBoundary(low, tpos + 6)) {
      tpos += 6;
      continue;
    }
    auto gt = FindTagEndQuoteAware(html, tpos, 1024);
    auto te = (gt == std::string::npos) ? std::string::npos : low.find("</title>", gt + 1);
    if (gt != std::string::npos && te != std::string::npos && te > gt + 1) {
      d.title = DecodeHtmlEntities(html.substr(gt + 1, te - gt - 1));
    }
    break;
  }

  // <meta ...> tags
  size_t pos = 0;
  std::string og_title, og_desc, meta_desc, og_site, og_img;
  while ((pos = low.find("<meta", pos)) != std::string::npos) {
    if (!IsTagBoundary(low, pos + 5)) {
      pos += 5;
      continue;
    }
    size_t end = FindTagEndQuoteAware(html, pos, 8192);
    if (end == std::string::npos) break;
    std::string tag = html.substr(pos, end - pos + 1);
    std::string prop, name, content;
    ParseTagAttributes(tag, &prop, &name, &content);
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
  d.title = TruncateUtf8(d.title, 200);

  d.description = !og_desc.empty() ? og_desc : meta_desc;
  d.description = TruncateUtf8(d.description, 260);

  if (!og_site.empty()) d.site_name = og_site;
  d.site_name = TruncateUtf8(d.site_name, 120);

  if (!og_img.empty() && IsSafeLinkPreviewUrl(og_img)) {
    d.image = og_img;
  }
  return d;
}

namespace {

bool IsTokenChar(unsigned char c) {
  return std::isalnum(c) != 0 || c == '-' || c == '_' || c == '.' || c == '+' || c == '/' ||
         c == '=';
}

bool IsAsciiAlnumLocal(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9');
}

bool StartsWithCaseInsensitive(const std::string& s, size_t pos, const char* lit) {
  size_t n = std::strlen(lit);
  if (pos + n > s.size()) return false;
  for (size_t i = 0; i < n; ++i) {
    unsigned char a = static_cast<unsigned char>(s[pos + i]);
    unsigned char b = static_cast<unsigned char>(lit[i]);
    if (std::tolower(a) != std::tolower(b)) return false;
  }
  return true;
}

std::string NormalizeMimeType(const std::string& mime) {
  std::string m = Lower(mime);
  auto semi = m.find(';');
  if (semi != std::string::npos) m.resize(semi);
  size_t b = 0;
  size_t e = m.size();
  while (b < e && std::isspace(static_cast<unsigned char>(m[b]))) ++b;
  while (e > b && std::isspace(static_cast<unsigned char>(m[e - 1]))) --e;
  return m.substr(b, e - b);
}

void RedactHeaderValuesCaseInsensitive(std::string* text, const char* header_prefix) {
  if (!text || text->empty()) return;
  const size_t plen = std::strlen(header_prefix);
  size_t pos = 0;
  while (pos < text->size()) {
    if (StartsWithCaseInsensitive(*text, pos, header_prefix) &&
        (pos == 0 || !IsAsciiAlnumLocal(static_cast<unsigned char>((*text)[pos - 1])))) {
      size_t val_start = pos + plen;
      while (val_start < text->size() &&
             ((*text)[val_start] == ' ' || (*text)[val_start] == '\t')) {
        ++val_start;
      }
      size_t val_end = val_start;
      while (val_end < text->size()) {
        char c = (*text)[val_end];
        if (c == '\r' || c == '\n' || c == '"' || c == '\'' || c == ',' || c == '}' || c == ';') {
          break;
        }
        ++val_end;
      }
      if (val_end > val_start) {
        static constexpr const char kRedacted[] = "[REDACTED]";
        text->replace(val_start, val_end - val_start, kRedacted);
        pos = val_start + sizeof(kRedacted) - 1;
        continue;
      }
    }
    ++pos;
  }
}

void RedactSchemeTokensCaseInsensitive(std::string* text, const char* scheme_prefix) {
  if (!text || text->empty()) return;
  const size_t plen = std::strlen(scheme_prefix);
  size_t pos = 0;
  while (pos < text->size()) {
    if (StartsWithCaseInsensitive(*text, pos, scheme_prefix) &&
        (pos == 0 || !IsAsciiAlnumLocal(static_cast<unsigned char>((*text)[pos - 1])))) {
      size_t tok_start = pos + plen;
      while (tok_start < text->size() &&
             ((*text)[tok_start] == ' ' || (*text)[tok_start] == '\t')) {
        ++tok_start;
      }
      size_t tok_end = tok_start;
      while (tok_end < text->size() && IsTokenChar(static_cast<unsigned char>((*text)[tok_end]))) {
        ++tok_end;
      }
      if (tok_end > tok_start) {
        static constexpr const char kRedacted[] = "[REDACTED]";
        text->replace(tok_start, tok_end - tok_start, kRedacted);
        pos = tok_start + sizeof(kRedacted) - 1;
        continue;
      }
    }
    ++pos;
  }
}

void RedactPrefixedSecrets(std::string* text) {
  if (!text || text->empty()) return;
  static constexpr const char* kPrefixes[] = {
      "github_pat_",
      "sk-",
      "gsk_",
      "AIza",
      "ghp_",
      "hf_",
      "pplx-",
      "xai-",
  };
  size_t pos = 0;
  while (pos < text->size()) {
    bool matched = false;
    if (pos == 0 || !IsAsciiAlnumLocal(static_cast<unsigned char>((*text)[pos - 1]))) {
      for (const char* pfx : kPrefixes) {
        size_t plen = std::strlen(pfx);
        if (pos + plen < text->size() && text->compare(pos, plen, pfx) == 0) {
          size_t end = pos + plen;
          while (end < text->size() && IsTokenChar(static_cast<unsigned char>((*text)[end]))) {
            ++end;
          }
          if (end - (pos + plen) >= 8) {
            static constexpr const char kRedacted[] = "[REDACTED]";
            text->replace(pos, end - pos, kRedacted);
            pos += sizeof(kRedacted) - 1;
            matched = true;
            break;
          }
        }
      }
    }
    if (!matched) ++pos;
  }
}

}  // namespace

bool ValidateAgentSendRequest(const std::string& req_id,
                              const std::string& body_json,
                              std::string* error_out) {
  auto fail = [&](const std::string& msg) {
    if (error_out) *error_out = msg;
    return false;
  };
  if (!IsValidAcpIdentifier(req_id, kMaxAcpIdBytes)) {
    return fail("Invalid agent request identifier");
  }
  if (body_json.empty()) {
    return fail("Agent request payload is empty");
  }
  if (body_json.size() > kMaxAgentSendBodyBytes) {
    return fail("Agent request payload exceeds maximum size");
  }
  if (body_json.find('\0') != std::string::npos) {
    return fail("Agent request payload contains NUL byte");
  }

  JsonValue root;
  std::string parse_err;
  if (!ParseJson(body_json, &root, &parse_err) || !root.IsObject()) {
    return fail("Agent request payload must be a valid JSON object");
  }

  if (const JsonValue* model = root.Find("model")) {
    if (!model->IsString() || model->str_val.empty() ||
        model->str_val.size() > kMaxAcpModelIdBytes ||
        HasControlOrInvisibleUnicode(model->str_val)) {
      return fail("Invalid model field in agent request payload");
    }
    unsigned char first = static_cast<unsigned char>(model->str_val.front());
    unsigned char last = static_cast<unsigned char>(model->str_val.back());
    if (std::isspace(first) || std::isspace(last)) {
      return fail("Invalid model field in agent request payload");
    }
  }

  if (const JsonValue* messages = root.Find("messages")) {
    if (!messages->IsArray() || messages->arr_val.size() > kMaxAgentSendMessages) {
      return fail("Invalid or oversized messages array in agent request payload");
    }
    for (const auto& item : messages->arr_val) {
      if (!item.IsObject()) {
        return fail("Invalid message entry in agent request payload");
      }
    }
  }

  return true;
}

bool IsChromiumTlsError(int net_error) {
  if (net_error <= -200 && net_error >= -299) return true;  // ERR_CERT_*
  switch (net_error) {
    case -107:  // ERR_SSL_PROTOCOL_ERROR
    case -113:  // ERR_SSL_VERSION_OR_CIPHER_MISMATCH
    case -136:  // ERR_PROXY_CERTIFICATE_INVALID
    case -150:  // ERR_SSL_PINNED_KEY_NOT_IN_CERT_CHAIN
    case -156:  // ERR_SSL_SERVER_CERT_CHANGED
    case -167:  // ERR_SSL_SERVER_CERT_BAD_FORMAT
    case -180:  // ERR_TLS13_DOWNGRADE_DETECTED
    case -181:  // ERR_SSL_KEY_USAGE_INCOMPATIBLE
    case -184:  // ERR_ECH_FALLBACK_CERTIFICATE_INVALID
      return true;
    default:
      return false;
  }
}

std::string SanitizeAgentErrorMessage(const std::string& raw, const std::string& secret_key) {
  std::string text = raw;

  // Scrub secrets strictly BEFORE truncating so a secret straddling byte 512 never leaks its prefix.
  if (!secret_key.empty()) {
    static constexpr const char kRedacted[] = "[REDACTED]";
    size_t pos = 0;
    while ((pos = text.find(secret_key, pos)) != std::string::npos) {
      text.replace(pos, secret_key.size(), kRedacted);
      pos += sizeof(kRedacted) - 1;
    }
  }

  RedactHeaderValuesCaseInsensitive(&text, "authorization:");
  RedactHeaderValuesCaseInsensitive(&text, "x-api-key:");
  RedactSchemeTokensCaseInsensitive(&text, "bearer ");
  RedactSchemeTokensCaseInsensitive(&text, "basic ");
  RedactPrefixedSecrets(&text);

  // Strip control characters (< 0x20, 0x7f) and collapse whitespace.
  std::string clean;
  clean.reserve(std::min(text.size(), kMaxAgentErrorMsgBytes + 32));
  bool prev_ws = false;
  for (unsigned char c : text) {
    if (c == '\r' || c == '\n' || c == '\t' || c == ' ') {
      if (!prev_ws && !clean.empty()) clean.push_back(' ');
      prev_ws = true;
      continue;
    }
    if (c < 0x20 || c == 0x7f) continue;
    clean.push_back(static_cast<char>(c));
    prev_ws = false;
  }
  while (!clean.empty() && clean.back() == ' ') clean.pop_back();
  if (clean.empty()) return "Request failed";
  return TruncateUtf8(clean, kMaxAgentErrorMsgBytes);
}

void AgentSseStreamParser::Reset() {
  mode_ = Mode::Unknown;
  non_2xx_status_ = 0;
  line_buf_.clear();
  line_buf_.shrink_to_fit();
  raw_.clear();
  raw_.shrink_to_fit();
  error_buf_.clear();
  error_buf_.shrink_to_fit();
  total_bytes_ = 0;
  total_delta_bytes_ = 0;
  sse_events_ = 0;
  got_stream_ = false;
  saw_done_ = false;
}

AgentSseStreamParser::FeedResult AgentSseStreamParser::ProcessSseLine(
    std::string line,
    const std::function<void(const std::string&)>& on_delta,
    std::string* error_out) {
  if (!line.empty() && line.back() == '\r') line.pop_back();
  if (line.empty()) return FeedResult::Ok;
  // SSE comment keep-alives (e.g. ": OPENROUTER PROCESSING") do not count toward event cap.
  if (line.front() == ':') return FeedResult::Ok;
  if (line.rfind("data:", 0) != 0) return FeedResult::Ok;

  if (mode_ != Mode::Sse) {
    mode_ = Mode::Sse;
    raw_.clear();
    raw_.shrink_to_fit();
  }

  std::string payload = line.substr(5);
  size_t skip = 0;
  while (skip < payload.size() && payload[skip] == ' ') ++skip;
  if (skip > 0) payload.erase(0, skip);
  if (payload.empty()) return FeedResult::Ok;
  if (payload == "[DONE]") {
    saw_done_ = true;
    return FeedResult::Ok;
  }

  // Count ALL parsed data: JSON lines (including empty objects) to prevent CPU DoS.
  if (sse_events_ >= kMaxAgentSseEvents) {
    if (error_out) *error_out = "Agent stream exceeded maximum event count";
    return FeedResult::LimitExceeded;
  }
  ++sse_events_;

  JsonValue parsed;
  if (!ParseJson(payload, &parsed) || !parsed.IsObject()) return FeedResult::Ok;
  const JsonValue* choices = parsed.Find("choices");
  if (!choices || !choices->IsArray() || choices->arr_val.empty()) return FeedResult::Ok;
  const JsonValue& c0 = choices->arr_val[0];
  if (!c0.IsObject()) return FeedResult::Ok;
  const JsonValue* delta = c0.Find("delta");
  if (!delta || !delta->IsObject()) return FeedResult::Ok;
  const JsonValue* content = delta->Find("content");
  if (!content || !content->IsString() || content->str_val.empty()) return FeedResult::Ok;

  if (content->str_val.size() > kMaxAgentDeltaBytes - total_delta_bytes_) {
    if (error_out) *error_out = "Agent response exceeded maximum output size";
    return FeedResult::LimitExceeded;
  }
  total_delta_bytes_ += content->str_val.size();
  got_stream_ = true;
  if (on_delta) on_delta(content->str_val);
  return FeedResult::Ok;
}

AgentSseStreamParser::FeedResult AgentSseStreamParser::Feed(
    int http_status,
    const std::string& mime_type,
    const void* data,
    size_t len,
    const std::function<void(const std::string&)>& on_delta,
    std::string* error_out) {
  if (http_status >= 300 && http_status < 400) {
    non_2xx_status_ = http_status;
    if (error_out) *error_out = "Agent endpoint redirected; redirects are disabled";
    return FeedResult::RedirectRejected;
  }

  if (http_status < 200 || http_status >= 300) {
    if (http_status > 0) non_2xx_status_ = http_status;
    if (!data || len == 0) return FeedResult::Ok;
    if (error_buf_.size() < kMaxAgentErrorBodyBytes) {
      size_t rem = kMaxAgentErrorBodyBytes - error_buf_.size();
      size_t take = std::min(len, rem);
      error_buf_.append(static_cast<const char*>(data), take);
      if (len > rem || error_buf_.size() >= kMaxAgentErrorBodyBytes) {
        return FeedResult::ErrorBodyCapped;
      }
      return FeedResult::Ok;
    }
    return FeedResult::ErrorBodyCapped;
  }

  if (!data || len == 0) return FeedResult::Ok;

  if (len > kMaxAgentResponseBytes - total_bytes_) {
    if (error_out) *error_out = "Agent response exceeded maximum download size";
    return FeedResult::LimitExceeded;
  }
  total_bytes_ += len;

  if (mode_ == Mode::Unknown && !mime_type.empty()) {
    std::string m = NormalizeMimeType(mime_type);
    if (m == "text/event-stream") {
      mode_ = Mode::Sse;
      raw_.clear();
      raw_.shrink_to_fit();
    } else if (m == "application/json" ||
               (m.size() > 5 && m.compare(m.size() - 5, 5, "+json") == 0)) {
      mode_ = Mode::Json;
    }
  }

  const char* bytes = static_cast<const char*>(data);
  if (mode_ == Mode::Json) {
    raw_.append(bytes, len);
    return FeedResult::Ok;
  }

  if (mode_ == Mode::Unknown) {
    raw_.append(bytes, len);
  }

  if (saw_done_) return FeedResult::Ok;

  size_t pos = 0;
  while (pos < len) {
    if (saw_done_) break;
    const char* nl_ptr = static_cast<const char*>(std::memchr(bytes + pos, '\n', len - pos));
    if (!nl_ptr) {
      size_t rem = len - pos;
      if (rem > kMaxAgentSseLineBytes - line_buf_.size()) {
        if (error_out) *error_out = "Agent stream line exceeded maximum size";
        return FeedResult::LimitExceeded;
      }
      line_buf_.append(bytes + pos, rem);
      return FeedResult::Ok;
    }
    size_t seg = static_cast<size_t>(nl_ptr - (bytes + pos));
    if (seg > kMaxAgentSseLineBytes - line_buf_.size()) {
      if (error_out) *error_out = "Agent stream line exceeded maximum size";
      return FeedResult::LimitExceeded;
    }
    line_buf_.append(bytes + pos, seg);
    pos = static_cast<size_t>(nl_ptr - bytes) + 1;
    std::string line = std::move(line_buf_);
    line_buf_.clear();
    FeedResult r = ProcessSseLine(std::move(line), on_delta, error_out);
    if (r != FeedResult::Ok) return r;
  }
  return FeedResult::Ok;
}

bool AgentSseStreamParser::Finish(int http_status,
                                  int net_error,
                                  bool request_succeeded,
                                  const std::string& secret_key,
                                  const std::function<void(const std::string&)>& on_delta,
                                  std::string* error_out) {
  const int eff_status = (http_status != 0) ? http_status : non_2xx_status_;
  if (eff_status >= 300 && eff_status < 400) {
    if (error_out) *error_out = "Agent endpoint redirected; redirects are disabled";
    return false;
  }

  if (!request_succeeded || eff_status < 200 || eff_status >= 300) {
    if (eff_status == 0 && IsChromiumTlsError(net_error)) {
      if (error_out) *error_out = "TLS certificate verification failed";
      return false;
    }
    std::string msg = (eff_status > 0) ? ("HTTP " + std::to_string(eff_status))
                                       : "Agent network request failed";
    if (!error_buf_.empty()) {
      JsonValue parsed;
      if (ParseJson(error_buf_, &parsed) && parsed.IsObject()) {
        if (const JsonValue* err = parsed.Find("error")) {
          if (err->IsObject()) {
            std::string em = err->GetString("message");
            if (!em.empty()) msg = std::move(em);
          } else if (err->IsString() && !err->str_val.empty()) {
            msg = err->str_val;
          }
        }
      }
    }
    if (error_out) *error_out = SanitizeAgentErrorMessage(msg, secret_key);
    return false;
  }

  // Flush trailing unterminated SSE line at 2xx EOF.
  if (mode_ != Mode::Json && !saw_done_ && !line_buf_.empty()) {
    std::string tail = std::move(line_buf_);
    line_buf_.clear();
    FeedResult r = ProcessSseLine(std::move(tail), on_delta, error_out);
    if (r != FeedResult::Ok) return false;
  }

  // Non-streaming JSON fallback if server returned plain JSON completion.
  if (!got_stream_ && mode_ != Mode::Sse && !raw_.empty()) {
    JsonValue parsed;
    if (ParseJson(raw_, &parsed) && parsed.IsObject()) {
      const JsonValue* choices = parsed.Find("choices");
      if (choices && choices->IsArray() && !choices->arr_val.empty() &&
          choices->arr_val[0].IsObject()) {
        const JsonValue* msg = choices->arr_val[0].Find("message");
        if (msg && msg->IsObject()) {
          const JsonValue* content = msg->Find("content");
          if (content && content->IsString() && !content->str_val.empty()) {
            if (content->str_val.size() > kMaxAgentDeltaBytes - total_delta_bytes_) {
              if (error_out) *error_out = "Agent response exceeded maximum output size";
              return false;
            }
            total_delta_bytes_ += content->str_val.size();
            if (on_delta) on_delta(content->str_val);
          }
        }
      }
    }
  }
  return true;
}

AgentCompletionRegistry::AgentCompletionRegistry(size_t max_concurrent)
    : max_concurrent_(max_concurrent == 0 ? 1 : max_concurrent) {}

uint64_t AgentCompletionRegistry::TryRegister(uint64_t owner_id,
                                              const std::string& req_id,
                                              std::function<void()> cancel_fn,
                                              std::string* error_out) {
  if (owner_id == 0 || req_id.empty()) {
    if (error_out) *error_out = "Invalid agent request registration";
    return 0;
  }
  std::lock_guard<std::mutex> lock(mu_);
  for (const auto& e : entries_) {
    if (e.owner_id == owner_id && e.req_id == req_id) {
      if (error_out) *error_out = "Duplicate in-flight agent request identifier";
      return 0;
    }
  }
  if (entries_.size() >= max_concurrent_) {
    if (error_out) *error_out = "Too many concurrent agent requests in flight";
    return 0;
  }
  uint64_t tok = next_token_++;
  if (tok == 0) tok = next_token_++;
  entries_.push_back(Entry{tok, owner_id, req_id, std::move(cancel_fn)});
  return tok;
}

bool AgentCompletionRegistry::Unregister(uint64_t token) {
  if (token == 0) return false;
  std::lock_guard<std::mutex> lock(mu_);
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (it->token == token) {
      entries_.erase(it);
      return true;
    }
  }
  return false;
}

void AgentCompletionRegistry::CancelOwner(uint64_t owner_id) {
  std::vector<std::function<void()>> to_cancel;
  {
    std::lock_guard<std::mutex> lock(mu_);
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (it->owner_id == owner_id) {
        if (it->cancel_fn) to_cancel.push_back(std::move(it->cancel_fn));
        it = entries_.erase(it);
      } else {
        ++it;
      }
    }
  }
  for (auto& fn : to_cancel) {
    if (fn) fn();
  }
}

void AgentCompletionRegistry::CancelAll() {
  std::vector<std::function<void()>> to_cancel;
  {
    std::lock_guard<std::mutex> lock(mu_);
    to_cancel.reserve(entries_.size());
    for (auto& e : entries_) {
      if (e.cancel_fn) to_cancel.push_back(std::move(e.cancel_fn));
    }
    entries_.clear();
  }
  for (auto& fn : to_cancel) {
    if (fn) fn();
  }
}

size_t AgentCompletionRegistry::ActiveCount() const {
  std::lock_guard<std::mutex> lock(mu_);
  return entries_.size();
}

}  // namespace qi
