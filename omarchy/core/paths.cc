#include "paths.h"

#include <sys/stat.h>
#include <unistd.h>

#include <cstdlib>
#include <sstream>
#include <vector>

namespace qi {
namespace {

std::vector<std::string>& BlockedDirs() {
  static std::vector<std::string> v;
  return v;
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
  if (DirCreationBlocked(path)) return false;
  std::string cur;
  std::stringstream ss(path);
  std::string part;
  if (!path.empty() && path[0] == '/') cur = "/";
  while (std::getline(ss, part, '/')) {
    if (part.empty()) continue;
    cur += part + "/";
    if (DirCreationBlocked(cur.substr(0, cur.size() - 1))) return false;
    ::mkdir(cur.c_str(), 0700);
  }
  struct stat st {};
  return ::stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

}  // namespace qi
