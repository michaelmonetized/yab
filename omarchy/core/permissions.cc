#include "permissions.h"
#include "config.h"
#include "mini_json.h"
#include "paths.h"
#include "profile_compat.h"
#include "theme.h"

#include <arpa/inet.h>

#include <algorithm>
#include <cstdint>
#include <sstream>

namespace qi {
namespace {

bool IsAsciiSpace(unsigned char c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

bool IsAsciiDigit(unsigned char c) { return c >= '0' && c <= '9'; }

bool IsAsciiAlpha(unsigned char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

bool IsAsciiAlnum(unsigned char c) { return IsAsciiAlpha(c) || IsAsciiDigit(c); }

char AsciiLowerChar(unsigned char c) {
  if (c >= 'A' && c <= 'Z') return static_cast<char>(c - 'A' + 'a');
  return static_cast<char>(c);
}

std::string LowerStr(std::string s) {
  for (char& c : s) c = AsciiLowerChar(static_cast<unsigned char>(c));
  return s;
}

bool HasControlOrSpace(const std::string& s) {
  for (unsigned char c : s) {
    if (c <= 0x20 || c == 0x7F) return true;
  }
  return false;
}

bool ParseStrictIpv4Local(const std::string& host) {
  int parts = 0;
  size_t pos = 0;
  while (pos <= host.size()) {
    size_t dot = host.find('.', pos);
    std::string seg = host.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
    if (seg.empty() || seg.size() > 3) return false;
    if (seg.size() > 1 && seg[0] == '0') return false;
    unsigned int val = 0;
    for (unsigned char c : seg) {
      if (!IsAsciiDigit(c)) return false;
      val = val * 10u + static_cast<unsigned int>(c - '0');
    }
    if (val > 255u) return false;
    ++parts;
    if (dot == std::string::npos) break;
    pos = dot + 1;
  }
  return parts == 4;
}

bool IsValidDnsHostLocal(const std::string& host) {
  if (host.empty() || host.size() > 253) return false;
  if (host.front() == '.' || host.back() == '.' || host.find("..") != std::string::npos) {
    return false;
  }
  if (ParseStrictIpv4Local(host)) return true;
  // Reject non-canonical / hex / octal / shorthand IPv4 obfuscations (e.g. 0x7f000001, 127.1).
  struct in_addr in4 {};
  if (::inet_aton(host.c_str(), &in4) != 0) return false;

  size_t pos = 0;
  while (pos <= host.size()) {
    size_t dot = host.find('.', pos);
    std::string lab = host.substr(pos, dot == std::string::npos ? std::string::npos : dot - pos);
    if (lab.empty() || lab.size() > 63 || lab.front() == '-' || lab.back() == '-') return false;
    for (unsigned char ch : lab) {
      if (!IsAsciiAlnum(ch) && ch != '-') return false;
    }
    if (dot == std::string::npos) break;
    pos = dot + 1;
  }
  return true;
}

bool IsAllAsciiDigits(const std::string& s) {
  if (s.empty()) return false;
  for (unsigned char ch : s) {
    if (!IsAsciiDigit(ch)) return false;
  }
  return true;
}

}  // namespace

const char* PermTypeKey(PermType t) {
  switch (t) {
    case PermType::Camera: return "camera";
    case PermType::Microphone: return "microphone";
    case PermType::Notifications: return "notifications";
    case PermType::ScreenShare: return "screen_share";
  }
  return "camera";
}

bool ParsePermType(const std::string& s, PermType* out) {
  if (!out) return false;
  if (s == "camera") { *out = PermType::Camera; return true; }
  if (s == "microphone") { *out = PermType::Microphone; return true; }
  if (s == "notifications") { *out = PermType::Notifications; return true; }
  if (s == "screen_share") { *out = PermType::ScreenShare; return true; }
  return false;
}

const char* PermDecisionKey(PermDecision d) {
  switch (d) {
    case PermDecision::Ask: return "ask";
    case PermDecision::Allow: return "allow";
    case PermDecision::Block: return "block";
  }
  return "ask";
}

bool ParsePermDecision(const std::string& s, PermDecision* out) {
  if (!out) return false;
  if (s == "ask" || s == "default") { *out = PermDecision::Ask; return true; }
  if (s == "allow") { *out = PermDecision::Allow; return true; }
  if (s == "block") { *out = PermDecision::Block; return true; }
  return false;
}

std::string NormalizePermissionOrigin(const std::string& raw) {
  if (raw.empty() || raw.size() > kMaxWebUrlBytesLimit) return "";
  if (HasUnsafePathChars(raw)) return "";
  size_t b = 0;
  size_t e = raw.size();
  while (b < e && IsAsciiSpace(static_cast<unsigned char>(raw[b]))) ++b;
  while (e > b && IsAsciiSpace(static_cast<unsigned char>(raw[e - 1]))) --e;
  if (b >= e) return "";

  std::string s(raw.data() + b, e - b);

  auto sep = s.find("://");
  std::string scheme;
  std::string rest;
  if (sep == std::string::npos) {
    // Allow user typing bare host or host/path like "meet.google.com/abc?x=1" in Settings -> https://
    scheme = "https";
    rest = s;
  } else {
    scheme = LowerStr(s.substr(0, sep));
    if (scheme != "http" && scheme != "https") return "";
    rest = s.substr(sep + 3);
  }

  // Isolate the authority component before any '/', '?', or '#' so full URLs
  // (e.g. https://meet.google.com/abc-defg-hij?authuser=0 or https://medium.com/@x)
  // normalize cleanly to their origin.
  size_t cut = rest.find_first_of("/?#");
  if (cut != std::string::npos) {
    rest.resize(cut);
  }
  if (rest.empty() || rest.size() > 512 || HasControlOrSpace(rest) ||
      HasControlOrInvisibleUnicode(rest)) {
    return "";
  }
  // Reject wildcards, userinfo (@), backslashes, and commas in the authority.
  if (rest.find('*') != std::string::npos || rest.find('@') != std::string::npos ||
      rest.find('\\') != std::string::npos || rest.find(',') != std::string::npos) {
    return "";
  }
  if (sep == std::string::npos && rest.find(':') != std::string::npos && rest.front() != '[') {
    // Without "://", ensure ':' is a numeric port (like localhost:3000) and not another scheme (javascript:foo).
    auto c = rest.find(':');
    if (rest.find(':', c + 1) != std::string::npos) return "";
    std::string after = rest.substr(c + 1);
    if (!IsAllAsciiDigits(after)) return "";
  }

  std::string host;
  std::string port;
  if (rest.front() == '[') {
    auto close = rest.find(']');
    if (close == std::string::npos || close <= 1) return "";
    std::string inner = rest.substr(1, close - 1);
    if (inner.find('%') != std::string::npos) return "";
    struct in6_addr addr6 {};
    if (::inet_pton(AF_INET6, inner.c_str(), &addr6) != 1) return "";
    char norm6[INET6_ADDRSTRLEN] = {};
    if (!::inet_ntop(AF_INET6, &addr6, norm6, sizeof(norm6))) return "";
    host = "[" + LowerStr(norm6) + "]";
    if (close + 1 < rest.size()) {
      if (rest[close + 1] != ':') return "";
      port = rest.substr(close + 2);
      if (port.empty()) return "";  // Reject empty port after ':' (e.g. https://[::1]:)
    }
  } else {
    auto colon = rest.find(':');
    if (colon != std::string::npos) {
      if (rest.find(':', colon + 1) != std::string::npos) return "";
      host = LowerStr(rest.substr(0, colon));
      port = rest.substr(colon + 1);
      if (port.empty()) return "";  // Reject empty port after ':' (e.g. https://example.com:)
    } else {
      host = LowerStr(rest);
    }
    if (!IsValidDnsHostLocal(host)) return "";
  }

  if (!port.empty()) {
    if (port.size() > 5 || !IsAllAsciiDigits(port)) return "";
    unsigned int pnum = 0;
    for (unsigned char ch : port) {
      pnum = pnum * 10u + static_cast<unsigned int>(ch - '0');
    }
    if (pnum < 1u || pnum > 65535u) return "";
    if ((scheme == "https" && pnum == 443u) || (scheme == "http" && pnum == 80u)) {
      port.clear();
    } else {
      port = std::to_string(pnum);
    }
  }

  return scheme + "://" + host + (port.empty() ? "" : (":" + port));
}

std::vector<std::string> ExtractOriginsFromChromiumPreferencesJson(const std::string& prefs_json) {
  std::set<std::string> origins;
  JsonValue root;
  if (!ParseJson(prefs_json, &root) || !root.IsObject()) return {};
  const JsonValue* prof = root.Find("profile");
  if (!prof || !prof->IsObject()) return {};
  const JsonValue* cs = prof->Find("content_settings");
  if (!cs || !cs->IsObject()) return {};
  const JsonValue* exc = cs->Find("exceptions");
  if (!exc || !exc->IsObject()) return {};

  static constexpr const char* kKeys[] = {
      "media_stream_camera",
      "media_stream_mic",
      "notifications",
  };
  for (const char* key : kKeys) {
    const JsonValue* tbl = exc->Find(key);
    if (!tbl || !tbl->IsObject()) continue;
    for (const auto& [pattern, val] : tbl->obj_val) {
      (void)val;
      if (origins.size() >= kMaxPermissionOrigins) break;
      // Pattern in Chromium Preferences is "https://meet.google.com:443,*" or similar.
      if (pattern.find("[*.") != std::string::npos) continue;
      std::string primary = pattern;
      if (auto comma = primary.find(','); comma != std::string::npos) {
        if (primary.substr(comma) != ",*") continue;
        primary.resize(comma);
      }
      std::string norm = NormalizePermissionOrigin(primary);
      if (!norm.empty()) origins.insert(std::move(norm));
    }
  }
  return {origins.begin(), origins.end()};
}

std::string PermissionStoreFilePath(const std::string& state_dir, const std::string& profile_dir) {
  if (state_dir.empty() || HasControlOrInvisibleUnicode(state_dir) ||
      HasDotOrDotDotComponent(state_dir)) {
    return "";
  }
  std::string clean_state_dir = state_dir;
  while (clean_state_dir.size() > 1 && clean_state_dir.back() == '/') {
    clean_state_dir.pop_back();
  }
  if (clean_state_dir.empty()) return "";

  std::string prof = profile_dir.empty() ? "Default" : profile_dir;
  if (!ValidateProfileFolderName(prof)) return "";  // Fail closed: never alias onto Default.

  // Disjoint collision-free encoding staying strictly under Linux NAME_MAX (255):
  // - Pure [A-Za-z0-9-] names <= 180 bytes map directly to permissions-<name>.json (e.g. Default).
  // - Any name with spaces/underscores/dots/other chars or >180 bytes appends "_<fnv1a16>",
  //   which is mathematically disjoint from the pure [A-Za-z0-9-] namespace (no '_' allowed there).
  constexpr size_t kMaxSafePrefix = 180;
  bool pure_simple = (prof.size() <= kMaxSafePrefix);
  std::string safe;
  safe.reserve(std::min(prof.size(), kMaxSafePrefix));
  for (unsigned char c : prof) {
    const bool simple_char = IsAsciiAlnum(c) || c == '-';
    if (!simple_char) pure_simple = false;
    if (safe.size() < kMaxSafePrefix) {
      safe.push_back(simple_char ? static_cast<char>(c) : '-');
    }
  }
  if (safe.empty()) safe = "profile";
  if (pure_simple) {
    return clean_state_dir + "/permissions-" + safe + ".json";
  }
  return clean_state_dir + "/permissions-" + safe + "_" + Fnv1aHex(prof) + ".json";
}

void PermissionStore::Load(const std::string& state_dir, const std::string& profile_dir) {
  known_origins_.clear();
  screen_share_sites_.clear();
  screen_share_default_ = PermDecision::Ask;
  path_ = PermissionStoreFilePath(state_dir, profile_dir);
  persistent_ = !path_.empty();
  if (!persistent_) return;

  std::string raw;
  bool existed = false;
  if (!ReadRegularFileNoFollow(path_, &raw, &existed, kMaxPermissionStoreBytes)) {
    // Fail closed on symlink/FIFO/oversize/unreadable store so later mutations never clobber it.
    persistent_ = false;
    path_.clear();
    return;
  }
  if (!existed || raw.empty()) return;

  JsonValue root;
  if (!ParseJson(raw, &root) || !root.IsObject()) return;

  PermDecision def = PermDecision::Ask;
  if (ParsePermDecision(root.GetString("screen_share_default"), &def)) {
    screen_share_default_ = def;
  }
  // Parse explicit screen_share overrides FIRST so passive origins cannot evict Block/Allow rules.
  if (const JsonValue* ss = root.Find("screen_share"); ss && ss->IsObject()) {
    for (const auto& [k, v] : ss->obj_val) {
      if (screen_share_sites_.size() >= kMaxPermissionOrigins) break;
      if (!v.IsString()) continue;
      std::string norm = NormalizePermissionOrigin(k);
      PermDecision d = PermDecision::Ask;
      if (!norm.empty() && ParsePermDecision(v.str_val, &d)) {
        known_origins_.insert(norm);
        screen_share_sites_[norm] = d;
      }
    }
  }
  if (const JsonValue* arr = root.Find("origins"); arr && arr->IsArray()) {
    for (const auto& item : arr->arr_val) {
      if (known_origins_.size() >= kMaxPermissionOrigins) break;
      if (!item.IsString()) continue;
      std::string norm = NormalizePermissionOrigin(item.str_val);
      if (!norm.empty()) known_origins_.insert(std::move(norm));
    }
  }
}

bool PermissionStore::Save() const {
  if (!persistent_ || path_.empty()) return false;
  std::ostringstream o;
  o << "{\"version\":1,\"screen_share_default\":\"" << PermDecisionKey(screen_share_default_)
    << "\",\"origins\":[";
  bool first = true;
  for (const auto& orig : known_origins_) {
    if (!first) o << ",";
    first = false;
    o << "\"" << JsonEscape(orig) << "\"";
  }
  o << "],\"screen_share\":{";
  first = true;
  for (const auto& [orig, dec] : screen_share_sites_) {
    if (!first) o << ",";
    first = false;
    o << "\"" << JsonEscape(orig) << "\":\"" << PermDecisionKey(dec) << "\"";
  }
  o << "}}\n";
  return WriteFileAtomicPrivate(path_, o.str());
}

void PermissionStore::AddKnownOrigin(const std::string& raw_origin) {
  std::string norm = NormalizePermissionOrigin(raw_origin);
  if (norm.empty()) return;
  if (known_origins_.count(norm) > 0) return;
  if (known_origins_.size() >= kMaxPermissionOrigins) return;
  if (known_origins_.insert(std::move(norm)).second) Save();
}

void PermissionStore::RemoveKnownOrigin(const std::string& raw_origin) {
  std::string norm = NormalizePermissionOrigin(raw_origin);
  if (norm.empty()) return;
  bool changed = known_origins_.erase(norm) > 0;
  changed = (screen_share_sites_.erase(norm) > 0) || changed;
  if (changed) Save();
}

void PermissionStore::SeedOriginsFromPreferencesFile(const std::string& prefs_path) {
  if (prefs_path.empty() || known_origins_.size() >= kMaxPermissionOrigins) return;
  std::string raw;
  bool existed = false;
  if (!ReadRegularFileNoFollow(prefs_path, &raw, &existed, kMaxChromiumPrefsReadBytes) ||
      !existed || raw.empty()) {
    return;
  }
  bool changed = false;
  for (const auto& orig : ExtractOriginsFromChromiumPreferencesJson(raw)) {
    if (known_origins_.size() >= kMaxPermissionOrigins) break;
    if (known_origins_.insert(orig).second) changed = true;
  }
  if (changed) Save();
}

std::vector<std::string> PermissionStore::KnownOrigins() const {
  return {known_origins_.begin(), known_origins_.end()};
}

void PermissionStore::SetScreenShareDefault(PermDecision d) {
  screen_share_default_ = d;
  Save();
}

bool PermissionStore::GetSiteScreenShare(const std::string& raw_origin, PermDecision* out) const {
  std::string norm = NormalizePermissionOrigin(raw_origin);
  if (norm.empty()) return false;
  auto it = screen_share_sites_.find(norm);
  if (it == screen_share_sites_.end()) return false;
  if (out) *out = it->second;
  return true;
}

PermDecision PermissionStore::EffectiveScreenShare(const std::string& raw_origin,
                                                   bool is_wayland) const {
  PermDecision d = screen_share_default_;
  PermDecision site = PermDecision::Ask;
  if (GetSiteScreenShare(raw_origin, &site)) d = site;
  // On X11 there is no xdg-desktop-portal picker, so never auto-allow screen capture
  // without Qi's explicit consent prompt.
  if (!is_wayland && d == PermDecision::Allow) return PermDecision::Ask;
  return d;
}

void PermissionStore::SetSiteScreenShare(const std::string& raw_origin, PermDecision d) {
  std::string norm = NormalizePermissionOrigin(raw_origin);
  if (norm.empty()) return;
  const bool existing_site = (screen_share_sites_.count(norm) > 0);
  if (!existing_site && known_origins_.count(norm) == 0 &&
      known_origins_.size() >= kMaxPermissionOrigins) {
    // Evict a passive origin (not carrying an explicit screen_share rule) so malicious
    // passive origin floods can never DoS the user from saving new Block/Allow rules.
    bool evicted = false;
    for (auto it = known_origins_.begin(); it != known_origins_.end(); ++it) {
      if (screen_share_sites_.count(*it) == 0) {
        known_origins_.erase(it);
        evicted = true;
        break;
      }
    }
    if (!evicted) return;
  }
  known_origins_.insert(norm);
  // Preserve explicit per-site Ask overrides so a site can override a global Block/Allow default.
  // Use ResetSiteScreenShare() to remove the override and inherit the default.
  screen_share_sites_[norm] = d;
  Save();
}

void PermissionStore::ResetSiteScreenShare(const std::string& raw_origin) {
  std::string norm = NormalizePermissionOrigin(raw_origin);
  if (norm.empty()) return;
  if (screen_share_sites_.erase(norm) > 0) Save();
}

void PermissionStore::ResetAll() {
  screen_share_default_ = PermDecision::Ask;
  screen_share_sites_.clear();
  known_origins_.clear();
  Save();
}

}  // namespace qi
