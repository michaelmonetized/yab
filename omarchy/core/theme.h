#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <vector>

namespace qi {

struct OmarchyTheme {
  std::string name = "tokyo-night (built in)";
  std::string source = "built-in";
  std::string font = "JetBrainsMono Nerd Font";
  bool dark = true;
  std::map<std::string, std::string> colors;  // key -> "#rrggbb"

  std::string Color(const std::string& key, const std::string& fallback = "#1a1b26") const;
  uint32_t Argb(const std::string& key, uint32_t fallback = 0xFF1A1B26u) const;
  std::string ToJson() const;
};

// Pure parsing/derivation helpers (unit-tested without CEF).
std::string NormalizeHex(const std::string& raw);
std::string MixHex(const std::string& a, const std::string& b, double t);
double LuminanceHex(const std::string& hex);
double ContrastHex(const std::string& a, const std::string& b);
uint32_t HexToArgb(const std::string& hex, uint32_t fallback = 0xFF1A1B26u);
std::string DetectOmarchyFont();
OmarchyTheme LoadThemeFromDir(const std::string& dir);
OmarchyTheme LoadActiveTheme();
std::vector<std::string> ThemeWatchDirs();
std::string JsonEscape(const std::string& s);

// Runtime singleton + live inotify watcher (implemented in theme.cc).
const OmarchyTheme& CurrentTheme();
bool ReloadThemeIfChanged();
void StartThemeWatcher(std::function<void()> on_changed);
void StopThemeWatcher();

}  // namespace qi
