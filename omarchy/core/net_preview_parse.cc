// Pure CEF-free HTML metadata parsing and SSRF-safe URL validation for Link Preview Cards.
#include "net_preview_parse.h"
#include "blocker.h"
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

  // Reject reserved local/internal suffixes.
  std::string last_label = host.substr(last_dot + 1);
  if (last_label == "localhost" || last_label == "local" || last_label == "internal") {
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

}  // namespace qi
