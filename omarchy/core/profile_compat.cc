#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif

#include "profile_compat.h"

#include "config.h"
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
#include <atomic>
#include <cctype>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <thread>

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
  int flags = O_RDONLY | O_CLOEXEC | O_NONBLOCK | (follow_symlinks ? 0 : O_NOFOLLOW);
  int fd = ::open(path.c_str(), flags);
  if (fd < 0) return "";
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) > max_bytes) {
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

bool ReadFileAtNoFollow(int dirfd,
                        const char* name,
                        std::string* out,
                        bool* existed = nullptr,
                        size_t max_bytes = 16 * 1024 * 1024) {
  if (!out || dirfd < 0 || !name || !*name) return false;
  out->clear();
  if (existed) *existed = false;

  int fd = ::openat(dirfd, name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    if (errno == ENOENT) return true;
    return false;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0 ||
      static_cast<uint64_t>(st.st_size) > max_bytes) {
    ::close(fd);
    return false;
  }
  std::string buf;
  if (st.st_size > 0) buf.reserve(static_cast<size_t>(st.st_size));
  char chunk[16384];
  while (true) {
    ssize_t n = ::read(fd, chunk, sizeof(chunk));
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return false;
    }
    if (n == 0) break;
    size_t un = static_cast<size_t>(n);
    if (un > max_bytes - buf.size()) {
      ::close(fd);
      return false;
    }
    buf.append(chunk, un);
  }
  ::close(fd);
  if (existed) *existed = true;
  *out = std::move(buf);
  return true;
}

bool IsRealDirAt(int dirfd, const char* name, bool* existed = nullptr) {
  if (existed) *existed = false;
  if (dirfd < 0 || !name || !*name) return false;
  struct stat st {};
  if (::fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
    if (errno != ENOENT && existed) *existed = true;
    return false;
  }
  if (existed) *existed = true;
  return S_ISDIR(st.st_mode);
}

bool IsRegularNonSymlinkAt(int dirfd,
                           const char* name,
                           uint64_t* size_out = nullptr,
                           bool* existed = nullptr) {
  if (existed) *existed = false;
  if (size_out) *size_out = 0;
  if (dirfd < 0 || !name || !*name) return false;
  struct stat st {};
  if (::fstatat(dirfd, name, &st, AT_SYMLINK_NOFOLLOW) != 0) {
    if (errno != ENOENT && existed) *existed = true;
    return false;
  }
  if (existed) *existed = true;
  if (!S_ISREG(st.st_mode) || st.st_size < 0) return false;
  if (size_out) *size_out = static_cast<uint64_t>(st.st_size);
  return true;
}

// Checks a SQLite rollback journal safely with O_NOFOLLOW|O_NONBLOCK.
// Returns false on symlink/non-regular/read-error (fail closed).
// Sets *hot_out=true ONLY when the journal is non-empty AND at least one of its first 28 bytes
// is non-zero (allowing Chromium's cold PERSIST-mode zeroed-header journals while rejecting hot ones).
bool CheckRollbackJournalAtNoFollow(int dirfd, const char* journal_name, bool* hot_out) {
  if (!hot_out) return false;
  *hot_out = false;
  int fd = ::openat(dirfd, journal_name, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  if (fd < 0) {
    return errno == ENOENT;
  }
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
    ::close(fd);
    return false;
  }
  if (st.st_size == 0) {
    ::close(fd);
    return true;
  }
  unsigned char hdr[28] = {};
  size_t got = 0;
  const size_t want = std::min<size_t>(sizeof(hdr), static_cast<size_t>(st.st_size));
  while (got < want) {
    ssize_t n = ::read(fd, hdr + got, want - got);
    if (n < 0) {
      if (errno == EINTR) continue;
      ::close(fd);
      return false;
    }
    if (n == 0) break;
    got += static_cast<size_t>(n);
  }
  ::close(fd);
  for (size_t i = 0; i < got; ++i) {
    if (hdr[i] != 0) {
      *hot_out = true;
      break;
    }
  }
  return true;
}

// Ensures path exists as a real non-symlink directory owned by geteuid() with mode 0700.
// Tightens looser user-owned directories (e.g. 0755) via fchmod(0700); fails closed on symlinks
// or directories owned by another user.
bool EnsureOwnedPrivateDir(const std::string& path, int* dirfd_out = nullptr) {
  if (dirfd_out) *dirfd_out = -1;
  if (path.empty() || HasControlOrInvisibleUnicode(path) || HasDotOrDotDotComponent(path)) {
    return false;
  }
  std::string clean = path;
  while (clean.size() > 1 && clean.back() == '/') clean.pop_back();
  if (clean.empty()) return false;

  struct stat lst {};
  if (::lstat(clean.c_str(), &lst) != 0) {
    if (errno != ENOENT) return false;
    if (!MakeDirs(clean)) return false;
  } else if (S_ISLNK(lst.st_mode) || !S_ISDIR(lst.st_mode)) {
    return false;
  }

  int fd = ::open(clean.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISDIR(st.st_mode) || st.st_uid != ::geteuid()) {
    ::close(fd);
    return false;
  }
  if ((st.st_mode & 0077) != 0) {
    if (::fchmod(fd, 0700) != 0) {
      ::close(fd);
      return false;
    }
  }
  if (dirfd_out) *dirfd_out = fd;
  else ::close(fd);
  return true;
}

bool FileExists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0;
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
  if (!base.empty() && EnsureOwnedPrivateDir(base)) {
    return base;
  }
  if (const char* rt = std::getenv("XDG_RUNTIME_DIR"); rt && rt[0]) {
    std::string rt_sub = std::string(rt) + "/qi-cef";
    if (EnsureOwnedPrivateDir(rt_sub)) return rt_sub;
  }
  std::string per_user_tmp = "/tmp/qi-cef-" + std::to_string(static_cast<unsigned long>(::geteuid()));
  if (EnsureOwnedPrivateDir(per_user_tmp)) return per_user_tmp;
  return "";
}

// Copies an already-opened regular non-symlink FD into dst_dirfd/dst_name with O_CREAT|O_EXCL|O_NOFOLLOW
// mode 0600, trying FICLONE (with post-clone fstat size check) and falling back to bounded read/write.
bool CopyOpenFdBoundedToDir(int src_fd,
                            int dst_dirfd,
                            const std::string& dst_name,
                            uint64_t max_bytes,
                            bool* too_large_out = nullptr) {
  if (too_large_out) *too_large_out = false;
  if (src_fd < 0 || dst_dirfd < 0 || dst_name.empty()) return false;

  struct stat st {};
  if (::fstat(src_fd, &st) != 0 || !S_ISREG(st.st_mode) || st.st_size < 0) {
    return false;
  }
  if (static_cast<uint64_t>(st.st_size) > max_bytes) {
    if (too_large_out) *too_large_out = true;
    return false;
  }

  int dst_fd = ::openat(dst_dirfd, dst_name.c_str(),
                        O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
  if (dst_fd < 0) return false;

  bool copied = false;
  if (::ioctl(dst_fd, FICLONE, src_fd) == 0) {
    struct stat dst_st {};
    if (::fstat(dst_fd, &dst_st) == 0 && dst_st.st_size >= 0 &&
        static_cast<uint64_t>(dst_st.st_size) <= max_bytes) {
      copied = true;
    } else {
      if (too_large_out) *too_large_out = true;
      ::close(dst_fd);
      ::unlinkat(dst_dirfd, dst_name.c_str(), 0);
      return false;
    }
  }
  if (!copied) {
    if (::lseek(src_fd, 0, SEEK_SET) != 0) {
      ::close(dst_fd);
      ::unlinkat(dst_dirfd, dst_name.c_str(), 0);
      return false;
    }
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

  if (::close(dst_fd) != 0) copied = false;
  if (!copied) ::unlinkat(dst_dirfd, dst_name.c_str(), 0);
  return copied;
}

// Copies a single sensitive DB file from an already-opened directory FD into a 0700 temp directory.
bool CopySensitiveFileAtBounded(int src_dirfd,
                                const char* src_name,
                                int dst_dirfd,
                                const std::string& dst_name,
                                uint64_t max_bytes,
                                bool* too_large_out = nullptr) {
  if (too_large_out) *too_large_out = false;
  int src_fd = ::openat(src_dirfd, src_name, O_RDONLY | O_CLOEXEC | O_NOFOLLOW | O_NONBLOCK);
  if (src_fd < 0) return false;
  bool ok = CopyOpenFdBoundedToDir(src_fd, dst_dirfd, dst_name, max_bytes, too_large_out);
  ::close(src_fd);
  return ok;
}

std::string EncodeSqliteFileUri(const std::string& path, bool immutable) {
  std::string out = "file:";
  static constexpr char kHex[] = "0123456789ABCDEF";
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

bool OpenHardenedReadOnlySqlite(const std::string& copy_path, bool has_wal, sqlite3** db_out) {
  if (!db_out) return false;
  *db_out = nullptr;
  const std::string uri = EncodeSqliteFileUri(copy_path, !has_wal);
  sqlite3* db = nullptr;
  int rc = sqlite3_open_v2(uri.c_str(), &db, SQLITE_OPEN_READONLY | SQLITE_OPEN_URI, nullptr);
  if (rc != SQLITE_OK || !db) {
    if (db) sqlite3_close(db);
    return false;
  }
  sqlite3_db_config(db, SQLITE_DBCONFIG_DEFENSIVE, 1, nullptr);
  sqlite3_db_config(db, SQLITE_DBCONFIG_TRUSTED_SCHEMA, 0, nullptr);
  sqlite3_limit(db, SQLITE_LIMIT_LENGTH, 4 * 1024 * 1024);
  sqlite3_busy_timeout(db, 50);
  sqlite3_exec(db, "PRAGMA query_only = ON;", nullptr, nullptr, nullptr);
  *db_out = db;
  return true;
}

void InspectCopiedSqliteDbAt(int src_dirfd,
                             const char* src_name,
                             int temp_dirfd,
                             const std::string& temp_dir,
                             const std::string& copy_name,
                             bool is_cookies,
                             int cef_chromium_major,
                             ProfileCryptoInfo* info) {
  bool existed = false;
  uint64_t sz = 0;
  if (!IsRegularNonSymlinkAt(src_dirfd, src_name, &sz, &existed)) {
    if (existed) info->unknown = true;  // Symlink, FIFO, socket, dir, or unreadable -> fail closed
    return;
  }
  if (is_cookies) info->has_cookies_db = true;
  else info->has_login_db = true;
  if (sz == 0) return;

  // Fail closed on symlink/non-regular or hot (non-zero header) rollback journal while allowing
  // cold Chromium PERSIST-mode zeroed-header rollback journals.
  const std::string jname = std::string(src_name) + "-journal";
  bool hot_journal = false;
  if (!CheckRollbackJournalAtNoFollow(src_dirfd, jname.c_str(), &hot_journal) || hot_journal) {
    info->unknown = true;
    return;
  }

  bool too_large = false;
  if (!CopySensitiveFileAtBounded(src_dirfd, src_name, temp_dirfd, copy_name, kMaxProbeCopyBytes,
                                  &too_large)) {
    info->unknown = true;
    return;
  }

  bool has_wal = false;
  bool wal_existed = false;
  uint64_t wal_sz = 0;
  const std::string wal_name = std::string(src_name) + "-wal";
  if (IsRegularNonSymlinkAt(src_dirfd, wal_name.c_str(), &wal_sz, &wal_existed)) {
    if (wal_sz > 0) {
      if (!CopySensitiveFileAtBounded(src_dirfd, wal_name.c_str(), temp_dirfd,
                                      copy_name + "-wal", kMaxProbeCopyBytes, &too_large)) {
        info->unknown = true;
        return;
      }
      has_wal = true;
    }
  } else if (wal_existed) {
    info->unknown = true;
    return;
  }

  const std::string dst = temp_dir + "/" + copy_name;
  sqlite3* db = nullptr;
  if (!OpenHardenedReadOnlySqlite(dst, has_wal, &db)) {
    info->unknown = true;
    return;
  }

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
  if (name.front() == '.' || name.front() == '-') return false;
  if (HasControlOrInvisibleUnicode(name)) return false;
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

  // Open third-party browser root allowing symlinked root dir (e.g. dotfiles/stow),
  // then enforce O_NOFOLLOW on Local State, profile_dir, Network, Cookies, Login Data & sidecars.
  int root_fd = ::open(user_data_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) return info;
  struct FdGuard {
    int fd = -1;
    ~FdGuard() {
      if (fd >= 0) ::close(fd);
    }
  };
  FdGuard root_guard{root_fd};

  // Check Local State for SecretPortalKeyProvider token (presence only, zeroize after parse).
  {
    std::string ls_text;
    bool ls_existed = false;
    if (!ReadFileAtNoFollow(root_fd, "Local State", &ls_text, &ls_existed, 4 * 1024 * 1024)) {
      info.unknown = true;
    } else if (ls_existed && !ls_text.empty()) {
      JsonValue root;
      if (ParseJson(ls_text, &root) && root.IsObject()) {
        if (const JsonValue* oc = root.Find("os_crypt"); oc && oc->IsObject()) {
          if (const JsonValue* portal = oc->Find("portal"); portal && portal->IsObject()) {
            const JsonValue* tok = portal->Find("token");
            if (tok && tok->IsString() && !tok->str_val.empty()) {
              info.has_portal_token = true;
            }
          }
        }
      }
    }
    SecureZeroString(&ls_text);
  }

  if (!ValidateProfileFolderName(profile_dir)) {
    info.unknown = true;
    return info;
  }

  int prof_fd =
      ::openat(root_fd, profile_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (prof_fd < 0) {
    if (errno != ENOENT) info.unknown = true;  // Symlinked or non-directory profile -> fail closed
    return info;
  }
  FdGuard prof_guard{prof_fd};

  // Check Network/Cookies first, then legacy Cookies, then Login Data.
  // ENOENT on Network/ is normal (e.g. fresh/synthetic profile); symlink/non-dir fails closed!
  int net_fd = ::openat(prof_fd, "Network", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  FdGuard net_guard{net_fd};
  if (net_fd < 0 && errno != ENOENT) {
    info.unknown = true;
  }

  int cookies_dirfd = -1;
  bool cookies_existed = false;
  if (net_fd >= 0) {
    if (IsRegularNonSymlinkAt(net_fd, "Cookies", nullptr, &cookies_existed)) {
      cookies_dirfd = net_fd;
    } else if (cookies_existed) {
      info.unknown = true;
    }
  }
  if (cookies_dirfd < 0) {
    bool legacy_existed = false;
    if (IsRegularNonSymlinkAt(prof_fd, "Cookies", nullptr, &legacy_existed)) {
      cookies_dirfd = prof_fd;
    } else if (legacy_existed) {
      info.unknown = true;
    }
  }

  bool has_login_candidate = false;
  bool login_existed = false;
  if (IsRegularNonSymlinkAt(prof_fd, "Login Data", nullptr, &login_existed)) {
    has_login_candidate = true;
  } else if (login_existed) {
    info.unknown = true;
  }

  if (cookies_dirfd < 0 && !has_login_candidate) return info;

  const std::string base = probe_base_dir.empty() ? DefaultProbeBaseDir() : probe_base_dir;
  if (base.empty() || !EnsureOwnedPrivateDir(base)) {
    info.unknown = true;
    return info;
  }
  SweepStaleProbeDirs(base);

  std::string tmpl = base + "/.qi-probe-" + std::to_string(static_cast<long long>(getpid())) + "-XXXXXX";
  std::vector<char> tmpl_buf(tmpl.begin(), tmpl.end());
  tmpl_buf.push_back('\0');
  char* made = ::mkdtemp(tmpl_buf.data());
  if (!made) {
    info.unknown = true;
    return info;
  }
  TempDirGuard guard{made};
  int temp_fd = -1;
  if (!EnsureOwnedPrivateDir(guard.path, &temp_fd)) {
    info.unknown = true;
    return info;
  }
  FdGuard temp_guard{temp_fd};

  if (cookies_dirfd >= 0) {
    InspectCopiedSqliteDbAt(cookies_dirfd, "Cookies", temp_fd, guard.path, "cookies.db", true,
                            cef_chromium_major, &info);
  }
  if (has_login_candidate) {
    InspectCopiedSqliteDbAt(prof_fd, "Login Data", temp_fd, guard.path, "logins.db", false,
                            cef_chromium_major, &info);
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

  if (!MakeDirs(target_ws_dir)) return false;

  std::string ws_bytes;
  bool ws_existed = false;
  if (!ReadRegularFileNoFollow(legacy_ws, &ws_bytes, &ws_existed, 16 * 1024 * 1024) || !ws_existed) {
    return false;
  }
  if (!WriteFileAtomicPrivate(target_ws, ws_bytes)) return false;

  const std::string legacy_clean = state_dir + "/clean-exit";
  const std::string target_clean = target_ws_dir + "/clean-exit";
  std::string clean_bytes;
  bool clean_existed = false;
  if (ReadRegularFileNoFollow(legacy_clean, &clean_bytes, &clean_existed, 4096) && clean_existed) {
    WriteFileAtomicPrivate(target_clean, clean_bytes);
  } else if (legacy_clean_exit) {
    WriteFileAtomicPrivate(target_clean, "1\n");
  }

  // Retire legacy workspace.json to .bak when the fallback root or a strong
  // non-Default match claims it, so migration runs once.
  const std::string backup_ws = state_dir + "/workspace.json.bak";
  std::error_code ec;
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

// ---- CEF-free Chrome profile, SQLite snapshot, bookmark & extension readers ----

namespace {

struct FileStamp {
  bool present = false;
  dev_t dev = 0;
  ino_t ino = 0;
  int64_t size = 0;
  int64_t mtim_sec = 0;
  long mtim_nsec = 0;

  bool operator==(const FileStamp& o) const {
    return present == o.present && dev == o.dev && ino == o.ino && size == o.size &&
           mtim_sec == o.mtim_sec && mtim_nsec == o.mtim_nsec;
  }
};

FileStamp StampFromStat(const struct stat& st) {
  FileStamp f;
  f.present = true;
  f.dev = st.st_dev;
  f.ino = st.st_ino;
  f.size = static_cast<int64_t>(st.st_size);
  f.mtim_sec = static_cast<int64_t>(st.st_mtim.tv_sec);
  f.mtim_nsec = st.st_mtim.tv_nsec;
  return f;
}

struct SqliteCacheEntry {
  std::string state_dir;
  std::string canon_data_dir;
  std::string profile_dir;
  std::string db_name;
  FileStamp db_stamp;
  FileStamp wal_stamp;
  std::string pid_dir;
  std::string copy_path;
  bool has_wal = false;
  uint64_t last_used = 0;
};

// Namespace-scope cache state (safe under -fno-threadsafe-statics).
std::mutex g_sqlite_cache_mu;
std::vector<SqliteCacheEntry> g_sqlite_cache_entries;
std::set<std::string> g_swept_db_cache_dirs;
std::atomic<uint64_t> g_sqlite_gen_seq{1};
uint64_t g_sqlite_lru_tick = 1;
constexpr size_t kMaxSqliteCacheEntries = 8;

void UnlinkSnapshotGeneration(const std::string& copy_path) {
  if (copy_path.empty()) return;
  ::unlink(copy_path.c_str());
  ::unlink((copy_path + "-wal").c_str());
  ::unlink((copy_path + "-shm").c_str());
}

void SweepDeadPidDbCacheDirsLocked(const std::string& db_cache_dir) {
  if (!g_swept_db_cache_dirs.insert(db_cache_dir).second) return;
  std::error_code ec;
  if (!fs::exists(db_cache_dir, ec) || ec) return;
  const pid_t me = ::getpid();
  const uid_t my_uid = ::geteuid();
  for (fs::directory_iterator it(db_cache_dir, ec), end; !ec && it != end; it.increment(ec)) {
    std::string fname = it->path().filename().string();
    if (fname.rfind("p-", 0) != 0 || fname.size() <= 2) continue;
    std::string pid_str = fname.substr(2);
    bool all_digits = true;
    for (unsigned char c : pid_str) {
      if (c < '0' || c > '9') {
        all_digits = false;
        break;
      }
    }
    if (!all_digits) continue;
    long p = std::strtol(pid_str.c_str(), nullptr, 10);
    if (p <= 0 || static_cast<pid_t>(p) == me) continue;
    // Never expire live sessions by age — ONLY remove when process is confirmed dead (ESRCH).
    if (::kill(static_cast<pid_t>(p), 0) == 0 || errno != ESRCH) continue;
    struct stat st {};
    if (::lstat(it->path().c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISDIR(st.st_mode) ||
        st.st_uid != my_uid) {
      continue;
    }
    std::error_code rem_ec;
    fs::remove_all(it->path(), rem_ec);
  }
}

bool AcquireSqliteSnapshotLocked(const std::string& data_dir,
                                 const std::string& state_dir,
                                 const std::string& profile_dir,
                                 const std::string& db_name,
                                 const std::string& kind_tag,
                                 std::string* copy_path_out,
                                 bool* has_wal_out) {
  if (!copy_path_out || !has_wal_out) return false;
  copy_path_out->clear();
  *has_wal_out = false;
  if (data_dir.empty() || state_dir.empty() || !ValidateProfileFolderName(profile_dir) ||
      db_name.empty()) {
    return false;
  }

  // Open browser root dir (allowing symlinked root), then require non-symlink profile_dir.
  int root_fd = ::open(data_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) return false;
  struct FdClose {
    int fd = -1;
    ~FdClose() {
      if (fd >= 0) ::close(fd);
    }
    void Reset(int nfd = -1) {
      if (fd >= 0) ::close(fd);
      fd = nfd;
    }
  };
  FdClose root_guard{root_fd};

  int prof_fd =
      ::openat(root_fd, profile_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (prof_fd < 0) return false;
  FdClose prof_guard{prof_fd};

  const std::string canon_data_dir = CanonicalPathStr(data_dir);
  auto find_existing = [&]() -> SqliteCacheEntry* {
    for (auto& e : g_sqlite_cache_entries) {
      if (e.state_dir == state_dir && e.canon_data_dir == canon_data_dir &&
          e.profile_dir == profile_dir && e.db_name == db_name) {
        return &e;
      }
    }
    return nullptr;
  };

  // Validate rollback journal (allow cold PERSIST-mode zeroed journals; briefly retry on hot).
  const std::string jname = db_name + "-journal";
  bool hot_journal = false;
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (!CheckRollbackJournalAtNoFollow(prof_fd, jname.c_str(), &hot_journal)) {
      return false;  // Symlink / FIFO / unreadable journal -> fail closed
    }
    if (!hot_journal) break;
    if (attempt < 2) std::this_thread::sleep_for(std::chrono::milliseconds(5));
  }
  if (hot_journal) {
    // Active CEF writer holds a hot journal: fall back to valid cached snapshot if present.
    if (auto* ex = find_existing()) {
      struct stat cst {};
      if (::lstat(ex->copy_path.c_str(), &cst) == 0 && !S_ISLNK(cst.st_mode) &&
          S_ISREG(cst.st_mode)) {
        ex->last_used = ++g_sqlite_lru_tick;
        *copy_path_out = ex->copy_path;
        *has_wal_out = ex->has_wal;
        return true;
      }
    }
    return false;
  }

  // Stat live DB and optional -wal using O_NOFOLLOW|O_NONBLOCK before checking cache hit.
  FdClose src_fd{::openat(prof_fd, db_name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK)};
  if (src_fd.fd < 0) return false;
  struct stat db_st {};
  if (::fstat(src_fd.fd, &db_st) != 0 || !S_ISREG(db_st.st_mode) || db_st.st_size <= 0 ||
      static_cast<uint64_t>(db_st.st_size) > kMaxChromeSqliteCopyBytes) {
    return false;
  }
  FileStamp cur_db_stamp = StampFromStat(db_st);

  const std::string wal_name = db_name + "-wal";
  FdClose wal_fd;
  FileStamp cur_wal_stamp;
  {
    int wfd = ::openat(prof_fd, wal_name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
    if (wfd >= 0) {
      wal_fd.Reset(wfd);
      struct stat wst {};
      if (::fstat(wfd, &wst) != 0 || !S_ISREG(wst.st_mode) || wst.st_size < 0 ||
          static_cast<uint64_t>(wst.st_size) > kMaxChromeWalCopyBytes) {
        return false;
      }
      cur_wal_stamp = StampFromStat(wst);
    } else if (errno != ENOENT) {
      return false;  // Symlink / unreadable -wal -> fail closed
    }
  }

  if (auto* ex = find_existing()) {
    struct stat cst {};
    if (ex->db_stamp == cur_db_stamp && ex->wal_stamp == cur_wal_stamp &&
        ::lstat(ex->copy_path.c_str(), &cst) == 0 && !S_ISLNK(cst.st_mode) &&
        S_ISREG(cst.st_mode)) {
      ex->last_used = ++g_sqlite_lru_tick;
      *copy_path_out = ex->copy_path;
      *has_wal_out = ex->has_wal;
      return true;
    }
  }

  // Ensure verified 0700 per-PID cache directory: <state_dir>/db-cache/p-<pid>
  if (!EnsureOwnedPrivateDir(state_dir)) return false;
  const std::string db_cache_dir = state_dir + "/db-cache";
  if (!EnsureOwnedPrivateDir(db_cache_dir)) return false;
  SweepDeadPidDbCacheDirsLocked(db_cache_dir);

  const std::string pid_dir =
      db_cache_dir + "/p-" + std::to_string(static_cast<long long>(::getpid()));
  int pid_dirfd = -1;
  if (!EnsureOwnedPrivateDir(pid_dir, &pid_dirfd)) return false;
  FdClose pid_dir_guard{pid_dirfd};

  // Copy into a fresh immutable generation-stamped pair with torn-copy retry (up to 3 attempts).
  for (int attempt = 0; attempt < 3; ++attempt) {
    if (attempt > 0) {
      src_fd.Reset(::openat(prof_fd, db_name.c_str(),
                            O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK));
      if (src_fd.fd < 0) return false;
      if (::fstat(src_fd.fd, &db_st) != 0 || !S_ISREG(db_st.st_mode) || db_st.st_size <= 0 ||
          static_cast<uint64_t>(db_st.st_size) > kMaxChromeSqliteCopyBytes) {
        return false;
      }
      cur_db_stamp = StampFromStat(db_st);

      wal_fd.Reset();
      cur_wal_stamp = FileStamp{};
      int wfd = ::openat(prof_fd, wal_name.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
      if (wfd >= 0) {
        wal_fd.Reset(wfd);
        struct stat wst {};
        if (::fstat(wfd, &wst) != 0 || !S_ISREG(wst.st_mode) || wst.st_size < 0 ||
            static_cast<uint64_t>(wst.st_size) > kMaxChromeWalCopyBytes) {
          return false;
        }
        cur_wal_stamp = StampFromStat(wst);
      } else if (errno != ENOENT) {
        return false;
      }
    }

    const uint64_t gen = g_sqlite_gen_seq.fetch_add(1, std::memory_order_relaxed);
    const std::string gen_name = "g-" + std::to_string(gen) + "-" + kind_tag + ".db";
    const std::string gen_path = pid_dir + "/" + gen_name;

    if (!CopyOpenFdBoundedToDir(src_fd.fd, pid_dirfd, gen_name, kMaxChromeSqliteCopyBytes)) {
      return false;
    }

    // Treat 0-byte -wal (after Chromium wal_checkpoint(TRUNCATE)) as has_wal=false (immutable=1)
    // while keeping its stamp in cur_wal_stamp for cache invalidation.
    const bool copy_wal = (wal_fd.fd >= 0 && cur_wal_stamp.size > 0);
    if (copy_wal) {
      if (!CopyOpenFdBoundedToDir(wal_fd.fd, pid_dirfd, gen_name + "-wal",
                                  kMaxChromeWalCopyBytes)) {
        UnlinkSnapshotGeneration(gen_path);
        return false;
      }
    }

    // Re-check source DB (both open FD and dir entry), -wal, and -journal after copy
    // to catch live-writer mutation, checkpoint, or in-place atomic rename replacement.
    bool consistent = true;
    struct stat db_st2 {};
    struct stat db_st_at {};
    if (::fstat(src_fd.fd, &db_st2) != 0 || !(StampFromStat(db_st2) == cur_db_stamp) ||
        ::fstatat(prof_fd, db_name.c_str(), &db_st_at, AT_SYMLINK_NOFOLLOW) != 0 ||
        !S_ISREG(db_st_at.st_mode) || !(StampFromStat(db_st_at) == cur_db_stamp)) {
      consistent = false;
    }
    if (consistent) {
      struct stat wal_st2 {};
      int wrc = ::fstatat(prof_fd, wal_name.c_str(), &wal_st2, AT_SYMLINK_NOFOLLOW);
      if (wrc == 0) {
        if (!S_ISREG(wal_st2.st_mode) || !(StampFromStat(wal_st2) == cur_wal_stamp)) {
          consistent = false;
        }
      } else if (errno == ENOENT) {
        if (cur_wal_stamp.present) consistent = false;
      } else {
        consistent = false;
      }
    }
    if (consistent) {
      bool hot_after = false;
      if (!CheckRollbackJournalAtNoFollow(prof_fd, jname.c_str(), &hot_after) || hot_after) {
        consistent = false;
      }
    }

    if (!consistent) {
      UnlinkSnapshotGeneration(gen_path);
      continue;
    }

    // Commit new generation atomically in-memory and unlink any superseded generation.
    if (auto* ex = find_existing()) {
      UnlinkSnapshotGeneration(ex->copy_path);
      ex->db_stamp = cur_db_stamp;
      ex->wal_stamp = cur_wal_stamp;
      ex->pid_dir = pid_dir;
      ex->copy_path = gen_path;
      ex->has_wal = copy_wal;
      ex->last_used = ++g_sqlite_lru_tick;
    } else {
      if (g_sqlite_cache_entries.size() >= kMaxSqliteCacheEntries) {
        auto oldest = std::min_element(
            g_sqlite_cache_entries.begin(), g_sqlite_cache_entries.end(),
            [](const SqliteCacheEntry& a, const SqliteCacheEntry& b) {
              return a.last_used < b.last_used;
            });
        if (oldest != g_sqlite_cache_entries.end()) {
          UnlinkSnapshotGeneration(oldest->copy_path);
          g_sqlite_cache_entries.erase(oldest);
        }
      }
      g_sqlite_cache_entries.push_back(SqliteCacheEntry{
          state_dir, canon_data_dir, profile_dir, db_name, cur_db_stamp, cur_wal_stamp, pid_dir,
          gen_path, copy_wal, ++g_sqlite_lru_tick});
    }

    *copy_path_out = gen_path;
    *has_wal_out = copy_wal;
    return true;
  }
  return false;
}

int64_t ChromeTimeToUnixLocal(int64_t us) {
  constexpr int64_t kEpochDiffSec = 11644473600LL;
  if (us <= 0) return 0;
  return (us / 1000000LL) - kEpochDiffSec;
}

std::string TruncateUtf8Safe(const std::string& s, size_t max_bytes) {
  if (s.size() <= max_bytes) return s;
  size_t cut = max_bytes;
  // Back up over any UTF-8 continuation bytes (10xxxxxx) so we never split a multibyte codepoint.
  while (cut > 0 && (static_cast<unsigned char>(s[cut]) & 0xC0u) == 0x80u) {
    --cut;
  }
  return s.substr(0, cut);
}

std::string EscapeSqliteLike(const std::string& s) {
  std::string out;
  out.reserve(s.size() + 8);
  for (char c : s) {
    if (c == '\\' || c == '%' || c == '_') out.push_back('\\');
    out.push_back(c);
  }
  return out;
}

bool HasAsciiControlOrNul(const std::string& s) {
  for (unsigned char c : s) {
    if (c < 0x20 || c == 0x7f) return true;
  }
  return false;
}

bool IsSafeRasterIconExtensionLocal(const std::string& path) {
  auto dot = path.find_last_of('.');
  if (dot == std::string::npos) return false;
  std::string ext = Lower(path.substr(dot));
  return ext == ".png" || ext == ".jpg" || ext == ".jpeg" || ext == ".webp" || ext == ".gif" ||
         ext == ".ico" || ext == ".bmp";
}

bool IsPathInsideDirLocal(const std::string& base_dir,
                          const std::string& candidate,
                          std::string* canon_out) {
  std::error_code ec1, ec2;
  fs::path base_c = fs::canonical(fs::path(base_dir), ec1);
  fs::path cand_c = fs::canonical(fs::path(candidate), ec2);
  if (ec1 || ec2 || base_c.empty() || cand_c.empty()) return false;
  std::string bs = base_c.string();
  std::string cs = cand_c.string();
  if (!bs.empty() && bs.back() != '/') bs.push_back('/');
  if (cs.rfind(bs, 0) != 0) return false;
  if (canon_out) *canon_out = std::move(cs);
  return true;
}

void ReadBookmarkNodesJson(const JsonValue* list,
                           const std::string& folder_name,
                           std::vector<BookmarkEntry>* out,
                           size_t* node_count,
                           int depth) {
  if (!list || !list->IsArray() || !out || !node_count || depth > kMaxBookmarkDepth) return;
  for (const auto& item : list->arr_val) {
    if (*node_count >= kMaxBookmarkNodes) break;
    if (!item.IsObject()) continue;
    std::string type = item.GetString("type");
    BookmarkEntry e;
    e.id = TruncateUtf8Safe(item.GetString("id"), 128);
    e.title = TruncateUtf8Safe(item.GetString("name"), 512);
    e.folder = folder_name;
    if (type == "folder") {
      if (depth >= kMaxBookmarkDepth) continue;
      ++(*node_count);
      e.is_folder = true;
      ReadBookmarkNodesJson(item.Find("children"), e.title, &e.children, node_count, depth + 1);
      out->push_back(std::move(e));
    } else if (type == "url") {
      std::string norm_url;
      if (NormalizeWebUrl(item.GetString("url"), &norm_url, /*allow_userinfo=*/true)) {
        ++(*node_count);
        e.url = std::move(norm_url);
        out->push_back(std::move(e));
      }
    }
  }
}

std::string ResolveLocalizedNameSafe(const std::string& raw, int ext_dirfd) {
  if (ext_dirfd < 0 || raw.rfind("__MSG_", 0) != 0 || raw.size() < 9 ||
      raw.substr(raw.size() - 2) != "__") {
    return raw;
  }
  const std::string key = Lower(raw.substr(6, raw.size() - 8));
  int locales_fd =
      ::openat(ext_dirfd, "_locales", O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (locales_fd < 0) return raw;
  static constexpr const char* kLocales[] = {"en", "en_US", "en_GB"};
  for (const char* loc : kLocales) {
    int loc_fd = ::openat(locales_fd, loc, O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (loc_fd < 0) continue;
    std::string text;
    bool existed = false;
    bool ok = ReadFileAtNoFollow(loc_fd, "messages.json", &text, &existed, 2 * 1024 * 1024);
    ::close(loc_fd);
    if (!ok || !existed || text.empty()) continue;
    JsonValue parsed;
    if (!ParseJson(text, &parsed) || !parsed.IsObject()) continue;
    for (const auto& [k, v] : parsed.obj_val) {
      if (Lower(k) == key && v.IsObject()) {
        std::string msg = v.GetString("message");
        if (!msg.empty()) {
          ::close(locales_fd);
          return msg;
        }
      }
    }
  }
  ::close(locales_fd);
  return raw;
}

std::string BestIconFromJsonObj(const JsonValue* icons, const std::string& ext_dir) {
  if (!icons || !icons->IsObject()) return "";
  int best_size = -1;
  std::string best_path;
  for (const auto& [k, v] : icons->obj_val) {
    if (!v.IsString()) continue;
    int sz = std::atoi(k.c_str());
    std::string full = ResolveSafeExtensionIcon(ext_dir, v.str_val);
    if (full.empty()) continue;
    int score = (sz >= 32 && sz <= 64) ? (1000 + sz) : sz;
    if (score > best_size) {
      best_size = score;
      best_path = std::move(full);
    }
  }
  return best_path;
}

bool ParseExtensionDirSafe(const std::string& ext_dir,
                           const std::string& id,
                           bool enabled,
                           bool pinned,
                           bool unpacked,
                           InstalledExtension* out) {
  if (!out || ext_dir.empty()) return false;
  int ext_dirfd = ::open(ext_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (ext_dirfd < 0) return false;
  std::string text;
  bool existed = false;
  bool ok = ReadFileAtNoFollow(ext_dirfd, "manifest.json", &text, &existed, 2 * 1024 * 1024);
  if (!ok || !existed || text.empty()) {
    ::close(ext_dirfd);
    return false;
  }
  JsonValue parsed;
  if (!ParseJson(text, &parsed) || !parsed.IsObject()) {
    ::close(ext_dirfd);
    return false;
  }

  out->id = id;
  out->name = TruncateUtf8Safe(ResolveLocalizedNameSafe(parsed.GetString("name"), ext_dirfd), 256);
  if (out->name.empty()) out->name = id;
  out->version = TruncateUtf8Safe(parsed.GetString("version"), 64);
  out->description =
      TruncateUtf8Safe(ResolveLocalizedNameSafe(parsed.GetString("description"), ext_dirfd), 512);
  out->enabled = enabled;
  out->pinned = pinned;
  out->unpacked = unpacked;
  out->popup_path.clear();
  out->icon_path = BestIconFromJsonObj(parsed.Find("icons"), ext_dir);

  static constexpr const char* kActKeys[] = {"action", "browser_action", "page_action"};
  for (const char* act_key : kActKeys) {
    const JsonValue* act = parsed.Find(act_key);
    if (!act || !act->IsObject()) continue;
    if (out->popup_path.empty()) {
      std::string safe_popup = SanitizeExtensionPopupPath(act->GetString("default_popup"));
      if (!safe_popup.empty()) out->popup_path = std::move(safe_popup);
    }
    if (out->icon_path.empty()) {
      const JsonValue* di = act->Find("default_icon");
      if (di && di->IsObject()) {
        out->icon_path = BestIconFromJsonObj(di, ext_dir);
      } else if (di && di->IsString()) {
        std::string safe = ResolveSafeExtensionIcon(ext_dir, di->str_val);
        if (!safe.empty()) out->icon_path = std::move(safe);
      }
    }
  }
  ::close(ext_dirfd);
  return true;
}

}  // namespace

std::string DetectSafeRasterImageMime(const std::string& bytes) {
  const size_t n = bytes.size();
  const auto* b = reinterpret_cast<const unsigned char*>(bytes.data());
  if (n >= 8 && b[0] == 0x89 && b[1] == 'P' && b[2] == 'N' && b[3] == 'G' &&
      b[4] == 0x0D && b[5] == 0x0A && b[6] == 0x1A && b[7] == 0x0A) {
    return "image/png";
  }
  if (n >= 3 && b[0] == 0xFF && b[1] == 0xD8 && b[2] == 0xFF) {
    return "image/jpeg";
  }
  if (n >= 12 && b[0] == 'R' && b[1] == 'I' && b[2] == 'F' && b[3] == 'F' &&
      b[8] == 'W' && b[9] == 'E' && b[10] == 'B' && b[11] == 'P') {
    return "image/webp";
  }
  if (n >= 6 && b[0] == 'G' && b[1] == 'I' && b[2] == 'F' && b[3] == '8' &&
      (b[4] == '7' || b[4] == '9') && b[5] == 'a') {
    return "image/gif";
  }
  if (n >= 6 && b[0] == 0x00 && b[1] == 0x00 && (b[2] == 0x01 || b[2] == 0x02) && b[3] == 0x00) {
    return "image/x-icon";
  }
  if (n >= 14 && b[0] == 'B' && b[1] == 'M') {
    return "image/bmp";
  }
  return "";
}

bool HasRegularNonSymlinkLocalState(const std::string& root_dir) {
  if (root_dir.empty()) return false;
  int dirfd = ::open(root_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (dirfd < 0) return false;
  bool ok = IsRegularNonSymlinkAt(dirfd, "Local State");
  ::close(dirfd);
  return ok;
}

std::vector<ChromeProfile> ListChromeProfilesInDir(const std::string& dir,
                                                   bool* local_state_absent_out) {
  if (local_state_absent_out) *local_state_absent_out = false;
  std::vector<ChromeProfile> out;
  if (dir.empty()) return out;

  // Allow symlinked third-party browser root dir (e.g. ~/.config/chromium -> /mnt/data/chromium),
  // while strictly refusing symlinked Local State, profile folders, or profile pictures.
  int root_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) {
    if (errno == ENOENT && local_state_absent_out) *local_state_absent_out = true;
    return out;
  }
  struct FdClose {
    int fd = -1;
    ~FdClose() {
      if (fd >= 0) ::close(fd);
    }
  };
  FdClose root_guard{root_fd};

  std::string ls_raw;
  bool ls_existed = false;
  if (!ReadFileAtNoFollow(root_fd, "Local State", &ls_raw, &ls_existed, 16 * 1024 * 1024)) {
    return out;  // Symlink / FIFO / oversize Local State -> fail closed (return empty)
  }
  if (!ls_existed && local_state_absent_out) {
    *local_state_absent_out = true;
  }

  JsonValue root;
  const JsonValue* cache = nullptr;
  const JsonValue* order = nullptr;
  if (ls_existed && !ls_raw.empty()) {
    if (ParseJson(ls_raw, &root) && root.IsObject()) {
      if (const JsonValue* profile = root.Find("profile"); profile && profile->IsObject()) {
        if (const JsonValue* ic = profile->Find("info_cache"); ic && ic->IsObject()) cache = ic;
        if (const JsonValue* po = profile->Find("profiles_order"); po && po->IsArray()) order = po;
      }
    }
    SecureZeroString(&ls_raw);
  }

  constexpr size_t kMaxProfilesListed = 256;
  std::vector<std::string> dirs;
  std::set<std::string> seen;
  if (order) {
    for (const auto& item : order->arr_val) {
      if (dirs.size() >= kMaxProfilesListed) break;
      if (!item.IsString()) continue;
      if (seen.insert(item.str_val).second) dirs.push_back(item.str_val);
    }
  }
  if (cache) {
    for (const auto& [k, v] : cache->obj_val) {
      (void)v;
      if (dirs.size() >= kMaxProfilesListed) break;
      if (seen.insert(k).second) dirs.push_back(k);
    }
  }
  if (dirs.empty() && IsRealDirAt(root_fd, "Default")) {
    dirs.push_back("Default");
  }

  for (const auto& d : dirs) {
    if (!ValidateProfileFolderName(d)) continue;
    int prof_fd = ::openat(root_fd, d.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (prof_fd < 0) continue;

    ChromeProfile p;
    p.dir = d;
    p.name = d;
    if (cache) {
      if (const JsonValue* e = cache->Find(d); e && e->IsObject()) {
        std::string n = e->GetString("name");
        if (!n.empty()) p.name = std::move(n);
        p.gaia_name = e->GetString("gaia_name");
        p.avatar = e->GetString("avatar_icon");
        if (const JsonValue* cv = e->Find("profile_highlight_color"); cv && cv->IsNumber()) {
          p.color = static_cast<uint32_t>(e->GetInt("profile_highlight_color", 0));
        }
      }
    }
    if (IsRegularNonSymlinkAt(prof_fd, "Google Profile Picture.png")) {
      p.picture = dir + "/" + d + "/Google Profile Picture.png";
    }
    ::close(prof_fd);
    out.push_back(std::move(p));
  }
  return out;
}

std::string LastUsedProfileInDir(const std::string& dir) {
  if (dir.empty()) return "Default";
  int root_fd = ::open(dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) return "Default";
  std::string ls_raw;
  bool ls_existed = false;
  bool ok = ReadFileAtNoFollow(root_fd, "Local State", &ls_raw, &ls_existed, 16 * 1024 * 1024);
  std::string result = "Default";
  if (ok && ls_existed && !ls_raw.empty()) {
    JsonValue root;
    if (ParseJson(ls_raw, &root) && root.IsObject()) {
      if (const JsonValue* profile = root.Find("profile"); profile && profile->IsObject()) {
        std::string last = profile->GetString("last_used");
        if (ValidateProfileFolderName(last) && IsRealDirAt(root_fd, last.c_str())) {
          result = std::move(last);
        }
      }
    }
  }
  SecureZeroString(&ls_raw);
  ::close(root_fd);
  return result;
}

std::vector<HistoryEntry> QueryChromeHistoryFromDir(const std::string& data_dir,
                                                    const std::string& state_dir,
                                                    const std::string& profile_dir,
                                                    const std::string& query,
                                                    int limit) {
  std::vector<HistoryEntry> rows;
  if (data_dir.empty() || state_dir.empty() || !ValidateProfileFolderName(profile_dir)) return rows;
  if (query.size() > 256 || HasAsciiControlOrNul(query)) return rows;
  const int clamped_limit = std::clamp(limit, 1, 500);

  std::lock_guard<std::mutex> lock(g_sqlite_cache_mu);
  std::string copy_path;
  bool has_wal = false;
  if (!AcquireSqliteSnapshotLocked(data_dir, state_dir, profile_dir, "History", "history",
                                   &copy_path, &has_wal)) {
    return rows;
  }

  sqlite3* db = nullptr;
  if (!OpenHardenedReadOnlySqlite(copy_path, has_wal, &db)) return rows;

  sqlite3_stmt* stmt = nullptr;
  const char* sql = query.empty()
                        ? "SELECT url, title, visit_count, last_visit_time FROM urls "
                          "WHERE hidden = 0 AND (url LIKE 'http://%' OR url LIKE 'https://%') "
                          "ORDER BY last_visit_time DESC LIMIT ?1"
                        : "SELECT url, title, visit_count, last_visit_time FROM urls "
                          "WHERE hidden = 0 AND (url LIKE 'http://%' OR url LIKE 'https://%') "
                          "AND (url LIKE ?1 ESCAPE '\\' OR title LIKE ?1 ESCAPE '\\') "
                          "ORDER BY visit_count DESC, last_visit_time DESC LIMIT ?2";
  if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
    if (query.empty()) {
      sqlite3_bind_int(stmt, 1, clamped_limit);
    } else {
      std::string pat = "%" + EscapeSqliteLike(query) + "%";
      sqlite3_bind_text(stmt, 1, pat.data(), static_cast<int>(pat.size()), SQLITE_TRANSIENT);
      sqlite3_bind_int(stmt, 2, clamped_limit);
    }
    while (sqlite3_step(stmt) == SQLITE_ROW) {
      const char* u = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 0));
      int u_len = sqlite3_column_bytes(stmt, 0);
      if (!u || u_len <= 0 || static_cast<size_t>(u_len) > kMaxWebUrlBytesLimit) continue;
      std::string raw_url(u, static_cast<size_t>(u_len));
      std::string norm_url;
      if (!NormalizeWebUrl(raw_url, &norm_url, /*allow_userinfo=*/true)) continue;

      const char* t = reinterpret_cast<const char*>(sqlite3_column_text(stmt, 1));
      int t_len = sqlite3_column_bytes(stmt, 1);
      std::string title;
      if (t && t_len > 0) {
        size_t safe_len = std::min<size_t>(static_cast<size_t>(t_len), 4096);
        title = TruncateUtf8Safe(std::string(t, safe_len), 1024);
      }

      HistoryEntry e;
      e.url = std::move(norm_url);
      e.title = title.empty() ? e.url : std::move(title);
      e.visit_count = sqlite3_column_int(stmt, 2);
      e.last_visit = ChromeTimeToUnixLocal(sqlite3_column_int64(stmt, 3));
      rows.push_back(std::move(e));
    }
    sqlite3_finalize(stmt);
  }
  sqlite3_close(db);
  return rows;
}

bool ReadChromeFaviconBytesFromDir(const std::string& data_dir,
                                   const std::string& state_dir,
                                   const std::string& profile_dir,
                                   const std::string& page_url,
                                   std::string* bytes_out,
                                   std::string* mime_out) {
  if (!bytes_out || !mime_out || data_dir.empty() || state_dir.empty() ||
      !ValidateProfileFolderName(profile_dir)) {
    return false;
  }
  bytes_out->clear();
  mime_out->clear();
  std::string norm_page;
  if (!NormalizeWebUrl(page_url, &norm_page, /*allow_userinfo=*/true)) {
    return false;
  }

  std::lock_guard<std::mutex> lock(g_sqlite_cache_mu);
  std::string copy_path;
  bool has_wal = false;
  if (!AcquireSqliteSnapshotLocked(data_dir, state_dir, profile_dir, "Favicons", "favicons",
                                   &copy_path, &has_wal)) {
    return false;
  }

  sqlite3* db = nullptr;
  if (!OpenHardenedReadOnlySqlite(copy_path, has_wal, &db)) return false;

  auto lookup = [&](const std::string& pattern, bool exact) -> bool {
    sqlite3_stmt* stmt = nullptr;
    const char* sql =
        exact ? "SELECT fb.image_data FROM favicon_bitmaps fb "
                "JOIN icon_mapping im ON fb.icon_id = im.icon_id "
                "WHERE im.page_url = ?1 AND fb.image_data IS NOT NULL "
                "AND length(fb.image_data) > 0 AND length(fb.image_data) <= ?2 "
                "ORDER BY fb.width DESC LIMIT 8"
              : "SELECT fb.image_data FROM favicon_bitmaps fb "
                "JOIN icon_mapping im ON fb.icon_id = im.icon_id "
                "WHERE im.page_url LIKE ?1 ESCAPE '\\' AND fb.image_data IS NOT NULL "
                "AND length(fb.image_data) > 0 AND length(fb.image_data) <= ?2 "
                "ORDER BY fb.width DESC LIMIT 8";
    bool ok = false;
    if (sqlite3_prepare_v2(db, sql, -1, &stmt, nullptr) == SQLITE_OK) {
      sqlite3_bind_text(stmt, 1, pattern.data(), static_cast<int>(pattern.size()),
                        SQLITE_TRANSIENT);
      sqlite3_bind_int64(stmt, 2, static_cast<sqlite3_int64>(kMaxFaviconBlobBytes));
      while (sqlite3_step(stmt) == SQLITE_ROW) {
        if (sqlite3_column_type(stmt, 0) != SQLITE_BLOB) continue;
        const void* blob = sqlite3_column_blob(stmt, 0);
        int n = sqlite3_column_bytes(stmt, 0);
        if (!blob || n <= 0 || static_cast<size_t>(n) > kMaxFaviconBlobBytes) continue;
        std::string cand(static_cast<const char*>(blob), static_cast<size_t>(n));
        std::string mime = DetectSafeRasterImageMime(cand);
        if (!mime.empty()) {
          *bytes_out = std::move(cand);
          *mime_out = std::move(mime);
          ok = true;
          break;
        }
      }
      sqlite3_finalize(stmt);
    }
    return ok;
  };

  bool found = lookup(norm_page, true);
  if (!found) {
    auto scheme = norm_page.find("://");
    if (scheme != std::string::npos) {
      auto auth_end = norm_page.find_first_of("/?#", scheme + 3);
      std::string auth = (auth_end == std::string::npos)
                             ? norm_page.substr(scheme + 3)
                             : norm_page.substr(scheme + 3, auth_end - (scheme + 3));
      auto at = auth.rfind('@');
      std::string hostport = (at == std::string::npos) ? auth : auth.substr(at + 1);
      std::string origin = norm_page.substr(0, scheme + 3) + hostport;
      found = lookup(EscapeSqliteLike(origin) + "/%", false);
    }
  }
  sqlite3_close(db);
  return found;
}

std::vector<BookmarkEntry> ReadChromeBookmarksFromDir(const std::string& data_dir,
                                                      const std::string& profile_dir) {
  std::vector<BookmarkEntry> out;
  if (data_dir.empty() || !ValidateProfileFolderName(profile_dir)) return out;

  int root_fd = ::open(data_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) return out;
  int prof_fd =
      ::openat(root_fd, profile_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  ::close(root_fd);
  if (prof_fd < 0) return out;

  std::string text;
  bool existed = false;
  bool ok = ReadFileAtNoFollow(prof_fd, "Bookmarks", &text, &existed, 16 * 1024 * 1024);
  ::close(prof_fd);
  if (!ok || !existed || text.empty()) return out;

  JsonValue parsed;
  if (!ParseJson(text, &parsed) || !parsed.IsObject()) return out;
  const JsonValue* roots = parsed.Find("roots");
  if (!roots || !roots->IsObject()) return out;

  size_t node_count = 0;
  static constexpr std::pair<const char*, const char*> kRoots[] = {
      {"bookmark_bar", "Bookmarks Bar"},
      {"other", "Other Bookmarks"},
      {"synced", "Mobile Bookmarks"},
  };
  for (const auto& [key, label] : kRoots) {
    if (node_count >= kMaxBookmarkNodes) break;
    const JsonValue* node = roots->Find(key);
    if (!node || !node->IsObject()) continue;
    BookmarkEntry folder;
    folder.id = key;
    folder.title = label;
    folder.is_folder = true;
    ReadBookmarkNodesJson(node->Find("children"), label, &folder.children, &node_count, 1);
    if (!folder.children.empty()) out.push_back(std::move(folder));
  }
  return out;
}

std::string SanitizeExtensionPopupPath(const std::string& raw) {
  if (raw.empty() || raw.size() > 512) return "";
  if (HasControlOrInvisibleUnicode(raw)) return "";
  std::string s = raw;
  // Chrome extensions frequently use a single leading '/' ("/popup.html") to mean extension-root.
  if (s.front() == '/') s.erase(0, 1);
  if (s.empty() || s.front() == '/') return "";  // Reject "//" protocol-relative
  if (s.find('\\') != std::string::npos) return "";
  std::string lo = Lower(s);
  if (lo.find("%2e") != std::string::npos || lo.find("%2f") != std::string::npos ||
      lo.find("%5c") != std::string::npos || lo.find("%00") != std::string::npos) {
    return "";
  }
  // Reject URL schemes (colon before '/', '?', or '#').
  size_t first_sep = s.find_first_of("/?#");
  size_t colon = s.find(':');
  if (colon != std::string::npos && (first_sep == std::string::npos || colon < first_sep)) {
    return "";
  }
  std::string path_part = (first_sep == std::string::npos) ? s : s.substr(0, first_sep);
  if (path_part.empty() || HasDotOrDotDotComponent(path_part)) return "";
  return s;
}

std::string ResolveSafeExtensionIcon(const std::string& ext_dir, const std::string& raw_rel) {
  if (ext_dir.empty() || raw_rel.empty() || raw_rel.size() > 512) return "";
  if (HasUnsafePathChars(raw_rel)) return "";
  std::string rel = raw_rel;
  if (rel.front() == '/') rel.erase(0, 1);
  if (rel.empty() || rel.front() == '/') return "";
  if (rel.find('\\') != std::string::npos || HasDotOrDotDotComponent(rel)) return "";

  std::string full = ext_dir + "/" + rel;
  std::string canon;
  if (!IsPathInsideDirLocal(ext_dir, full, &canon)) return "";
  struct stat st {};
  if (::lstat(canon.c_str(), &st) != 0 || S_ISLNK(st.st_mode) || !S_ISREG(st.st_mode)) return "";
  if (!IsSafeRasterIconExtensionLocal(canon)) return "";
  return canon;
}

std::vector<InstalledExtension> ReadChromeExtensionsFromDir(
    const std::string& data_dir,
    const std::string& profile_dir,
    const std::vector<std::string>& unpacked_ext_dirs) {
  std::vector<InstalledExtension> out;
  if (data_dir.empty() || !ValidateProfileFolderName(profile_dir)) return out;

  int root_fd = ::open(data_dir.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (root_fd < 0) return out;
  int prof_fd =
      ::openat(root_fd, profile_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  ::close(root_fd);
  if (prof_fd < 0) return out;

  std::string pref_text;
  bool pref_existed = false;
  bool pref_ok = ReadFileAtNoFollow(prof_fd, "Preferences", &pref_text, &pref_existed,
                                    16 * 1024 * 1024);
  const bool has_real_ext_subdir = IsRealDirAt(prof_fd, "Extensions");
  ::close(prof_fd);
  if (!pref_ok || !pref_existed || pref_text.empty()) return out;

  JsonValue parsed;
  if (!ParseJson(pref_text, &parsed) || !parsed.IsObject()) return out;
  const JsonValue* ext_node = parsed.Find("extensions");
  if (!ext_node || !ext_node->IsObject()) return out;

  std::vector<std::string> pinned_order;
  std::set<std::string> pinned_set;
  if (const JsonValue* plist = ext_node->Find("pinned_extensions"); plist && plist->IsArray()) {
    for (const auto& item : plist->arr_val) {
      if (!item.IsString()) continue;
      if (item.str_val.size() <= 128 && ValidateProfileFolderName(item.str_val)) {
        if (pinned_set.insert(item.str_val).second) pinned_order.push_back(item.str_val);
      }
    }
  }

  const JsonValue* settings = ext_node->Find("settings");
  if (!settings || !settings->IsObject()) return out;

  const std::string prof_path = data_dir + "/" + profile_dir;
  const std::string ext_root = prof_path + "/Extensions";

  constexpr size_t kMaxExtensions = 512;
  std::map<std::string, InstalledExtension> by_id;
  std::set<std::string> seen_canon_dirs;

  for (const auto& [id, entry] : settings->obj_val) {
    if (by_id.size() >= kMaxExtensions) break;
    if (!entry.IsObject() || id.size() > 128 || !ValidateProfileFolderName(id)) continue;
    int loc = static_cast<int>(entry.GetInt("location", 0));
    if (loc == 5 || loc == 10) continue;  // Built-in component extensions
    bool enabled = (entry.GetInt("state", 1) == 1);
    std::string path = entry.GetString("path");
    if (path.empty() || path.size() > 4096 || HasUnsafePathChars(path)) continue;
    bool unpacked = (loc == 4);
    std::string full_dir;
    if (unpacked && path[0] == '/') {
      if (HasDotOrDotDotComponent(path)) continue;
      std::error_code ec;
      fs::path canon = fs::canonical(fs::path(path), ec);
      if (ec || canon.empty() || !fs::is_directory(canon, ec) || ec) continue;
      full_dir = canon.string();
    } else {
      if (!has_real_ext_subdir) continue;
      if (path[0] == '/' || path.find('\\') != std::string::npos || HasDotOrDotDotComponent(path)) {
        continue;
      }
      if (!IsPathInsideDirLocal(ext_root, ext_root + "/" + path, &full_dir)) continue;
      std::error_code ec;
      if (!fs::is_directory(fs::path(full_dir), ec) || ec) continue;
    }
    InstalledExtension ext;
    if (ParseExtensionDirSafe(full_dir, id, enabled, pinned_set.count(id) > 0, unpacked, &ext)) {
      seen_canon_dirs.insert(full_dir);
      by_id[id] = std::move(ext);
    }
  }

  for (const auto& dir : unpacked_ext_dirs) {
    if (by_id.size() >= kMaxExtensions) break;
    if (dir.empty() || dir.size() > 4096 || HasUnsafePathChars(dir)) continue;
    std::error_code ec;
    fs::path canon_dir = fs::canonical(fs::path(dir), ec);
    if (ec || canon_dir.empty() || !fs::is_directory(canon_dir, ec) || ec) continue;
    const std::string resolved_dir = canon_dir.string();
    if (seen_canon_dirs.count(resolved_dir) > 0) continue;

    std::string base = canon_dir.filename().string();
    std::string fake_id = "unpacked-" + base;
    if (base.empty() || fake_id.size() > 128 || !ValidateProfileFolderName(fake_id)) {
      fake_id = "unpacked-" + Fnv1aHex(resolved_dir);
    }
    InstalledExtension ext;
    if (ParseExtensionDirSafe(resolved_dir, fake_id, true, true, true, &ext)) {
      seen_canon_dirs.insert(resolved_dir);
      by_id[fake_id] = std::move(ext);
    }
  }

  std::set<std::string> emitted;
  for (const auto& id : pinned_order) {
    auto it = by_id.find(id);
    if (it != by_id.end()) {
      out.push_back(it->second);
      emitted.insert(id);
    }
  }
  for (const auto& [id, e] : by_id) {
    if (!emitted.count(id) && e.enabled) {
      out.push_back(e);
      emitted.insert(id);
    }
  }
  for (const auto& [id, e] : by_id) {
    if (!emitted.count(id)) out.push_back(e);
  }
  return out;
}

void CleanupSqliteSnapshotCache() {
  std::lock_guard<std::mutex> lock(g_sqlite_cache_mu);
  std::set<std::string> pid_dirs;
  for (const auto& e : g_sqlite_cache_entries) {
    UnlinkSnapshotGeneration(e.copy_path);
    if (!e.pid_dir.empty()) pid_dirs.insert(e.pid_dir);
  }
  g_sqlite_cache_entries.clear();
  g_swept_db_cache_dirs.clear();
  const uid_t my_uid = ::geteuid();
  for (const auto& pd : pid_dirs) {
    struct stat st {};
    if (::lstat(pd.c_str(), &st) == 0 && !S_ISLNK(st.st_mode) && S_ISDIR(st.st_mode) &&
        st.st_uid == my_uid) {
      std::error_code ec;
      fs::remove_all(pd, ec);
    }
  }
}

}  // namespace qi
