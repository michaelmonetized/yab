// Safe read-only Chrome profile readers: History, Bookmarks, Favicons, Extensions.
#include "chrome_data.h"
#include "qi.h"
#include "theme.h"

#include <sqlite3.h>

#include <algorithm>
#include <cctype>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>

#include "include/cef_parser.h"
#include "include/cef_values.h"

namespace fs = std::filesystem;

namespace qi {
namespace {

std::string ReadFileStr(const std::string& path) {
  std::ifstream in(path);
  if (!in) return "";
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

// Chrome WebKit epoch: microseconds since 1601-01-01.
int64_t ChromeTimeToUnix(int64_t us) {
  constexpr int64_t kEpochDiffSec = 11644473600LL;
  if (us <= 0) return 0;
  return (us / 1000000LL) - kEpochDiffSec;
}

struct SqliteCopyCache {
  std::mutex mu;
  std::string src;
  fs::file_time_type mtime{};
  bool ready = false;
  std::string copy_path;
};

bool RefreshSqliteCopy(SqliteCopyCache& cache, const std::string& src, const std::string& name) {
  std::error_code ec;
  if (!fs::exists(src, ec)) return false;
  auto mt = fs::last_write_time(src, ec);
  if (ec) return false;
  if (cache.ready && cache.src == src && cache.mtime == mt && fs::exists(cache.copy_path, ec)) {
    return true;
  }
  MakeDirs(StateDir());
  std::string dest = StateDir() + "/" + name;
  fs::copy_file(src, dest, fs::copy_options::overwrite_existing, ec);
  if (ec) return false;
  fs::remove(dest + "-wal", ec);
  fs::remove(dest + "-shm", ec);
  if (fs::exists(src + "-wal", ec)) {
    fs::copy_file(src + "-wal", dest + "-wal", fs::copy_options::overwrite_existing, ec);
  }
  if (fs::exists(src + "-shm", ec)) {
    fs::copy_file(src + "-shm", dest + "-shm", fs::copy_options::overwrite_existing, ec);
  }
  cache.src = src;
  cache.mtime = mt;
  cache.copy_path = dest;
  cache.ready = true;
  return true;
}

SqliteCopyCache g_hist_cache;
SqliteCopyCache g_fav_cache;

void ReadBookmarkNodes(CefRefPtr<CefListValue> list,
                       const std::string& folder_name,
                       std::vector<BookmarkEntry>* out) {
  if (!list || !out) return;
  for (size_t i = 0; i < list->GetSize(); ++i) {
    auto d = list->GetDictionary(i);
    if (!d) continue;
    BookmarkEntry e;
    e.id = d->GetString("id");
    e.title = d->GetString("name");
    e.folder = folder_name;
    std::string type = d->GetString("type");
    if (type == "folder") {
      e.is_folder = true;
      ReadBookmarkNodes(d->GetList("children"), e.title, &e.children);
      out->push_back(std::move(e));
    } else if (type == "url") {
      e.url = d->GetString("url");
      if (!e.url.empty()) out->push_back(std::move(e));
    }
  }
}

void SerializeBookmarks(const std::vector<BookmarkEntry>& list, std::ostringstream& o) {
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
    SerializeBookmarks(b.children, o);
    o << "}";
  }
  o << "]";
}

std::string ResolveLocalizedName(const std::string& raw, const std::string& ext_dir) {
  if (raw.rfind("__MSG_", 0) != 0 || raw.size() < 9 || raw.substr(raw.size() - 2) != "__") {
    return raw;
  }
  std::string key = raw.substr(6, raw.size() - 8);
  for (const char* loc : {"en", "en_US", "en_GB"}) {
    std::string p = ext_dir + "/_locales/" + loc + "/messages.json";
    std::string text = ReadFileStr(p);
    if (text.empty()) continue;
    auto parsed = CefParseJSON(text, JSON_PARSER_RFC);
    if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) continue;
    auto dict = parsed->GetDictionary();
    CefDictionaryValue::KeyList keys;
    dict->GetKeys(keys);
    for (auto& k : keys) {
      if (Lower(k.ToString()) == Lower(key)) {
        if (auto entry = dict->GetDictionary(k)) {
          std::string msg = entry->GetString("message");
          if (!msg.empty()) return msg;
        }
      }
    }
  }
  return raw;
}

std::string BestIconFromDict(CefRefPtr<CefDictionaryValue> icons, const std::string& ext_dir) {
  if (!icons) return "";
  CefDictionaryValue::KeyList keys;
  icons->GetKeys(keys);
  int best_size = -1;
  std::string best_path;
  for (auto& k : keys) {
    int sz = std::atoi(k.ToString().c_str());
    std::string rel = icons->GetString(k);
    if (rel.empty()) continue;
    if (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
    std::string full = ext_dir + "/" + rel;
    if (!Exists(full)) continue;
    // Prefer 32-64px, otherwise largest available
    int score = (sz >= 32 && sz <= 64) ? (1000 + sz) : sz;
    if (score > best_size) {
      best_size = score;
      best_path = full;
    }
  }
  return best_path;
}

bool ParseExtensionDir(const std::string& ext_dir,
                       const std::string& id,
                       bool enabled,
                       bool pinned,
                       bool unpacked,
                       InstalledExtension* out) {
  std::string text = ReadFileStr(ext_dir + "/manifest.json");
  if (text.empty()) return false;
  auto parsed = CefParseJSON(text, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return false;
  auto m = parsed->GetDictionary();

  out->id = id;
  out->name = ResolveLocalizedName(m->GetString("name"), ext_dir);
  if (out->name.empty()) out->name = id;
  out->version = m->GetString("version");
  out->description = ResolveLocalizedName(m->GetString("description"), ext_dir);
  out->enabled = enabled;
  out->pinned = pinned;
  out->unpacked = unpacked;

  // Prefer crisp full-color manifest icons (e.g. LastPass red icon-48.png),
  // falling back to action.default_icon if manifest.icons is absent.
  out->icon_path = BestIconFromDict(m->GetDictionary("icons"), ext_dir);
  for (const char* act_key : {"action", "browser_action", "page_action"}) {
    if (auto act = m->GetDictionary(act_key)) {
      if (out->popup_path.empty()) out->popup_path = act->GetString("default_popup");
      if (out->icon_path.empty()) {
        if (act->GetType("default_icon") == VTYPE_DICTIONARY) {
          out->icon_path = BestIconFromDict(act->GetDictionary("default_icon"), ext_dir);
        } else if (act->GetType("default_icon") == VTYPE_STRING) {
          std::string rel = act->GetString("default_icon");
          if (!rel.empty() && rel[0] == '/') rel.erase(0, 1);
          if (Exists(ext_dir + "/" + rel)) out->icon_path = ext_dir + "/" + rel;
        }
      }
    }
  }
  return true;
}

}  // namespace

std::vector<HistoryEntry> QueryChromeHistory(const std::string& profile_dir,
                                             const std::string& query,
                                             int limit) {
  std::vector<HistoryEntry> rows;
  if (ActiveDataDir().empty() || profile_dir.empty()) return rows;
  std::string src = ActiveDataDir() + "/" + profile_dir + "/History";

  std::lock_guard<std::mutex> lock(g_hist_cache.mu);
  if (!RefreshSqliteCopy(g_hist_cache, src, "history-read.db")) return rows;

  sqlite3* db = nullptr;
  if (sqlite3_open_v2(g_hist_cache.copy_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    if (db) sqlite3_close(db);
    return rows;
  }

  sqlite3_stmt* stmt = nullptr;
  const char* sql = query.empty()
                        ? "SELECT url, title, visit_count, last_visit_time FROM urls "
                          "WHERE hidden = 0 AND url NOT LIKE 'qi://%' AND url NOT LIKE 'chrome-extension://%' "
                          "ORDER BY last_visit_time DESC LIMIT ?1"
                        : "SELECT url, title, visit_count, last_visit_time FROM urls "
                          "WHERE hidden = 0 AND url NOT LIKE 'qi://%' AND url NOT LIKE 'chrome-extension://%' "
                          "AND (url LIKE ?1 OR title LIKE ?1) "
                          "ORDER BY visit_count DESC, last_visit_time DESC LIMIT ?2";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    if (query.empty()) {
      sqlite3_bind_int(stmt, 1, limit);
    } else {
      std::string pat = "%" + query + "%";
      sqlite3_bind_text(stmt, 1, pat.c_str(), -1, SQLITE_TRANSIENT);
      sqlite3_bind_int(stmt, 2, limit);
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      const char* u = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
      const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
      if (!u || !*u) continue;
      HistoryEntry e;
      e.url = u;
      e.title = (t && *t) ? t : u;
      e.visit_count = sqlite3_column_int(stmt, 2);
      e.last_visit = ChromeTimeToUnix(sqlite3_column_int64(stmt, 3));
      rows.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
  }
  sqlite3_close(db);
  return rows;
}

std::vector<BookmarkEntry> ReadChromeBookmarks(const std::string& profile_dir) {
  std::vector<BookmarkEntry> out;
  if (ActiveDataDir().empty() || profile_dir.empty()) return out;
  std::string text = ReadFileStr(ActiveDataDir() + "/" + profile_dir + "/Bookmarks");
  if (text.empty()) return out;
  auto parsed = CefParseJSON(text, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return out;
  auto roots = parsed->GetDictionary()->GetDictionary("roots");
  if (!roots) return out;
  for (auto [key, label] : std::vector<std::pair<const char*, const char*>>{
           {"bookmark_bar", "Bookmarks Bar"},
           {"other", "Other Bookmarks"},
           {"synced", "Mobile Bookmarks"}}) {
    if (auto node = roots->GetDictionary(key)) {
      BookmarkEntry folder;
      folder.id = key;
      folder.title = label;
      folder.is_folder = true;
      ReadBookmarkNodes(node->GetList("children"), label, &folder.children);
      if (!folder.children.empty()) out.push_back(std::move(folder));
    }
  }
  return out;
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
  if (!bytes_out || !mime_out || ActiveDataDir().empty() || profile_dir.empty() || page_url.empty()) {
    return false;
  }
  std::string src = ActiveDataDir() + "/" + profile_dir + "/Favicons";
  std::lock_guard<std::mutex> lock(g_fav_cache.mu);
  if (!RefreshSqliteCopy(g_fav_cache, src, "favicons-read.db")) return false;

  sqlite3* db = nullptr;
  if (sqlite3_open_v2(g_fav_cache.copy_path.c_str(), &db, SQLITE_OPEN_READONLY, nullptr) != SQLITE_OK) {
    if (db) sqlite3_close(db);
    return false;
  }

  auto lookup = [&](const std::string& pattern, bool exact) -> bool {
    sqlite3_stmt* stmt = nullptr;
    const char* sql = exact
                          ? "SELECT fb.image_data FROM favicon_bitmaps fb "
                            "JOIN icon_mapping im ON fb.icon_id = im.icon_id "
                            "WHERE im.page_url = ?1 ORDER BY fb.width DESC LIMIT 1"
                          : "SELECT fb.image_data FROM favicon_bitmaps fb "
                            "JOIN icon_mapping im ON fb.icon_id = im.icon_id "
                            "WHERE im.page_url LIKE ?1 ORDER BY fb.width DESC LIMIT 1";
    bool ok = false;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, pattern.c_str(), -1, SQLITE_TRANSIENT);
      if (sqlite3_step(stmt) == SQLITE_ROW) {
        const void* blob = sqlite3_column_blob(stmt, 0);
        int n = sqlite3_column_bytes(stmt, 0);
        if (blob && n > 8) {
          bytes_out->assign(static_cast<const char*>(blob), static_cast<size_t>(n));
          const auto* b = reinterpret_cast<const unsigned char*>(bytes_out->data());
          if (b[0] == 0x89 && b[1] == 'P') *mime_out = "image/png";
          else if (b[0] == 0xFF && b[1] == 0xD8) *mime_out = "image/jpeg";
          else if (b[0] == 'R' && b[1] == 'I') *mime_out = "image/webp";
          else *mime_out = "image/x-icon";
          ok = true;
        }
      }
      sqlite3_finalize(stmt);
    }
    return ok;
  };

  bool found = lookup(page_url, true);
  if (!found) {
    auto scheme = page_url.find("://");
    if (scheme != std::string::npos) {
      auto slash = page_url.find('/', scheme + 3);
      std::string origin = slash == std::string::npos ? page_url : page_url.substr(0, slash);
      found = lookup(origin + "/%", false);
    }
  }
  sqlite3_close(db);
  return found;
}

std::vector<InstalledExtension> ReadChromeExtensions(const std::string& profile_dir) {
  std::vector<InstalledExtension> out;
  if (ActiveDataDir().empty() || profile_dir.empty()) return out;
  std::string prof_path = ActiveDataDir() + "/" + profile_dir;
  std::string pref_text = ReadFileStr(prof_path + "/Preferences");
  auto parsed = pref_text.empty() ? nullptr : CefParseJSON(pref_text, JSON_PARSER_RFC);
  if (!parsed || parsed->GetType() != VTYPE_DICTIONARY) return out;
  auto prefs = parsed->GetDictionary();
  auto ext_node = prefs->GetDictionary("extensions");
  if (!ext_node) return out;

  std::vector<std::string> pinned_order;
  std::set<std::string> pinned_set;
  if (auto plist = ext_node->GetList("pinned_extensions")) {
    for (size_t i = 0; i < plist->GetSize(); ++i) {
      std::string id = plist->GetString(i);
      if (!id.empty()) {
        pinned_order.push_back(id);
        pinned_set.insert(id);
      }
    }
  }

  auto settings = ext_node->GetDictionary("settings");
  if (!settings) return out;

  std::map<std::string, InstalledExtension> by_id;
  CefDictionaryValue::KeyList ids;
  settings->GetKeys(ids);
  for (auto& kid : ids) {
    std::string id = kid.ToString();
    auto entry = settings->GetDictionary(id);
    if (!entry) continue;
    // Skip built-in component extensions (location 5 or 10) unless visible
    int loc = entry->GetInt("location");
    if (loc == 5 || loc == 10) continue;
    int state = entry->HasKey("state") ? entry->GetInt("state") : 1;
    bool enabled = (state == 1);
    std::string path = entry->GetString("path");
    if (path.empty()) continue;
    bool unpacked = (loc == 4);  // LOAD / COMMAND_LINE
    std::string full_dir = (!path.empty() && path[0] == '/')
                               ? path
                               : (prof_path + "/Extensions/" + path);
    InstalledExtension ext;
    if (ParseExtensionDir(full_dir, id, enabled, pinned_set.count(id) > 0, unpacked, &ext)) {
      by_id[id] = std::move(ext);
    }
  }

  // Also check command-line --load-extension unpacked dirs if not yet in Preferences
  for (const auto& dir : UnpackedExtensionDirs()) {
    bool already = false;
    for (auto& [id, e] : by_id) {
      if (e.icon_path.rfind(dir, 0) == 0) already = true;
    }
    if (already) continue;
    InstalledExtension ext;
    std::string fake_id = "unpacked-" + fs::path(dir).filename().string();
    if (ParseExtensionDir(dir, fake_id, true, true, true, &ext)) {
      by_id[fake_id] = std::move(ext);
    }
  }

  // Order pinned extensions first in Chrome's exact pinned order, then enabled, then disabled.
  std::set<std::string> emitted;
  for (const auto& id : pinned_order) {
    auto it = by_id.find(id);
    if (it != by_id.end()) {
      out.push_back(it->second);
      emitted.insert(id);
    }
  }
  for (auto& [id, e] : by_id) {
    if (!emitted.count(id) && e.enabled) {
      out.push_back(e);
      emitted.insert(id);
    }
  }
  for (auto& [id, e] : by_id) {
    if (!emitted.count(id)) out.push_back(e);
  }
  return out;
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
  for (const auto& e : ReadChromeExtensions(profile_dir)) {
    if (e.id == ext_id) return e.icon_path;
  }
  return "";
}

}  // namespace qi
