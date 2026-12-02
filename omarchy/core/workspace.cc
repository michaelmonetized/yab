// Workspace state: Spaces, Folders, Favorites, Pinned & Today Tabs, Auto-Archive.
// Persisted atomically to ~/.local/state/qi/workspace.json.
#include "workspace.h"
#include "theme.h"

#include <algorithm>
#include <ctime>
#include <filesystem>
#include <fstream>
#include <sstream>

#include "include/cef_parser.h"
#include "include/cef_values.h"

namespace fs = std::filesystem;

namespace qi {
namespace {

int64_t NowSec() { return static_cast<int64_t>(std::time(nullptr)); }

std::string ReadAllText(const std::string& path) {
  std::ifstream in(path);
  if (!in) return "";
  std::ostringstream ss;
  ss << in.rdbuf();
  return ss.str();
}

}  // namespace

std::string Workspace::NextId(const std::string& prefix) {
  return prefix + "-" + std::to_string(NowSec()) + "-" + std::to_string(seq_++);
}

void Workspace::Load(const std::string& state_dir, const std::string& default_profile) {
  path_ = state_dir + "/workspace.json";
  spaces_.clear();
  favorites_.clear();
  folders_.clear();
  tabs_.clear();
  archive_.clear();
  active_space_id_.clear();
  active_tab_id_.clear();
  split_tab_id_.clear();
  split_ratio_ = 0.5;

  std::string raw = ReadAllText(path_);
  auto parsed = raw.empty() ? nullptr : CefParseJSON(raw, JSON_PARSER_RFC);
  if (parsed && parsed->GetType() == VTYPE_DICTIONARY) {
    auto root = parsed->GetDictionary();
    if (auto slist = root->GetList("spaces")) {
      for (size_t i = 0; i < slist->GetSize(); ++i) {
        auto d = slist->GetDictionary(i);
        if (!d) continue;
        SpaceItem s;
        s.id = d->GetString("id");
        s.name = d->GetString("name");
        s.icon = d->GetString("icon");
        s.color_key = d->GetString("color_key");
        if (s.color_key.empty()) s.color_key = d->GetString("color");
        s.profile_dir = d->GetString("profile");
        if (s.id.empty()) s.id = NextId("sp");
        if (s.name.empty()) s.name = "Personal";
        if (s.icon.empty()) s.icon = s.name.substr(0, 1);
        if (s.color_key.empty()) s.color_key = "accent";
        if (s.profile_dir.empty()) s.profile_dir = default_profile;
        spaces_.push_back(std::move(s));
      }
    }
    if (auto flist = root->GetList("favorites")) {
      for (size_t i = 0; i < flist->GetSize(); ++i) {
        auto d = flist->GetDictionary(i);
        if (!d) continue;
        FavoriteItem f;
        f.id = d->GetString("id");
        f.url = d->GetString("url");
        f.title = d->GetString("title");
        f.favicon = d->GetString("favicon");
        if (f.id.empty()) f.id = NextId("fav");
        if (!f.url.empty()) favorites_.push_back(std::move(f));
      }
    }
    if (auto flist = root->GetList("folders")) {
      for (size_t i = 0; i < flist->GetSize(); ++i) {
        auto d = flist->GetDictionary(i);
        if (!d) continue;
        FolderItem f;
        f.id = d->GetString("id");
        f.space_id = d->GetString("space_id");
        f.parent_id = d->GetString("parent_id");
        f.name = d->GetString("name");
        f.collapsed = d->GetBool("collapsed");
        if (f.id.empty()) f.id = NextId("fld");
        if (f.name.empty()) f.name = "Folder";
        folders_.push_back(std::move(f));
      }
    }
    if (auto tlist = root->GetList("tabs")) {
      for (size_t i = 0; i < tlist->GetSize(); ++i) {
        auto d = tlist->GetDictionary(i);
        if (!d) continue;
        TabModel t;
        t.id = d->GetString("id");
        t.space_id = d->GetString("space_id");
        t.folder_id = d->GetString("folder_id");
        t.url = d->GetString("url");
        t.pinned_url = d->GetString("pinned_url");
        t.title = d->GetString("title");
        t.favicon = d->GetString("favicon");
        t.pinned = d->GetBool("pinned");
        t.sleeping = true;
        t.last_active = static_cast<int64_t>(d->GetDouble("last_active"));
        if (t.last_active <= 0) t.last_active = NowSec();
        if (t.id.empty()) t.id = NextId("tab");
        if (t.url.empty()) t.url = "qi://ui/newtab.html";
        if (t.pinned && t.pinned_url.empty()) t.pinned_url = t.url;
        if (t.title.empty()) t.title = t.url;
        tabs_.push_back(std::move(t));
      }
    }
    if (auto alist = root->GetList("archive")) {
      for (size_t i = 0; i < alist->GetSize(); ++i) {
        auto d = alist->GetDictionary(i);
        if (!d) continue;
        ArchivedTab a;
        a.id = d->GetString("id");
        a.url = d->GetString("url");
        a.title = d->GetString("title");
        a.space_id = d->GetString("space_id");
        a.space_name = d->GetString("space_name");
        a.archived_at = static_cast<int64_t>(d->GetDouble("archived_at"));
        if (a.id.empty()) a.id = NextId("arc");
        if (!a.url.empty()) archive_.push_back(std::move(a));
      }
    }
    active_space_id_ = root->GetString("active_space_id");
    active_tab_id_ = root->GetString("active_tab_id");
  }

  // Ensure at least one Space exists.
  if (spaces_.empty()) {
    SpaceItem def;
    def.id = "space-personal";
    def.name = "Personal";
    def.icon = "P";
    def.color_key = "accent";
    def.profile_dir = default_profile.empty() ? "Default" : default_profile;
    spaces_.push_back(std::move(def));
  }
  if (!FindSpace(active_space_id_)) active_space_id_ = spaces_.front().id;

  // Repair orphan tabs/folders
  for (auto& f : folders_) {
    if (!FindSpace(f.space_id)) f.space_id = spaces_.front().id;
  }
  for (auto& t : tabs_) {
    if (!FindSpace(t.space_id)) t.space_id = spaces_.front().id;
    if (!t.folder_id.empty() && !FindFolder(t.folder_id)) t.folder_id.clear();
  }
  if (!FindTab(active_tab_id_)) {
    active_tab_id_.clear();
    for (auto& t : tabs_) {
      if (t.space_id == active_space_id_) {
        active_tab_id_ = t.id;
        break;
      }
    }
  }
}

void Workspace::Save() const {
  if (path_.empty()) return;
  std::error_code ec;
  fs::create_directories(fs::path(path_).parent_path(), ec);
  std::string tmp = path_ + ".tmp";
  {
    std::ofstream out(tmp, std::ios::trunc);
    if (!out) return;
    out << ToJson() << "\n";
    out.flush();
    if (!out) return;
  }
  fs::rename(tmp, path_, ec);
}

SpaceItem* Workspace::FindSpace(const std::string& id) {
  for (auto& s : spaces_)
    if (s.id == id) return &s;
  return nullptr;
}

const SpaceItem* Workspace::FindSpace(const std::string& id) const {
  for (const auto& s : spaces_)
    if (s.id == id) return &s;
  return nullptr;
}

TabModel* Workspace::FindTab(const std::string& id) {
  for (auto& t : tabs_)
    if (t.id == id) return &t;
  return nullptr;
}

const TabModel* Workspace::FindTab(const std::string& id) const {
  for (const auto& t : tabs_)
    if (t.id == id) return &t;
  return nullptr;
}

FolderItem* Workspace::FindFolder(const std::string& id) {
  for (auto& f : folders_)
    if (f.id == id) return &f;
  return nullptr;
}

FavoriteItem* Workspace::FindFavorite(const std::string& id) {
  for (auto& f : favorites_)
    if (f.id == id) return &f;
  return nullptr;
}

std::string Workspace::ActiveProfileDir() const {
  if (auto* sp = FindSpace(active_space_id_)) {
    if (!sp->profile_dir.empty()) return sp->profile_dir;
  }
  return "Default";
}

SpaceItem& Workspace::CreateSpace(const std::string& name,
                                  const std::string& icon,
                                  const std::string& color_key,
                                  const std::string& profile_dir) {
  SpaceItem s;
  s.id = NextId("sp");
  s.name = name.empty() ? "Space" : name;
  s.icon = icon.empty() ? s.name.substr(0, 1) : icon;
  s.color_key = color_key.empty() ? "blue" : color_key;
  s.profile_dir = profile_dir.empty() ? ActiveProfileDir() : profile_dir;
  spaces_.push_back(std::move(s));
  Save();
  return spaces_.back();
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
  if (!profile_dir.empty()) s->profile_dir = profile_dir;
  Save();
  return true;
}

bool Workspace::DeleteSpace(const std::string& id) {
  if (spaces_.size() <= 1) return false;
  auto it = std::find_if(spaces_.begin(), spaces_.end(), [&](const SpaceItem& s) { return s.id == id; });
  if (it == spaces_.end()) return false;
  spaces_.erase(it);
  std::string fallback = spaces_.front().id;
  for (auto& f : folders_)
    if (f.space_id == id) f.space_id = fallback;
  for (auto& t : tabs_)
    if (t.space_id == id) t.space_id = fallback;
  if (active_space_id_ == id) active_space_id_ = fallback;
  Save();
  return true;
}

bool Workspace::SetActiveSpace(const std::string& id) {
  if (!FindSpace(id)) return false;
  active_space_id_ = id;
  Save();
  return true;
}

FolderItem& Workspace::CreateFolder(const std::string& space_id,
                                    const std::string& name,
                                    const std::string& parent_id) {
  FolderItem f;
  f.id = NextId("fld");
  f.space_id = FindSpace(space_id) ? space_id : active_space_id_;
  f.parent_id = parent_id;
  f.name = name.empty() ? "Folder" : name;
  f.collapsed = false;
  folders_.push_back(std::move(f));
  Save();
  return folders_.back();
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
  auto it = std::find_if(folders_.begin(), folders_.end(), [&](const FolderItem& f) { return f.id == id; });
  if (it == folders_.end()) return false;
  std::string parent = it->parent_id;
  folders_.erase(it);
  for (auto& f : folders_)
    if (f.parent_id == id) f.parent_id = parent;
  for (auto& t : tabs_)
    if (t.folder_id == id) t.folder_id = parent;
  Save();
  return true;
}

TabModel& Workspace::AddTab(const std::string& space_id,
                            const std::string& url,
                            const std::string& title,
                            bool pinned,
                            const std::string& folder_id) {
  TabModel t;
  t.id = NextId("tab");
  t.space_id = FindSpace(space_id) ? space_id : active_space_id_;
  t.folder_id = folder_id;
  t.url = url.empty() ? "qi://ui/newtab.html" : url;
  t.pinned = pinned || !folder_id.empty();
  if (t.pinned) t.pinned_url = t.url;
  t.title = title.empty() ? (t.url == "qi://ui/newtab.html" ? "New Tab" : t.url) : title;
  t.last_active = NowSec();
  t.sleeping = false;
  tabs_.push_back(std::move(t));
  Save();
  return tabs_.back();
}

bool Workspace::RemoveTab(const std::string& id, bool archive_if_today) {
  auto it = std::find_if(tabs_.begin(), tabs_.end(), [&](const TabModel& t) { return t.id == id; });
  if (it == tabs_.end()) return false;
  if (archive_if_today && !it->pinned && it->url.rfind("qi://", 0) != 0 &&
      it->url.rfind("about:", 0) != 0 && it->url.rfind("data:", 0) != 0) {
    ArchivedTab a;
    a.id = NextId("arc");
    a.url = it->url;
    a.title = it->title.empty() ? it->url : it->title;
    a.space_id = it->space_id;
    if (auto* sp = FindSpace(it->space_id)) a.space_name = sp->name;
    a.archived_at = NowSec();
    archive_.insert(archive_.begin(), std::move(a));
    if (archive_.size() > 250) archive_.resize(250);
  }
  if (split_tab_id_ == id) split_tab_id_.clear();
  if (active_tab_id_ == id) active_tab_id_.clear();
  tabs_.erase(it);
  Save();
  return true;
}

void Workspace::SetActiveTab(const std::string& id) {
  if (auto* t = FindTab(id)) {
    active_tab_id_ = id;
    active_space_id_ = t->space_id;
    t->last_active = NowSec();
    Save();
  }
}

void Workspace::SetSplitTab(const std::string& id) {
  if (id.empty() || id == active_tab_id_ || !FindTab(id)) {
    split_tab_id_.clear();
  } else {
    split_tab_id_ = id;
  }
}

void Workspace::SetSplitRatio(double ratio) {
  split_ratio_ = std::clamp(ratio, 0.2, 0.8);
}

bool Workspace::TogglePinTab(const std::string& id) {
  auto* t = FindTab(id);
  if (!t) return false;
  t->pinned = !t->pinned;
  if (t->pinned) {
    t->pinned_url = t->url;
  } else {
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
  auto it = std::find_if(tabs_.begin(), tabs_.end(), [&](const TabModel& t) { return t.id == tab_id; });
  if (it == tabs_.end()) return false;
  TabModel moved = *it;
  if (!target_space_id.empty() && FindSpace(target_space_id)) moved.space_id = target_space_id;
  moved.folder_id = target_folder_id;
  moved.pinned = target_pinned || !target_folder_id.empty();
  if (moved.pinned && moved.pinned_url.empty()) moved.pinned_url = moved.url;
  if (!moved.pinned) moved.pinned_url.clear();

  tabs_.erase(it);
  if (insert_before_index >= 0 && insert_before_index < static_cast<int>(tabs_.size())) {
    tabs_.insert(tabs_.begin() + insert_before_index, std::move(moved));
  } else {
    tabs_.push_back(std::move(moved));
  }
  Save();
  return true;
}

int Workspace::ClearTodayTabs(const std::string& space_id) {
  std::vector<std::string> victims;
  for (const auto& t : tabs_) {
    if (t.space_id == space_id && !t.pinned && t.id != active_tab_id_ && t.id != split_tab_id_) {
      victims.push_back(t.id);
    }
  }
  for (const auto& id : victims) RemoveTab(id, true);
  return static_cast<int>(victims.size());
}

int Workspace::SweepAutoArchive(int hours) {
  if (hours <= 0) return 0;
  int64_t cutoff = NowSec() - static_cast<int64_t>(hours) * 3600;
  std::vector<std::string> victims;
  for (const auto& t : tabs_) {
    if (!t.pinned && t.id != active_tab_id_ && t.id != split_tab_id_ && t.last_active > 0 &&
        t.last_active < cutoff) {
      victims.push_back(t.id);
    }
  }
  for (const auto& id : victims) RemoveTab(id, true);
  return static_cast<int>(victims.size());
}

TabModel* Workspace::RestoreArchived(const std::string& archive_id) {
  auto it = std::find_if(archive_.begin(), archive_.end(),
                         [&](const ArchivedTab& a) { return a.id == archive_id; });
  if (it == archive_.end()) return nullptr;
  ArchivedTab item = *it;
  archive_.erase(it);
  std::string sp = FindSpace(item.space_id) ? item.space_id : active_space_id_;
  TabModel& created = AddTab(sp, item.url, item.title, false, "");
  Save();
  return &created;
}

void Workspace::ClearArchive() {
  archive_.clear();
  Save();
}

FavoriteItem& Workspace::AddFavorite(const std::string& url,
                                     const std::string& title,
                                     const std::string& favicon) {
  for (auto& existing : favorites_) {
    if (existing.url == url) {
      if (!title.empty()) existing.title = title;
      if (!favicon.empty()) existing.favicon = favicon;
      Save();
      return existing;
    }
  }
  FavoriteItem f;
  f.id = NextId("fav");
  f.url = url;
  f.title = title.empty() ? url : title;
  f.favicon = favicon;
  favorites_.push_back(std::move(f));
  Save();
  return favorites_.back();
}

bool Workspace::RemoveFavorite(const std::string& id) {
  auto it = std::find_if(favorites_.begin(), favorites_.end(),
                         [&](const FavoriteItem& f) { return f.id == id; });
  if (it == favorites_.end()) return false;
  favorites_.erase(it);
  Save();
  return true;
}

bool Workspace::ReorderFavorite(const std::string& id, int new_index) {
  auto it = std::find_if(favorites_.begin(), favorites_.end(),
                         [&](const FavoriteItem& f) { return f.id == id; });
  if (it == favorites_.end()) return false;
  FavoriteItem item = *it;
  favorites_.erase(it);
  new_index = std::clamp(new_index, 0, static_cast<int>(favorites_.size()));
  favorites_.insert(favorites_.begin() + new_index, std::move(item));
  Save();
  return true;
}

std::string Workspace::ToJson() const {
  std::ostringstream o;
  o << "{";
  o << "\"active_space_id\":\"" << JsonEscape(active_space_id_) << "\",";
  o << "\"active_tab_id\":\"" << JsonEscape(active_tab_id_) << "\",";
  o << "\"split_tab_id\":\"" << JsonEscape(split_tab_id_) << "\",";
  o << "\"split_ratio\":" << split_ratio_ << ",";

  o << "\"spaces\":[";
  for (size_t i = 0; i < spaces_.size(); ++i) {
    if (i) o << ",";
    const auto& s = spaces_[i];
    o << "{\"id\":\"" << JsonEscape(s.id)
      << "\",\"name\":\"" << JsonEscape(s.name)
      << "\",\"icon\":\"" << JsonEscape(s.icon)
      << "\",\"color_key\":\"" << JsonEscape(s.color_key)
      << "\",\"profile\":\"" << JsonEscape(s.profile_dir) << "\"}";
  }
  o << "],";

  o << "\"favorites\":[";
  for (size_t i = 0; i < favorites_.size(); ++i) {
    if (i) o << ",";
    const auto& f = favorites_[i];
    o << "{\"id\":\"" << JsonEscape(f.id)
      << "\",\"url\":\"" << JsonEscape(f.url)
      << "\",\"title\":\"" << JsonEscape(f.title)
      << "\",\"favicon\":\"" << JsonEscape(f.favicon) << "\"}";
  }
  o << "],";

  o << "\"folders\":[";
  for (size_t i = 0; i < folders_.size(); ++i) {
    if (i) o << ",";
    const auto& f = folders_[i];
    o << "{\"id\":\"" << JsonEscape(f.id)
      << "\",\"space_id\":\"" << JsonEscape(f.space_id)
      << "\",\"parent_id\":\"" << JsonEscape(f.parent_id)
      << "\",\"name\":\"" << JsonEscape(f.name)
      << "\",\"collapsed\":" << (f.collapsed ? "true" : "false") << "}";
  }
  o << "],";

  o << "\"tabs\":[";
  for (size_t i = 0; i < tabs_.size(); ++i) {
    if (i) o << ",";
    const auto& t = tabs_[i];
    o << "{\"id\":\"" << JsonEscape(t.id)
      << "\",\"space_id\":\"" << JsonEscape(t.space_id)
      << "\",\"folder_id\":\"" << JsonEscape(t.folder_id)
      << "\",\"url\":\"" << JsonEscape(t.url)
      << "\",\"pinned_url\":\"" << JsonEscape(t.pinned_url)
      << "\",\"title\":\"" << JsonEscape(t.title)
      << "\",\"favicon\":\"" << JsonEscape(t.favicon)
      << "\",\"pinned\":" << (t.pinned ? "true" : "false")
      << ",\"muted\":" << (t.muted ? "true" : "false")
      << ",\"loading\":" << (t.loading ? "true" : "false")
      << ",\"can_back\":" << (t.can_back ? "true" : "false")
      << ",\"can_fwd\":" << (t.can_fwd ? "true" : "false")
      << ",\"sleeping\":" << (t.sleeping ? "true" : "false")
      << ",\"blocked_count\":" << t.blocked_count
      << ",\"last_active\":" << t.last_active << "}";
  }
  o << "],";

  o << "\"archive\":[";
  for (size_t i = 0; i < archive_.size(); ++i) {
    if (i) o << ",";
    const auto& a = archive_[i];
    o << "{\"id\":\"" << JsonEscape(a.id)
      << "\",\"url\":\"" << JsonEscape(a.url)
      << "\",\"title\":\"" << JsonEscape(a.title)
      << "\",\"space_id\":\"" << JsonEscape(a.space_id)
      << "\",\"space_name\":\"" << JsonEscape(a.space_name)
      << "\",\"archived_at\":" << a.archived_at << "}";
  }
  o << "]}";
  return o.str();
}

}  // namespace qi
