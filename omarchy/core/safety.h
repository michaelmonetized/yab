// CEF-free profile safety declarations: SingletonLock checks, profile claims,
// snapshots, daily backups, startup pref patching, session hold, and Last Version.
#pragma once

#include <string>
#include <utility>
#include <vector>

namespace qi {

struct ChromeRoot {
  std::string id;          // "chromium", "google-chrome", "brave", "vivaldi", "qi"
  std::string label;       // "Chromium"
  std::string dir;         // ~/.config/chromium
  std::string flags_file;  // ~/.config/chromium-flags.conf ("" for none)
};

std::string LiveLockHolder(const std::string& user_data_dir);
bool LockHeldByQi(const std::string& user_data_dir);

enum class ProfileClaim { Owner, Busy, Error, Preparing };
ProfileClaim ClaimProfile(const std::string& data_dir);
void ReleaseProfileClaim();

std::string SnapshotDirFor(const ChromeRoot& root);
bool SnapshotClobbersSource(const std::string& source, const std::string& dest);
bool SnapshotCanReuse(const std::string& data_dir, const std::string& source);
bool WriteSnapshotMarker(const std::string& data_dir,
                         const std::string& source,
                         const std::string& label);
std::string AbsolutePath(const std::string& path);

bool CopyUserDataDir(const std::string& src,
                     const std::string& dest,
                     std::string* error,
                     bool tolerate_vanished = false);

std::string BackupUserDataDir(const ChromeRoot& root,
                              std::string* error,
                              const std::string& cef_version);

bool PatchStartupPref(const std::string& path, bool had, int value);
bool RememberStartupPrefs(const std::string& data_dir);
void RestoreStartupPrefsOnDisk();
void DiscardStartupPrefs();
bool ApplyStartupPrefFile(const std::string& path);

bool HoldBrowserSessions(const std::string& data_dir);
void ReleaseBrowserSessions(const std::string& data_dir);
const std::vector<std::pair<std::string, int>>& OpenStartupPrefValues();

void RememberLastVersion(const std::string& data_dir, bool snapshot_mode);
void RestoreLastVersion();

void ResetSafetyStateForTest();

}  // namespace qi
