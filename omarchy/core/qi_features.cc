#include "qi_features.h"

#include <algorithm>
#include <cctype>
#include <sstream>
#include <vector>

namespace qi {
namespace {

std::string TrimToken(std::string s) {
  while (!s.empty() && (s.front() == ' ' || s.front() == '\t')) s.erase(s.begin());
  while (!s.empty() && (s.back() == ' ' || s.back() == '\t')) s.pop_back();
  return s;
}

std::string StripFeatureParams(const std::string& token) {
  auto colon = token.find(':');
  return colon == std::string::npos ? token : token.substr(0, colon);
}

bool HasToken(const std::string& list, const std::string& name) {
  std::string cur;
  std::istringstream in(list);
  while (std::getline(in, cur, ',')) {
    if (StripFeatureParams(TrimToken(cur)) == name) return true;
  }
  return false;
}

std::string LowerStr(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

}  // namespace

std::string WithOverlayScrollbars(const std::string& existing) {
  static const char* kNames[] = {
      "OverlayScrollbar",
      "OverlayScrollbarFlashAfterAnyScrollUpdate",
      "OverlayScrollbarFlashWhenMouseEnter",
  };
  std::string out = existing;
  for (const char* name : kNames) {
    if (HasToken(out, name)) continue;
    if (!out.empty()) out.push_back(',');
    out += name;
  }
  return out;
}

std::string ResolveOzonePlatform(const std::string& explicit_platform,
                                 bool has_wayland_display,
                                 bool force_x11) {
  std::string p = LowerStr(TrimToken(explicit_platform));
  if (!p.empty() && p != "auto") return p;
  if (force_x11) return "x11";
  return has_wayland_display ? "wayland" : "x11";
}

std::string WithWaylandMediaFeatures(const std::string& existing_enable,
                                     const std::string& existing_disable,
                                     bool is_wayland) {
  if (!is_wayland) return existing_enable;
  static const char* kPipeWire = "WebRTCPipeWireCapturer";
  if (HasToken(existing_disable, kPipeWire)) return existing_enable;
  if (HasToken(existing_enable, kPipeWire)) return existing_enable;
  std::string out = existing_enable;
  if (!out.empty()) out.push_back(',');
  out += kPipeWire;
  return out;
}

}  // namespace qi
