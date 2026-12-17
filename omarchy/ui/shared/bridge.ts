// Typed bridge to the Qi native CEF backend + live Omarchy CSS variable sync.

export interface OmarchyTheme {
  name: string;
  source: string;
  font: string;
  dark: boolean;
  colors: Record<string, string>;
}

export interface AcpOption {
  value: string;
  name: string;
  description: string;
  group: string;
}

export interface AcpHarnessInfo {
  id: string;
  name: string;
  registry_id: string;
  installed: boolean;
  transport: string;
  command_display: string;
  source_path: string;
  auth_hint: string;
}

export interface AcpSessionState {
  harness_id: string;
  harness_name: string;
  status: "idle" | "connecting" | "ready" | "auth_required" | "error";
  error: string;
  auth_hint: string;
  agent_name: string;
  agent_version: string;
  session_id: string;
  model_config_id: string;
  current_model: string;
  models: AcpOption[];
  effort_config_id: string;
  effort_label: string;
  current_effort: string;
  efforts: AcpOption[];
  busy: boolean;
}

export interface AcpSnapshot {
  harnesses: AcpHarnessInfo[];
  session: AcpSessionState;
}

export interface QiConfig {
  search: string;
  sidebar_pinned: boolean;
  sidebar_mode: "full" | "icons" | "hidden";
  sidebar_width: number;
  peek_enabled: boolean;
  peek_external_from_pinned: boolean;
  link_preview_cards: boolean;
  archive_after_hours: number;
  blocker_enabled: boolean;
  show_sidebar_extensions: boolean;
  agent_acp_harness: string;
  agent_acp_model: string;
  agent_acp_effort: string;
  agent_acp_custom_command: string;
  agent_acp_custom_args: string;
  agent_endpoint: string;
  agent_model: string;
  agent_api_key_env: string;
  agent_max_page_chars: number;
  agent_has_key: boolean;
}

export interface SpaceItem {
  id: string;
  name: string;
  icon: string;
  color_key: string;
  profile: string;
}

export interface FavoriteItem {
  id: string;
  url: string;
  title: string;
  favicon: string;
}

export interface FolderItem {
  id: string;
  space_id: string;
  parent_id: string;
  name: string;
  collapsed: boolean;
}

export interface TabModel {
  id: string;
  space_id: string;
  folder_id: string;
  url: string;
  pinned_url: string;
  title: string;
  favicon: string;
  pinned: boolean;
  muted: boolean;
  loading: boolean;
  can_back: boolean;
  can_fwd: boolean;
  sleeping: boolean;
  blocked_count: number;
  last_active: number;
}

export interface ArchivedTab {
  id: string;
  url: string;
  title: string;
  space_id: string;
  space_name: string;
  archived_at: number;
}

export interface WorkspaceState {
  active_space_id: string;
  active_tab_id: string;
  split_tab_id: string;
  split_ratio: number;
  spaces: SpaceItem[];
  favorites: FavoriteItem[];
  folders: FolderItem[];
  tabs: TabModel[];
  archive: ArchivedTab[];
}

export interface ChromeProfileInfo {
  dir: string;
  name: string;
  gaia_name: string;
  has_picture: boolean;
  color: string;
}

export interface ChromeRootInfo {
  id: string;
  label: string;
  dir: string;
  active: boolean;
  lock_holder: string;
  keyring_status?: string;
  portal_isolated?: boolean;
  force_snapshot?: boolean;
  force_snapshot_reason?: string;
  profiles: ChromeProfileInfo[];
}

export interface ProfilesPayload {
  active_root: string;
  active_root_label: string;
  active_data_dir: string;
  active_profile: string;
  snapshot: boolean;
  snapshot_reason: string;
  roots: ChromeRootInfo[];
}

export interface ExtensionInfo {
  id: string;
  name: string;
  version: string;
  description: string;
  popup: string;
  has_icon: boolean;
  enabled: boolean;
  pinned: boolean;
  unpacked: boolean;
}

export interface DownloadInfo {
  id: number;
  filename: string;
  full_path: string;
  url: string;
  received: number;
  total: number;
  state: number; // 0=in_progress, 1=complete, 2=canceled
  updated_at: number;
}

export interface BootstrapState {
  theme: OmarchyTheme;
  config: QiConfig;
  workspace: WorkspaceState;
  sidebar: { pinned: boolean; mode: string; width: number; peeking: boolean };
  ext_bar_open: boolean;
  agent_open: boolean;
  private: boolean;
  focused_pane: string;
  hover_url: string;
  profiles: ProfilesPayload;
  extensions: ExtensionInfo[];
  downloads: DownloadInfo[];
  site: { host: string; blocked: number; allowed: boolean; hidden_count: number };
  hidden_all: Record<string, string[]>;
  acp?: AcpSnapshot;
}

declare global {
  interface Window {
    qi?: {
      invoke<T = any>(method: string, params?: Record<string, any>): Promise<T>;
      on<T = any>(eventName: string, cb: (data: T) => void): () => void;
    };
  }
}

export function invoke<T = any>(method: string, params?: Record<string, any>): Promise<T> {
  if (!window.qi) return Promise.resolve(null as T);
  return window.qi.invoke<T>(method, params);
}

export function onEvent<T = any>(eventName: string, cb: (data: T) => void): () => void {
  if (!window.qi) return () => {};
  return window.qi.on<T>(eventName, cb);
}

export function applyTheme(theme: OmarchyTheme, spaceColorKey?: string): void {
  if (!theme || !theme.colors) return;
  const r = document.documentElement.style;
  const c = theme.colors;
  const map: Record<string, string | undefined> = {
    "--bg": c.background,
    "--bg-dark": c.dark_background,
    "--bg-darker": c.darker_background,
    "--bg-light": c.lighter_background,
    "--fg": c.foreground,
    "--fg-muted": c.dark_foreground,
    "--fg-light": c.light_foreground,
    "--fg-bright": c.bright_foreground,
    "--accent": c.accent,
    "--on-accent": c.on_accent,
    "--selection": c.selection,
    "--muted": c.muted,
    "--red": c.red,
    "--yellow": c.yellow,
    "--orange": c.orange,
    "--green": c.green,
    "--cyan": c.cyan,
    "--blue": c.blue,
    "--magenta": c.magenta,
  };
  for (const [k, v] of Object.entries(map)) {
    if (v) r.setProperty(k, v);
  }
  if (theme.font) {
    r.setProperty("--font-mono", `"${theme.font}", ui-monospace, SFMono-Regular, monospace`);
  }
  const spHex = (spaceColorKey && c[spaceColorKey]) || c.accent || "#89b4fa";
  r.setProperty("--space-color", spHex);
  document.documentElement.dataset.theme = theme.dark ? "dark" : "light";
}

export function spaceColorHex(theme: OmarchyTheme | undefined, colorKey: string): string {
  if (!theme?.colors) return "#89b4fa";
  return theme.colors[colorKey] || theme.colors.accent || "#89b4fa";
}

export function displayHost(url: string): string {
  if (!url) return "";
  if (url.startsWith("qi://ui/newtab")) return "New Tab";
  if (url.startsWith("qi://ui/settings")) return "Settings";
  if (url.startsWith("qi://ui/library")) return "Library";
  if (url.startsWith("qi://ui/profiles")) return "Profiles";
  if (url.startsWith("chrome://")) return url.replace(/^chrome:\/\//, "chrome://").replace(/\/$/, "");
  try {
    const u = new URL(url);
    return u.hostname.replace(/^www\./, "") || url;
  } catch {
    return url;
  }
}

export function initialLetter(url: string, title: string): string {
  const host = displayHost(url);
  const src = (host && host !== "New Tab" ? host : title || "Q").trim();
  return (src[0] || "Q").toUpperCase();
}

export function faviconSrc(profile: string, url: string, fallbackIconUrl?: string): string {
  if (fallbackIconUrl && (fallbackIconUrl.startsWith("http") || fallbackIconUrl.startsWith("data:"))) {
    return fallbackIconUrl;
  }
  if (!url || url.startsWith("qi://") || url.startsWith("about:") || url.startsWith("data:")) return "";
  return `qi://favicon?p=${encodeURIComponent(profile || "Default")}&u=${encodeURIComponent(url)}`;
}

export function extIconSrc(profile: string, extId: string): string {
  return `qi://ext-icon/${encodeURIComponent(profile || "Default")}/${encodeURIComponent(extId)}`;
}

export function avatarSrc(rootId: string, profileDir: string): string {
  return `qi://avatar/${encodeURIComponent(rootId)}/${encodeURIComponent(profileDir)}`;
}

export function escapeHtml(s: string): string {
  return String(s ?? "")
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;");
}

export function formatBytes(bytes: number): string {
  if (!bytes || bytes <= 0) return "0 B";
  const units = ["B", "KB", "MB", "GB"];
  let i = 0;
  let v = bytes;
  while (v >= 1024 && i < units.length - 1) { v /= 1024; i++; }
  return `${v < 10 && i > 0 ? v.toFixed(1) : Math.round(v)} ${units[i]}`;
}

export function timeAgo(unixSec: number): string {
  if (!unixSec) return "";
  const diff = Math.max(0, Math.floor(Date.now() / 1000) - unixSec);
  if (diff < 60) return "just now";
  if (diff < 3600) return `${Math.floor(diff / 60)}m ago`;
  if (diff < 86400) return `${Math.floor(diff / 3600)}h ago`;
  return `${Math.floor(diff / 86400)}d ago`;
}

// Allow full-page Qi tabs (New Tab, Settings, Library, Profiles) to trigger
// floating Sidebar Peek when the pointer touches the left edge of the window.
(() => {
  const path = typeof location !== "undefined" ? location.pathname : "";
  if (
    path.endsWith("/newtab.html") ||
    path.endsWith("/settings.html") ||
    path.endsWith("/library.html") ||
    path.endsWith("/profiles.html")
  ) {
    let lastPing = 0;
    window.addEventListener(
      "mousemove",
      (e) => {
        if (e.clientX <= 8 && e.buttons === 0) {
          const now = Date.now();
          if (now - lastPing > 350) {
            lastPing = now;
            invoke("sidebar.peek", { open: true });
          }
        }
      },
      { passive: true }
    );
  }
})();
