// Per-profile site permission index, origin normalization, Chromium Preferences
// origin discovery, and screen-share policy store. Pure C++ (unit-tested in qi-tests).
#pragma once

#include <map>
#include <set>
#include <string>
#include <vector>

namespace qi {

enum class PermType {
  Camera,
  Microphone,
  Notifications,
  ScreenShare,
};

enum class PermDecision {
  Ask,
  Allow,
  Block,
};

const char* PermTypeKey(PermType t);
bool ParsePermType(const std::string& s, PermType* out);
const char* PermDecisionKey(PermDecision d);
bool ParsePermDecision(const std::string& s, PermDecision* out);

// Canonicalizes an http(s) origin or full URL to "scheme://host[:port]" (lowercased
// scheme/host, stripping path/query/fragment and default :80/:443). Rejects unsafe
// schemes, wildcards ([*.]), userinfo (@), whitespace, commas, and control characters
// in the authority. Returns "" if invalid.
std::string NormalizePermissionOrigin(const std::string& raw);

// Extracts normalized http(s) origins from a Chromium profile Preferences JSON string
// (profile.content_settings.exceptions.{media_stream_camera,media_stream_mic,notifications})
// for read-only origin listing. Strips ",*" secondary patterns and skips wildcard patterns.
std::vector<std::string> ExtractOriginsFromChromiumPreferencesJson(const std::string& prefs_json);

// Per-profile index of known origins + Qi-managed screen_share policy.
// Camera, microphone, and notifications values live in Chromium's CefRequestContext
// content settings (single source of truth); this store tracks known origins for UI
// enumeration plus screen_share policy (which Chromium does not expose via content settings).
class PermissionStore {
 public:
  void Load(const std::string& state_dir, const std::string& profile_dir);
  bool Save() const;

  void AddKnownOrigin(const std::string& raw_origin);
  void RemoveKnownOrigin(const std::string& raw_origin);
  void SeedOriginsFromPreferencesFile(const std::string& prefs_path);
  std::vector<std::string> KnownOrigins() const;

  PermDecision ScreenShareDefault() const { return screen_share_default_; }
  void SetScreenShareDefault(PermDecision d);

  // Returns explicit per-origin screen_share override, or false if using default.
  bool GetSiteScreenShare(const std::string& raw_origin, PermDecision* out) const;
  PermDecision EffectiveScreenShare(const std::string& raw_origin, bool is_wayland) const;
  void SetSiteScreenShare(const std::string& raw_origin, PermDecision d);
  void ResetSiteScreenShare(const std::string& raw_origin);
  void ResetAll();

  const std::string& Path() const { return path_; }

 private:
  std::string path_;
  bool persistent_ = false;
  std::set<std::string> known_origins_;
  PermDecision screen_share_default_ = PermDecision::Ask;
  std::map<std::string, PermDecision> screen_share_sites_;
};

inline constexpr size_t kMaxPermissionOrigins = 2048;
inline constexpr size_t kMaxPermissionStoreBytes = 2 * 1024 * 1024;
inline constexpr size_t kMaxChromiumPrefsReadBytes = 16 * 1024 * 1024;

// Sanitizes a profile folder name into a collision-free, NAME_MAX-safe single filename component.
// Returns "" (fail closed) on invalid state_dir or invalid non-empty profile_dir.
std::string PermissionStoreFilePath(const std::string& state_dir, const std::string& profile_dir);

}  // namespace qi
