// Pure Omarchy theme parser and color derivation.
// Supports Omarchy 4 (~/.local/state/omarchy/current/theme/colors.toml),
// Omarchy 3 (~/.config/omarchy/current/theme/colors.toml), alacritty.toml
// fallback, and Omarchy's fontconfig/terminal font detection.
#include "theme.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <sstream>

namespace fs = std::filesystem;

namespace qi {
namespace {

std::string HomePath() {
  const char* h = std::getenv("HOME");
  return (h && *h) ? std::string(h) : "/tmp";
}

std::string XdgPath(const char* var, const char* fallback) {
  const char* v = std::getenv(var);
  return (v && *v) ? std::string(v) : HomePath() + "/" + fallback;
}

std::string Trim(std::string s) {
  auto not_ws = [](unsigned char c) { return !std::isspace(c); };
  s.erase(s.begin(), std::find_if(s.begin(), s.end(), not_ws));
  s.erase(std::find_if(s.rbegin(), s.rend(), not_ws).base(), s.end());
  return s;
}

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string ReadText(const std::string& path) {
  std::ifstream in(path);
  if (!in) return "";
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string UnquoteValue(const std::string& raw) {
  std::string out;
  bool in_single = false;
  bool in_double = false;
  for (size_t i = 0; i < raw.size(); ++i) {
    char c = raw[i];
    if (c == '"' && !in_single) {
      in_double = !in_double;
      continue;
    }
    if (c == '\'' && !in_double) {
      in_single = !in_single;
      continue;
    }
    if (!in_single && !in_double && c == '#') break;
    out.push_back(c);
  }
  return Trim(out);
}

void Rgb(const std::string& hex, double& r, double& g, double& b) {
  std::string h = hex;
  if (!h.empty() && h[0] == '#') h.erase(0, 1);
  if (h.size() < 6) {
    r = g = b = 0;
    return;
  }
  auto byte = [&](size_t i) -> double {
    return static_cast<double>(std::strtoul(h.substr(i, 2).c_str(), nullptr, 16));
  };
  r = byte(0);
  g = byte(2);
  b = byte(4);
}

std::string ReadThemeName(const std::string& dir) {
  fs::path p(dir);
  if (p.has_parent_path()) {
    std::string n = Trim(ReadText((p.parent_path() / "theme.name").string()));
    if (!n.empty()) return n;
  }
  std::error_code ec;
  if (fs::is_symlink(p, ec)) {
    fs::path target = fs::read_symlink(p, ec);
    if (!ec && target.has_filename()) {
      std::string n = target.filename().string();
      if (!n.empty()) return n;
    }
  }
  return "omarchy";
}

std::pair<std::map<std::string, std::string>, std::string> ParseColorsToml(const std::string& text) {
  std::map<std::string, std::string> colors;
  std::string mode;
  std::istringstream ss(text);
  std::string line;
  while (std::getline(ss, line)) {
    std::string trimmed = Trim(line);
    if (trimmed.empty() || trimmed[0] == '#' || trimmed[0] == '[') continue;
    auto eq = trimmed.find('=');
    if (eq == std::string::npos) continue;
    std::string key = Trim(trimmed.substr(0, eq));
    std::string val = UnquoteValue(trimmed.substr(eq + 1));
    if (key == "mode") {
      mode = Lower(val);
    } else {
      std::string hex = NormalizeHex(val);
      if (!hex.empty()) colors[key] = hex;
    }
  }
  return {colors, mode};
}

std::map<std::string, std::string> ParseAlacrittyToml(const std::string& text) {
  std::map<std::string, std::string> raw;
  std::string section;
  std::istringstream ss(text);
  std::string line;
  while (std::getline(ss, line)) {
    std::string t = Trim(line);
    if (t.empty() || t[0] == '#') continue;
    if (t.front() == '[' && t.back() == ']') {
      section = Trim(t.substr(1, t.size() - 2));
      continue;
    }
    auto eq = t.find('=');
    if (eq == std::string::npos) continue;
    std::string key = Trim(t.substr(0, eq));
    std::string val = UnquoteValue(t.substr(eq + 1));
    std::string hex = NormalizeHex(val);
    if (!hex.empty()) raw[section + "." + key] = hex;
  }

  std::map<std::string, std::string> colors;
  const char* names[] = {"black", "red", "green", "yellow", "blue", "magenta", "cyan", "white"};
  for (int i = 0; i < 8; ++i) {
    auto it = raw.find(std::string("colors.normal.") + names[i]);
    if (it != raw.end()) {
      colors["color" + std::to_string(i)] = it->second;
      if (i > 0 && i < 7) colors[names[i]] = it->second;
    }
    auto bit = raw.find(std::string("colors.bright.") + names[i]);
    if (bit != raw.end()) {
      colors["color" + std::to_string(i + 8)] = bit->second;
      if (i > 0 && i < 7) colors[std::string("bright_") + names[i]] = bit->second;
    }
  }
  if (auto it = raw.find("colors.primary.background"); it != raw.end()) colors["background"] = it->second;
  if (auto it = raw.find("colors.primary.foreground"); it != raw.end()) colors["foreground"] = it->second;
  if (auto it = raw.find("colors.selection.background"); it != raw.end()) colors["selection"] = it->second;
  return colors;
}

OmarchyTheme FinishTheme(std::string name,
                         std::string source,
                         std::map<std::string, std::string> c,
                         const std::string& mode) {
  static const std::pair<const char*, const char*> kFallback[] = {
      {"accent", "#7aa2f7"},
      {"selection", "#292e42"},
      {"muted", "#414868"},
      {"background", "#1a1b26"},
      {"foreground", "#a9b1d6"},
      {"bright_foreground", "#c0caf5"},
      {"red", "#f7768e"},
      {"yellow", "#e0af68"},
      {"orange", "#ff9e64"},
      {"green", "#9ece6a"},
      {"cyan", "#7dcfff"},
      {"blue", "#7aa2f7"},
      {"magenta", "#bb9af7"},
  };

  auto pick = [&](std::initializer_list<const char*> keys) -> std::string {
    for (const char* k : keys) {
      auto it = c.find(k);
      if (it != c.end() && !it->second.empty()) return it->second;
    }
    return "";
  };
  auto set_if_missing = [&](const std::string& key, const std::string& val) {
    if (!val.empty() && c.find(key) == c.end()) c[key] = val;
  };

  std::string bg = pick({"background", "color0"});
  if (bg.empty()) bg = "#1a1b26";
  std::string fg = pick({"foreground", "color7"});
  if (fg.empty()) fg = "#a9b1d6";
  c["background"] = bg;
  c["foreground"] = fg;

  set_if_missing("light_foreground", pick({"color7"}).empty() ? fg : pick({"color7"}));
  set_if_missing("bright_foreground", pick({"color15"}).empty() ? fg : pick({"color15"}));
  set_if_missing("dark_foreground", pick({"color8"}).empty() ? MixHex(fg, bg, 0.4) : pick({"color8"}));
  set_if_missing("muted", pick({"color8", "dark_foreground"}));
  std::string sel = pick({"selection_background", "color8", "color0"});
  set_if_missing("selection", sel.empty() ? MixHex(bg, fg, 0.14) : sel);

  bool dark = true;
  if (mode == "light") dark = false;
  else if (mode == "dark") dark = true;
  else dark = LuminanceHex(bg) < 0.5;

  std::string away = dark ? "#000000" : "#ffffff";
  std::string toward = dark ? "#ffffff" : "#000000";
  set_if_missing("dark_background", MixHex(bg, away, 0.25));
  set_if_missing("darker_background", MixHex(bg, away, 0.50));
  std::string lb = pick({"color0"});
  if (lb.empty() || lb == bg) lb = MixHex(bg, toward, 0.08);
  set_if_missing("lighter_background", lb);

  const char* ansi[] = {"red", "green", "yellow", "blue", "magenta", "cyan"};
  for (int i = 0; i < 6; ++i) {
    set_if_missing(ansi[i], pick({("color" + std::to_string(i + 1)).c_str()}));
  }
  set_if_missing("orange", pick({"yellow"}));
  std::string acc = pick({"accent", "color4", "blue"});
  set_if_missing("accent", acc.empty() ? "#7aa2f7" : acc);

  for (auto& [k, v] : kFallback) {
    set_if_missing(k, v);
  }

  std::string accent = c["accent"];
  std::string on_accent = ContrastHex(accent, c["background"]) >= ContrastHex(accent, c["bright_foreground"])
                              ? c["background"]
                              : c["bright_foreground"];
  c["on_accent"] = on_accent;

  OmarchyTheme t;
  t.name = std::move(name);
  t.source = std::move(source);
  t.font = DetectOmarchyFont();
  t.dark = dark;
  t.colors = std::move(c);
  return t;
}

std::string ParseFontconfigMonospace(const std::string& xml) {
  const std::string marker = "<family>monospace</family>";
  auto idx = xml.find(marker);
  if (idx == std::string::npos) return "";
  std::string rest = xml.substr(idx + marker.size());
  auto s = rest.find("<family>");
  if (s == std::string::npos) return "";
  s += 8;
  auto e = rest.find("</family>", s);
  if (e == std::string::npos) return "";
  return Trim(rest.substr(s, e - s));
}

}  // namespace

std::string JsonEscape(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (unsigned char c : s) {
    switch (c) {
      case '"': out += "\\\""; break;
      case '\\': out += "\\\\"; break;
      case '\b': out += "\\b"; break;
      case '\f': out += "\\f"; break;
      case '\n': out += "\\n"; break;
      case '\r': out += "\\r"; break;
      case '\t': out += "\\t"; break;
      default:
        if (c < 0x20) {
          char buf[8];
          std::snprintf(buf, sizeof(buf), "\\u%04x", c);
          out += buf;
        } else {
          out.push_back(static_cast<char>(c));
        }
    }
  }
  return out;
}

std::string NormalizeHex(const std::string& raw) {
  std::string s = Trim(raw);
  if (s.rfind("#", 0) == 0) s.erase(0, 1);
  else if (s.rfind("0x", 0) == 0 || s.rfind("0X", 0) == 0) s.erase(0, 2);
  if (s.empty()) return "";
  for (char c : s) {
    if (!std::isxdigit(static_cast<unsigned char>(c))) return "";
  }
  if (s.size() == 3) {
    std::string expanded = {s[0], s[0], s[1], s[1], s[2], s[2]};
    return "#" + Lower(expanded);
  }
  if (s.size() == 6 || s.size() == 8) {
    return "#" + Lower(s.substr(0, 6));
  }
  return "";
}

std::string MixHex(const std::string& a, const std::string& b, double t) {
  double ar, ag, ab, br, bg, bb;
  Rgb(a, ar, ag, ab);
  Rgb(b, br, bg, bb);
  auto m = [&](double x, double y) -> unsigned int {
    double v = std::round(x + (y - x) * t);
    return static_cast<unsigned int>(std::clamp(v, 0.0, 255.0));
  };
  char buf[8];
  std::snprintf(buf, sizeof(buf), "#%02x%02x%02x", m(ar, br), m(ag, bg), m(ab, bb));
  return buf;
}

double LuminanceHex(const std::string& hex) {
  double r, g, b;
  Rgb(hex, r, g, b);
  auto lin = [](double c) {
    c /= 255.0;
    return c <= 0.03928 ? c / 12.92 : std::pow((c + 0.055) / 1.055, 2.4);
  };
  return 0.2126 * lin(r) + 0.7152 * lin(g) + 0.0722 * lin(b);
}

double ContrastHex(const std::string& a, const std::string& b) {
  double la = LuminanceHex(a);
  double lb = LuminanceHex(b);
  return (std::max(la, lb) + 0.05) / (std::min(la, lb) + 0.05);
}

uint32_t HexToArgb(const std::string& hex, uint32_t fallback) {
  std::string h = NormalizeHex(hex);
  if (h.size() != 7) return fallback;
  return 0xFF000000u | static_cast<uint32_t>(std::strtoul(h.c_str() + 1, nullptr, 16));
}

std::string DetectOmarchyFont() {
  for (const char* env : {"QI_FONT", "OMAWEB_FONT"}) {
    const char* v = std::getenv(env);
    if (v && *v) {
      std::string t = Trim(v);
      if (!t.empty()) return t;
    }
  }
  std::string cfg = XdgPath("XDG_CONFIG_HOME", ".config");
  if (std::string xml = ReadText(cfg + "/fontconfig/fonts.conf"); !xml.empty()) {
    std::string f = ParseFontconfigMonospace(xml);
    if (!f.empty()) return f;
  }
  if (std::string al = ReadText(cfg + "/alacritty/alacritty.toml"); !al.empty()) {
    std::istringstream ss(al);
    std::string line;
    bool in_normal = false;
    while (std::getline(ss, line)) {
      std::string t = Trim(line);
      if (t.rfind("[", 0) == 0) in_normal = (t == "[font.normal]");
      else if (in_normal && t.rfind("family", 0) == 0) {
        auto eq = t.find('=');
        if (eq != std::string::npos) {
          std::string f = UnquoteValue(t.substr(eq + 1));
          if (!f.empty()) return f;
        }
      }
    }
  }
  if (std::string gh = ReadText(cfg + "/ghostty/config"); !gh.empty()) {
    std::istringstream ss(gh);
    std::string line;
    while (std::getline(ss, line)) {
      std::string t = Trim(line);
      if (t.rfind("font-family", 0) == 0) {
        auto eq = t.find('=');
        if (eq != std::string::npos) {
          std::string f = UnquoteValue(t.substr(eq + 1));
          if (!f.empty()) return f;
        }
      }
    }
  }
  return "JetBrainsMono Nerd Font";
}

OmarchyTheme LoadThemeFromDir(const std::string& dir) {
  std::string name = ReadThemeName(dir);
  std::string colors_path = dir + "/colors.toml";
  if (std::string text = ReadText(colors_path); !text.empty()) {
    auto [colors, mode] = ParseColorsToml(text);
    if (!colors.empty()) {
      if (mode.empty() && fs::exists(dir + "/light.mode")) mode = "light";
      return FinishTheme(name, colors_path, std::move(colors), mode);
    }
  }
  std::string alacritty_path = dir + "/alacritty.toml";
  if (std::string text = ReadText(alacritty_path); !text.empty()) {
    auto colors = ParseAlacrittyToml(text);
    if (!colors.empty()) {
      std::string mode = fs::exists(dir + "/light.mode") ? "light" : "";
      return FinishTheme(name, alacritty_path, std::move(colors), mode);
    }
  }
  return OmarchyTheme{};
}

static std::vector<std::string> CandidateThemeDirs() {
  if (const char* d = std::getenv("QI_THEME_DIR"); d && *d) return {d};
  if (const char* d = std::getenv("OMAWEB_THEME_DIR"); d && *d) return {d};
  return {
      XdgPath("XDG_STATE_HOME", ".local/state") + "/omarchy/current/theme",
      XdgPath("XDG_CONFIG_HOME", ".config") + "/omarchy/current/theme",
  };
}

OmarchyTheme LoadActiveTheme() {
  for (const auto& dir : CandidateThemeDirs()) {
    OmarchyTheme t = LoadThemeFromDir(dir);
    if (!t.colors.empty()) return t;
  }
  return FinishTheme("tokyo-night (built in)", "built-in", {}, "dark");
}

std::vector<std::string> ThemeWatchDirs() {
  std::vector<std::string> out;
  auto push_if = [&](const fs::path& p) {
    std::error_code ec;
    if (!p.empty() && fs::exists(p, ec)) {
      std::string s = p.string();
      if (std::find(out.begin(), out.end(), s) == out.end()) out.push_back(std::move(s));
    }
  };
  for (const auto& dir : CandidateThemeDirs()) {
    fs::path p(dir);
    if (p.has_parent_path()) push_if(p.parent_path());
    push_if(p);
  }
  push_if(fs::path(XdgPath("XDG_CONFIG_HOME", ".config")) / "fontconfig");
  return out;
}

std::string OmarchyTheme::Color(const std::string& key, const std::string& fallback) const {
  auto it = colors.find(key);
  return (it != colors.end() && !it->second.empty()) ? it->second : fallback;
}

uint32_t OmarchyTheme::Argb(const std::string& key, uint32_t fallback) const {
  auto it = colors.find(key);
  if (it == colors.end()) return fallback;
  return HexToArgb(it->second, fallback);
}

std::string OmarchyTheme::ToJson() const {
  std::ostringstream o;
  o << "{\"name\":\"" << JsonEscape(name)
    << "\",\"source\":\"" << JsonEscape(source)
    << "\",\"font\":\"" << JsonEscape(font)
    << "\",\"dark\":" << (dark ? "true" : "false")
    << ",\"colors\":{";
  bool first = true;
  for (const auto& [k, v] : colors) {
    if (!first) o << ",";
    first = false;
    o << "\"" << JsonEscape(k) << "\":\"" << JsonEscape(v) << "\"";
  }
  o << "}}";
  return o.str();
}

}  // namespace qi
