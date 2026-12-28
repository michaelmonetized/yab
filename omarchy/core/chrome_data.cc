// Safe read-only Chrome profile readers: History, Bookmarks, Favicons, Extensions.
// Delegates all dirfd-anchored O_NOFOLLOW I/O, generation-stamped SQLite snapshots,
// and JSON/icon/popup sanitization to CEF-free profile_compat.cc (unit-tested in qi-tests).
#include "chrome_data.h"
#include "paths.h"
#include "profile_compat.h"
#include "qi.h"
#include "theme.h"

#include <sstream>

namespace qi {
namespace {

void SerializeBookmarks(const std::vector<BookmarkEntry>& list,
                        std::ostringstream& o,
                        int depth = 0) {
  if (depth > kMaxBookmarkDepth) {
    o << "[]";
    return;
  }
  o << "[";
  for (size_t i = 0; i < list.size(); ++i) {
    if (i) o << ",";
    const auto& b = list[i];
    o << "{\"id\":\"" << JsonEscape(b.id)
      << "\",\"title\":\"" << JsonEscape(b.title)
      << "\",\"url\":\"" << JsonEscape(b.url)
      << "\",\"folder\":\"" << JsonEscape(b.folder)
      << "\",\"is_folder\":" << (b.is_folder ? "true" : "false")
      << ",\"children\":";
    SerializeBookmarks(b.children, o, depth + 1);
    o << "}";
  }
  o << "]";
}

}  // namespace

std::vector<HistoryEntry> QueryChromeHistory(const std::string& profile_dir,
                                             const std::string& query,
                                             int limit) {
  return QueryChromeHistoryFromDir(ActiveDataDir(), StateDir(), profile_dir, query, limit);
}

std::vector<BookmarkEntry> ReadChromeBookmarks(const std::string& profile_dir) {
  return ReadChromeBookmarksFromDir(ActiveDataDir(), profile_dir);
}

std::string ChromeBookmarksJson(const std::string& profile_dir) {
  auto list = ReadChromeBookmarks(profile_dir);
  std::ostringstream o;
  SerializeBookmarks(list, o);
  return o.str();
}

bool ReadChromeFaviconBytes(const std::string& profile_dir,
                            const std::string& page_url,
                            std::string* bytes_out,
                            std::string* mime_out) {
  return ReadChromeFaviconBytesFromDir(ActiveDataDir(), StateDir(), profile_dir, page_url,
                                       bytes_out, mime_out);
}

std::vector<InstalledExtension> ReadChromeExtensions(const std::string& profile_dir) {
  return ReadChromeExtensionsFromDir(ActiveDataDir(), profile_dir, UnpackedExtensionDirs());
}

std::string ChromeExtensionsJson(const std::string& profile_dir) {
  auto list = ReadChromeExtensions(profile_dir);
  std::ostringstream o;
  o << "[";
  for (size_t i = 0; i < list.size(); ++i) {
    if (i) o << ",";
    const auto& e = list[i];
    o << "{\"id\":\"" << JsonEscape(e.id)
      << "\",\"name\":\"" << JsonEscape(e.name)
      << "\",\"version\":\"" << JsonEscape(e.version)
      << "\",\"description\":\"" << JsonEscape(e.description)
      << "\",\"popup\":\"" << JsonEscape(e.popup_path)
      << "\",\"has_icon\":" << (e.icon_path.empty() ? "false" : "true")
      << ",\"enabled\":" << (e.enabled ? "true" : "false")
      << ",\"pinned\":" << (e.pinned ? "true" : "false")
      << ",\"unpacked\":" << (e.unpacked ? "true" : "false") << "}";
  }
  o << "]";
  return o.str();
}

std::string ExtensionIconPath(const std::string& profile_dir, const std::string& ext_id) {
  if (!ValidateProfileFolderName(profile_dir) || !ValidateProfileFolderName(ext_id)) return "";
  for (const auto& e : ReadChromeExtensions(profile_dir)) {
    if (e.id == ext_id) return e.icon_path;
  }
  return "";
}

}  // namespace qi
