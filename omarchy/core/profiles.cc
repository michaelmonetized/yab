#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
// Real Chrome profiles, the way Yab finds them.
//
// Yab (Sources/Fast/Import.swift, TabImport.swift, ExtensionImport.swift)
// finds each Chromium-family browser by its data folder, reads the profile
// list from "Local State" (profile.info_cache: folder -> name, avatar,
// colour) and treats every profile folder as a place with its own sign-ins.
// Qi (CEF) goes one step further on Linux: instead of copying a profile
// in, it opens the browser's own user data dir as CEF's root cache path and
// each profile folder as a request context, so the profile itself is live.
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>

#include <cstring>

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <iostream>
#include <map>
#include <sstream>
#include <vector>

#ifndef RENAME_NOREPLACE
#define RENAME_NOREPLACE 1
#endif

#include "include/cef_parser.h"
#include "include/cef_request_context_handler.h"
#include "include/cef_values.h"
#include "qi.h"
#include "scheme.h"

namespace qi {

static bool OmawebRunning() {
  DIR* d = opendir("/proc");
  if (!d) return false;
  const uid_t me = geteuid();
  bool found = false;
  while (dirent* ent = readdir(d)) {
    if (ent->d_name[0] < '1' || ent->d_name[0] > '9') continue;
    std::string proc = std::string("/proc/") + ent->d_name;
    struct stat st;
    if (stat(proc.c_str(), &st) != 0 || st.st_uid != me) continue;
    std::ifstream in(proc + "/comm");
    std::string comm;
    std::getline(in, comm);
    if (comm == "omaweb") {
      found = true;
      break;
    }
  }
  closedir(d);
  return found;
}

static bool Listed(const std::string& path) {
  struct stat st;
  return lstat(path.c_str(), &st) == 0;
}

static bool RealDir(const std::string& path) {
  struct stat st;
  return lstat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

static bool Dot(const char* name) {
  return name[0] == '.' && (name[1] == '\0' || (name[1] == '.' && name[2] == '\0'));
}

// A directory of nothing but empty directories. A symlink is content, and
// it is not followed. Uses openat(O_DIRECTORY|O_NOFOLLOW) + close-before-recurse
// with bounded depth so symlinks and deep trees cannot cause TOCTOU or EMFILE.
static constexpr int kMaxLegacyMigrationDepth = 64;

static bool StubDirAt(int dirfd, int depth) {
  if (dirfd < 0 || depth > kMaxLegacyMigrationDepth) return false;
  int dup_fd = ::fcntl(dirfd, F_DUPFD_CLOEXEC, 3);
  if (dup_fd < 0) return false;
  DIR* d = ::fdopendir(dup_fd);
  if (!d) {
    ::close(dup_fd);
    return false;
  }
  std::vector<std::string> kids;
  while (dirent* ent = ::readdir(d)) {
    if (Dot(ent->d_name)) continue;
    kids.emplace_back(ent->d_name);
  }
  ::closedir(d);

  for (const auto& name : kids) {
    int child_fd = ::openat(dirfd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (child_fd < 0) return false;
    bool ok = StubDirAt(child_fd, depth + 1);
    ::close(child_fd);
    if (!ok) return false;
  }
  return true;
}

static bool StubDir(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  bool ok = StubDirAt(fd, 0);
  ::close(fd);
  return ok;
}

static bool RemoveStubAt(int dirfd, int depth) {
  if (dirfd < 0 || depth > kMaxLegacyMigrationDepth) return false;
  int dup_fd = ::fcntl(dirfd, F_DUPFD_CLOEXEC, 3);
  if (dup_fd < 0) return false;
  DIR* d = ::fdopendir(dup_fd);
  if (!d) {
    ::close(dup_fd);
    return false;
  }
  std::vector<std::string> kids;
  while (dirent* ent = ::readdir(d)) {
    if (Dot(ent->d_name)) continue;
    kids.emplace_back(ent->d_name);
  }
  ::closedir(d);

  for (const auto& name : kids) {
    int child_fd = ::openat(dirfd, name.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
    if (child_fd < 0) return false;
    bool ok = RemoveStubAt(child_fd, depth + 1);
    ::close(child_fd);
    if (!ok || ::unlinkat(dirfd, name.c_str(), AT_REMOVEDIR) != 0) return false;
  }
  return true;
}

static bool RemoveStub(const std::string& path) {
  int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (fd < 0) return false;
  bool ok = RemoveStubAt(fd, 0);
  ::close(fd);
  if (!ok) return false;
  return ::rmdir(path.c_str()) == 0;
}

static bool MergeDirs(const std::string& from, const std::string& to, int depth = 0);

static bool Relocate(const std::string& from, const std::string& to, int depth = 0) {
  auto slash = to.find_last_of('/');
  if (slash != std::string::npos) {
    std::string parent = to.substr(0, slash);
    if (DirCreationBlocked(parent) || !MakeDirs(parent)) {
      if (Exists(from) && !Exists(to)) BlockDirCreation(to);
      return false;
    }
  }
  if (renameat2(AT_FDCWD, from.c_str(), AT_FDCWD, to.c_str(), RENAME_NOREPLACE) == 0) return true;
  if (errno == ENOENT) return true;
  if ((errno == EEXIST || errno == ENOTEMPTY) && RealDir(from) && RealDir(to)) {
    return MergeDirs(from, to, depth + 1);
  }
  std::cerr << "qi-cef: couldn't move " << from << " to " << to << ": " << strerror(errno)
            << "\n";
  if (Exists(from) && !Exists(to)) BlockDirCreation(to);
  return false;
}

static bool SidecarBase(const std::string& name, std::string* base) {
  static const char* suffixes[] = {"-wal", "-shm", "-journal"};
  for (const char* suffix : suffixes) {
    const size_t n = std::strlen(suffix);
    if (name.size() > n && name.compare(name.size() - n, n, suffix) == 0) {
      *base = name.substr(0, name.size() - n);
      return true;
    }
  }
  return false;
}

// Moves each missing child. A SQLite database and its -wal, -shm and -journal
// files move together. A crash halfway through is finished on the next
// launch when the destination already has the database and the source only
// has sidecars. A sidecar that is already at the destination without the
// database stays put, so a foreign -wal is not paired with this database.
// `from` is removed only when empty.
static bool MoveSqliteGroup(const std::string& from, const std::string& to, const std::string& base) {
  const std::string members[] = {base, base + "-wal", base + "-shm", base + "-journal"};
  const bool src_main = Listed(from + "/" + base);
  const bool dst_main = Listed(to + "/" + base);
  bool dst_side = false;
  for (int i = 1; i < 4; ++i) dst_side = dst_side || Listed(to + "/" + members[i]);
  if (src_main && dst_main) return true;
  if (src_main && !dst_main && dst_side) return true;
  std::vector<std::pair<std::string, std::string>> moved;
  for (auto& member : members) {
    const std::string src = from + "/" + member;
    const std::string dst = to + "/" + member;
    if (!Listed(src) || Listed(dst)) continue;
    if (!Relocate(src, dst)) {
      for (auto it = moved.rbegin(); it != moved.rend(); ++it) {
        renameat2(AT_FDCWD, it->second.c_str(), AT_FDCWD, it->first.c_str(), RENAME_NOREPLACE);
      }
      return false;
    }
    moved.emplace_back(src, dst);
  }
  return true;
}

static bool MergeDirs(const std::string& from, const std::string& to, int depth) {
  if (depth > kMaxLegacyMigrationDepth) return false;
  int to_fd = ::open(to.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (to_fd < 0) return false;
  ::close(to_fd);

  int from_fd = ::open(from.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (from_fd < 0) return false;
  DIR* d = ::fdopendir(from_fd);
  if (!d) {
    ::close(from_fd);
    return false;
  }
  std::vector<std::string> kids;
  while (dirent* ent = readdir(d)) {
    if (Dot(ent->d_name)) continue;
    kids.emplace_back(ent->d_name);
  }
  closedir(d);

  std::vector<std::string> bases;
  for (auto& name : kids) {
    std::string base;
    if (!SidecarBase(name, &base)) base = name;
    bool seen = false;
    for (auto& have : bases)
      if (have == base) seen = true;
    if (!seen) bases.push_back(std::move(base));
  }

  static const char* suffixes[] = {"-wal", "-shm", "-journal"};
  bool ok = true;
  for (auto& base : bases) {
    bool sidecars = false;
    for (const char* suffix : suffixes) {
      const std::string side = base + suffix;
      if (Listed(from + "/" + side) || Listed(to + "/" + side)) sidecars = true;
    }
    if (sidecars) {
      ok = MoveSqliteGroup(from, to, base) && ok;
      continue;
    }
    const std::string src = from + "/" + base;
    const std::string dst = to + "/" + base;
    if (!Listed(src)) continue;
    if (!Listed(dst)) {
      ok = Relocate(src, dst, depth + 1) && ok;
    } else if (RealDir(src) && RealDir(dst)) {
      if (StubDir(dst) && RemoveStub(dst))
        ok = Relocate(src, dst, depth + 1) && ok;
      else if (RealDir(dst))
        ok = MergeDirs(src, dst, depth + 1) && ok;
    }
  }
  rmdir(from.c_str());
  return ok;
}

static void MoveIfAbsent(const std::string& from, const std::string& to) {
  if (!Listed(from)) return;
  if (!Listed(to)) {
    Relocate(from, to);
    return;
  }
  if (RealDir(from) && RealDir(to)) {
    if (StubDir(to) && RemoveStub(to))
      Relocate(from, to);
    else
      MergeDirs(from, to);
  }
}

void MigrateLegacyDirs() {
  const std::string st_dir = StateDir();
  if (!MakeDirs(st_dir)) return;
  int st_dirfd = ::open(st_dir.c_str(), O_RDONLY | O_DIRECTORY | O_NOFOLLOW | O_CLOEXEC);
  if (st_dirfd < 0) return;
  int lock = ::openat(st_dirfd, "migrate.lock", O_CREAT | O_RDWR | O_NOFOLLOW | O_CLOEXEC, 0600);
  ::close(st_dirfd);
  if (lock < 0) return;
  struct stat lst {};
  if (::fstat(lock, &lst) != 0 || !S_ISREG(lst.st_mode) || ::fchmod(lock, 0600) != 0) {
    ::close(lock);
    return;
  }
  bool got = false;
  for (int i = 0; i < 600 && !got; ++i) {
    if (flock(lock, LOCK_EX | LOCK_NB) == 0) got = true;
    else usleep(50000);
  }
  if (!got) {
    std::cerr << "qi-cef: another launch is still moving the old folders\n";
    ::close(lock);
    return;
  }
  const std::string cfg = XdgDir("XDG_CONFIG_HOME", ".config");
  const std::string data = XdgDir("XDG_DATA_HOME", ".local/share");
  const std::string state = XdgDir("XDG_STATE_HOME", ".local/state");
  const std::string cache = XdgDir("XDG_CACHE_HOME", ".cache");
  if (OmawebRunning()) {
    std::cerr << "qi-cef: Omaweb is still open, so its folders were left where they are\n";
    const std::pair<std::string, std::string> pairs[] = {
        {cfg + "/omaweb", cfg + "/qi"},
        {data + "/omaweb", data + "/qi"},
        {state + "/omaweb", state + "/qi"},
        {cache + "/omaweb", cache + "/qi"},
        {cache + "/omaweb-cef", cache + "/qi-cef"},
    };
    for (auto& [from, to] : pairs) {
      if (Exists(from) && !Exists(to)) BlockDirCreation(to);
    }
    ::close(lock);
    return;
  }
  MoveIfAbsent(cfg + "/omaweb", cfg + "/qi");
  MoveIfAbsent(data + "/omaweb", data + "/qi");
  MoveIfAbsent(state + "/omaweb", state + "/qi");
  MoveIfAbsent(cache + "/omaweb", cache + "/qi");
  MoveIfAbsent(cache + "/omaweb-cef", cache + "/qi-cef");
  MoveIfAbsent(data + "/qi/omaweb", data + "/qi/qi");
  MoveIfAbsent(cache + "/qi/omaweb", cache + "/qi/qi");
  MoveIfAbsent(data + "/qi/qi/QtWebEngine/omaweb", data + "/qi/qi/QtWebEngine/qi");
  MoveIfAbsent(cache + "/qi/qi/QtWebEngine/omaweb", cache + "/qi/qi/QtWebEngine/qi");
  ::close(lock);
}

static std::string ReadFileBoundedNoFollow(const std::string& path) {
  std::string out;
  bool existed = false;
  if (!ReadRegularFileNoFollow(path, &out, &existed, 16 * 1024 * 1024) || !existed) return "";
  return out;
}

// ---- roots ------------------------------------------------------------------

static std::vector<ChromeRoot> AllRoots() {
  const std::string cfg = XdgDir("XDG_CONFIG_HOME", ".config");
  const std::string home = HomeDir();
  return {
      {"chromium", "Chromium", cfg + "/chromium", ResolveFlagsFilePath("chromium", cfg)},
      {"google-chrome", "Google Chrome", cfg + "/google-chrome",
       ResolveFlagsFilePath("google-chrome", cfg)},
      {"google-chrome-beta", "Chrome Beta", cfg + "/google-chrome-beta",
       ResolveFlagsFilePath("google-chrome-beta", cfg)},
      {"brave", "Brave", cfg + "/BraveSoftware/Brave-Browser", ResolveFlagsFilePath("brave", cfg)},
      {"vivaldi", "Vivaldi", cfg + "/vivaldi", ResolveFlagsFilePath("vivaldi", cfg)},
      // Sandboxed Flatpak / Snap installs (listed when present, marked portal-isolated).
      {"google-chrome-flatpak", "Google Chrome (Flatpak)",
       home + "/.var/app/com.google.Chrome/config/google-chrome", ""},
      {"brave-flatpak", "Brave (Flatpak)",
       home + "/.var/app/com.brave.Browser/config/BraveSoftware/Brave-Browser", ""},
      {"vivaldi-flatpak", "Vivaldi (Flatpak)",
       home + "/.var/app/com.vivaldi.Vivaldi/config/vivaldi", ""},
      {"chromium-snap", "Chromium (Snap)", home + "/snap/chromium/common/chromium", ""},
      // Qi's own, for machines with no Chromium browser.
      {"qi", "Qi", DataDir() + "/cef", ""},
  };
}

std::vector<ChromeRoot> KnownRoots() {
  std::vector<ChromeRoot> out;
  for (auto& r : AllRoots()) {
    if (r.id != "qi" && IsDirectory(r.dir) && HasRegularNonSymlinkLocalState(r.dir)) {
      out.push_back(r);
    }
  }
  if (out.empty()) out.push_back(AllRoots().back());
  return out;
}

ChromeRoot RootById(const std::string& id) {
  std::string canon = CanonicalBrowserRootId(id);
  const std::string want = canon.empty() ? id : canon;
  for (auto& r : AllRoots()) {
    if (r.id == want) return r;
  }
  return {};
}

static ChromeRoot g_root;
static std::string g_data_dir;
static std::string g_workspace_state_dir;
static LaunchDecision g_launch_decision;
static std::string g_startup_profile = "Default";
static bool g_snapshot_mode = false;
static std::string g_snapshot_reason;
static std::vector<std::string> g_unpacked_ext_dirs;

const ChromeRoot& ActiveRoot() { return g_root; }
const std::string& ActiveDataDir() { return g_data_dir; }
void SetActiveRoot(const ChromeRoot& root, const std::string& data_dir) {
  g_root = root;
  g_data_dir = data_dir;
}
std::string WorkspaceStateDir() {
  return g_workspace_state_dir.empty() ? StateDir() : g_workspace_state_dir;
}
void SetWorkspaceStateDir(const std::string& dir) { g_workspace_state_dir = dir; }
void SetLaunchDecision(const LaunchDecision& d) { g_launch_decision = d; }
const LaunchDecision& CurrentLaunchDecision() { return g_launch_decision; }
bool IsSnapshotMode() { return g_snapshot_mode; }
void SetSnapshotMode(bool snap, const std::string& reason) {
  g_snapshot_mode = snap;
  g_snapshot_reason = reason;
}
std::string SnapshotReason() { return g_snapshot_reason; }
void SetStartupProfile(const std::string& dir) {
  g_startup_profile = ValidateProfileFolderName(dir) ? dir : "Default";
}
const std::string& StartupProfile() { return g_startup_profile; }
static bool g_wayland_session = false;
const std::vector<std::string>& UnpackedExtensionDirs() { return g_unpacked_ext_dirs; }
void SetUnpackedExtensionDirs(const std::vector<std::string>& dirs) { g_unpacked_ext_dirs = dirs; }
bool IsWaylandSession() { return g_wayland_session; }
void SetWaylandSession(bool wayland) { g_wayland_session = wayland; }

// ---- profiles ---------------------------------------------------------------

static std::vector<ChromeProfile> ProfilesInDir(const std::string& dir) {
  bool local_state_absent = false;
  auto out = ListChromeProfilesInDir(dir, &local_state_absent);
  if (out.empty() && local_state_absent) {
    // Synthesize "Default" ONLY when Local State was legitimately absent (e.g. fresh --browser=qi)
    // and dir/Default is not a symlink.
    struct stat dst {};
    const std::string def_path = dir + "/Default";
    if (::lstat(def_path.c_str(), &dst) != 0 || !S_ISLNK(dst.st_mode)) {
      out.push_back({"Default", "Default"});
    }
  }
  return out;
}

std::vector<ChromeProfile> ProfilesIn(const ChromeRoot& root) {
  // A snapshot run reads its own copy of Local State.
  if (root.id == g_root.id && !g_data_dir.empty())
    return ProfilesInDir(g_data_dir);
  return ProfilesInDir(root.dir);
}

std::string ResolveProfileDir(const std::string& want) {
  if (want.empty()) return "";
  auto list = ProfilesIn(g_root);
  for (auto& p : list) {
    if (p.dir == want) return p.dir;
  }
  for (auto& p : list) {
    if (strcasecmp(p.name.c_str(), want.c_str()) == 0) return p.dir;
  }
  for (auto& p : list) {
    if (!p.gaia_name.empty() &&
        strcasecmp(p.gaia_name.c_str(), want.c_str()) == 0)
      return p.dir;
  }
  return "";
}

std::string ProfileLabel(const std::string& dir) {
  for (auto& p : ProfilesIn(g_root)) {
    if (p.dir == dir) return p.name;
  }
  return dir;
}

// ---- Spaces -----------------------------------------------------------------

std::vector<Space> Spaces() {
  std::vector<Space> out;
  auto v = CefParseJSON(ReadFileBoundedNoFollow(WorkspaceStateDir() + "/workspace.json"),
                        JSON_PARSER_RFC);
  if (v && v->GetType() == VTYPE_DICTIONARY) {
    auto list = v->GetDictionary()->GetList("spaces");
    for (size_t i = 0; list && i < list->GetSize(); ++i) {
      auto d = list->GetDictionary(i);
      if (!d) continue;
      Space s{d->GetString("id"), d->GetString("name"),
              d->GetString("profile")};
      if (s.profile.empty() || !ValidateProfileFolderName(s.profile)) s.profile = "Default";
      out.push_back(s);
    }
  }
  return out;
}

std::string ProfileForSpace(int index) {
  auto spaces = Spaces();
  if (index >= 0 && index < static_cast<int>(spaces.size())) {
    std::string dir = ResolveProfileDir(spaces[index].profile);
    if (dir.empty()) dir = ResolveProfileDir(spaces[index].name);
    return dir;
  }
  // No Space there: the Nth Chrome profile, like Chrome's own Ctrl+Shift+M.
  auto list = ProfilesIn(g_root);
  if (index >= 0 && index < static_cast<int>(list.size()))
    return list[index].dir;
  return "";
}

std::string ResolveSpaceSwitch(const std::string& selector) {
  if (selector.empty()) return "";
  int index = -1;
  if (selector.find_first_not_of("0123456789") == std::string::npos) {
    index = atoi(selector.c_str()) - 1;
  } else {
    auto spaces = Spaces();
    for (size_t i = 0; i < spaces.size(); ++i) {
      if (spaces[i].id == selector ||
          strcasecmp(spaces[i].name.c_str(), selector.c_str()) == 0) {
        index = static_cast<int>(i);
        break;
      }
    }
  }
  if (index < 0) return "";
  return ProfileForSpace(index);
}

bool KnownProfileFolder(const ChromeRoot& root, const std::string& dir) {
  if (!ValidateProfileFolderName(dir)) return false;
  const std::string base =
      (root.id == g_root.id && !g_data_dir.empty()) ? g_data_dir : root.dir;
  if (base.empty()) return false;
  int base_fd = ::open(base.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (base_fd < 0) return false;
  struct stat st {};
  const bool is_real_dir =
      (::fstatat(base_fd, dir.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0 && S_ISDIR(st.st_mode));
  ::close(base_fd);
  if (!is_real_dir) return false;
  for (auto& p : ProfilesIn(root)) {
    if (p.dir == dir) return true;
  }
  return false;
}

// ---- request contexts -------------------------------------------------------

namespace {

class ContextHandler : public CefRequestContextHandler {
 public:
  void OnRequestContextInitialized(
      CefRefPtr<CefRequestContext> ctx) override {
    ApplyTheme(ctx);
    RegisterQiSchemeHandlers(ctx);
  }

 private:
  IMPLEMENT_REFCOUNTING(ContextHandler);
};

std::map<std::string, CefRefPtr<CefRequestContext>>& Contexts() {
  static std::map<std::string, CefRefPtr<CefRequestContext>> m;
  return m;
}

}  // namespace

CefRefPtr<CefRequestContext> ContextFor(const std::string& raw) {
  std::string dir = raw.empty() ? g_startup_profile : raw;
  // Require a known profile folder in ActiveRoot() (single path component,
  // real profile directory listed in Local State / Default) so non-profile
  // folders like Crashpad or ../x traversal can never open as a profile.
  if (dir != g_startup_profile) {
    if (!ValidateProfileFolderName(dir) || !KnownProfileFolder(g_root, dir)) {
      dir = g_startup_profile;
    }
  }
  auto& m = Contexts();
  auto it = m.find(dir);
  if (it != m.end()) return it->second;
  CefRefPtr<CefRequestContext> ctx;
  if (dir == g_startup_profile || g_data_dir.empty()) {
    // CefSettings.cache_path is this profile's folder.
    ctx = CefRequestContext::GetGlobalContext();
    ApplyTheme(ctx);
    RegisterQiSchemeHandlers(ctx);
  } else {
    CefRequestContextSettings s;
    CefString(&s.cache_path) = g_data_dir + "/" + dir;
    s.persist_session_cookies = true;
    ctx = CefRequestContext::CreateContext(s, new ContextHandler());
  }
  m[dir] = ctx;
  return ctx;
}

std::vector<CefRefPtr<CefRequestContext>> AllOpenContexts() {
  std::vector<CefRefPtr<CefRequestContext>> out;
  auto g = CefRequestContext::GetGlobalContext();
  if (g) out.push_back(g);
  for (auto& [k, c] : Contexts()) {
    if (!c) continue;
    bool seen = false;
    for (auto& x : out)
      if (x->IsSame(c)) seen = true;
    if (!seen) out.push_back(c);
  }
  return out;
}

void RestoreOpenStartupPrefs() {
  for (auto& [folder, value] : OpenStartupPrefValues()) {
    CefRefPtr<CefRequestContext> ctx;
    auto& m = Contexts();
    auto it = m.find(folder);
    if (it != m.end()) ctx = it->second;
    if (!ctx) {
      auto g = CefRequestContext::GetGlobalContext();
      if (g) {
        std::string cache = g->GetCachePath().ToString();
        auto slash = cache.find_last_of('/');
        if ((slash == std::string::npos ? cache : cache.substr(slash + 1)) == folder) ctx = g;
      }
    }
    if (!ctx) continue;
    auto v = CefValue::Create();
    v->SetInt(value);
    CefString err;
    if (!ctx->SetPreference("session.restore_on_startup", v, err)) {
      std::cerr << "qi-cef: couldn't keep the startup setting for " << folder << "\n";
    }
  }
}

}  // namespace qi
