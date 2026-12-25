#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "profile_compat.h"

#include "keyring_dbus.h"
#include "mini_json.h"
#include "paths.h"

#include <dbus/dbus.h>
#include <fcntl.h>
#include <linux/fs.h>
#include <signal.h>
#include <sqlite3.h>
#include <sys/ioctl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace qi {
namespace {

constexpr uint64_t kMaxProbeCopyBytes = 64ull * 1024ull * 1024ull;  // 64 MiB safety cap

std::string Lower(std::string s) {
  for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  return s;
}

std::string Trim(std::string s) {
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.erase(s.begin());
  while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.pop_back();
  return s;
}

std::string ReadSmallFile(const std::string& path,
                          size_t max_bytes = 2 * 1024 * 1024,
                          bool follow_symlinks = false) {
  int flags = O_RDONLY | O_CLOEXEC | (follow_symlinks ? 0 : O_NOFOLLOW);
  int fd = ::open(path.c_str(), flags);
  if (fd < 0) return "";
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || static_cast<size_t>(st.st_size) > max_bytes) {
    ::close(fd);
    return "";
  }
  std::string out;
  out.resize(static_cast<size_t>(st.st_size));
  size_t off = 0;
  while (off < out.size()) {
    ssize_t n = ::read(fd, out.data() + off, out.size() - off);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return "";
    }
    if (n == 0) break;
    off += static_cast<size_t>(n);
  }
  ::close(fd);
  out.resize(off);
  return out;
}

bool FileExists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0;
}

bool RegularFileSize(const std::string& path, uint64_t* size_out) {
  struct stat st {};
  if (::lstat(path.c_str(), &st) != 0 || !S_ISREG(st.st_mode)) return false;
  if (size_out) *size_out = static_cast<uint64_t>(st.st_size);
  return true;
}

struct TempDirGuard {
  std::string path;
  ~TempDirGuard() {
    if (!path.empty()) {
      std::error_code ec;
      fs::remove_all(path, ec);
    }
  }
};

std::string DefaultProbeBaseDir() {
  const char* cache = std::getenv("XDG_CACHE_HOME");
  std::string base;
  if (cache && cache[0]) {
    base = std::string(cache) + "/qi-cef";
  } else if (const char* home = std::getenv("HOME"); home && home[0]) {
    base = std::string(home) + "/.cache/qi-cef";
  }
  if (!base.empty()) {
    std::error_code ec;
    fs::create_directories(base, ec);
    if (!ec && ::access(base.c_str(), W_OK | X_OK) == 0) return base;
  }
  if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && rt[0]) {
    if (::access(rt, W_OK | X_OK) == 0) return std::string(rt);
  }
  return "/tmp";
}

// Copies a single sensitive DB file into a 0700 temp directory using O_NOFOLLOW|O_EXCL,
// trying zero-copy FICLONE reflink first and falling back to bounded read/write.
bool CopySensitiveFileBounded(const std::string& src,
                              const std::string& dst,
                              uint64_t max_bytes,
                              bool* too_large_out = nullptr) {
  if (too_large_out) *too_large_out = false;
  int src_fd = ::open(src.c_str(), O_RDONLY | O_CLOEXEC | O_NOFOLLOW);
  if (src_fd < 0) return false;
  struct stat st {};
  if (::fstat(src_fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(src_fd);
    return false;
  }
  if (static_cast<uint64_t>(st.st_size) > max_bytes) {
    ::close(src_fd);
    if (too_large_out) *too_large_out = true;
    return false;
  }
  int dst_fd = ::open(dst.c_str(), O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (dst_fd < 0) {
    ::close(src_fd);
    return false;
  }

  bool copied = (::ioctl(dst_fd, FICLONE, src_fd) == 0);
  if (!copied) {
    char buf[65536];
    uint64_t total = 0;
    bool ok = true;
    while (ok) {
      ssize_t n = ::read(src_fd, buf, sizeof(buf));
      if (n < 0) {
        if (errno == EINTR) continue;
        ok = false;
        break;
      }
      if (n == 0) break;
      total += static_cast<uint64_t>(n);
      if (total > max_bytes) {
        if (too_large_out) *too_large_out = true;
        ok = false;
        break;
      }
      const char* p = buf;
      ssize_t left = n;
      while (left > 0) {
        ssize_t w = ::write(dst_fd, p, static_cast<size_t>(left));
        if (w < 0) {
          if (errno == EINTR) continue;
          ok = false;
          break;
        }
        p += w;
        left -= w;
      }
    }
    copied = ok;
  }

  ::close(src_fd);
  if (::close(dst_fd) != 0) copied = false;
  if (!copied) ::unlink(dst.c_str());
  return copied;
}

std::string EncodeSqliteFileUri(const std::string& path, bool immutable) {
  std::string out = "file:";
  static const char kHex[] = "0123456789ABCDEF";
  for (unsigned char c : path) {
    if (c == '?' || c == '#' || c == '%') {
      out.push_back('%');
      out.push_back(kHex[(c >> 4) & 0xF]);
      out.push_back(kHex[c & 0xF]);
    } else {
      out.push_back(static_cast<char>(c));
    }
  }
  out += immutable ? "?mode=ro&immutable=1" : "?mode=ro";
  return out;
}

void InspectCopiedSqliteDb(const std::string& src_path,
                           const std::string& temp_dir,
                           const std::string& copy_name,
                           bool is_cookies,
                           int cef_chromium_major,
                           ProfileCryptoInfo* info) {
  uint64_t sz = 0;
  if (!RegularFileSize(src_path, &sz)) return;
  if (is_cookies) info->has_cookies_db = true;
  else info->has_login_db = true;
  if (sz == 0) return;

  // A non-empty hot rollback journal means an active writer or crash recovery state;
  // fail closed as unknown rather than guessing from partial data.
  uint64_t jsz = 0;
  if (RegularFileSize(src_path + "-journal", &jsz) && jsz > 0) {
    info->unknown = true;
    return;
  }

  const std::string dst = temp_dir + "/" + copy_name;
  bool too_large = false;
  if (!CopySensitiveFileBounded(src_path, dst, kMaxProbeCopyBytes, &too_large)) {
    info->unknown = true;
    return;
  }

  bool has_wal = false;
  uint64_t wal_sz = 0;
  if (RegularFileSize(src_path + "-wal", &wal_sz) && wal_sz > 0) {
    if (!CopySensitiveFileBounded(src_path + "-wal", dst + "-wal", kMaxProbeCopyBytes, &too_large)) {
      info->unknown = true;
      return;
    }
    has_wal = true;
  }

  const std::string uri = EncodeSqliteFileUri(dst, !has_wal);
  sqlite3* db = nullptr;
  int rc = sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
  if (rc != SQLITE_OK || !db) {
    if (db) sqlite3_close(db);
    info->unknown = true;
    return;
  }
  sqlite3_busy_timeout(db, 50);
  sqlite3_exec(db, "PRAGMA query_only = ON;", nullptr, nullptr, nullptr);

  if (is_cookies) {
    sqlite3_stmt* mstmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT key, value FROM meta", -1, &mstmt, nullptr) == SQLITE_OK) {
      while (sqlite3_step(mstmt) == SQLITE_ROW) {
        const char* k = reinterpret_cast<const char*>(sqlite3_column_text(mstmt, 0));
        const char* v = reinterpret_cast<const char*>(sqlite3_column_text(mstmt, 1));
        if (!k || !v) continue;
        if (std::strcmp(k, "version") == 0) {
          info->cookie_schema_version = std::atoi(v);
        } else if (std::strcmp(k, "last_compatible_version") == 0) {
          info->cookie_last_compatible_version = std::atoi(v);
        }
      }
      sqlite3_finalize(mstmt);
    }
    // Bundled CEF (Chromium 156/158) supports Cookies schema up to v24.
    (void)cef_chromium_major;
    constexpr int kMaxSupportedCookieSchema = 24;
    if (info->cookie_last_compatible_version > kMaxSupportedCookieSchema) {
      info->schema_too_new = true;
    }
  }

  // Strictly metadata-only queries: read ONLY the 3-byte encryption tag prefix
  // (never selects names, hosts, URLs, or full values). Uses fast EXISTS checks
  // per tag so older v11 rows are never hidden behind >=64 newer v10 rows.
  const char* table = is_cookies ? "cookies" : "logins";
  const char* col = is_cookies ? "encrypted_value" : "password_value";
  bool table_exists = false;
  {
    sqlite3_stmt* tstmt = nullptr;
    if (sqlite3_prepare_v2(db, "SELECT 1 FROM sqlite_master WHERE type='table' AND name=?1 LIMIT 1",
                           -1, &tstmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(tstmt, 1, table, -1, SQLITE_STATIC);
      table_exists = (sqlite3_step(tstmt) == SQLITE_ROW);
      sqlite3_finalize(tstmt);
    } else {
      info->unknown = true;
      sqlite3_close(db);
      return;
    }
  }

  if (table_exists) {
    auto check_prefix = [&](const char* hex_prefix, int plen, bool* flag_out) {
      std::string sql = std::string("SELECT 1 FROM ") + table + " WHERE substr(" + col + ", 1, " +
                        std::to_string(plen) + ") = X'" + hex_prefix + "' LIMIT 1";
      sqlite3_stmt* stmt = nullptr;
      int prc = sqlite3_prepare_v2(db, sql.c_str(), -1, &stmt, nullptr);
      if (prc == SQLITE_OK) {
        int step_rc = sqlite3_step(stmt);
        if (step_rc == SQLITE_ROW) {
          *flag_out = true;
        } else if (step_rc != SQLITE_DONE) {
          info->unknown = true;
        }
        sqlite3_finalize(stmt);
      } else {
        info->unknown = true;
      }
    };
    check_prefix("763131", 3, &info->has_v11);          // "v11"
    check_prefix("763130", 3, &info->has_v10);          // "v10"
    check_prefix("763132", 3, &info->has_portal_prefix);  // "v12"
    check_prefix("7065", 2, &info->has_portal_prefix);    // "pe"
  }

  sqlite3_close(db);
}

struct PrivateBusGuard {
  DBusConnection* conn = nullptr;
  ~PrivateBusGuard() {
    if (conn) {
      dbus_connection_close(conn);
      dbus_connection_unref(conn);
    }
  }
};

bool CallNameHasOwner(DBusConnection* conn, const char* name, int timeout_ms, bool* err_out) {
  DBusMessage* req = dbus_message_new_method_call(
      "org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner");
  if (!req) {
    if (err_out) *err_out = true;
    return false;
  }
  dbus_message_append_args(req, DBUS_TYPE_STRING, &name, DBUS_TYPE_INVALID);
  DBusError err;
  dbus_error_init(&err);
  DBusMessage* rep = dbus_connection_send_with_reply_and_block(conn, req, timeout_ms, &err);
  dbus_message_unref(req);
  if (dbus_error_is_set(&err) || !rep) {
    dbus_error_free(&err);
    if (rep) dbus_message_unref(rep);
    if (err_out) *err_out = true;
    return false;
  }
  dbus_bool_t owned = FALSE;
  if (!dbus_message_get_args(rep, &err, DBUS_TYPE_BOOLEAN, &owned, DBUS_TYPE_INVALID)) {
    dbus_error_free(&err);
    dbus_message_unref(rep);
    if (err_out) *err_out = true;
    return false;
  }
  dbus_message_unref(rep);
  return owned != FALSE;
}

bool QueryDefaultCollectionLocked(DBusConnection* conn,
                                  int timeout_ms,
                                  bool* locked_out,
                                  bool* err_out) {
  if (locked_out) *locked_out = false;
  DBusMessage* req = dbus_message_new_method_call("org.freedesktop.secrets",
                                                  "/org/freedesktop/secrets/aliases/default",
                                                  "org.freedesktop.DBus.Properties",
                                                  "Get");
  if (!req) {
    if (err_out) *err_out = true;
    return false;
  }
  dbus_message_set_auto_start(req, FALSE);
  const char* iface = "org.freedesktop.Secret.Collection";
  const char* prop = "Locked";
  dbus_message_append_args(
      req, DBUS_TYPE_STRING, &iface, DBUS_TYPE_STRING, &prop, DBUS_TYPE_INVALID);
  DBusError err;
  dbus_error_init(&err);
  DBusMessage* rep = dbus_connection_send_with_reply_and_block(conn, req, timeout_ms, &err);
  dbus_message_unref(req);
  if (dbus_error_is_set(&err) || !rep) {
    // UnknownObject means no default collection exists yet (not locked, just empty).
    if (dbus_error_is_set(&err) &&
        (!err.name || std::strcmp(err.name, "org.freedesktop.DBus.Error.UnknownObject") != 0)) {
      if (err_out) *err_out = true;
    }
    dbus_error_free(&err);
    if (rep) dbus_message_unref(rep);
    return false;
  }
  DBusMessageIter it;
  if (dbus_message_iter_init(rep, &it) && dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_VARIANT) {
    DBusMessageIter var;
    dbus_message_iter_recurse(&it, &var);
    if (dbus_message_iter_get_arg_type(&var) == DBUS_TYPE_BOOLEAN) {
      dbus_bool_t locked = FALSE;
      dbus_message_iter_get_basic(&var, &locked);
      if (locked_out) *locked_out = (locked != FALSE);
      dbus_message_unref(rep);
      return true;
    }
  }
  dbus_message_unref(rep);
  if (err_out) *err_out = true;
  return false;
}

bool SearchSecretItemsMetadata(DBusConnection* conn,
                               const std::string& target_app,
                               bool include_schema,
                               int timeout_ms,
                               bool* found_out,
                               bool* err_out) {
  if (found_out) *found_out = false;
  DBusMessage* req = dbus_message_new_method_call("org.freedesktop.secrets",
                                                  "/org/freedesktop/secrets",
                                                  "org.freedesktop.Secret.Service",
                                                  "SearchItems");
  if (!req) {
    if (err_out) *err_out = true;
    return false;
  }
  dbus_message_set_auto_start(req, FALSE);
  DBusMessageIter root;
  DBusMessageIter arr;
  dbus_message_iter_init_append(req, &root);
  dbus_message_iter_open_container(&root, DBUS_TYPE_ARRAY, "{ss}", &arr);
  auto append_kv = [&](const char* k, const char* v) {
    DBusMessageIter ent;
    dbus_message_iter_open_container(&arr, DBUS_TYPE_DICT_ENTRY, nullptr, &ent);
    dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &k);
    dbus_message_iter_append_basic(&ent, DBUS_TYPE_STRING, &v);
    dbus_message_iter_close_container(&arr, &ent);
  };
  append_kv("application", target_app.c_str());
  if (include_schema) {
    append_kv("xdg:schema", "chrome_libsecret_os_crypt_password_v2");
  }
  dbus_message_iter_close_container(&root, &arr);

  DBusError err;
  dbus_error_init(&err);
  DBusMessage* rep = dbus_connection_send_with_reply_and_block(conn, req, timeout_ms, &err);
  dbus_message_unref(req);
  if (dbus_error_is_set(&err) || !rep) {
    dbus_error_free(&err);
    if (rep) dbus_message_unref(rep);
    if (err_out) *err_out = true;
    return false;
  }

  // Service.SearchItems returns (ao unlocked, ao locked): object paths only, never secrets!
  bool any = false;
  DBusMessageIter it;
  if (dbus_message_iter_init(rep, &it)) {
    for (int idx = 0; idx < 2; ++idx) {
      if (dbus_message_iter_get_arg_type(&it) == DBUS_TYPE_ARRAY) {
        DBusMessageIter sub;
        dbus_message_iter_recurse(&it, &sub);
        if (dbus_message_iter_get_arg_type(&sub) == DBUS_TYPE_OBJECT_PATH) {
          any = true;
        }
      }
      if (!dbus_message_iter_next(&it)) break;
    }
  }
  dbus_message_unref(rep);
  if (found_out) *found_out = any;
  return true;
}

bool IsKeyringStoreValue(const std::string& store) {
  std::string s = Lower(store);
  return s == "gnome-libsecret" || s == "gnome" || s == "gnome-keyring" ||
         s == "kwallet" || s == "kwallet5" || s == "kwallet6";
}

bool IsKWalletStoreValue(const std::string& store) {
  std::string s = Lower(store);
  return s == "kwallet" || s == "kwallet5" || s == "kwallet6";
}

}  // namespace

std::string CanonicalBrowserRootId(const std::string& raw) {
  std::string s = Lower(Trim(raw));
  if (s == "chromium" || s == "chromium-browser") return "chromium";
  if (s == "chrome" || s == "google-chrome" || s == "google-chrome-stable") {
    return "google-chrome";
  }
  if (s == "chrome-beta" || s == "google-chrome-beta") return "google-chrome-beta";
  if (s == "brave" || s == "brave-browser") return "brave";
  if (s == "vivaldi" || s == "vivaldi-stable") return "vivaldi";
  if (s == "qi") return "qi";
  return "";
}

bool ValidateProfileFolderName(const std::string& name) {
  if (name.empty() || name.size() > 255) return false;
  if (name == "." || name == ".." || name.find("..") != std::string::npos) return false;
  if (name.front() == ' ' || name.back() == ' ') return false;
  bool has_non_space = false;
  for (unsigned char c : name) {
    if (c < 0x20 || c == 0x7f) return false;
    if (c == '/' || c == '\\' || c == '%' || c == '+' || c == '?' || c == '#') return false;
    if (c != ' ') has_non_space = true;
  }
  return has_non_space;
}

bool IsFlatpakOrSnapPath(const std::string& path) {
  if (path.empty()) return false;
  if (path.find("/.var/app/") != std::string::npos) return true;
  const std::string home_snap = HomeDir() + "/snap/";
  if (path.rfind(home_snap, 0) == 0) return true;
  // Also recognize standard /home/<user>/snap/ paths regardless of HOME override.
  if (path.rfind("/home/", 0) == 0) {
    auto slash = path.find('/', 6);
    if (slash != std::string::npos && path.compare(slash, 6, "/snap/") == 0) return true;
  }
  return false;
}

std::string CanonicalPathStr(const std::string& path) {
  std::error_code ec;
  fs::path c = fs::weakly_canonical(fs::path(path), ec);
  return (!ec && !c.empty()) ? c.string() : path;
}

std::string Fnv1aHex(const std::string& input) {
  uint64_t h = 14695981039346656037ull;
  for (unsigned char c : input) {
    h ^= c;
    h *= 1099511628211ull;
  }
  char buf[17];
  std::snprintf(buf, sizeof(buf), "%016llx", static_cast<unsigned long long>(h));
  return buf;
}

KeyringIdentity KeyringIdentityForRoot(const std::string& root_id,
                                       const std::string& user_data_dir,
                                       const std::string& explicit_override) {
  std::string ov = Lower(Trim(explicit_override));
  if (!ov.empty()) {
    if (ov == "chrome" || ov == "google-chrome" || ov == "google-chrome-beta") {
      return {"chrome", "Chrome Safe Storage", "Chrome Keys"};
    }
    if (ov == "brave" || ov == "brave-browser") {
      return {"brave", "Brave Safe Storage", "Brave Keys"};
    }
    if (ov == "chromium" || ov == "none" || ov == "default") {
      return {"chromium", "Chromium Safe Storage", "Chromium Keys"};
    }
  }

  std::string cid = CanonicalBrowserRootId(root_id);
  if (cid == "google-chrome" || cid == "google-chrome-beta") {
    return {"chrome", "Chrome Safe Storage", "Chrome Keys"};
  }
  if (cid == "brave") {
    return {"brave", "Brave Safe Storage", "Brave Keys"};
  }
  if (cid == "chromium" || cid == "vivaldi" || cid == "qi") {
    return {"chromium", "Chromium Safe Storage", "Chromium Keys"};
  }

  // Infer browser family from --user-data-dir path for custom roots.
  if (!user_data_dir.empty()) {
    std::string p = Lower(CanonicalPathStr(user_data_dir));
    if (p.find("/google-chrome") != std::string::npos) {
      return {"chrome", "Chrome Safe Storage", "Chrome Keys"};
    }
    if (p.find("/bravesoftware/brave-browser") != std::string::npos) {
      return {"brave", "Brave Safe Storage", "Brave Keys"};
    }
  }
  return {"chromium", "Chromium Safe Storage", "Chromium Keys"};
}

std::string ResolveFlagsFilePath(const std::string& root_id, const std::string& config_dir) {
  if (config_dir.empty()) return "";
  std::string cid = CanonicalBrowserRootId(root_id);
  if (cid == "chromium") return config_dir + "/chromium-flags.conf";
  if (cid == "google-chrome") {
    std::string primary = config_dir + "/chrome-flags.conf";
    if (FileExists(primary)) return primary;
    std::string alt = config_dir + "/google-chrome-flags.conf";
    if (FileExists(alt)) return alt;
    return primary;
  }
  if (cid == "google-chrome-beta") return config_dir + "/chrome-beta-flags.conf";
  if (cid == "brave") {
    std::string primary = config_dir + "/brave-flags.conf";
    if (FileExists(primary)) return primary;
    std::string alt = config_dir + "/brave-browser-flags.conf";
    if (FileExists(alt)) return alt;
    return primary;
  }
  if (cid == "vivaldi") {
    std::string primary = config_dir + "/vivaldi-flags.conf";
    if (FileExists(primary)) return primary;
    std::string alt = config_dir + "/vivaldi-stable-flags.conf";
    if (FileExists(alt)) return alt;
    return primary;
  }
  return "";
}

bool IsAllowedBrowserFlag(const std::string& key) {
  static const char* const kAllowed[] = {
      "password-store",   "enable-features",      "disable-features",
      "load-extension",   "gtk-version",          "oauth2-client-id",
      "oauth2-client-secret",
  };
  for (const char* k : kAllowed) {
    if (key == k) return true;
  }
  return false;
}

std::vector<ParsedFlag> ParseFlagsFileText(const std::string& content) {
  std::vector<ParsedFlag> out;
  std::istringstream in(content);
  std::string line;
  while (std::getline(in, line)) {
    if (!line.empty() && line.back() == '\r') line.pop_back();
    std::vector<std::string> tokens;
    std::string cur;
    bool in_token = false;
    bool in_single = false;
    bool in_double = false;
    bool unclosed = false;

    for (size_t i = 0; i < line.size(); ++i) {
      char c = line[i];
      if (in_single) {
        if (c == '\'') {
          in_single = false;
        } else {
          cur.push_back(c);
        }
        continue;
      }
      if (in_double) {
        if (c == '"') {
          in_double = false;
        } else if (c == '\\' && i + 1 < line.size()) {
          char next = line[i + 1];
          if (next == '"' || next == '\\') {
            cur.push_back(next);
            ++i;
          } else {
            cur.push_back(c);
          }
        } else {
          cur.push_back(c);
        }
        continue;
      }

      if (c == '#' && !in_token) {
        break;  // Comment starts at token boundary.
      }
      if (std::isspace(static_cast<unsigned char>(c))) {
        if (in_token) {
          tokens.push_back(std::move(cur));
          cur.clear();
          in_token = false;
        }
        continue;
      }
      if (c == '\'') {
        in_single = true;
        in_token = true;
        continue;
      }
      if (c == '"') {
        in_double = true;
        in_token = true;
        continue;
      }
      if (c == '\\' && i + 1 < line.size()) {
        cur.push_back(line[++i]);
        in_token = true;
        continue;
      }
      cur.push_back(c);
      in_token = true;
    }

    if (in_single || in_double) {
      unclosed = true;
    }
    if (!unclosed && in_token) {
      tokens.push_back(std::move(cur));
    }
    if (unclosed) continue;

    for (const auto& tok : tokens) {
      if (tok.rfind("--", 0) != 0 || tok.size() <= 2) continue;
      std::string kv = tok.substr(2);
      auto eq = kv.find('=');
      ParsedFlag pf;
      if (eq == std::string::npos) {
        pf.key = kv;
        pf.has_value = false;
      } else {
        pf.key = kv.substr(0, eq);
        pf.value = kv.substr(eq + 1);
        pf.has_value = true;
      }
      if (!pf.key.empty()) out.push_back(std::move(pf));
    }
  }
  return out;
}

std::string ExtractPasswordStoreFromFlagsFile(const std::string& flags_file_path) {
  if (flags_file_path.empty()) return "";
  std::string text = ReadSmallFile(flags_file_path, 256 * 1024, true);
  if (text.empty()) return "";
  std::string result;
  for (const auto& pf : ParseFlagsFileText(text)) {
    if (pf.key == "password-store" && pf.has_value) {
      result = Trim(pf.value);
    }
  }
  return result;
}

std::string MergeCommaFeatureList(const std::string& existing, const std::string& extra) {
  std::vector<std::string> items;
  std::set<std::string> seen;
  auto ingest = [&](const std::string& src) {
    std::istringstream in(src);
    std::string part;
    while (std::getline(in, part, ',')) {
      std::string t = Trim(part);
      if (t.empty() || !seen.insert(t).second) continue;
      items.push_back(std::move(t));
    }
  };
  ingest(existing);
  ingest(extra);
  std::string out;
  for (size_t i = 0; i < items.size(); ++i) {
    if (i) out.push_back(',');
    out += items[i];
  }
  return out;
}

void SweepStaleProbeDirs(const std::string& probe_base_dir) {
  const std::string base = probe_base_dir.empty() ? DefaultProbeBaseDir() : probe_base_dir;
  std::error_code ec;
  if (!fs::is_directory(base, ec)) return;
  const time_t now = std::time(nullptr);
  for (auto& ent : fs::directory_iterator(base, ec)) {
    std::string name = ent.path().filename().string();
    const std::string prefix = ".qi-probe-";
    if (name.rfind(prefix, 0) != 0) continue;
    // Remove if older than 10 minutes even if PID was reused.
    struct stat st {};
    bool expired = (::lstat(ent.path().c_str(), &st) == 0 && (now - st.st_mtime) > 600);
    if (!expired) {
      std::string rest = name.substr(prefix.size());
      auto dash = rest.find('-');
      if (dash != std::string::npos && dash > 0) {
        std::string pid_str = rest.substr(0, dash);
        bool digits = true;
        for (char c : pid_str) digits = digits && std::isdigit(static_cast<unsigned char>(c));
        if (digits) {
          long pid = std::atol(pid_str.c_str());
          if (pid == getpid()) continue;
          if (pid > 0 && ::kill(static_cast<pid_t>(pid), 0) == 0) continue;
          if (pid > 0 && errno != ESRCH) continue;
        }
      }
    }
    std::error_code rem_ec;
    fs::remove_all(ent.path(), rem_ec);
  }
}

ProfileCryptoInfo InspectProfileCrypto(const std::string& user_data_dir,
                                       const std::string& profile_dir,
                                       int cef_chromium_major,
                                       const std::string& probe_base_dir) {
  ProfileCryptoInfo info;
  info.is_sandboxed_path = IsFlatpakOrSnapPath(user_data_dir);
  if (user_data_dir.empty()) return info;

  // Check Local State for SecretPortalKeyProvider token (presence only, never log value).
  std::string ls_text = ReadSmallFile(user_data_dir + "/Local State", 4 * 1024 * 1024);
  if (!ls_text.empty()) {
    JsonValue root;
    if (ParseJson(ls_text, &root) && root.IsObject()) {
      if (const JsonValue* oc = root.Find("os_crypt"); oc && oc->IsObject()) {
        if (const JsonValue* portal = oc->Find("portal"); portal && portal->IsObject()) {
          if (!portal->GetString("token").empty()) {
            info.has_portal_token = true;
          }
        }
      }
    }
  }

  if (!ValidateProfileFolderName(profile_dir)) return info;
  const std::string pdir = user_data_dir + "/" + profile_dir;

  std::string cookies_path = pdir + "/Network/Cookies";
  if (!RegularFileSize(cookies_path, nullptr)) {
    cookies_path = pdir + "/Cookies";
    if (!RegularFileSize(cookies_path, nullptr)) cookies_path.clear();
  }
  std::string login_path = pdir + "/Login Data";
  if (!RegularFileSize(login_path, nullptr)) login_path.clear();

  if (cookies_path.empty() && login_path.empty()) return info;

  const std::string base = probe_base_dir.empty() ? DefaultProbeBaseDir() : probe_base_dir;
  std::error_code ec;
  fs::create_directories(base, ec);
  SweepStaleProbeDirs(base);

  std::string tmpl = base + "/.qi-probe-" + std::to_string(static_cast<long long>(getpid())) + "-XXXXXX";
  std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
  tmpl_buf.push_back('\0');
  char* made = ::mkdtemp(tmpl_buf.data());
  if (!made) {
    info.unknown = true;
    return info;
  }
  ::chmod(made, 0700);
  TempDirGuard guard{made};

  if (!cookies_path.empty()) {
    InspectCopiedSqliteDb(cookies_path, guard.path, "cookies.db", true, cef_chromium_major, &info);
  }
  if (!login_path.empty()) {
    InspectCopiedSqliteDb(login_path, guard.path, "logins.db", false, cef_chromium_major, &info);
  }
  return info;
}

KeyringProbeResult ProbeKeyringStatus(const std::string& target_app, int timeout_ms) {
  KeyringProbeResult res;
  const char* bus_addr = std::getenv("DBUS_SESSION_BUS_ADDRESS");
  const char* rt = std::getenv("XDG_RUNTIME_DIR");
  const bool has_bus_env = (bus_addr && bus_addr[0]) ||
                           (rt && rt[0] && FileExists(std::string(rt) + "/bus"));
  if (!has_bus_env) return res;

  // Bypass our own libqi_keyring.so interposer on this thread so runtime probes
  // for inactive roots (e.g. Chromium while running on Chrome) are never rewritten.
  struct BypassGuard {
    BypassGuard() { qi_keyring_set_thread_bypass(1); }
    ~BypassGuard() { qi_keyring_set_thread_bypass(0); }
  } bypass;

  dbus_threads_init_default();

  DBusError err;
  dbus_error_init(&err);
  PrivateBusGuard bus;
  bus.conn = dbus_bus_get_private(DBUS_BUS_SESSION, &err);
  if (dbus_error_is_set(&err) || !bus.conn) {
    dbus_error_free(&err);
    res.probe_error = true;
    return res;
  }
  dbus_connection_set_exit_on_disconnect(bus.conn, FALSE);
  res.bus_available = true;

  bool call_err = false;
  res.secret_service_running = CallNameHasOwner(bus.conn, "org.freedesktop.secrets", timeout_ms, &call_err);
  if (!call_err) {
    res.kwallet6_running = CallNameHasOwner(bus.conn, "org.kde.kwalletd6", timeout_ms, &call_err);
  }
  if (!call_err) {
    res.kwallet5_running = CallNameHasOwner(bus.conn, "org.kde.kwalletd5", timeout_ms, &call_err);
  }
  if (call_err) {
    res.probe_error = true;
    return res;
  }

  if (res.secret_service_running) {
    bool lock_err = false;
    QueryDefaultCollectionLocked(bus.conn, timeout_ms, &res.secret_collection_locked, &lock_err);
    if (lock_err) {
      res.probe_error = true;
      return res;
    }

    const std::string app = target_app.empty() ? "chromium" : target_app;
    bool found = false;
    bool search_err = false;
    if (SearchSecretItemsMetadata(bus.conn, app, true, timeout_ms, &found, &search_err) && found) {
      res.secret_item_found = true;
    } else if (!search_err) {
      if (SearchSecretItemsMetadata(bus.conn, app, false, timeout_ms, &found, &search_err) && found) {
        res.secret_item_found = true;
      }
    }
    if (search_err) res.probe_error = true;
  }
  return res;
}

std::string DesktopDefaultStore(const std::string& xdg_current_desktop) {
  std::istringstream in(xdg_current_desktop);
  std::string tok;
  while (std::getline(in, tok, ':')) {
    std::string d = Lower(Trim(tok));
    if (d == "gnome" || d == "cinnamon" || d == "x-cinnamon" || d == "pantheon" ||
        d == "unity" || d == "xfce" || d == "lxqt") {
      return "gnome-libsecret";
    }
    if (d == "kde" || d == "plasma") {
      return "kwallet";
    }
  }
  return "basic";
}

LaunchDecision DecideProfileLaunch(const std::string& root_id,
                                   const std::string& root_label,
                                   const std::string& user_data_dir,
                                   const std::string& explicit_cli_store,
                                   const std::string& flags_file_store,
                                   const std::string& explicit_keyring_override,
                                   const std::string& xdg_current_desktop,
                                   const ProfileCryptoInfo& crypto,
                                   const KeyringProbeResult& probe,
                                   bool is_snapshot) {
  LaunchDecision d;
  d.keyring = KeyringIdentityForRoot(root_id, user_data_dir, explicit_keyring_override);
  const std::string cid = CanonicalBrowserRootId(root_id);

  if (cid == "qi") {
    d.store_source = "default";
    d.keyring_status = "qi-default";
    d.summary_line = "store=default (qi), keyring_app=chromium, keyring=qi-default";
    return d;
  }

  // 1. Determine effective password store with strict precedence:
  //    CLI > flags file > desktop auto-detect > v11 auto-select on OTHER desktops.
  const std::string cli_store = Lower(Trim(explicit_cli_store));
  const std::string cfg_store = Lower(Trim(flags_file_store));
  const std::string desk_store = DesktopDefaultStore(xdg_current_desktop);

  auto resolve_kwallet = [&]() -> std::string {
    if (probe.kwallet6_running) return "kwallet6";
    if (probe.kwallet5_running) return "kwallet5";
    return "kwallet6";
  };

  if (!cli_store.empty() && cli_store != "detect") {
    d.effective_password_store = (cli_store == "kwallet") ? resolve_kwallet() : cli_store;
    d.store_source = "cli";
  } else if (!cfg_store.empty() && cfg_store != "detect") {
    d.effective_password_store = (cfg_store == "kwallet") ? resolve_kwallet() : cfg_store;
    d.store_source = "flags";
  } else if (desk_store != "basic") {
    d.effective_password_store = (desk_store == "kwallet") ? resolve_kwallet() : desk_store;
    d.store_source = "desktop";
  } else if (crypto.has_v11) {
    if (probe.secret_service_running) {
      d.effective_password_store = "gnome-libsecret";
      d.store_source = "auto-v11";
    } else if (probe.kwallet6_running) {
      d.effective_password_store = "kwallet6";
      d.store_source = "auto-v11";
    } else if (probe.kwallet5_running) {
      d.effective_password_store = "kwallet5";
      d.store_source = "auto-v11";
    } else {
      d.effective_password_store = "basic";
      d.store_source = "default";
    }
  } else {
    d.effective_password_store = "";
    d.store_source = "default";
  }

  const bool uses_keyring = IsKeyringStoreValue(d.effective_password_store);
  const bool uses_kwallet = IsKWalletStoreValue(d.effective_password_store);
  const bool is_foreign = d.keyring.needs_remap();
  const bool requested_kwallet_running =
      (d.effective_password_store == "kwallet6")
          ? probe.kwallet6_running
          : ((d.effective_password_store == "kwallet5")
                 ? probe.kwallet5_running
                 : (probe.kwallet6_running || probe.kwallet5_running));

  d.activate_keyring_shim = is_foreign && uses_keyring;
  d.disable_secret_portal_encryption = !crypto.is_portal_isolated();

  // 2. Compute concise keyring status label for --list-profiles and UI.
  if (crypto.has_portal_crypto()) {
    d.keyring_status = "portal-isolated";
  } else if (crypto.is_sandboxed_path) {
    d.keyring_status = "sandboxed (snapshot only)";
  } else if (crypto.schema_too_new) {
    d.keyring_status = "newer-cookie-schema";
  } else if (!uses_keyring && !crypto.has_v11) {
    d.keyring_status = crypto.has_v10 ? "v10/basic" : "basic";
  } else if (uses_kwallet) {
    d.keyring_status = requested_kwallet_running ? "kwallet" : "no KWallet on D-Bus";
  } else if (!probe.bus_available || !probe.secret_service_running) {
    d.keyring_status = "no Secret Service on D-Bus";
  } else if (probe.secret_collection_locked) {
    d.keyring_status = "locked";
  } else if (probe.probe_error) {
    d.keyring_status = "keyring probe failed";
  } else if (probe.secret_item_found) {
    d.keyring_status = "unlocked";
  } else {
    d.keyring_status = "missing key (" + d.keyring.app_name + ")";
  }

  // 3. Data-loss safety guards for live profiles (fail closed -> snapshot).
  const bool unverified_custom_or_vivaldi =
      (cid == "vivaldi" || (cid.empty() && !is_foreign)) && explicit_keyring_override.empty();
  if (!is_snapshot) {
    if (crypto.has_portal_crypto()) {
      d.force_snapshot = true;
      d.force_snapshot_reason =
          root_label + " uses sandbox portal encryption (cookies are unreadable outside its sandbox); opening a safe snapshot";
    } else if (crypto.is_sandboxed_path) {
      d.force_snapshot = true;
      d.force_snapshot_reason =
          root_label + " is a sandboxed Flatpak/Snap profile; opening a safe snapshot";
    } else if (crypto.schema_too_new) {
      d.force_snapshot = true;
      d.force_snapshot_reason =
          root_label + " uses a newer Cookies schema (v" +
          std::to_string(crypto.cookie_last_compatible_version) +
          ") than this CEF build supports; opening a safe snapshot";
    } else if (crypto.unknown) {
      d.force_snapshot = true;
      d.force_snapshot_reason =
          "couldn't verify " + root_label + "'s cookie encryption state safely; opening a safe snapshot";
    } else if (crypto.has_v11) {
      if (unverified_custom_or_vivaldi) {
        d.force_snapshot = true;
        d.force_snapshot_reason =
            root_label + " has v11 data with unverified keyring identity (pass --keyring-app=chrome|brave|chromium for live); opening a safe snapshot";
      } else if (d.effective_password_store == "basic" || d.effective_password_store.empty()) {
        if (!cli_store.empty() && cli_store == "basic") {
          d.force_snapshot = true;
          d.force_snapshot_reason =
              root_label + " has keyring-encrypted (v11) data but --password-store=basic was selected; opening a safe snapshot";
        } else {
          d.force_snapshot = true;
          d.force_snapshot_reason =
              root_label + " has keyring-encrypted (v11) data and no Secret Service is running on D-Bus; opening a safe snapshot";
        }
      } else if (uses_kwallet) {
        if (!requested_kwallet_running) {
          d.force_snapshot = true;
          d.force_snapshot_reason =
              root_label + " expects " + d.effective_password_store +
              " for v11 cookies, but that KWallet daemon is not running; opening a safe snapshot";
        } else if (is_foreign) {
          // Qi never unlocks KWallet during pre-flight; protect live foreign KWallet
          // profiles from key-missing writes by opening a safe snapshot.
          d.force_snapshot = true;
          d.force_snapshot_reason =
              root_label + " uses KWallet with a foreign keyring namespace; opening a safe snapshot";
        }
      } else {
        if (!probe.bus_available || !probe.secret_service_running) {
          d.force_snapshot = true;
          d.force_snapshot_reason =
              root_label + " needs gnome-keyring (Secret Service) for v11 cookies; opening a safe snapshot";
        } else if (probe.secret_collection_locked) {
          d.force_snapshot = true;
          d.force_snapshot_reason =
              "keyring is locked for " + root_label + " (unlock keyring for live sign-ins); opening a safe snapshot";
        } else if (probe.probe_error) {
          d.force_snapshot = true;
          d.force_snapshot_reason =
              "keyring check timed out for " + root_label + "; opening a safe snapshot";
        } else if (!probe.secret_item_found) {
          d.force_snapshot = true;
          d.force_snapshot_reason =
              "no '" + d.keyring.key_name + "' (application=" + d.keyring.app_name +
              ") key found in keyring; opening a safe snapshot";
        }
      }
    }
  }

  // 4. Concise summary line (American English, no em dashes).
  std::ostringstream ss;
  ss << "store=" << (d.effective_password_store.empty() ? "default" : d.effective_password_store)
     << " (" << d.store_source << ")"
     << ", keyring_app=" << d.keyring.app_name
     << ", keyring=" << d.keyring_status;
  if (crypto.has_v11 || crypto.has_v10 || crypto.has_portal_prefix) {
    ss << ", cookies=";
    bool first = true;
    auto add = [&](const char* tag) {
      if (!first) ss << "+";
      ss << tag;
      first = false;
    };
    if (crypto.has_v11) add("v11");
    if (crypto.has_v10) add("v10");
    if (crypto.has_portal_prefix) add("portal");
  }
  d.summary_line = ss.str();
  return d;
}

std::string WorkspaceDirForRoot(const std::string& state_dir,
                                const std::string& /*root_id*/,
                                const std::string& root_dir) {
  // Key purely on canonical root path so --browser=google-chrome and
  // --user-data-dir=~/.config/google-chrome share the exact same workspace.
  return state_dir + "/workspaces/root-" + Fnv1aHex(CanonicalPathStr(root_dir));
}

bool MigrateLegacyWorkspaceIfNeeded(const std::string& state_dir,
                                    const std::string& target_ws_dir,
                                    const std::vector<std::string>& known_root_profiles,
                                    bool is_fallback_root) {
  const std::string legacy_ws = state_dir + "/workspace.json";
  const std::string target_ws = target_ws_dir + "/workspace.json";
  if (!FileExists(legacy_ws) || FileExists(target_ws)) return false;

  std::string raw = ReadSmallFile(legacy_ws, 8 * 1024 * 1024);
  if (raw.empty()) return false;

  JsonValue root;
  bool parsed = ParseJson(raw, &root) && root.IsObject();
  bool all_spaces_match = true;
  bool had_non_default = false;
  bool legacy_clean_exit = false;
  if (parsed) {
    legacy_clean_exit = root.GetBool("clean_exit", false);
    if (const JsonValue* slist = root.Find("spaces"); slist && slist->IsArray()) {
      for (const auto& item : slist->arr_val) {
        if (!item.IsObject()) continue;
        std::string p = item.GetString("profile");
        if (p.empty()) p = "Default";
        if (p != "Default") had_non_default = true;
        bool found = false;
        for (const auto& kp : known_root_profiles) {
          if (kp == p) {
            found = true;
            break;
          }
        }
        if (!found) {
          all_spaces_match = false;
          break;
        }
      }
    }
  }

  // Only claim legacy workspace.json if this is the fallback (default) root OR
  // the legacy file named a non-Default profile that exists in this root.
  // Otherwise launching --browser=brave first would steal Chromium's Default workspace.
  const bool strong_match = had_non_default && all_spaces_match;
  if (!strong_match && !is_fallback_root) return false;

  std::error_code ec;
  fs::create_directories(target_ws_dir, ec);
  if (ec) return false;

  fs::copy_file(legacy_ws, target_ws, fs::copy_options::overwrite_existing, ec);
  if (ec) return false;

  const std::string legacy_clean = state_dir + "/clean-exit";
  const std::string target_clean = target_ws_dir + "/clean-exit";
  if (FileExists(legacy_clean)) {
    fs::copy_file(legacy_clean, target_clean, fs::copy_options::overwrite_existing, ec);
  } else if (legacy_clean_exit) {
    std::ofstream out(target_clean, std::ios::trunc);
    out << "1\n";
  }

  // Retire legacy workspace.json to .bak when the fallback root or a strong
  // non-Default match claims it, so migration runs once.
  const std::string backup_ws = state_dir + "/workspace.json.bak";
  ec.clear();
  if (!FileExists(backup_ws)) {
    fs::rename(legacy_ws, backup_ws, ec);
  } else {
    fs::remove(legacy_ws, ec);
  }
  ec.clear();
  fs::remove(legacy_clean, ec);
  return true;
}

std::vector<std::string> BuildSpawnEnv(char* const* envp) {
  std::vector<std::string> out;
  if (!envp) return out;
  for (size_t i = 0; envp[i] != nullptr; ++i) {
    const char* entry = envp[i];
    if (std::strncmp(entry, "QI_KEYRING_", 11) == 0) continue;
    out.emplace_back(entry);
  }
  return out;
}

}  // namespace qi
