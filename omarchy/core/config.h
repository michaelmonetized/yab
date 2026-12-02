#pragma once

#include <string>

namespace qi {

struct Config {
  std::string search = "https://duckduckgo.com/?q={}";
  bool sidebar_pinned = true;
  std::string sidebar_mode = "full";  // "full", "icons", "hidden"
  int sidebar_width = 264;
  bool peek_enabled = true;
  bool peek_external_from_pinned = true;
  bool link_preview_cards = true;
  int archive_after_hours = 12;
  bool blocker_enabled = true;
  bool show_sidebar_extensions = true;

  std::string agent_acp_harness;
  std::string agent_acp_model;
  std::string agent_acp_effort;
  std::string agent_acp_custom_command;
  std::string agent_acp_custom_args;
  std::string agent_endpoint = "https://api.openai.com/v1";
  std::string agent_model = "gpt-4o-mini";
  std::string agent_api_key_env = "QI_AGENT_API_KEY";
  std::string agent_api_key_command;
  int agent_max_page_chars = 16000;

  std::string ToJson() const;
};

std::string ConfigFilePath();
Config LoadConfig(const std::string& path = "");
bool SaveConfig(const Config& cfg, const std::string& path = "");
const Config& CurrentConfig();
void UpdateConfig(const Config& cfg);

// URL & search helpers
bool LooksLikeUrl(const std::string& input);
std::string NormalizeInputToUrl(const std::string& input, const Config& cfg);
std::string UrlEncode(const std::string& s);

// Resolves agent API key from environment or command (never exposed to JS).
std::string ResolveAgentApiKey(const Config& cfg);
bool HasAgentApiKey(const Config& cfg);

}  // namespace qi
