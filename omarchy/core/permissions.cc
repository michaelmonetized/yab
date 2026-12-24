#include "permissions.h"
#include "mini_json.h"
#include "paths.h"
#include "profile_compat.h"
#include "theme.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace qi {
namespace {

bool HasControlOrSpace(const std::string& s) {
  for (unsigned char c : s) {
    if (c <= 0x20 || c == 0x7F) return true;
  }
  return false;
}

std::string LowerStr(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool AtomicWritePrivateFile(const std::string& path, const std::string& body) {
  if (path.empty()) return false;
  fs::path p(path);
  std::error_code ec;
  if (p.has_parent_path()) fs::create_directories(p.parent_path(), ec);
  std::string tmp = path + ".tmp." + std::to_string(static_cast<long>(::getpid()));
  int fd = ::open(tmp.c_str(), O_WRONLY | O_CREAT | O_TRUNC | O_CLOEXEC, 0600);
  if (fd < 0) return false;
  const char* ptr = body.data();
  size_t left = body.size();
  bool ok = true;
  while (left > 0) {
    ssize_t n = ::write(fd, ptr, left);
    if (n <= 0) {
      ok = false;
      break;
    }
    ptr += n;
    left -= static_cast<size_t>(n);
  }
  if (ok && ::fsync(fd) != 0) ok = false;
  ::close(fd);
  if (!ok) {
    ::unlink(tmp.c_str());
    return false;
  }
  if (::rename(tmp.c_str(), path.c_str()) != 0) {
    ::unlink(tmp.c_str());
    return false;
  }
  return true;
}

std::string ReadWholeFile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) return "";
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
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
  std::string s = raw;
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  if (s.empty()) return "";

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
  if (rest.empty() || rest.size() > 512 || HasControlOrSpace(rest)) return "";
  // Reject wildcards, userinfo (@), backslashes, and commas in the authority.
  if (rest.find('*') != std::string::npos || rest.find('@') != std::string::npos ||
      rest.find('\\') != std::string::npos || rest.find(',') != std::string::npos) {
    return "";
  }
  if (sep == std::string::npos && rest.find(':') != std::string::npos && rest.front() != '[') {
    // Without "://", ensure ':' is a numeric port (like localhost:3000) and not another scheme (javascript:foo).
    auto c = rest.find(':');
    std::string after = rest.substr(c + 1);
    bool all_digits = !after.empty();
    for (unsigned char ch : after) {
      if (!std::isdigit(ch)) { all_digits = false; break; }
    }
    if (!all_digits) return "";
  }

  std::string host;
  std::string port;
  if (rest.front() == '[') {
    auto close = rest.find(']');
    if (close == std::string::npos || close <= 1) return "";
    host = LowerStr(rest.substr(0, close + 1));
    // Validate IPv6 characters inside brackets (hex digits and colons only).
    for (size_t i = 1; i < close; ++i) {
      unsigned char ch = static_cast<unsigned char>(host[i]);
      if (!std::isxdigit(ch) && ch != ':') return "";
    }
    if (close + 1 < rest.size()) {
      if (rest[close + 1] != ':') return "";
      port = rest.substr(close + 2);
    }
  } else {
    auto colon = rest.find(':');
    if (colon != std::string::npos) {
      host = LowerStr(rest.substr(0, colon));
      port = rest.substr(colon + 1);
    } else {
      host = LowerStr(rest);
    }
    if (host.empty() || host.front() == '.' || host.back() == '.' || host.find("..") != std::string::npos) {
      return "";
    }
    for (unsigned char ch : host) {
      if (!std::isalnum(ch) && ch != '.' && ch != '-') return "";
    }
  }

  if (!port.empty()) {
    if (port.size() > 5) return "";
    unsigned int pnum = 0;
    for (unsigned char ch : port) {
      if (!std::isdigit(ch)) return "";
      pnum = pnum * 10 + static_cast<unsigned int>(ch - '0');
    }
    if (pnum < 1 || pnum > 65535) return "";
    if ((scheme == "https" && pnum == 443) || (scheme == "http" && pnum == 80)) {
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

  static const char* kKeys[] = {
      "media_stream_camera",
      "media_stream_mic",
      "notifications",
  };
  for (const char* key : kKeys) {
    const JsonValue* tbl = exc->Find(key);
    if (!tbl || !tbl->IsObject()) continue;
    for (const auto& [pattern, val] : tbl->obj_val) {
      (void)val;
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
  if (state_dir.empty()) return "";
  std::string prof = profile_dir.empty() ? "Default" : profile_dir;
  if (!ValidateProfileFolderName(prof)) prof = "Default";
  std::string safe;
  safe.reserve(prof.size());
  for (unsigned char c : prof) {
    if (std::isalnum(c) || c == '-' || c == '_') safe.push_back(static_cast<char>(c));
    else safe.push_back('_');
  }
  if (safe.empty()) safe = "Default";
  return state_dir + "/permissions-" + safe + ".json";
}

void PermissionStore::Load(const std::string& state_dir, const std::string& profile_dir) {
  known_origins_.clear();
  screen_share_sites_.clear();
  screen_share_default_ = PermDecision::Ask;
  path_ = PermissionStoreFilePath(state_dir, profile_dir);
  persistent_ = !path_.empty();
  if (!persistent_) return;

  std::string raw = ReadWholeFile(path_);
  if (raw.empty()) return;
  JsonValue root;
  if (!ParseJson(raw, &root) || !root.IsObject()) return;

  PermDecision def = PermDecision::Ask;
  if (ParsePermDecision(root.GetString("screen_share_default"), &def)) {
    screen_share_default_ = def;
  }
  if (const JsonValue* arr = root.Find("origins"); arr && arr->IsArray()) {
    for (const auto& item : arr->arr_val) {
      if (!item.IsString()) continue;
      std::string norm = NormalizePermissionOrigin(item.str_val);
      if (!norm.empty()) known_origins_.insert(std::move(norm));
    }
  }
  if (const JsonValue* ss = root.Find("screen_share"); ss && ss->IsObject()) {
    for (const auto& [k, v] : ss->obj_val) {
      if (!v.IsString()) continue;
      std::string norm = NormalizePermissionOrigin(k);
      PermDecision d = PermDecision::Ask;
      if (!norm.empty() && ParsePermDecision(v.str_val, &d)) {
        known_origins_.insert(norm);
        screen_share_sites_[norm] = d;
      }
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
  return AtomicWritePrivateFile(path_, o.str());
}

void PermissionStore::AddKnownOrigin(const std::string& raw_origin) {
  std::string norm = NormalizePermissionOrigin(raw_origin);
  if (norm.empty()) return;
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
  if (prefs_path.empty()) return;
  std::string raw = ReadWholeFile(prefs_path);
  if (raw.empty()) return;
  bool changed = false;
  for (const auto& orig : ExtractOriginsFromChromiumPreferencesJson(raw)) {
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
