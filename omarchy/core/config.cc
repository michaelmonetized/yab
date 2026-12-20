// Comment-preserving TOML configuration for Qi (~/.config/qi/config.toml).
#include "config.h"
#include "blocker.h"
#include "paths.h"
#include "theme.h"

#include <arpa/inet.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

namespace qi {
namespace {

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

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string Trim(std::string s) {
  auto ok = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), ok));
  s.erase(std::find_if(s.rbegin(), s.rend(), ok).base(), s.end());
  return s;
}

int HexDigit(char c) {
  if (c >= '0' && c <= '9') return c - '0';
  if (c >= 'a' && c <= 'f') return 10 + (c - 'a');
  if (c >= 'A' && c <= 'F') return 10 + (c - 'A');
  return -1;
}

void AppendUtf8(std::string* out, uint32_t cp) {
  if (cp == 0 || cp > 0x10FFFF || (cp >= 0xD800 && cp <= 0xDFFF)) return;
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
  if (v.empty()) return fb;
  errno = 0;
  char* end = nullptr;
  long n = std::strtol(v.c_str(), &end, 10);
  if (errno == ERANGE || end == v.c_str() || *end != '\0') return fb;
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
  if (scheme.empty() || !std::isalpha(static_cast<unsigned char>(scheme[0]))) return false;
  for (size_t i = 1; i < scheme.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(scheme[i]);
    if (!std::isalnum(c) && c != '+' && c != '-' && c != '.') return false;
  }
  return true;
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

bool IsValidDomainLabel(const std::string& label) {
  if (label.empty() || label.size() > 63) return false;
  if (label.front() == '-' || label.back() == '-') return false;
  for (unsigned char c : label) {
    if (!std::isalnum(c) && c != '-') return false;
  }
  return true;
}

bool IsValidBareTld(const std::string& label) {
  if (label.size() >= 2) {
    bool all_alpha = true;
    for (unsigned char c : label) {
      if (!std::isalpha(c)) {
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
  if (auth.empty() || HasControlChars(auth) || HasAnyWhitespace(auth)) return false;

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
    bool all_digits = std::all_of(labels[0].begin(), labels[0].end(),
                                  [](unsigned char c) { return std::isdigit(c); });
    return !all_digits;
  }

  if (!allow_single_label) {
    return IsValidBareTld(labels.back());
  }
  // Explicit http(s):// multi-label domain: reject all-numeric final label (non-IPv4 obfuscation).
  bool final_digits = std::all_of(labels.back().begin(), labels.back().end(),
                                  [](unsigned char c) { return std::isdigit(c); });
  return !final_digits;
}

bool LooksLikeBareHostPort(const std::string& s, size_t colon) {
  if (colon + 1 >= s.size()) return false;
  if (!std::isdigit(static_cast<unsigned char>(s[colon + 1]))) return false;
  size_t auth_end = s.find_first_of("/?#\\");
  std::string auth = s.substr(0, auth_end);
  bool loopback = false;
  return ValidateAuthority(auth, false, false, &loopback);
}

bool IsValidInternalAuthority(const std::string& auth) {
  if (auth.empty() || auth.find('@') != std::string::npos) return false;
  for (unsigned char c : auth) {
    if (!std::isalnum(c) && c != '.' && c != '-' && c != '_') return false;
  }
  return true;
}

bool TryNormalizeAllowedUrl(const std::string& s, bool allow_file_spaces, std::string* out_url) {
  if (s.empty() || HasControlChars(s)) return false;

  // Inspect whether s begins with a scheme prefix before any authority/path delimiter.
  size_t first_delim = s.find_first_of(":/?#\\");
  if (first_delim != std::string::npos && s[first_delim] == ':') {
    std::string prefix = s.substr(0, first_delim);
    if (IsValidSchemeName(prefix) && !LooksLikeBareHostPort(s, first_delim)) {
      std::string scheme = Lower(prefix);
      std::string after_colon = s.substr(first_delim + 1);

      if (scheme == "http" || scheme == "https") {
        if (HasAnyWhitespace(s)) return false;
        if (after_colon.rfind("//", 0) != 0) return false;
        std::string rest = after_colon.substr(2);
        size_t auth_end = rest.find_first_of("/?#\\");
        std::string auth = rest.substr(0, auth_end);
        if (!ValidateAuthority(auth, true, true, nullptr)) return false;
        if (out_url) *out_url = scheme + "://" + rest;
        return true;
      }

      if (scheme == "chrome" || scheme == "qi") {
        if (HasAnyWhitespace(s)) return false;
        if (after_colon.rfind("//", 0) != 0) return false;
        std::string rest = after_colon.substr(2);
        size_t auth_end = rest.find_first_of("/?#\\");
        std::string auth = rest.substr(0, auth_end);
        if (!IsValidInternalAuthority(auth)) return false;
        if (out_url) *out_url = scheme + "://" + rest;
        return true;
      }

      if (scheme == "about") {
        if (HasAnyWhitespace(s)) return false;
        if (after_colon.empty() || after_colon.rfind("//", 0) == 0) return false;
        for (unsigned char c : after_colon) {
          if (!std::isalnum(c) && c != '.' && c != '-' && c != '_') return false;
        }
        if (out_url) *out_url = "about:" + after_colon;
        return true;
      }

      if (scheme == "file") {
        if (!allow_file_spaces && HasAnyWhitespace(s)) return false;
        if (after_colon.rfind("//", 0) != 0) return false;
        std::string rest = after_colon.substr(2);
        if (rest.empty()) return false;
        if (rest[0] == '/') {
          // Allow file:///... (reject file:////... and file:///\...).
          if (rest.size() >= 2 && (rest[1] == '/' || rest[1] == '\\')) return false;
          if (out_url) *out_url = "file://" + rest;
          return true;
        }
        if (rest.size() >= 10 && Lower(rest.substr(0, 9)) == "localhost" && rest[9] == '/') {
          // Reject file://localhost//... and file://localhost/\...
          if (rest.size() >= 11 && (rest[10] == '/' || rest[10] == '\\')) return false;
          if (out_url) *out_url = "file://localhost" + rest.substr(9);
          return true;
        }
        return false;
      }

      // Default-deny all other schemes (javascript:, vbscript:, data:, blob:, smb:, etc.).
      return false;
    }
  }

  // Scheme-less bare host/IP/IPv6 input.
  if (HasAnyWhitespace(s)) return false;
  size_t auth_end = s.find_first_of("/?#\\");
  std::string auth = s.substr(0, auth_end);
  bool loopback = false;
  if (!ValidateAuthority(auth, false, false, &loopback)) return false;
  if (out_url) *out_url = (loopback ? "http://" : "https://") + s;
  return true;
}

Config g_config;
bool g_config_loaded = false;

}  // namespace

std::string ConfigFilePath() {
  const char* xdg = std::getenv("XDG_CONFIG_HOME");
  if (xdg && *xdg) return std::string(xdg) + "/qi/config.toml";
  const char* home = std::getenv("HOME");
  return std::string(home && *home ? home : "/tmp") + "/.config/qi/config.toml";
}

Config LoadConfig(const std::string& custom_path) {
  Config cfg;
  std::string path = custom_path.empty() ? ConfigFilePath() : custom_path;
  std::ifstream in(path);
  if (!in) return cfg;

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
      if (!u.empty()) cfg.search = u;
    } else if (full == "sidebar_pinned" || full == "pin_sidebar") {
      cfg.sidebar_pinned = ParseBool(val, cfg.sidebar_pinned);
    } else if (full == "sidebar_mode" || full == "sidebar") {
      std::string m = Unquote(val);
      if (m == "full" || m == "icons" || m == "hidden") cfg.sidebar_mode = m;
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
      cfg.agent_acp_harness = Unquote(val);
    } else if (full == "agent.acp_model") {
      cfg.agent_acp_model = Unquote(val);
    } else if (full == "agent.acp_effort") {
      cfg.agent_acp_effort = Unquote(val);
    } else if (full == "agent.acp_custom_command") {
      cfg.agent_acp_custom_command = Unquote(val);
    } else if (full == "agent.acp_custom_args") {
      cfg.agent_acp_custom_args = Unquote(val);
    } else if (full == "agent.endpoint") {
      std::string u = Unquote(val);
      if (!u.empty()) cfg.agent_endpoint = u;
    } else if (full == "agent.model") {
      std::string m = Unquote(val);
      if (!m.empty()) cfg.agent_model = m;
    } else if (full == "agent.api_key_env") {
      cfg.agent_api_key_env = Unquote(val);
    } else if (full == "agent.api_key_command") {
      cfg.agent_api_key_command = Unquote(val);
    } else if (full == "agent.max_page_chars") {
      cfg.agent_max_page_chars = ParseInt(val, cfg.agent_max_page_chars, 1000, 100000);
    }
  }
  return cfg;
}

bool SaveConfig(const Config& cfg, const std::string& custom_path) {
  std::string path = custom_path.empty() ? ConfigFilePath() : custom_path;

  // Refuse symlinked target or parent BEFORE reading existing contents.
  std::string existing;
  bool existed = false;
  if (!ReadRegularFileNoFollow(path, &existing, &existed)) return false;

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
      {"max_page_chars", std::to_string(cfg.agent_max_page_chars)},
  };
  if (!cfg.agent_acp_custom_command.empty()) {
    agent_vals["acp_custom_command"] = QuoteToml(cfg.agent_acp_custom_command);
  }
  if (!cfg.agent_acp_custom_args.empty()) {
    agent_vals["acp_custom_args"] = QuoteToml(cfg.agent_acp_custom_args);
  }
  if (!cfg.agent_endpoint.empty()) {
    agent_vals["endpoint"] = QuoteToml(cfg.agent_endpoint);
  }
  if (!cfg.agent_model.empty()) {
    agent_vals["model"] = QuoteToml(cfg.agent_model);
  }
  if (!cfg.agent_api_key_env.empty()) {
    agent_vals["api_key_env"] = QuoteToml(cfg.agent_api_key_env);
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
            lines.push_back(key + " = " + root_vals[key]);
            wrote_root[key] = true;
            continue;
          }
          if (section == "agent" && agent_vals.count(key)) {
            lines.push_back(key + " = " + agent_vals[key]);
            wrote_agent[key] = true;
            continue;
          }
          if (section == "agent" &&
              (key == "acp_custom_command" || key == "acp_custom_args")) {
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
  g_config = cfg;
  g_config_loaded = true;
  SaveConfig(cfg);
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
    if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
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
  std::string s = Trim(input);
  if (s.empty() || HasControlChars(s) || HasAnyWhitespace(s)) return false;
  return TryNormalizeAllowedUrl(s, false, nullptr);
}

std::string NormalizeInputToUrl(const std::string& raw, const Config& cfg) {
  std::string s = Trim(raw);
  if (s.empty()) return "qi://ui/newtab.html";

  auto make_search = [&](const std::string& q) {
    std::string tmpl = cfg.search.empty() ? "https://duckduckgo.com/?q={}" : cfg.search;
    std::string enc = UrlEncode(q);
    auto at = tmpl.find("{}");
    if (at == std::string::npos) return tmpl + enc;
    tmpl.replace(at, 2, enc);
    return tmpl;
  };

  if (HasControlChars(s)) {
    for (char& c : s) {
      unsigned char uc = static_cast<unsigned char>(c);
      if (uc < 0x20 || uc == 0x7f) c = ' ';
    }
    s = Trim(std::move(s));
    if (s.empty()) return "qi://ui/newtab.html";
    return make_search(s);
  }

  if (s[0] == '/') {
    if (s.size() >= 2 && (s[1] == '/' || s[1] == '\\')) {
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
  if (!cfg.agent_api_key_env.empty()) vars.push_back(cfg.agent_api_key_env);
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
    FILE* p = popen(cfg.agent_api_key_command.c_str(), "r");
    if (p) {
      char buf[512];
      std::string out;
      while (fgets(buf, sizeof(buf), p)) out += buf;
      pclose(p);
      out = Trim(out);
      if (!out.empty()) return out;
    }
  }
  return "";
}

bool HasAgentApiKey(const Config& cfg) {
  std::string host = Blocker::ExtractHost(cfg.agent_endpoint);
  if (host == "localhost" || host == "127.0.0.1" || host == "[::1]") {
    return true;  // local Ollama / llama.cpp needs no key
  }
  return !ResolveAgentApiKey(cfg).empty();
}

}  // namespace qi
