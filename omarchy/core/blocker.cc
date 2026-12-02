#include "blocker.h"
#include "theme.h"

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace qi {
namespace {

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string StripWww(std::string h) {
  h = Lower(std::move(h));
  if (h.rfind("www.", 0) == 0) h.erase(0, 4);
  return h;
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
  auto scheme = url.find("://");
  if (scheme == std::string::npos) return "";
  size_t start = scheme + 3;
  size_t end = url.find_first_of("/?#", start);
  std::string authority = url.substr(start, end == std::string::npos ? std::string::npos : end - start);
  auto at = authority.rfind('@');
  if (at != std::string::npos) authority = authority.substr(at + 1);
  if (!authority.empty() && authority.front() == '[') {
    auto close = authority.find(']');
    if (close != std::string::npos) return Lower(authority.substr(0, close + 1));
  }
  auto colon = authority.find(':');
  if (colon != std::string::npos) authority.resize(colon);
  return Lower(authority);
}

void Blocker::Load(const std::string& data_dir) {
  data_dir_ = data_dir;
  allow_hosts_.clear();
  hidden_selectors_.clear();
  if (data_dir_.empty()) return;

  if (std::ifstream in(data_dir_ + "/blocker-allow.txt"); in) {
    std::string line;
    while (std::getline(in, line)) {
      if (!line.empty()) allow_hosts_.insert(StripWww(line));
    }
  }
  if (std::ifstream in(data_dir_ + "/hidden-elements.tsv"); in) {
    std::string line;
    while (std::getline(in, line)) {
      auto tab = line.find('\t');
      if (tab == std::string::npos) continue;
      std::string host = StripWww(line.substr(0, tab));
      std::string sel = line.substr(tab + 1);
      if (!host.empty() && !sel.empty()) hidden_selectors_[host].push_back(sel);
    }
  }
}

void Blocker::Save() const {
  if (data_dir_.empty()) return;
  std::error_code ec;
  fs::create_directories(data_dir_, ec);

  {
    std::ofstream out(data_dir_ + "/blocker-allow.txt", std::ios::trunc);
    for (const auto& h : allow_hosts_) out << h << "\n";
  }
  {
    std::ofstream out(data_dir_ + "/hidden-elements.tsv", std::ios::trunc);
    for (const auto& [host, sels] : hidden_selectors_) {
      for (const auto& sel : sels) out << host << "\t" << sel << "\n";
    }
  }
}

bool Blocker::IsSiteAllowed(const std::string& host) const {
  return allow_hosts_.count(StripWww(host)) > 0;
}

void Blocker::SetSiteAllowed(const std::string& host, bool allowed) {
  std::string h = StripWww(host);
  if (h.empty()) return;
  if (allowed) allow_hosts_.insert(h);
  else allow_hosts_.erase(h);
  Save();
}

std::vector<std::string> Blocker::AllowedSites() const {
  return {allow_hosts_.begin(), allow_hosts_.end()};
}

bool Blocker::ShouldBlock(const std::string& request_url, const std::string& page_host) const {
  if (request_url.rfind("http://", 0) != 0 && request_url.rfind("https://", 0) != 0) return false;
  std::string ph = StripWww(page_host);
  if (!ph.empty() && allow_hosts_.count(ph)) return false;

  std::string rh = ExtractHost(request_url);
  if (rh.empty()) return false;
  // Never block first-party exact host
  if (!ph.empty() && StripWww(rh) == ph) return false;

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
  std::string h = StripWww(host);
  if (h.empty() || selector.empty()) return;
  auto& vec = hidden_selectors_[h];
  if (std::find(vec.begin(), vec.end(), selector) == vec.end()) {
    vec.push_back(selector);
    Save();
  }
}

void Blocker::RemoveHiddenSelector(const std::string& host, const std::string& selector) {
  std::string h = StripWww(host);
  auto it = hidden_selectors_.find(h);
  if (it == hidden_selectors_.end()) return;
  auto& vec = it->second;
  vec.erase(std::remove(vec.begin(), vec.end(), selector), vec.end());
  if (vec.empty()) hidden_selectors_.erase(it);
  Save();
}

void Blocker::ClearHiddenSelectors(const std::string& host) {
  hidden_selectors_.erase(StripWww(host));
  Save();
}

std::vector<std::string> Blocker::HiddenSelectorsFor(const std::string& host) const {
  auto it = hidden_selectors_.find(StripWww(host));
  if (it == hidden_selectors_.end()) return {};
  return it->second;
}

std::string Blocker::HiddenAllJson() const {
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
