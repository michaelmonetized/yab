#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace qi {

struct HistoryEntry {
  std::string url;
  std::string title;
  int visit_count = 0;
  int64_t last_visit = 0;  // Unix seconds
};

struct BookmarkEntry {
  std::string id;
  std::string title;
  std::string url;
  std::string folder;
  bool is_folder = false;
  std::vector<BookmarkEntry> children;
};

struct InstalledExtension {
  std::string id;
  std::string name;
  std::string version;
  std::string description;
  std::string popup_path;   // relative path inside extension if any
  std::string icon_path;    // absolute filesystem path to best icon PNG
  bool enabled = true;
  bool pinned = false;
  bool unpacked = false;
};

// Safe read-only Chrome profile data readers (copy SQLite + WAL before opening).
std::vector<HistoryEntry> QueryChromeHistory(const std::string& profile_dir,
                                             const std::string& query = "",
                                             int limit = 100);

std::vector<BookmarkEntry> ReadChromeBookmarks(const std::string& profile_dir);
std::string ChromeBookmarksJson(const std::string& profile_dir);

// Extracts raw PNG/JPEG/ICO bytes from Chrome's Favicons SQLite database.
bool ReadChromeFaviconBytes(const std::string& profile_dir,
                            const std::string& page_url,
                            std::string* bytes_out,
                            std::string* mime_out);

// Reads installed & unpacked Chrome extensions for a profile (including icons & pinned order).
std::vector<InstalledExtension> ReadChromeExtensions(const std::string& profile_dir);
std::string ChromeExtensionsJson(const std::string& profile_dir);
std::string ExtensionIconPath(const std::string& profile_dir, const std::string& ext_id);

}  // namespace qi
