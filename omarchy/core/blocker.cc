#include "blocker.h"
#include "paths.h"
#include "theme.h"

#include <arpa/inet.h>

#include <algorithm>
#include <cctype>
#include <sstream>

namespace qi {
namespace {

bool HasControlChars(const std::string& s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

bool IsValidScheme(const std::string& scheme) {
  if (scheme.empty()) return false;
  if (!std::isalpha(static_cast<unsigned char>(scheme[0]))) return false;
  for (size_t i = 1; i < scheme.size(); ++i) {
    unsigned char c = static_cast<unsigned char>(scheme[i]);
    if (!std::isalnum(c) && c != '+' && c != '-' && c != '.') return false;
  }
  return true;
}

// Validates optional port string after ':'. Empty port (e.g. "host:/") is allowed per URL spec.
bool IsValidOptionalPort(const std::string& port) {
  if (port.empty()) return true;
  if (port.size() > 5) return false;
  unsigned int val = 0;
  for (unsigned char c : port) {
    if (!std::isdigit(c)) return false;
    val = val * 10 + static_cast<unsigned int>(c - '0');
  }
  return val >= 1 && val <= 65535;
}

// Normalizes a bare hostname or [ipv6] literal (no scheme, no path, optional :port).
// Returns "" if invalid.
std::string NormalizeHostToken(std::string raw, bool strip_www) {
  if (raw.empty() || HasControlChars(raw)) return "";
  for (unsigned char c : raw) {
    if (c == ' ' || c == '/' || c == '\\' || c == '?' || c == '#' || c == '@') return "";
  }

  if (raw.front() == '[') {
    auto close = raw.find(']');
    if (close == std::string::npos || close <= 1) return "";
    std::string inner = raw.substr(1, close - 1);
    std::string rest = raw.substr(close + 1);
    if (!rest.empty()) {
      if (rest[0] != ':' || !IsValidOptionalPort(rest.substr(1))) return "";
    }
    if (inner.find('%') != std::string::npos) return "";
    struct in6_addr addr6 {};
    if (::inet_pton(AF_INET6, inner.c_str(), &addr6) != 1) return "";
    return "[" + Lower(std::move(inner)) + "]";
  }

  auto colon = raw.find(':');
  if (colon != std::string::npos) {
    if (!IsValidOptionalPort(raw.substr(colon + 1))) return "";
    raw.resize(colon);
  }
  if (raw.empty()) return "";

  raw = Lower(std::move(raw));
  // Strip at most one trailing DNS root dot; reject leading '.', '..', or double trailing '..'.
  if (raw.back() == '.') raw.pop_back();
  if (raw.empty() || raw.front() == '.' || raw.back() == '.' || raw.find("..") != std::string::npos) {
    return "";
  }
  for (unsigned char c : raw) {
    if (c == '[' || c == ']' || c == ':') return "";
  }
  if (strip_www && raw.size() > 4 && raw.rfind("www.", 0) == 0) {
    raw.erase(0, 4);
  }
  return raw;
}

std::string NormalizeSiteKey(const std::string& host) {
  if (host.empty()) return "";
  if (host.find("://") != std::string::npos) {
    std::string extracted = Blocker::ExtractHost(host);
    return NormalizeHostToken(extracted, true);
  }
  return NormalizeHostToken(host, true);
}

std::string SanitizeHiddenSelector(const std::string& raw) {
  if (raw.empty() || HasControlChars(raw)) return "";
  size_t b = 0;
  size_t e = raw.size();
  while (b < e && raw[b] == ' ') ++b;
  while (e > b && raw[e - 1] == ' ') --e;
  if (b == e) return "";
  std::string s = raw.substr(b, e - b);
  if (s.size() > 512) return "";
  // Block CSS rule breakouts, @-rules (@import, @charset, etc.), comments, and tag closes.
  if (s.front() == '@') return "";
  if (s.find('{') != std::string::npos || s.find('}') != std::string::npos ||
      s.find(';') != std::string::npos || s.find("/*") != std::string::npos ||
      s.find("*/") != std::string::npos) {
    return "";
  }
  if (Lower(s).find("</style") != std::string::npos) return "";
  return s;
}

// Curated high-signal ad/tracker domains (zero false positives on real sites).
const char* kDefaultBlocked[] = {
    "doubleclick.net",          "googlesyndication.com",   "googleadservices.com",
    "google-analytics.com",     "googletagmanager.com",    "googletagservices.com",
    "adservice.google.com",     "pagead2.googlesyndication.com",
    "connect.facebook.net",     "pixel.facebook.com",      "analytics.tiktok.com",
    "ads.twitter.com",          "analytics.twitter.com",   "static.ads-twitter.com",
    "ads.linkedin.com",         "px.ads.linkedin.com",     "snap.licdn.com",
    "bat.bing.com",             "criteo.com",              "criteo.net",
    "taboola.com",              "outbrain.com",            "adnxs.com",
    "rubiconproject.com",       "pubmatic.com",            "openx.net",
    "casalemedia.com",          "amazon-adsystem.com",     "moatads.com",
    "scorecardresearch.com",    "quantserve.com",          "hotjar.com",
    "static.hotjar.com",        "fullstory.com",           "rs.fullstory.com",
    "mixpanel.com",             "api.mixpanel.com",        "segment.io",
    "api.segment.io",           "cdn.segment.com",         "amplitude.com",
    "api.amplitude.com",        "sentry-cdn.com",          "browser.sentry-cdn.com",
    "newrelic.com",             "js-agent.newrelic.com",   "bam.nr-data.net",
    "bugsnag.com",              "clarity.ms",              "cdn.branch.io",
    "app.link",                 "adsrvr.org",              "demdex.net",
    "omtrdc.net",               "2mdn.net",                "adform.net",
    "serving-sys.com",          "bidswitch.net",           "sharethrough.com",
    "spotxchange.com",          "teads.tv",                "yieldmo.com",
    "zeotap.com",               "permutive.com",           "lotame.com",
    "krxd.net",                 "bluekai.com",             "exelator.com",
    "rlcdn.com",                "agkn.com",                "addthis.com",
    "sharethis.com",            "chartbeat.com",           "chartbeat.net",
    "parsely.com",              "ping.chartbeat.net",      "adroll.com",
    "d.adroll.com",             "ads.pinterest.com",       "ct.pinterest.com",
    "ads.reddit.com",           "events.redditmedia.com",  "alb.reddit.com",
    "ads.yahoo.com",            "analytics.yahoo.com",     "ad.doubleclick.net",
};

}  // namespace

Blocker& Blocker::Instance() {
  static Blocker inst;
  return inst;
}

Blocker::Blocker() {
  for (const char* d : kDefaultBlocked) blocked_domains_.insert(d);
}

std::string Blocker::ExtractHost(const std::string& url) {
  if (url.empty() || HasControlChars(url)) return "";
  auto scheme_end = url.find("://");
  if (scheme_end == std::string::npos || scheme_end == 0) return "";
  std::string scheme = url.substr(0, scheme_end);
  if (!IsValidScheme(scheme)) return "";

  size_t start = scheme_end + 3;
  // Include '\\' per WHATWG URL standard so "http://127.0.0.1\\@example.com/" cannot confuse authority.
  size_t end = url.find_first_of("/?#\\", start);
  std::string authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
  if (authority.empty()) return "";
  // Reject spaces only in scheme/authority (allow spaces in path/query so tracker URLs still block).
  if (authority.find(' ') != std::string::npos) return "";

  auto at = authority.rfind('@');
  if (at != std::string::npos) authority = authority.substr(at + 1);
  return NormalizeHostToken(std::move(authority), false);
}

void Blocker::Load(const std::string& data_dir) {
  std::set<std::string> next_allow;
  std::map<std::string, std::vector<std::string>> next_hidden;

  if (!data_dir.empty()) {
    std::string allow_text;
    bool existed = false;
    if (ReadRegularFileNoFollow(data_dir + "/blocker-allow.txt", &allow_text, &existed) && existed) {
      std::istringstream in(allow_text);
      std::string line;
      while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        std::string h = NormalizeSiteKey(line);
        if (!h.empty()) next_allow.insert(std::move(h));
      }
    }

    std::string hidden_text;
    existed = false;
    if (ReadRegularFileNoFollow(data_dir + "/hidden-elements.tsv", &hidden_text, &existed) && existed) {
      std::istringstream in(hidden_text);
      std::string line;
      while (std::getline(in, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        auto tab = line.find('\t');
        if (tab == std::string::npos) continue;
        std::string host = NormalizeSiteKey(line.substr(0, tab));
        std::string sel = SanitizeHiddenSelector(line.substr(tab + 1));
        if (!host.empty() && !sel.empty()) {
          auto& vec = next_hidden[host];
          if (std::find(vec.begin(), vec.end(), sel) == vec.end()) {
            vec.push_back(std::move(sel));
          }
        }
      }
    }
  }

  std::lock_guard<std::mutex> lock(mu_);
  data_dir_ = data_dir;
  allow_hosts_ = std::move(next_allow);
  hidden_selectors_ = std::move(next_hidden);
}

bool Blocker::Save() const {
  std::string dir;
  std::set<std::string> allow_copy;
  std::map<std::string, std::vector<std::string>> hidden_copy;
  {
    std::lock_guard<std::mutex> lock(mu_);
    dir = data_dir_;
    allow_copy = allow_hosts_;
    hidden_copy = hidden_selectors_;
  }
  if (dir.empty()) return false;

  std::ostringstream allow_out;
  for (const auto& h : allow_copy) allow_out << h << "\n";

  std::ostringstream hidden_out;
  for (const auto& [host, sels] : hidden_copy) {
    for (const auto& sel : sels) hidden_out << host << "\t" << sel << "\n";
  }

  bool ok_allow = WriteFileAtomicPrivate(dir + "/blocker-allow.txt", allow_out.str());
  bool ok_hidden = WriteFileAtomicPrivate(dir + "/hidden-elements.tsv", hidden_out.str());
  return ok_allow && ok_hidden;
}

bool Blocker::IsSiteAllowed(const std::string& host) const {
  std::string h = NormalizeSiteKey(host);
  if (h.empty()) return false;
  std::lock_guard<std::mutex> lock(mu_);
  return allow_hosts_.count(h) > 0;
}

void Blocker::SetSiteAllowed(const std::string& host, bool allowed) {
  std::string h = NormalizeSiteKey(host);
  if (h.empty()) return;
  {
    std::lock_guard<std::mutex> lock(mu_);
    if (allowed) allow_hosts_.insert(h);
    else allow_hosts_.erase(h);
  }
  Save();
}

std::vector<std::string> Blocker::AllowedSites() const {
  std::lock_guard<std::mutex> lock(mu_);
  return {allow_hosts_.begin(), allow_hosts_.end()};
}

bool Blocker::ShouldBlock(const std::string& request_url, const std::string& page_host) const {
  if (request_url.size() < 8 || HasControlChars(request_url)) return false;
  auto scheme_end = request_url.find("://");
  if (scheme_end != 4 && scheme_end != 5) return false;
  std::string scheme = Lower(request_url.substr(0, scheme_end));
  if (scheme != "http" && scheme != "https") return false;

  std::string ph = NormalizeSiteKey(page_host);
  if (!ph.empty()) {
    std::lock_guard<std::mutex> lock(mu_);
    if (allow_hosts_.count(ph) > 0) return false;
  }

  std::string rh = ExtractHost(request_url);
  if (rh.empty()) return false;
  // Never block first-party exact host
  if (!ph.empty() && NormalizeHostToken(rh, true) == ph) return false;

  // Walk domain suffixes: sub.a.b.com -> a.b.com -> b.com
  std::string cur = rh;
  while (!cur.empty()) {
    if (blocked_domains_.count(cur)) return true;
    auto dot = cur.find('.');
    if (dot == std::string::npos) break;
    cur = cur.substr(dot + 1);
  }
  return false;
}

void Blocker::AddHiddenSelector(const std::string& host, const std::string& selector) {
  std::string h = NormalizeSiteKey(host);
  std::string sel = SanitizeHiddenSelector(selector);
  if (h.empty() || sel.empty()) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto& vec = hidden_selectors_[h];
    if (std::find(vec.begin(), vec.end(), sel) == vec.end()) {
      vec.push_back(std::move(sel));
      changed = true;
    }
  }
  if (changed) Save();
}

void Blocker::RemoveHiddenSelector(const std::string& host, const std::string& selector) {
  std::string h = NormalizeSiteKey(host);
  std::string sel = SanitizeHiddenSelector(selector);
  if (h.empty() || sel.empty()) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    auto it = hidden_selectors_.find(h);
    if (it != hidden_selectors_.end()) {
      auto& vec = it->second;
      auto before = vec.size();
      vec.erase(std::remove(vec.begin(), vec.end(), sel), vec.end());
      if (vec.size() != before) {
        changed = true;
        if (vec.empty()) hidden_selectors_.erase(it);
      }
    }
  }
  if (changed) Save();
}

void Blocker::ClearHiddenSelectors(const std::string& host) {
  std::string h = NormalizeSiteKey(host);
  if (h.empty()) return;
  bool changed = false;
  {
    std::lock_guard<std::mutex> lock(mu_);
    changed = hidden_selectors_.erase(h) > 0;
  }
  if (changed) Save();
}

std::vector<std::string> Blocker::HiddenSelectorsFor(const std::string& host) const {
  std::string h = NormalizeSiteKey(host);
  if (h.empty()) return {};
  std::lock_guard<std::mutex> lock(mu_);
  auto it = hidden_selectors_.find(h);
  if (it == hidden_selectors_.end()) return {};
  return it->second;
}

std::string Blocker::HiddenAllJson() const {
  std::lock_guard<std::mutex> lock(mu_);
  std::ostringstream o;
  o << "{";
  bool first_h = true;
  for (const auto& [h, sels] : hidden_selectors_) {
    if (!first_h) o << ",";
    first_h = false;
    o << "\"" << JsonEscape(h) << "\":[";
    for (size_t i = 0; i < sels.size(); ++i) {
      if (i) o << ",";
      o << "\"" << JsonEscape(sels[i]) << "\"";
    }
    o << "]";
  }
  o << "}";
  return o.str();
}

}  // namespace qi
