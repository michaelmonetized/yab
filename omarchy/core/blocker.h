#pragma once

#include <map>
#include <mutex>
#include <set>
#include <string>
#include <vector>

namespace qi {

// Fast host-based ad/tracker blocker + per-site element hider (Yab "Hide something").
class Blocker {
 public:
  static Blocker& Instance();

  void Load(const std::string& data_dir);
  bool Save() const;

  bool ShouldBlock(const std::string& request_url, const std::string& page_host) const;
  bool IsSiteAllowed(const std::string& host) const;
  void SetSiteAllowed(const std::string& host, bool allowed);
  std::vector<std::string> AllowedSites() const;

  // Per-site hidden CSS selectors (Ctrl+Shift+H element zap)
  void AddHiddenSelector(const std::string& host, const std::string& selector);
  void RemoveHiddenSelector(const std::string& host, const std::string& selector);
  void ClearHiddenSelectors(const std::string& host);
  std::vector<std::string> HiddenSelectorsFor(const std::string& host) const;
  std::string HiddenAllJson() const;

  static std::string ExtractHost(const std::string& url);

 private:
  Blocker();
  mutable std::mutex mu_;
  std::string data_dir_;
  std::set<std::string> blocked_domains_;
  std::set<std::string> allow_hosts_;
  std::map<std::string, std::vector<std::string>> hidden_selectors_;
};

}  // namespace qi
