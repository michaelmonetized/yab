// Comment-preserving TOML configuration for Qi (~/.config/qi/config.toml).
#include "config.h"
#include "theme.h"

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <vector>

namespace fs = std::filesystem;

namespace qi {
namespace {

std::string Trim(std::string s) {
  auto ok = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), ok));
  s.erase(std::find_if(s.rbegin(), s.rend(), ok).base(), s.end());
  return s;
}

std::string Unquote(const std::string& raw) {
  std::string out;
  bool dq = false, sq = false;
  for (char c : raw) {
    if (c == '"' && !sq) { dq = !dq; continue; }
    if (c == '\'' && !dq) { sq = !sq; continue; }
    if (!dq && !sq && c == '#') break;
    out.push_back(c);
  }
  return Trim(out);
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
  char* end = nullptr;
  long n = std::strtol(v.c_str(), &end, 10);
  if (end == v.c_str() || *end != '\0') return fb;
  return std::clamp(static_cast<int>(n), lo, hi);
}

std::string QuoteToml(const std::string& s) {
  std::string out = "\"";
  for (char c : s) {
    if (c == '\\' || c == '"') out.push_back('\\');
    out.push_back(c);
  }
  out.push_back('"');
  return out;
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
  std::error_code ec;
  fs::create_directories(fs::path(path).parent_path(), ec);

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

  if (std::ifstream in(path); in) {
    std::string line;
    while (std::getline(in, line)) {
      std::string t = Trim(line);
      if (!t.empty() && t.front() == '[' && t.back() == ']') {
        if (section.empty()) {
          // Insert any missing root keys before first section
          for (auto& [k, v] : root_vals) {
            if (!wrote_root[k]) {
              lines.push_back(k + " = " + v);
              wrote_root[k] = true;
            }
          }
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

  for (auto& [k, v] : root_vals) {
    if (!wrote_root[k]) lines.push_back(k + " = " + v);
  }
  if (!saw_agent_section) {
    lines.push_back("");
    lines.push_back("[agent]");
  }
  for (auto& [k, v] : agent_vals) {
    if (!wrote_agent[k]) lines.push_back(k + " = " + v);
  }

  std::string tmp = path + ".tmp";
  {
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return false;
    for (const auto& l : lines) out << l << "\n";
    out.flush();
    if (!out) return false;
  }
  fs::rename(tmp, path, ec);
  return !ec;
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
  if (s.empty()) return false;
  if (s.find("://") != std::string::npos) return true;
  if (s.find(' ') != std::string::npos) return false;
  if (s.rfind("localhost", 0) == 0 && (s.size() == 9 || s[9] == ':' || s[9] == '/')) return true;
  if (s.rfind("127.0.0.1", 0) == 0 || s.rfind("[::1]", 0) == 0) return true;
  if (s.rfind("chrome:", 0) == 0 || s.rfind("about:", 0) == 0 || s.rfind("qi:", 0) == 0) return true;
  auto dot = s.find('.');
  if (dot != std::string::npos && dot > 0 && dot + 1 < s.size()) {
    // Reject trailing dot without path unless looks like TLD
    return s.back() != '.';
  }
  return false;
}

std::string NormalizeInputToUrl(const std::string& raw, const Config& cfg) {
  std::string s = Trim(raw);
  if (s.empty()) return "qi://ui/newtab.html";
  if (s.rfind("chrome://", 0) == 0 || s.rfind("about:", 0) == 0 || s.rfind("qi://", 0) == 0 ||
      s.rfind("file://", 0) == 0 || s.rfind("data:", 0) == 0 || s.rfind("http://", 0) == 0 ||
      s.rfind("https://", 0) == 0) {
    return s;
  }
  if (s[0] == '/') return "file://" + s;
  if (LooksLikeUrl(s)) {
    if (s.rfind("localhost", 0) == 0 || s.rfind("127.0.0.1", 0) == 0 || s.rfind("[::1]", 0) == 0)
      return "http://" + s;
    return "https://" + s;
  }
  std::string tmpl = cfg.search.empty() ? "https://duckduckgo.com/?q={}" : cfg.search;
  std::string enc = UrlEncode(s);
  auto at = tmpl.find("{}");
  if (at == std::string::npos) return tmpl + enc;
  tmpl.replace(at, 2, enc);
  return tmpl;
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
  if (cfg.agent_endpoint.find("localhost") != std::string::npos ||
      cfg.agent_endpoint.find("127.0.0.1") != std::string::npos) {
    return true;  // local Ollama / llama.cpp needs no key
  }
  return !ResolveAgentApiKey(cfg).empty();
}

}  // namespace qi
