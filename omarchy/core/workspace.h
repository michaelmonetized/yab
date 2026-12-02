#pragma once

#include <cstdint>
#include <string>
#include <vector>

namespace qi {

struct FavoriteItem {
  std::string id;
  std::string url;
  std::string title;
  std::string favicon;
};

struct FolderItem {
  std::string id;
  std::string space_id;
  std::string parent_id;  // empty for root folder in space
  std::string name;
  bool collapsed = false;
};

struct TabModel {
  std::string id;
  std::string space_id;
  std::string folder_id;  // empty if not inside a folder
  std::string url;
  std::string pinned_url;  // original URL when pinned
  std::string title;
  std::string favicon;
  bool pinned = false;
  bool muted = false;
  bool loading = false;
  bool can_back = false;
  bool can_fwd = false;
  bool sleeping = true;  // true until a CefBrowserView is created for it
  int blocked_count = 0;
  int64_t last_active = 0;
};

struct SpaceItem {
  std::string id;
  std::string name;
  std::string icon;        // single glyph / emoji
  std::string color_key;   // Omarchy palette key: accent, blue, magenta, green, cyan, yellow, red, orange
  std::string profile_dir; // real Chrome profile dir: "Default", "Profile 1", etc.
};

struct ArchivedTab {
  std::string id;
  std::string url;
  std::string title;
  std::string space_id;
  std::string space_name;
  int64_t archived_at = 0;
};

class Workspace {
 public:
  void Load(const std::string& state_dir, const std::string& default_profile);
  void Save() const;

  std::string NextId(const std::string& prefix);

  // Accessors
  const std::vector<SpaceItem>& Spaces() const { return spaces_; }
  const std::vector<FavoriteItem>& Favorites() const { return favorites_; }
  const std::vector<FolderItem>& Folders() const { return folders_; }
  const std::vector<TabModel>& Tabs() const { return tabs_; }
  const std::vector<ArchivedTab>& Archive() const { return archive_; }
  const std::string& ActiveSpaceId() const { return active_space_id_; }
  const std::string& ActiveTabId() const { return active_tab_id_; }
  const std::string& SplitTabId() const { return split_tab_id_; }
  double SplitRatio() const { return split_ratio_; }

  SpaceItem* FindSpace(const std::string& id);
  const SpaceItem* FindSpace(const std::string& id) const;
  TabModel* FindTab(const std::string& id);
  const TabModel* FindTab(const std::string& id) const;
  FolderItem* FindFolder(const std::string& id);
  FavoriteItem* FindFavorite(const std::string& id);
  std::string ActiveProfileDir() const;

  // Space ops
  SpaceItem& CreateSpace(const std::string& name,
                         const std::string& icon,
                         const std::string& color_key,
                         const std::string& profile_dir);
  bool UpdateSpace(const std::string& id,
                   const std::string& name,
                   const std::string& icon,
                   const std::string& color_key,
                   const std::string& profile_dir);
  bool DeleteSpace(const std::string& id);
  bool SetActiveSpace(const std::string& id);

  // Folder ops
  FolderItem& CreateFolder(const std::string& space_id,
                           const std::string& name,
                           const std::string& parent_id = "");
  bool RenameFolder(const std::string& id, const std::string& name);
  bool ToggleFolder(const std::string& id);
  bool DeleteFolder(const std::string& id);

  // Tab ops
  TabModel& AddTab(const std::string& space_id,
                   const std::string& url,
                   const std::string& title = "New Tab",
                   bool pinned = false,
                   const std::string& folder_id = "");
  bool RemoveTab(const std::string& id, bool archive_if_today = true);
  void SetActiveTab(const std::string& id);
  void SetSplitTab(const std::string& id);
  void SetSplitRatio(double ratio);
  bool TogglePinTab(const std::string& id);
  bool MoveTab(const std::string& tab_id,
               const std::string& target_space_id,
               const std::string& target_folder_id,
               bool target_pinned,
               int insert_before_index = -1);
  int ClearTodayTabs(const std::string& space_id);
  int SweepAutoArchive(int hours);
  TabModel* RestoreArchived(const std::string& archive_id);
  void ClearArchive();

  // Favorite ops
  FavoriteItem& AddFavorite(const std::string& url,
                            const std::string& title,
                            const std::string& favicon = "");
  bool RemoveFavorite(const std::string& id);
  bool ReorderFavorite(const std::string& id, int new_index);

  // Serialization for WebUI state sync
  std::string ToJson() const;

 private:
  std::string path_;
  uint64_t seq_ = 1;
  std::vector<SpaceItem> spaces_;
  std::vector<FavoriteItem> favorites_;
  std::vector<FolderItem> folders_;
  std::vector<TabModel> tabs_;
  std::vector<ArchivedTab> archive_;
  std::string active_space_id_;
  std::string active_tab_id_;
  std::string split_tab_id_;
  double split_ratio_ = 0.5;
};

}  // namespace qi
