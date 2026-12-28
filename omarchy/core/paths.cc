#include "paths.h"

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <sstream>
#include <vector>

namespace qi {
namespace {

std::vector<std::string>& BlockedDirs() {
  static std::vector<std::string> v;
  return v;
}

std::atomic<uint64_t> g_atomic_tmp_seq{0};

bool SplitParentAndBase(const std::string& path, std::string* parent, std::string* base) {
  if (path.empty() || path.find('\0') != std::string::npos || path.back() == '/') return false;
  auto slash = path.find_last_of('/');
  if (slash == std::string::npos) {
    *parent = ".";
    *base = path;
  } else if (slash == 0) {
    *parent = "/";
    *base = path.substr(1);
  } else {
    *parent = path.substr(0, slash);
    while (parent->size() > 1 && parent->back() == '/') parent->pop_back();
    *base = path.substr(slash + 1);
  }
  if (base->empty() || *base == "." || *base == "..") return false;
  return true;
}

bool TargetSafeForAtomicReplace(int dirfd, const std::string& base) {
  struct stat st {};
  int rc = ::fstatat(dirfd, base.c_str(), &st, AT_SYMLINK_NOFOLLOW);
  if (rc == 0) return S_ISREG(st.st_mode);
  return errno == ENOENT;
}

}  // namespace

std::string HomeDir() {
  const char* h = std::getenv("HOME");
  return h && *h ? h : "/tmp";
}

std::string XdgDir(const char* var, const char* fallback) {
  const char* v = std::getenv(var);
  return v && *v ? std::string(v) : HomeDir() + "/" + fallback;
}

std::string DataDir() { return XdgDir("XDG_DATA_HOME", ".local/share") + "/qi"; }
std::string StateDir() { return XdgDir("XDG_STATE_HOME", ".local/state") + "/qi"; }

std::string ExeDir() {
  char buf[4096];
  ssize_t n = ::readlink("/proc/self/exe", buf, sizeof(buf) - 1);
  if (n > 0) {
    buf[n] = '\0';
    std::string p(buf);
    auto slash = p.find_last_of('/');
    if (slash != std::string::npos) return p.substr(0, slash);
  }
  return ".";
}

bool Exists(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0;
}

bool IsDirectory(const std::string& path) {
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool DirCreationBlocked(const std::string& path) {
  for (const auto& b : BlockedDirs()) {
    if (path == b || path.rfind(b + "/", 0) == 0) return true;
  }
  return false;
}

void BlockDirCreation(const std::string& path) { BlockedDirs().push_back(path); }

void ResetBlockedDirsForTest() { BlockedDirs().clear(); }

bool MakeDirs(const std::string& path) {
  if (path.empty() || path.find('\0') != std::string::npos) return false;
  // Pre-validate every path component BEFORE calling mkdir so invalid paths like
  // "/tmp/newdir/../escape" never create partial directories on disk.
  size_t pos = 0;
  while (pos < path.size()) {
    size_t slash = path.find('/', pos);
    size_t len = (slash == std::string::npos) ? (path.size() - pos) : (slash - pos);
    if ((len == 1 && path[pos] == '.') ||
        (len == 2 && path[pos] == '.' && path[pos + 1] == '.')) {
      return false;
    }
    if (slash == std::string::npos) break;
    pos = slash + 1;
  }

  std::string clean_path = path;
  while (clean_path.size() > 1 && clean_path.back() == '/') {
    clean_path.pop_back();
  }
  if (clean_path.empty() || DirCreationBlocked(clean_path)) return false;

  std::string cur;
  std::stringstream ss(clean_path);
  std::string part;
  if (clean_path[0] == '/') cur = "/";
  while (std::getline(ss, part, '/')) {
    if (part.empty()) continue;
    if (!cur.empty() && cur.back() != '/') cur.push_back('/');
    cur += part;
    if (DirCreationBlocked(cur)) return false;
    ::mkdir(cur.c_str(), 0700);
  }
  // Verify the leaf (with trailing slashes stripped) is a real directory, not a symlink.
  struct stat st {};
  return ::lstat(clean_path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool ReadRegularFileNoFollow(const std::string& path,
                             std::string* out,
                             bool* existed,
                             size_t max_bytes) {
  if (!out) return false;
  out->clear();
  if (existed) *existed = false;

  std::string parent, base;
  if (!SplitParentAndBase(path, &parent, &base)) return false;

  int dirfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dirfd < 0) {
    if (errno == ENOENT) return true;
    return false;
  }

  int fd = ::openat(dirfd, base.c_str(), O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
  int open_err = errno;
  ::close(dirfd);
  if (fd < 0) {
    if (open_err == ENOENT) return true;
    return false;
  }

  struct stat st {};
  if (::fstat(fd, &st) != 0 || !S_ISREG(st.st_mode)) {
    ::close(fd);
    return false;
  }
  if (st.st_size < 0 || static_cast<uint64_t>(st.st_size) > max_bytes) {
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

bool WriteFileAtomicPrivate(const std::string& path, const std::string& body) {
  std::string parent, base;
  if (!SplitParentAndBase(path, &parent, &base)) return false;

  struct stat pst {};
  if (::lstat(parent.c_str(), &pst) == 0) {
    if (S_ISLNK(pst.st_mode) || !S_ISDIR(pst.st_mode)) return false;
  } else if (errno == ENOENT) {
    if (!MakeDirs(parent)) return false;
  } else {
    return false;
  }

  int dirfd = ::open(parent.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (dirfd < 0) return false;

  if (!TargetSafeForAtomicReplace(dirfd, base)) {
    ::close(dirfd);
    return false;
  }

  std::string tmpname;
  int fd = -1;
  const long long pid = static_cast<long long>(::getpid());
  for (int attempt = 0; attempt < 64 && fd < 0; ++attempt) {
    const uint64_t seq = g_atomic_tmp_seq.fetch_add(1, std::memory_order_relaxed);
    tmpname = ".qi.tmp." + std::to_string(pid) + "." + std::to_string(seq);
    fd = ::openat(dirfd, tmpname.c_str(),
                  O_CREAT | O_EXCL | O_NOFOLLOW | O_WRONLY | O_CLOEXEC, 0600);
    if (fd < 0 && errno != EEXIST && errno != EINTR) break;
  }
  if (fd < 0) {
    ::close(dirfd);
    return false;
  }

  auto fail = [&]() {
    if (fd >= 0) {
      ::close(fd);
      fd = -1;
    }
    ::unlinkat(dirfd, tmpname.c_str(), 0);
    ::close(dirfd);
    return false;
  };

  const char* ptr = body.data();
  size_t left = body.size();
  while (left > 0) {
    ssize_t n = ::write(fd, ptr, left);
    if (n < 0) {
      if (errno == EINTR) continue;
      return fail();
    }
    if (n == 0) return fail();
    ptr += n;
    left -= static_cast<size_t>(n);
  }

  if (::fsync(fd) != 0) return fail();

  int close_rc = ::close(fd);
  fd = -1;
  if (close_rc != 0) return fail();

  if (!TargetSafeForAtomicReplace(dirfd, base)) return fail();

  if (::renameat(dirfd, tmpname.c_str(), dirfd, base.c_str()) != 0) return fail();

  // Best-effort parent directory fsync for power-loss durability.
  (void)::fsync(dirfd);
  ::close(dirfd);
  return true;
}

}  // namespace qi
