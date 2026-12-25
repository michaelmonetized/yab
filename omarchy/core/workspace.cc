// Workspace state: Spaces, Folders, Favorites, tabs, and one slice per window.
// Persisted atomically to ~/.local/state/qi/workspace.json. Save merges so one
// window cannot drop another's tabs, and a clean-exit marker distinguishes a
// quit from a crash.
#include "workspace.h"

#include "config.h"
#include "mini_json.h"
#include "paths.h"
#include "profile_compat.h"
#include "theme.h"

#include <unistd.h>

#include <algorithm>
#include <cmath>
#include <csignal>
#include <ctime>
#include <filesystem>
#include <limits>
#include <list>
#include <set>
#include <sstream>

namespace fs = std::filesystem;

namespace qi {
namespace {

int64_t NowSec() { return static_cast<int64_t>(std::time(nullptr)); }

double JsonNum(const JsonValue& obj, const char* key, double fallback) {
  const JsonValue* v = obj.Find(key);
  if (!v || !v->IsNumber() || !std::isfinite(v->num_val)) return fallback;
  return v->num_val;
}

double SafeSplitRatio(double r) {
  if (!std::isfinite(r)) return 0.5;
  return std::clamp(r, 0.2, 0.8);
}

const char* JBool(bool v) { return v ? "true" : "false"; }

template <typename T>
const std::vector<T>& EmptyVec() {
  static const std::vector<T> kEmpty;
  return kEmpty;
}

template <typename T>
std::vector<T> MergeById(const std::vector<T>& memory,
                         const std::vector<T>& disk,
                         const std::set<std::string>& loaded) {
  std::vector<T> out = memory;
  std::set<std::string> have;
  for (const auto& item : memory) have.insert(item.id);
  for (const auto& item : disk) {
    if (item.id.empty() || have.count(item.id) || loaded.count(item.id)) continue;
    out.push_back(item);
    have.insert(item.id);
  }
  return out;
}

std::string FirstUtf8Char(const std::string& s, const char* fallback = "P") {
  if (s.empty()) return fallback;
  unsigned char lead = static_cast<unsigned char>(s[0]);
  size_t len = 1;
  if ((lead & 0x80) == 0) len = 1;
  else if ((lead & 0xE0) == 0xC0) len = 2;
  else if ((lead & 0xF0) == 0xE0) len = 3;
  else if ((lead & 0xF8) == 0xF0) len = 4;
  if (len > s.size()) return fallback;
  for (size_t i = 1; i < len; ++i) {
    if ((static_cast<unsigned char>(s[i]) & 0xC0) != 0x80) return fallback;
  }
  return s.substr(0, len);
}

bool WriteAtomic(const std::string& path, const std::string& body) {
  if (!body.empty() && body.back() != '\n') {
    return WriteFileAtomicPrivate(path, body + "\n");
  }
  return WriteFileAtomicPrivate(path, body);
}

void AppendTabJson(std::ostringstream& o, const TabModel& t, bool include_runtime = false) {
  o << "{\"id\":\"" << JsonEscape(t.id) << "\",\"space_id\":\"" << JsonEscape(t.space_id)
    << "\",\"folder_id\":\"" << JsonEscape(t.folder_id) << "\",\"url\":\"" << JsonEscape(t.url)
    << "\",\"pinned_url\":\"" << JsonEscape(t.pinned_url) << "\",\"title\":\"" << JsonEscape(t.title)
    << "\",\"favicon\":\"" << JsonEscape(t.favicon) << "\",\"pinned\":" << JBool(t.pinned)
    << ",\"muted\":" << JBool(t.muted) << ",\"loading\":" << JBool(t.loading)
    << ",\"can_back\":" << JBool(t.can_back) << ",\"can_fwd\":" << JBool(t.can_fwd)
    << ",\"sleeping\":" << JBool(t.sleeping);
  if (include_runtime) {
    o << ",\"media_video\":" << JBool(t.media_video) << ",\"media_audio\":" << JBool(t.media_audio);
  }
  o << ",\"blocked_count\":" << t.blocked_count << ",\"last_active\":" << t.last_active << "}";
}

TabModel ParseTab(const JsonValue& d) {
  TabModel t;
  t.id = d.GetString("id");
  t.space_id = d.GetString("space_id");
  t.folder_id = d.GetString("folder_id");
  std::string raw_url = d.GetString("url");
  std::string norm_url;
  t.url = NormalizeTabUrl(raw_url, &norm_url) ? norm_url : "qi://ui/newtab.html";
  std::string raw_pinned = d.GetString("pinned_url");
  std::string norm_pinned;
  if (!raw_pinned.empty() && NormalizeTabUrl(raw_pinned, &norm_pinned)) {
    t.pinned_url = std::move(norm_pinned);
  }
  t.title = d.GetString("title");
  t.favicon = SanitizeFaviconUrl(d.GetString("favicon"));
  t.pinned = d.GetBool("pinned");
  t.muted = d.GetBool("muted");
  t.loading = false;
  t.can_back = d.GetBool("can_back");
  t.can_fwd = d.GetBool("can_fwd");
  t.sleeping = true;
  t.media_video = false;
  t.media_audio = false;
  int64_t bc = std::clamp<int64_t>(d.GetInt("blocked_count"), 0,
                                   static_cast<int64_t>(std::numeric_limits<int>::max()));
  t.blocked_count = static_cast<int>(bc);
  t.last_active = d.GetInt("last_active");
  if (t.last_active <= 0) t.last_active = NowSec();
  if (t.pinned && t.pinned_url.empty()) t.pinned_url = t.url;
  if (t.title.empty()) t.title = t.url;
  return t;
}

void QiCrashSignal(int sig) {
  static volatile sig_atomic_t in_sig = 0;
  const int code = 128 + (sig > 0 ? sig : 1);
  if (in_sig) _exit(code);
  in_sig = 1;
  Workspace::SaveKeepingSession();
  _exit(code);
}

}  // namespace

struct Workspace::WindowState {
  std::string id;
  std::string active_space_id;
  std::string active_tab_id;
  std::string split_tab_id;
  double split_ratio = 0.5;
  std::vector<TabModel> tabs;
};

struct Workspace::Store {
  std::string state_dir;
  std::string path;
  bool loaded = false;
  bool detached = false;
  bool ephemeral_windows = false;
  bool file_existed = false;
  bool crash_recovery = false;
  bool session_prepared = false;
  bool clean_exit = false;
  uint64_t seq = 1;

  std::list<WindowState> windows;
  std::vector<SpaceItem> spaces;
  std::vector<FavoriteItem> favorites;
  std::vector<FolderItem> folders;
  std::vector<ArchivedTab> archive;
  std::vector<ClosedTab> closed_stack;

  std::set<std::string> loaded_windows;
  std::set<std::string> loaded_spaces;
  std::set<std::string> loaded_favorites;
  std::set<std::string> loaded_folders;
  std::set<std::string> loaded_archive;
  std::set<std::string> removed_windows;

  std::string NextId(const std::string& prefix) {
    return prefix + "-" + std::to_string(NowSec()) + "-" + std::to_string(seq++);
  }

  WindowState* FindWindow(const std::string& id) {
    for (auto& w : windows)
      if (w.id == id) return &w;
    return nullptr;
  }

  SpaceItem* FindSpace(const std::string& id) {
    for (auto& s : spaces)
      if (s.id == id) return &s;
    return nullptr;
  }

  FolderItem* FindFolder(const std::string& id) {
    for (auto& f : folders)
      if (f.id == id) return &f;
    return nullptr;
  }

  void EnsureSpace(const std::string& profile, const std::string& label = "") {
    if (!spaces.empty()) return;
    SpaceItem def;
    def.id = "space-personal";
    def.name = label.empty() ? "Personal" : label;
    def.icon = FirstUtf8Char(def.name);
    def.color_key = "accent";
    def.profile_dir = profile.empty() ? "Default" : profile;
    spaces.push_back(std::move(def));
  }

  std::string SelectOrCreateSpace(const std::string& profile,
                                  const std::string& preferred_space_id,
                                  const std::string& label) {
    EnsureSpace(profile, label);
    if (!preferred_space_id.empty() && FindSpace(preferred_space_id)) {
      return preferred_space_id;
    }
    if (!profile.empty()) {
      for (const auto& s : spaces) {
        if (s.profile_dir == profile) return s.id;
      }
      static const char* const kColors[] = {
          "accent", "blue", "green", "magenta", "cyan", "yellow", "orange", "red"};
      SpaceItem sp;
      sp.id = NextId("sp");
      sp.name = label.empty() ? profile : label;
      sp.icon = FirstUtf8Char(sp.name);
      sp.color_key = kColors[spaces.size() % (sizeof(kColors) / sizeof(kColors[0]))];
      sp.profile_dir = profile;
      spaces.push_back(std::move(sp));
      return spaces.back().id;
    }
    return spaces.front().id;
  }

  std::string AddWindow(const std::string& profile,
                        const std::string& preferred_space_id = "",
                        const std::string& label = "") {
    WindowState w;
    w.id = NextId("win");
    w.active_space_id = SelectOrCreateSpace(profile, preferred_space_id, label);
    w.split_ratio = 0.5;
    windows.push_back(std::move(w));
    return windows.back().id;
  }

  std::string AddWindowId(const std::string& id,
                          const std::string& profile,
                          const std::string& preferred_space_id = "",
                          const std::string& label = "") {
    if (auto* existing = FindWindow(id)) return existing->id;
    WindowState w;
    w.id = id.empty() ? NextId("win") : id;
    w.active_space_id = SelectOrCreateSpace(profile, preferred_space_id, label);
    w.split_ratio = 0.5;
    windows.push_back(std::move(w));
    return windows.back().id;
  }

  void CaptureLoaded() {
    loaded_windows.clear();
    loaded_spaces.clear();
    loaded_favorites.clear();
    loaded_folders.clear();
    loaded_archive.clear();
    for (const auto& w : windows) loaded_windows.insert(w.id);
    for (const auto& s : spaces) loaded_spaces.insert(s.id);
    for (const auto& f : favorites) loaded_favorites.insert(f.id);
    for (const auto& f : folders) loaded_folders.insert(f.id);
    for (const auto& a : archive) loaded_archive.insert(a.id);
  }

  void Ingest(const JsonValue& root) {
    if (root.Has("seq")) {
      int64_t n = root.GetInt("seq", 1);
      if (n > 0) seq = std::max(seq, static_cast<uint64_t>(n));
    }
    clean_exit = root.Has("clean_exit") && root.GetBool("clean_exit");

    if (const JsonValue* slist = root.Find("spaces"); slist && slist->IsArray()) {
      for (const auto& item : slist->arr_val) {
        if (!item.IsObject()) continue;
        SpaceItem s;
        s.id = item.GetString("id");
        s.name = item.GetString("name");
        s.icon = item.GetString("icon");
        s.color_key = item.GetString("color_key");
        if (s.color_key.empty()) s.color_key = item.GetString("color");
        s.profile_dir = item.GetString("profile");
        if (s.id.empty()) s.id = NextId("sp");
        if (s.name.empty()) s.name = "Personal";
        if (s.icon.empty()) s.icon = s.name.substr(0, 1);
        if (s.color_key.empty()) s.color_key = "accent";
        if (s.profile_dir.empty() || !ValidateProfileFolderName(s.profile_dir)) {
          s.profile_dir = "Default";
        }
        spaces.push_back(std::move(s));
      }
    }
    if (const JsonValue* flist = root.Find("favorites"); flist && flist->IsArray()) {
      for (const auto& item : flist->arr_val) {
        if (!item.IsObject()) continue;
        std::string norm_url;
        if (!NormalizeWebUrl(item.GetString("url"), &norm_url, /*allow_userinfo=*/false)) {
          continue;
        }
        FavoriteItem f;
        f.id = item.GetString("id");
        f.url = std::move(norm_url);
        f.title = item.GetString("title");
        if (f.title.empty()) f.title = f.url;
        f.favicon = SanitizeFaviconUrl(item.GetString("favicon"));
        if (f.id.empty()) f.id = NextId("fav");
        favorites.push_back(std::move(f));
      }
    }
    if (const JsonValue* flist = root.Find("folders"); flist && flist->IsArray()) {
      for (const auto& item : flist->arr_val) {
        if (!item.IsObject()) continue;
        FolderItem f;
        f.id = item.GetString("id");
        f.space_id = item.GetString("space_id");
        f.parent_id = item.GetString("parent_id");
        f.name = item.GetString("name");
        f.collapsed = item.GetBool("collapsed");
        if (f.id.empty()) f.id = NextId("fld");
        if (f.name.empty()) f.name = "Folder";
        folders.push_back(std::move(f));
      }
    }
    if (const JsonValue* alist = root.Find("archive"); alist && alist->IsArray()) {
      for (const auto& item : alist->arr_val) {
        if (!item.IsObject()) continue;
        std::string norm_url;
        if (!NormalizeTabUrl(item.GetString("url"), &norm_url) ||
            IsSafeInternalQiUrl(norm_url) || IsSafeAboutUrl(norm_url)) {
          continue;
        }
        ArchivedTab a;
        a.id = item.GetString("id");
        a.url = std::move(norm_url);
        a.title = item.GetString("title");
        if (a.title.empty()) a.title = a.url;
        a.space_id = item.GetString("space_id");
        a.space_name = item.GetString("space_name");
        a.archived_at = item.GetInt("archived_at");
        if (a.id.empty()) a.id = NextId("arc");
        archive.push_back(std::move(a));
      }
    }
    if (const JsonValue* clist = root.Find("closed_stack"); clist && clist->IsArray()) {
      for (const auto& item : clist->arr_val) {
        if (!item.IsObject()) continue;
        std::string norm_url;
        if (!NormalizeTabUrl(item.GetString("url"), &norm_url)) continue;
        ClosedTab c;
        c.url = std::move(norm_url);
        c.title = item.GetString("title");
        c.space_id = item.GetString("space_id");
        closed_stack.push_back(std::move(c));
      }
      if (closed_stack.size() > 30) closed_stack.erase(closed_stack.begin(), closed_stack.end() - 30);
    }

    std::vector<TabModel> all_tabs;
    if (const JsonValue* tlist = root.Find("tabs"); tlist && tlist->IsArray()) {
      for (const auto& item : tlist->arr_val) {
        if (!item.IsObject()) continue;
        TabModel t = ParseTab(item);
        if (t.id.empty()) t.id = NextId("tab");
        all_tabs.push_back(std::move(t));
      }
    }

    const JsonValue* wlist = root.Find("windows");
    const bool had_windows = wlist && wlist->IsArray() && !wlist->arr_val.empty();
    if (!had_windows) {
      WindowState w;
      w.id = "win-1";
      w.active_space_id = root.GetString("active_space_id");
      w.active_tab_id = root.GetString("active_tab_id");
      w.split_tab_id = root.GetString("split_tab_id");
      w.split_ratio = JsonNum(root, "split_ratio", 0.5);
      w.tabs = std::move(all_tabs);
      windows.push_back(std::move(w));
      return;
    }

    struct Pending {
      WindowState window;
      std::vector<std::string> tab_ids;
    };
    std::vector<Pending> pending;
    for (const auto& item : wlist->arr_val) {
      if (!item.IsObject()) continue;
      Pending p;
      p.window.id = item.GetString("id");
      if (p.window.id.empty()) p.window.id = NextId("win");
      p.window.active_space_id = item.GetString("active_space_id");
      p.window.active_tab_id = item.GetString("active_tab_id");
      p.window.split_tab_id = item.GetString("split_tab_id");
      p.window.split_ratio = JsonNum(item, "split_ratio", 0.5);
      if (const JsonValue* ids = item.Find("tab_ids"); ids && ids->IsArray()) {
        for (const auto& idv : ids->arr_val) {
          if (idv.IsString() && !idv.str_val.empty()) p.tab_ids.push_back(idv.str_val);
        }
      }
      pending.push_back(std::move(p));
    }

    std::set<std::string> claimed;
    for (auto& p : pending) {
      for (const auto& id : p.tab_ids) {
        if (!claimed.insert(id).second) continue;
        for (auto& t : all_tabs) {
          if (t.id == id) {
            p.window.tabs.push_back(t);
            break;
          }
        }
      }
    }
    if (!pending.empty()) {
      for (const auto& t : all_tabs) {
        if (!claimed.count(t.id)) pending.front().window.tabs.push_back(t);
      }
    }
    for (auto& p : pending) windows.push_back(std::move(p.window));
  }

  void Repair(const std::string& profile) {
    EnsureSpace(profile);
    const std::string fallback = spaces.front().id;
    for (auto& f : folders) {
      if (!FindSpace(f.space_id)) f.space_id = fallback;
    }
    for (auto& w : windows) {
      if (!FindSpace(w.active_space_id)) w.active_space_id = fallback;
      for (auto& t : w.tabs) {
        if (!FindSpace(t.space_id)) t.space_id = w.active_space_id;
        if (!t.folder_id.empty() && !FindFolder(t.folder_id)) t.folder_id.clear();
      }
      bool active_ok = false;
      for (const auto& t : w.tabs)
        if (t.id == w.active_tab_id) active_ok = true;
      if (!active_ok) {
        w.active_tab_id.clear();
        for (const auto& t : w.tabs) {
          if (t.space_id == w.active_space_id) {
            w.active_tab_id = t.id;
            break;
          }
        }
        if (w.active_tab_id.empty() && !w.tabs.empty()) w.active_tab_id = w.tabs.front().id;
      }
      bool split_ok = false;
      for (const auto& t : w.tabs)
        if (t.id == w.split_tab_id) split_ok = true;
      if (!split_ok || w.split_tab_id == w.active_tab_id) w.split_tab_id.clear();
      w.split_ratio = SafeSplitRatio(w.split_ratio);
    }
  }

  void Read(const std::string& profile) {
    std::string raw;
    bool existed = false;
    bool read_ok = ReadRegularFileNoFollow(path, &raw, &existed);
    file_existed = read_ok && existed;

    std::string marker_raw;
    bool marker = false;
    bool marker_ok = ReadRegularFileNoFollow(state_dir + "/clean-exit", &marker_raw, &marker, 64);
    crash_recovery = file_existed && !(marker_ok && marker);

    if (read_ok && !raw.empty()) {
      JsonValue root;
      std::string err;
      if (ParseJson(raw, &root, &err) && root.IsObject()) Ingest(root);
    }
    CaptureLoaded();
    Repair(profile);
  }

  static std::string Document(const std::list<WindowState>& wins,
                              const std::vector<SpaceItem>& spaces_in,
                              const std::vector<FavoriteItem>& favorites_in,
                              const std::vector<FolderItem>& folders_in,
                              const std::vector<ArchivedTab>& archive_in,
                              const std::vector<ClosedTab>& closed_in,
                              bool clean,
                              uint64_t seq_in) {
    std::ostringstream o;
    const WindowState* first = wins.empty() ? nullptr : &wins.front();
    o << "{";
    o << "\"seq\":" << seq_in << ",";
    o << "\"clean_exit\":" << JBool(clean) << ",";
    o << "\"active_space_id\":\"" << JsonEscape(first ? first->active_space_id : "") << "\",";
    o << "\"active_tab_id\":\"" << JsonEscape(first ? first->active_tab_id : "") << "\",";
    o << "\"split_tab_id\":\"" << JsonEscape(first ? first->split_tab_id : "") << "\",";
    o << "\"split_ratio\":" << (first ? SafeSplitRatio(first->split_ratio) : 0.5) << ",";

    o << "\"windows\":[";
    bool first_w = true;
    for (const auto& w : wins) {
      if (!first_w) o << ",";
      first_w = false;
      o << "{\"id\":\"" << JsonEscape(w.id) << "\",\"active_space_id\":\""
        << JsonEscape(w.active_space_id) << "\",\"active_tab_id\":\"" << JsonEscape(w.active_tab_id)
        << "\",\"split_tab_id\":\"" << JsonEscape(w.split_tab_id)
        << "\",\"split_ratio\":" << SafeSplitRatio(w.split_ratio) << ",\"tab_ids\":[";
      for (size_t i = 0; i < w.tabs.size(); ++i) {
        if (i) o << ",";
        o << "\"" << JsonEscape(w.tabs[i].id) << "\"";
      }
      o << "]}";
    }
    o << "],";

    o << "\"spaces\":[";
    for (size_t i = 0; i < spaces_in.size(); ++i) {
      if (i) o << ",";
      const auto& s = spaces_in[i];
      o << "{\"id\":\"" << JsonEscape(s.id) << "\",\"name\":\"" << JsonEscape(s.name)
        << "\",\"icon\":\"" << JsonEscape(s.icon) << "\",\"color_key\":\"" << JsonEscape(s.color_key)
        << "\",\"profile\":\"" << JsonEscape(s.profile_dir) << "\"}";
    }
    o << "],";

    o << "\"favorites\":[";
    for (size_t i = 0; i < favorites_in.size(); ++i) {
      if (i) o << ",";
      const auto& f = favorites_in[i];
      o << "{\"id\":\"" << JsonEscape(f.id) << "\",\"url\":\"" << JsonEscape(f.url)
        << "\",\"title\":\"" << JsonEscape(f.title) << "\",\"favicon\":\"" << JsonEscape(f.favicon)
        << "\"}";
    }
    o << "],";

    o << "\"folders\":[";
    for (size_t i = 0; i < folders_in.size(); ++i) {
      if (i) o << ",";
      const auto& f = folders_in[i];
      o << "{\"id\":\"" << JsonEscape(f.id) << "\",\"space_id\":\"" << JsonEscape(f.space_id)
        << "\",\"parent_id\":\"" << JsonEscape(f.parent_id) << "\",\"name\":\"" << JsonEscape(f.name)
        << "\",\"collapsed\":" << JBool(f.collapsed) << "}";
    }
    o << "],";

    o << "\"tabs\":[";
    bool first_t = true;
    for (const auto& w : wins) {
      for (const auto& t : w.tabs) {
        if (!first_t) o << ",";
        first_t = false;
        AppendTabJson(o, t);
      }
    }
    o << "],";

    o << "\"archive\":[";
    for (size_t i = 0; i < archive_in.size(); ++i) {
      if (i) o << ",";
      const auto& a = archive_in[i];
      o << "{\"id\":\"" << JsonEscape(a.id) << "\",\"url\":\"" << JsonEscape(a.url)
        << "\",\"title\":\"" << JsonEscape(a.title) << "\",\"space_id\":\"" << JsonEscape(a.space_id)
        << "\",\"space_name\":\"" << JsonEscape(a.space_name) << "\",\"archived_at\":" << a.archived_at
        << "}";
    }
    o << "],";

    o << "\"closed_stack\":[";
    for (size_t i = 0; i < closed_in.size(); ++i) {
      if (i) o << ",";
      const auto& c = closed_in[i];
      o << "{\"url\":\"" << JsonEscape(c.url) << "\",\"title\":\"" << JsonEscape(c.title)
        << "\",\"space_id\":\"" << JsonEscape(c.space_id) << "\"}";
    }
    o << "]}";
    return o.str();
  }

  void Write() {
    if (path.empty() || detached) return;
    Store disk;
    std::string raw;
    bool existed = false;
    // Fail closed if the target or parent is a symlink, FIFO, oversized, or unreadable.
    if (!ReadRegularFileNoFollow(path, &raw, &existed)) return;
    bool have_disk = false;
    if (existed && !raw.empty()) {
      JsonValue root;
      std::string err;
      if (ParseJson(raw, &root, &err) && root.IsObject()) {
        disk.Ingest(root);
        have_disk = true;
        if (disk.seq > seq) seq = disk.seq;
      }
    }
    if (ephemeral_windows && existed && !have_disk) {
      // Do not overwrite an unreadable/corrupt workspace.json with empty snapshot windows.
      return;
    }

    std::list<WindowState> merged;
    if (ephemeral_windows) {
      // Snapshot windows share Spaces, Favorites, Folders, and Archive without
      // polluting the live browser root's persisted session windows.
      if (have_disk) merged = disk.windows;
    } else {
      merged = windows;
      std::set<std::string> mem_ids;
      std::set<std::string> mem_tabs;
      for (const auto& w : windows) {
        mem_ids.insert(w.id);
        for (const auto& t : w.tabs) mem_tabs.insert(t.id);
      }
      if (have_disk) {
        for (const auto& w : disk.windows) {
          if (w.id.empty() || mem_ids.count(w.id) || removed_windows.count(w.id) ||
              loaded_windows.count(w.id)) {
            continue;
          }
          WindowState keep = w;
          keep.tabs.erase(std::remove_if(keep.tabs.begin(), keep.tabs.end(),
                                         [&](const TabModel& t) { return mem_tabs.count(t.id) != 0; }),
                          keep.tabs.end());
          merged.push_back(std::move(keep));
        }
      }
    }

    const auto spaces_out = have_disk ? MergeById(spaces, disk.spaces, loaded_spaces) : spaces;
    const auto favorites_out =
        have_disk ? MergeById(favorites, disk.favorites, loaded_favorites) : favorites;
    const auto folders_out = have_disk ? MergeById(folders, disk.folders, loaded_folders) : folders;
    const auto archive_out = have_disk ? MergeById(archive, disk.archive, loaded_archive) : archive;
    const bool out_clean = ephemeral_windows ? (have_disk ? disk.clean_exit : true) : clean_exit;
    if (WriteAtomic(path, Document(merged, spaces_out, favorites_out, folders_out, archive_out,
                                   closed_stack, out_clean, seq))) {
      // If a root's very first run is a snapshot, also create clean-exit so the
      // next live launch does not trigger a false crash-recovery notification.
      if (ephemeral_windows && !existed && !state_dir.empty()) {
        WriteFileAtomicPrivate(state_dir + "/clean-exit", "1\n");
      }
    }
  }
};

namespace {

std::shared_ptr<Workspace::Store>& GlobalSlot() {
  static std::shared_ptr<Workspace::Store> g = std::make_shared<Workspace::Store>();
  return g;
}

void EnsureLoaded(const std::string& state_dir, const std::string& profile) {
  auto& slot = GlobalSlot();
  const std::string path = state_dir + "/workspace.json";
  if (slot && slot->loaded && slot->path == path) return;
  auto fresh = std::make_shared<Workspace::Store>();
  fresh->state_dir = state_dir;
  fresh->path = path;
  fresh->Read(profile);
  fresh->loaded = true;
  slot = fresh;
}

const std::string& EmptyString() {
  static const std::string k;
  return k;
}

SpaceItem& DummySpace() {
  static SpaceItem s;
  s = SpaceItem{};
  return s;
}

FolderItem& DummyFolder() {
  static FolderItem f;
  f = FolderItem{};
  return f;
}

TabModel& DummyTab() {
  static TabModel t;
  t = TabModel{};
  return t;
}

FavoriteItem& DummyFavorite() {
  static FavoriteItem f;
  f = FavoriteItem{};
  return f;
}

}  // namespace

Workspace::Workspace() = default;
Workspace::~Workspace() = default;
Workspace::Workspace(const Workspace&) = default;
Workspace& Workspace::operator=(const Workspace&) = default;

void Workspace::ResetStore() { GlobalSlot() = std::make_shared<Store>(); }

bool Workspace::PrepareSession(const std::string& state_dir, const std::string& default_profile) {
  EnsureLoaded(state_dir, default_profile);
  auto g = GlobalSlot();
  if (!g) return false;
  if (g->session_prepared) return false;
  g->session_prepared = true;
  std::error_code ec;
  fs::remove(fs::path(state_dir) / "clean-exit", ec);
  return g->crash_recovery;
}

std::vector<std::string> Workspace::SessionWindowIds() {
  std::vector<std::string> ids;
  auto g = GlobalSlot();
  if (!g || !g->loaded) return ids;
  for (const auto& w : g->windows) ids.push_back(w.id);
  return ids;
}

void Workspace::MarkCleanExit() {
  auto g = GlobalSlot();
  if (!g || !g->loaded || g->path.empty() || g->ephemeral_windows) return;
  g->clean_exit = true;
  g->Write();
  if (g->state_dir.empty()) return;
  WriteFileAtomicPrivate(g->state_dir + "/clean-exit", "1\n");
}

void Workspace::SaveKeepingSession() {
  auto g = GlobalSlot();
  if (!g || !g->loaded || g->detached || g->ephemeral_windows || g->path.empty()) return;
  g->clean_exit = false;
  g->Write();
}

void Workspace::InstallCrashHandlers() {
  std::signal(SIGTERM, QiCrashSignal);
  std::signal(SIGINT, QiCrashSignal);
}

void Workspace::Load(const std::string& state_dir,
                     const std::string& default_profile,
                     const std::string& window_id,
                     const std::string& preferred_space_id,
                     const std::string& profile_label,
                     bool ephemeral_windows) {
  EnsureLoaded(state_dir, default_profile);
  store_ = GlobalSlot();
  if (!store_) return;
  if (ephemeral_windows) store_->ephemeral_windows = true;
  if (!window_id.empty()) {
    window_id_ = store_->AddWindowId(window_id, default_profile, preferred_space_id, profile_label);
    return;
  }
  window_id_ = store_->AddWindow(default_profile, preferred_space_id, profile_label);
}

void Workspace::LoadPrivate(const std::string&) {
  store_ = std::make_shared<Store>();
  store_->detached = true;
  store_->loaded = true;
  WindowState w;
  w.id = "win-private";
  w.split_ratio = 0.5;
  store_->windows.push_back(std::move(w));
  window_id_ = "win-private";
}

void Workspace::Save() const {
  if (!store_ || store_->detached || store_->path.empty()) return;
  store_->clean_exit = false;
  store_->Write();
}

void Workspace::DropWindow() {
  if (!store_ || window_id_.empty()) return;
  store_->removed_windows.insert(window_id_);
  const std::string id = window_id_;
  store_->windows.remove_if([&](const WindowState& w) { return w.id == id; });
  window_id_.clear();
}

std::string Workspace::NextId(const std::string& prefix) {
  if (!store_) return prefix + "-0";
  return store_->NextId(prefix);
}

void Workspace::PushClosedTab(const std::string& url, const std::string& title, const std::string& space_id) {
  if (!store_) return;
  std::string norm_url;
  if (!NormalizeTabUrl(url, &norm_url)) return;
  store_->closed_stack.push_back(ClosedTab{std::move(norm_url), title, space_id});
  if (store_->closed_stack.size() > 30) store_->closed_stack.erase(store_->closed_stack.begin());
}

bool Workspace::PopClosedTab(ClosedTab* out) {
  if (!out || !store_ || store_->closed_stack.empty()) return false;
  *out = store_->closed_stack.back();
  store_->closed_stack.pop_back();
  return true;
}

Workspace::WindowState* Workspace::Mine() {
  if (!store_) return nullptr;
  return store_->FindWindow(window_id_);
}

const Workspace::WindowState* Workspace::Mine() const {
  if (!store_) return nullptr;
  for (const auto& w : store_->windows)
    if (w.id == window_id_) return &w;
  return nullptr;
}

const std::vector<SpaceItem>& Workspace::Spaces() const {
  return store_ ? store_->spaces : EmptyVec<SpaceItem>();
}
const std::vector<FavoriteItem>& Workspace::Favorites() const {
  return store_ ? store_->favorites : EmptyVec<FavoriteItem>();
}
const std::vector<FolderItem>& Workspace::Folders() const {
  return store_ ? store_->folders : EmptyVec<FolderItem>();
}
const std::vector<TabModel>& Workspace::Tabs() const {
  if (const auto* w = Mine()) return w->tabs;
  return EmptyVec<TabModel>();
}
const std::vector<ArchivedTab>& Workspace::Archive() const {
  return store_ ? store_->archive : EmptyVec<ArchivedTab>();
}
const std::vector<ClosedTab>& Workspace::ClosedStack() const {
  return store_ ? store_->closed_stack : EmptyVec<ClosedTab>();
}
const std::string& Workspace::ActiveSpaceId() const {
  if (const auto* w = Mine()) return w->active_space_id;
  return EmptyString();
}
const std::string& Workspace::ActiveTabId() const {
  if (const auto* w = Mine()) return w->active_tab_id;
  return EmptyString();
}
const std::string& Workspace::SplitTabId() const {
  if (const auto* w = Mine()) return w->split_tab_id;
  return EmptyString();
}
double Workspace::SplitRatio() const {
  if (const auto* w = Mine()) return w->split_ratio;
  return 0.5;
}

SpaceItem* Workspace::FindSpace(const std::string& id) {
  return store_ ? store_->FindSpace(id) : nullptr;
}
const SpaceItem* Workspace::FindSpace(const std::string& id) const {
  if (!store_) return nullptr;
  for (const auto& s : store_->spaces)
    if (s.id == id) return &s;
  return nullptr;
}
TabModel* Workspace::FindTab(const std::string& id) {
  auto* w = Mine();
  if (!w) return nullptr;
  for (auto& t : w->tabs)
    if (t.id == id) return &t;
  return nullptr;
}
const TabModel* Workspace::FindTab(const std::string& id) const {
  const auto* w = Mine();
  if (!w) return nullptr;
  for (const auto& t : w->tabs)
    if (t.id == id) return &t;
  return nullptr;
}
FolderItem* Workspace::FindFolder(const std::string& id) {
  return store_ ? store_->FindFolder(id) : nullptr;
}
FavoriteItem* Workspace::FindFavorite(const std::string& id) {
  if (!store_) return nullptr;
  for (auto& f : store_->favorites)
    if (f.id == id) return &f;
  return nullptr;
}

std::string Workspace::ActiveProfileDir() const {
  if (const auto* sp = FindSpace(ActiveSpaceId())) {
    if (!sp->profile_dir.empty()) return sp->profile_dir;
  }
  return "Default";
}

std::vector<std::string> Workspace::VisibleSpaceTabIds(const std::string& space_id) const {
  std::vector<std::string> out;
  if (!store_) return out;
  const auto* w = Mine();
  if (!w) return out;
  const auto& folders = store_->folders;
  const auto& tabs = w->tabs;
  std::set<std::string> visited_folders;
  std::set<std::string> seen_tabs;

  auto append_tab = [&](const TabModel& t) {
    if (seen_tabs.insert(t.id).second) out.push_back(t.id);
  };

  auto walk_folders = [&](auto& self, const std::string& parent_id, int depth) -> void {
    if (depth > 32) return;
    for (const auto& f : folders) {
      if (f.id.empty() || f.space_id != space_id || f.parent_id != parent_id) continue;
      if (!visited_folders.insert(f.id).second) continue;
      if (!f.collapsed) {
        self(self, f.id, depth + 1);
        for (const auto& t : tabs) {
          if (t.space_id == space_id && t.folder_id == f.id) append_tab(t);
        }
      }
    }
  };

  // Match sidebar.ts render order: expanded folder tree (subfolders before folder tabs),
  // then unfoldered pinned tabs, then Today's unpinned tabs.
  walk_folders(walk_folders, "", 0);
  for (const auto& t : tabs) {
    if (t.space_id == space_id && t.pinned && t.folder_id.empty()) append_tab(t);
  }
  for (const auto& t : tabs) {
    if (t.space_id == space_id && !t.pinned) append_tab(t);
  }
  return out;
}

SpaceItem& Workspace::CreateSpace(const std::string& name,
                                  const std::string& icon,
                                  const std::string& color_key,
                                  const std::string& profile_dir) {
  if (!store_) return DummySpace();
  SpaceItem s;
  s.id = store_->NextId("sp");
  s.name = name.empty() ? "Space" : name;
  s.icon = icon.empty() ? s.name.substr(0, 1) : icon;
  s.color_key = color_key.empty() ? "blue" : color_key;
  s.profile_dir =
      (!profile_dir.empty() && ValidateProfileFolderName(profile_dir)) ? profile_dir
                                                                       : ActiveProfileDir();
  store_->spaces.push_back(std::move(s));
  if (auto* w = Mine(); w && w->active_space_id.empty()) w->active_space_id = store_->spaces.back().id;
  Save();
  return store_->spaces.back();
}

bool Workspace::UpdateSpace(const std::string& id,
                            const std::string& name,
                            const std::string& icon,
                            const std::string& color_key,
                            const std::string& profile_dir) {
  auto* s = FindSpace(id);
  if (!s) return false;
  if (!name.empty()) s->name = name;
  if (!icon.empty()) s->icon = icon;
  if (!color_key.empty()) s->color_key = color_key;
  if (!profile_dir.empty() && ValidateProfileFolderName(profile_dir)) s->profile_dir = profile_dir;
  Save();
  return true;
}

bool Workspace::DeleteSpace(const std::string& id) {
  if (!store_ || store_->spaces.size() <= 1) return false;
  auto it = std::find_if(store_->spaces.begin(), store_->spaces.end(),
                         [&](const SpaceItem& s) { return s.id == id; });
  if (it == store_->spaces.end()) return false;
  store_->spaces.erase(it);
  const std::string fallback = store_->spaces.front().id;
  for (auto& f : store_->folders)
    if (f.space_id == id) f.space_id = fallback;
  for (auto& w : store_->windows) {
    if (w.active_space_id == id) w.active_space_id = fallback;
    for (auto& t : w.tabs)
      if (t.space_id == id) t.space_id = fallback;
  }
  Save();
  return true;
}

bool Workspace::SetActiveSpace(const std::string& id) {
  auto* w = Mine();
  if (!w || !FindSpace(id)) return false;
  w->active_space_id = id;
  Save();
  return true;
}

FolderItem& Workspace::CreateFolder(const std::string& space_id,
                                    const std::string& name,
                                    const std::string& parent_id) {
  if (!store_) return DummyFolder();
  FolderItem f;
  f.id = store_->NextId("fld");
  f.space_id = FindSpace(space_id) ? space_id : ActiveSpaceId();
  f.parent_id = parent_id;
  f.name = name.empty() ? "Folder" : name;
  f.collapsed = false;
  store_->folders.push_back(std::move(f));
  Save();
  return store_->folders.back();
}

bool Workspace::RenameFolder(const std::string& id, const std::string& name) {
  auto* f = FindFolder(id);
  if (!f || name.empty()) return false;
  f->name = name;
  Save();
  return true;
}

bool Workspace::ToggleFolder(const std::string& id) {
  auto* f = FindFolder(id);
  if (!f) return false;
  f->collapsed = !f->collapsed;
  Save();
  return true;
}

bool Workspace::DeleteFolder(const std::string& id) {
  if (!store_) return false;
  auto it = std::find_if(store_->folders.begin(), store_->folders.end(),
                         [&](const FolderItem& f) { return f.id == id; });
  if (it == store_->folders.end()) return false;
  const std::string parent = it->parent_id;
  store_->folders.erase(it);
  for (auto& f : store_->folders)
    if (f.parent_id == id) f.parent_id = parent;
  for (auto& w : store_->windows)
    for (auto& t : w.tabs)
      if (t.folder_id == id) t.folder_id = parent;
  Save();
  return true;
}

TabModel& Workspace::AddTab(const std::string& space_id,
                            const std::string& url,
                            const std::string& title,
                            bool pinned,
                            const std::string& folder_id) {
  auto* w = Mine();
  if (!w || !store_) return DummyTab();
  TabModel t;
  t.id = store_->NextId("tab");
  t.space_id = FindSpace(space_id) ? space_id : w->active_space_id;
  t.folder_id = folder_id;
  std::string norm_url;
  if (!url.empty() && NormalizeTabUrl(url, &norm_url)) {
    t.url = std::move(norm_url);
  } else {
    t.url = "qi://ui/newtab.html";
  }
  t.pinned = pinned || !folder_id.empty();
  if (t.pinned) t.pinned_url = t.url;
  t.title = title.empty() ? (t.url == "qi://ui/newtab.html" ? "New Tab" : t.url) : title;
  t.last_active = NowSec();
  t.sleeping = false;
  w->tabs.push_back(std::move(t));
  Save();
  return w->tabs.back();
}

bool Workspace::RemoveTab(const std::string& id, bool archive_if_today) {
  auto* w = Mine();
  if (!w || !store_) return false;
  auto it = std::find_if(w->tabs.begin(), w->tabs.end(), [&](const TabModel& t) { return t.id == id; });
  if (it == w->tabs.end()) return false;
  std::string norm_url;
  if (archive_if_today && !it->pinned && NormalizeTabUrl(it->url, &norm_url) &&
      !IsSafeInternalQiUrl(norm_url) && !IsSafeAboutUrl(norm_url)) {
    ArchivedTab a;
    a.id = store_->NextId("arc");
    a.url = std::move(norm_url);
    a.title = it->title.empty() ? a.url : it->title;
    a.space_id = it->space_id;
    if (auto* sp = FindSpace(it->space_id)) a.space_name = sp->name;
    a.archived_at = NowSec();
    store_->archive.insert(store_->archive.begin(), std::move(a));
    if (store_->archive.size() > 250) store_->archive.resize(250);
  }
  if (w->split_tab_id == id) w->split_tab_id.clear();
  if (w->active_tab_id == id) w->active_tab_id.clear();
  w->tabs.erase(it);
  Save();
  return true;
}

void Workspace::SetActiveTab(const std::string& id) {
  auto* w = Mine();
  if (!w) return;
  if (auto* t = FindTab(id)) {
    w->active_tab_id = id;
    w->active_space_id = t->space_id;
    t->last_active = NowSec();
    Save();
  }
}

void Workspace::SetSplitTab(const std::string& id) {
  auto* w = Mine();
  if (!w) return;
  if (id.empty() || id == w->active_tab_id || !FindTab(id)) w->split_tab_id.clear();
  else w->split_tab_id = id;
  Save();
}

void Workspace::SetSplitRatio(double ratio) {
  auto* w = Mine();
  if (!w) return;
  w->split_ratio = SafeSplitRatio(ratio);
  Save();
}

bool Workspace::TogglePinTab(const std::string& id) {
  auto* t = FindTab(id);
  if (!t) return false;
  t->pinned = !t->pinned;
  if (t->pinned) t->pinned_url = t->url;
  else {
    t->pinned_url.clear();
    t->folder_id.clear();
  }
  Save();
  return true;
}

bool Workspace::MoveTab(const std::string& tab_id,
                        const std::string& target_space_id,
                        const std::string& target_folder_id,
                        bool target_pinned,
                        int insert_before_index) {
  auto* w = Mine();
  if (!w) return false;
  auto it = std::find_if(w->tabs.begin(), w->tabs.end(), [&](const TabModel& t) { return t.id == tab_id; });
  if (it == w->tabs.end()) return false;
  TabModel moved = *it;
  if (!target_space_id.empty() && FindSpace(target_space_id)) moved.space_id = target_space_id;
  moved.folder_id = target_folder_id;
  moved.pinned = target_pinned || !target_folder_id.empty();
  if (moved.pinned && moved.pinned_url.empty()) moved.pinned_url = moved.url;
  if (!moved.pinned) moved.pinned_url.clear();
  w->tabs.erase(it);
  if (insert_before_index >= 0 && insert_before_index < static_cast<int>(w->tabs.size())) {
    w->tabs.insert(w->tabs.begin() + insert_before_index, std::move(moved));
  } else {
    w->tabs.push_back(std::move(moved));
  }
  Save();
  return true;
}

int Workspace::ClearTodayTabs(const std::string& space_id) {
  auto* w = Mine();
  if (!w) return 0;
  std::vector<std::string> victims;
  for (const auto& t : w->tabs) {
    if (t.space_id == space_id && !t.pinned && t.id != w->active_tab_id && t.id != w->split_tab_id)
      victims.push_back(t.id);
  }
  for (const auto& id : victims) RemoveTab(id, true);
  return static_cast<int>(victims.size());
}

int Workspace::SweepAutoArchive(int hours) {
  auto* w = Mine();
  if (!w || hours <= 0) return 0;
  const int64_t cutoff = NowSec() - static_cast<int64_t>(hours) * 3600;
  std::vector<std::string> victims;
  for (const auto& t : w->tabs) {
    if (!t.pinned && t.id != w->active_tab_id && t.id != w->split_tab_id && t.last_active > 0 &&
        t.last_active < cutoff) {
      victims.push_back(t.id);
    }
  }
  for (const auto& id : victims) RemoveTab(id, true);
  return static_cast<int>(victims.size());
}

TabModel* Workspace::RestoreArchived(const std::string& archive_id) {
  if (!store_ || !Mine()) return nullptr;
  auto it = std::find_if(store_->archive.begin(), store_->archive.end(),
                         [&](const ArchivedTab& a) { return a.id == archive_id; });
  if (it == store_->archive.end()) return nullptr;
  ArchivedTab item = *it;
  store_->archive.erase(it);
  std::string norm_url;
  if (!NormalizeTabUrl(item.url, &norm_url)) {
    Save();
    return nullptr;
  }
  const std::string sp = FindSpace(item.space_id) ? item.space_id : ActiveSpaceId();
  TabModel& created = AddTab(sp, norm_url, item.title, false, "");
  if (created.id.empty()) return nullptr;
  Save();
  return &created;
}

void Workspace::ClearArchive() {
  if (!store_) return;
  store_->archive.clear();
  Save();
}

FavoriteItem& Workspace::AddFavorite(const std::string& url,
                                     const std::string& title,
                                     const std::string& favicon) {
  if (!store_) return DummyFavorite();
  std::string norm_url;
  if (!NormalizeWebUrl(url, &norm_url, /*allow_userinfo=*/false)) {
    return DummyFavorite();
  }
  std::string safe_fav = SanitizeFaviconUrl(favicon);
  for (auto& existing : store_->favorites) {
    if (existing.url == norm_url) {
      if (!title.empty()) existing.title = title;
      if (!safe_fav.empty()) existing.favicon = safe_fav;
      Save();
      return existing;
    }
  }
  FavoriteItem f;
  f.id = store_->NextId("fav");
  f.url = norm_url;
  f.title = title.empty() ? norm_url : title;
  f.favicon = std::move(safe_fav);
  store_->favorites.push_back(std::move(f));
  Save();
  return store_->favorites.back();
}

bool Workspace::RemoveFavorite(const std::string& id) {
  if (!store_) return false;
  auto it = std::find_if(store_->favorites.begin(), store_->favorites.end(),
                         [&](const FavoriteItem& f) { return f.id == id; });
  if (it == store_->favorites.end()) return false;
  store_->favorites.erase(it);
  Save();
  return true;
}

bool Workspace::ReorderFavorite(const std::string& id, int new_index) {
  if (!store_) return false;
  auto it = std::find_if(store_->favorites.begin(), store_->favorites.end(),
                         [&](const FavoriteItem& f) { return f.id == id; });
  if (it == store_->favorites.end()) return false;
  FavoriteItem item = *it;
  store_->favorites.erase(it);
  new_index = std::clamp(new_index, 0, static_cast<int>(store_->favorites.size()));
  store_->favorites.insert(store_->favorites.begin() + new_index, std::move(item));
  Save();
  return true;
}

bool Workspace::ResolveFavoriteOpenUrl(const std::string& raw_url,
                                       std::string* normalized_url,
                                       std::string* existing_tab_id) const {
  if (normalized_url) normalized_url->clear();
  if (existing_tab_id) existing_tab_id->clear();
  std::string norm;
  if (!NormalizeWebUrl(raw_url, &norm, /*allow_userinfo=*/false)) return false;
  if (normalized_url) *normalized_url = norm;
  const std::string active_space = ActiveSpaceId();
  for (const auto& t : Tabs()) {
    if (t.space_id != active_space) continue;
    if (t.url == norm) {
      if (existing_tab_id) *existing_tab_id = t.id;
      return true;
    }
    std::string tnorm;
    if (NormalizeWebUrl(t.url, &tnorm, /*allow_userinfo=*/false) && tnorm == norm) {
      if (existing_tab_id) *existing_tab_id = t.id;
      return true;
    }
  }
  return true;
}

std::string Workspace::ToJson() const {
  const auto* w = Mine();
  std::ostringstream o;
  o << "{";
  o << "\"window_id\":\"" << JsonEscape(window_id_) << "\",";
  o << "\"active_space_id\":\"" << JsonEscape(w ? w->active_space_id : "") << "\",";
  o << "\"active_tab_id\":\"" << JsonEscape(w ? w->active_tab_id : "") << "\",";
  o << "\"split_tab_id\":\"" << JsonEscape(w ? w->split_tab_id : "") << "\",";
  o << "\"split_ratio\":" << (w ? SafeSplitRatio(w->split_ratio) : 0.5) << ",";
  o << "\"spaces\":[";
  const auto& spaces = Spaces();
  for (size_t i = 0; i < spaces.size(); ++i) {
    if (i) o << ",";
    const auto& s = spaces[i];
    o << "{\"id\":\"" << JsonEscape(s.id) << "\",\"name\":\"" << JsonEscape(s.name)
      << "\",\"icon\":\"" << JsonEscape(s.icon) << "\",\"color_key\":\"" << JsonEscape(s.color_key)
      << "\",\"profile\":\"" << JsonEscape(s.profile_dir) << "\"}";
  }
  o << "],\"favorites\":[";
  const auto& favorites = Favorites();
  for (size_t i = 0; i < favorites.size(); ++i) {
    if (i) o << ",";
    const auto& f = favorites[i];
    o << "{\"id\":\"" << JsonEscape(f.id) << "\",\"url\":\"" << JsonEscape(f.url) << "\",\"title\":\""
      << JsonEscape(f.title) << "\",\"favicon\":\"" << JsonEscape(f.favicon) << "\"}";
  }
  o << "],\"folders\":[";
  const auto& folders = Folders();
  for (size_t i = 0; i < folders.size(); ++i) {
    if (i) o << ",";
    const auto& f = folders[i];
    o << "{\"id\":\"" << JsonEscape(f.id) << "\",\"space_id\":\"" << JsonEscape(f.space_id)
      << "\",\"parent_id\":\"" << JsonEscape(f.parent_id) << "\",\"name\":\"" << JsonEscape(f.name)
      << "\",\"collapsed\":" << JBool(f.collapsed) << "}";
  }
  o << "],\"tabs\":[";
  const auto& tabs = Tabs();
  for (size_t i = 0; i < tabs.size(); ++i) {
    if (i) o << ",";
    AppendTabJson(o, tabs[i], true);
  }
  o << "],\"archive\":[";
  const auto& archive = Archive();
  for (size_t i = 0; i < archive.size(); ++i) {
    if (i) o << ",";
    const auto& a = archive[i];
    o << "{\"id\":\"" << JsonEscape(a.id) << "\",\"url\":\"" << JsonEscape(a.url) << "\",\"title\":\""
      << JsonEscape(a.title) << "\",\"space_id\":\"" << JsonEscape(a.space_id)
      << "\",\"space_name\":\"" << JsonEscape(a.space_name) << "\",\"archived_at\":" << a.archived_at
      << "}";
  }
  o << "],\"closed_stack\":[";
  const auto& closed = ClosedStack();
  for (size_t i = 0; i < closed.size(); ++i) {
    if (i) o << ",";
    const auto& c = closed[i];
    o << "{\"url\":\"" << JsonEscape(c.url) << "\",\"title\":\"" << JsonEscape(c.title)
      << "\",\"space_id\":\"" << JsonEscape(c.space_id) << "\"}";
  }
  o << "]}";
  return o.str();
}

}  // namespace qi
