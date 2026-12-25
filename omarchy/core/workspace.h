#pragma once

#include <cstdint>
#include <memory>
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
  bool media_video = false;  // runtime-only camera/screen indicator
  bool media_audio = false;  // runtime-only microphone indicator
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

struct ClosedTab {
  std::string url;
  std::string title;
  std::string space_id;
};

class Workspace {
 public:
  struct Store;

  Workspace();
  ~Workspace();
  Workspace(const Workspace&);
  Workspace& operator=(const Workspace&);

  // Process-wide session file. PrepareSession loads it once and reports whether
  // the previous run left no clean-exit marker. SessionWindowIds is the stable
  // id of every saved window, in file order.
  static void ResetStore();
  static bool PrepareSession(const std::string& state_dir, const std::string& default_profile);
  static std::vector<std::string> SessionWindowIds();
  static void MarkCleanExit();
  static void SaveKeepingSession();
  static void InstallCrashHandlers();

  // Bind this object to one window in the shared store. An empty window_id
  // creates a new window. LoadPrivate is an in-memory session that is not written.
  void Load(const std::string& state_dir,
            const std::string& default_profile,
            const std::string& window_id = "",
            const std::string& preferred_space_id = "",
            const std::string& profile_label = "",
            bool ephemeral_windows = false);
  void LoadPrivate(const std::string& default_profile);
  void Save() const;
  // Remove this window from the session. Its tabs leave with it. Call Save after.
  void DropWindow();

  const std::string& WindowId() const { return window_id_; }
  std::string NextId(const std::string& prefix);

  void PushClosedTab(const std::string& url, const std::string& title, const std::string& space_id);
  bool PopClosedTab(ClosedTab* out);

  const std::vector<SpaceItem>& Spaces() const;
  const std::vector<FavoriteItem>& Favorites() const;
  const std::vector<FolderItem>& Folders() const;
  const std::vector<TabModel>& Tabs() const;
  const std::vector<ArchivedTab>& Archive() const;
  const std::vector<ClosedTab>& ClosedStack() const;
  const std::string& ActiveSpaceId() const;
  const std::string& ActiveTabId() const;
  const std::string& SplitTabId() const;
  double SplitRatio() const;

  SpaceItem* FindSpace(const std::string& id);
  const SpaceItem* FindSpace(const std::string& id) const;
  TabModel* FindTab(const std::string& id);
  const TabModel* FindTab(const std::string& id) const;
  FolderItem* FindFolder(const std::string& id);
  FavoriteItem* FindFavorite(const std::string& id);
  std::string ActiveProfileDir() const;
  // Tab IDs in top-to-bottom visual sidebar order for a space:
  // expanded folder tree depth-first (subfolders before folder tabs),
  // then pinned tabs outside folders, then Today's unpinned tabs.
  std::vector<std::string> VisibleSpaceTabIds(const std::string& space_id) const;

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

  FolderItem& CreateFolder(const std::string& space_id,
                           const std::string& name,
                           const std::string& parent_id = "");
  bool RenameFolder(const std::string& id, const std::string& name);
  bool ToggleFolder(const std::string& id);
  bool DeleteFolder(const std::string& id);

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

  FavoriteItem& AddFavorite(const std::string& url,
                            const std::string& title,
                            const std::string& favicon = "");
  bool RemoveFavorite(const std::string& id);
  bool ReorderFavorite(const std::string& id, int new_index);
  // Validates & normalizes a favorite URL for fav.open (http/https only) and
  // looks up any matching tab in the active space. Fails closed (returns false)
  // on disallowed schemes or malformed URLs.
  bool ResolveFavoriteOpenUrl(const std::string& raw_url,
                              std::string* normalized_url,
                              std::string* existing_tab_id = nullptr) const;

  // Per-window snapshot for the sidebar. The on-disk file is the merged
  // multi-window document written by Save.
  std::string ToJson() const;

 private:
  struct WindowState;

  std::shared_ptr<Store> store_;
  std::string window_id_;

  WindowState* Mine();
  const WindowState* Mine() const;
};

}  // namespace qi
