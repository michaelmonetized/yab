// Typed bridge to the Qi native CEF backend + live Omarchy CSS variable sync.
import {
  asText,
  escapeAttr,
  escapeHtml,
  firstGraphemeChar,
  hasControlChars,
  isBlockedOmniboxInput,
  isDisplayHiddenScheme,
  isSafeAboutUrl,
  isSafeChromeUrl,
  isSafeHttpUrl,
  isSafeImageDataUrl,
  isSafeInternalQiUrl,
  isSafeLocalFileUrl,
  isSafeNavigableUrl,
  isSafeSearchTemplateUrl,
  safePathSegment,
  sanitizeCssColor,
  sanitizeCssFontFamily,
  sanitizeExternalImageUrl,
  sanitizeHttpUrl,
  sanitizeImageUrl,
  sanitizeNavigableUrl,
} from "./sanitize";

export {
  asText,
  escapeAttr,
  escapeHtml,
  firstGraphemeChar,
  isBlockedOmniboxInput,
  isSafeAboutUrl,
  isSafeChromeUrl,
  isSafeHttpUrl,
  isSafeImageDataUrl,
  isSafeInternalQiUrl,
  isSafeLocalFileUrl,
  isSafeNavigableUrl,
  isSafeSearchTemplateUrl,
  safePathSegment,
  sanitizeCssColor,
  sanitizeCssFontFamily,
  sanitizeExternalImageUrl,
  sanitizeHttpUrl,
  sanitizeImageUrl,
  sanitizeNavigableUrl,
};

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
  media_video?: boolean;
  media_audio?: boolean;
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

export type PermissionDecision = "ask" | "allow" | "block";

export interface SitePermissionsRecord {
  origin: string;
  camera: PermissionDecision;
  microphone: PermissionDecision;
  notifications: PermissionDecision;
  screen_share: PermissionDecision;
}

export interface PermissionsSnapshot {
  profile: string;
  private: boolean;
  snapshot: boolean;
  wayland: boolean;
  defaults: {
    camera: PermissionDecision;
    microphone: PermissionDecision;
    notifications: PermissionDecision;
    screen_share: PermissionDecision;
  };
  sites: SitePermissionsRecord[];
}

export interface ShortcutInfo {
  id: string;
  label: string;
  keys: string;
}

export interface BootstrapState {
  theme: OmarchyTheme;
  config: QiConfig;
  workspace: WorkspaceState;
  sidebar: { pinned: boolean; mode: string; width: number; peeking: boolean };
  ext_bar_open: boolean;
  agent_open: boolean;
  private: boolean;
  wayland?: boolean;
  focused_pane: string;
  hover_url: string;
  profiles: ProfilesPayload;
  extensions: ExtensionInfo[];
  downloads: DownloadInfo[];
  site: {
    host: string;
    origin?: string;
    blocked: number;
    allowed: boolean;
    hidden_count: number;
    media_video?: boolean;
    media_audio?: boolean;
    permissions?: SitePermissionsRecord | null;
  };
  hidden_all: Record<string, string[]>;
  shortcuts?: ShortcutInfo[];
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

function ownColor(colors: Record<string, string> | undefined, key: string): string {
  if (!colors || typeof colors !== "object" || !key) return "";
  if (!Object.prototype.hasOwnProperty.call(colors, key)) return "";
  return sanitizeCssColor(colors[key], "");
}

export function invoke<T = any>(method: string, params?: Record<string, any>): Promise<T> {
  if (typeof window === "undefined" || !window.qi) return Promise.resolve(null as T);
  return window.qi.invoke<T>(method, params);
}

export function onEvent<T = any>(eventName: string, cb: (data: T) => void): () => void {
  if (typeof window === "undefined" || !window.qi) return () => {};
  return window.qi.on<T>(eventName, cb);
}

export function applyTheme(theme: OmarchyTheme | null | undefined, spaceColorKey?: string): void {
  if (typeof document === "undefined" || !document.documentElement) return;
  if (!theme || typeof theme !== "object" || !theme.colors || typeof theme.colors !== "object") return;
  const r = document.documentElement.style;
  const c = theme.colors;
  const map: Record<string, string> = {
    "--bg": ownColor(c, "background"),
    "--bg-dark": ownColor(c, "dark_background"),
    "--bg-darker": ownColor(c, "darker_background"),
    "--bg-light": ownColor(c, "lighter_background"),
    "--fg": ownColor(c, "foreground"),
    "--fg-muted": ownColor(c, "dark_foreground"),
    "--fg-light": ownColor(c, "light_foreground"),
    "--fg-bright": ownColor(c, "bright_foreground"),
    "--accent": ownColor(c, "accent"),
    "--on-accent": ownColor(c, "on_accent"),
    "--selection": ownColor(c, "selection"),
    "--muted": ownColor(c, "muted"),
    "--red": ownColor(c, "red"),
    "--yellow": ownColor(c, "yellow"),
    "--orange": ownColor(c, "orange"),
    "--green": ownColor(c, "green"),
    "--cyan": ownColor(c, "cyan"),
    "--blue": ownColor(c, "blue"),
    "--magenta": ownColor(c, "magenta"),
  };
  for (const [k, v] of Object.entries(map)) {
    if (v) r.setProperty(k, v);
  }
  const safeFont = sanitizeCssFontFamily(theme.font);
  if (safeFont) {
    r.setProperty("--font-mono", `"${safeFont}", ui-monospace, SFMono-Regular, monospace`);
  }
  const spHex =
    (spaceColorKey ? ownColor(c, spaceColorKey) : "") ||
    ownColor(c, "accent") ||
    "#89b4fa";
  r.setProperty("--space-color", spHex);
  document.documentElement.dataset.theme = theme.dark ? "dark" : "light";
}

export function spaceColorHex(theme: OmarchyTheme | undefined, colorKey: string): string {
  if (!theme?.colors || typeof theme.colors !== "object") return "#89b4fa";
  return ownColor(theme.colors, colorKey) || ownColor(theme.colors, "accent") || "#89b4fa";
}

export function displayHost(url: string): string {
  const raw = asText(url).trim();
  if (!raw || hasControlChars(raw)) return "";
  if (isDisplayHiddenScheme(raw)) return "";
  const lower = raw.toLowerCase();
  if (lower.startsWith("qi://ui/newtab")) return "New Tab";
  if (lower.startsWith("qi://ui/settings")) return "Settings";
  if (lower.startsWith("qi://ui/library")) return "Library";
  if (lower.startsWith("qi://ui/profiles")) return "Profiles";
  if (lower.startsWith("chrome://")) {
    return isSafeChromeUrl(raw) ? raw.replace(/^chrome:\/\//i, "chrome://").replace(/\/$/, "") : "";
  }
  if (lower.startsWith("about:")) {
    return isSafeAboutUrl(raw) ? raw : "";
  }
  if (lower.startsWith("file://")) {
    return isSafeLocalFileUrl(raw) ? raw : "";
  }
  if (lower.startsWith("view-source:")) {
    return isSafeHttpUrl(raw.slice(12)) ? raw : "";
  }
  try {
    const u = new URL(raw);
    if (u.protocol === "http:" || u.protocol === "https:") {
      return u.hostname.replace(/^www\./i, "") || "";
    }
    return "";
  } catch {
    return "";
  }
}

export function initialLetter(url: string, title: string): string {
  const host = displayHost(url);
  const src = (host && host !== "New Tab" ? host : asText(title) || "Q").trim();
  return firstGraphemeChar(src, "Q").toUpperCase();
}

export function faviconSrc(profile: string, url: string, fallbackIconUrl?: string): string {
  // Untrusted website fallbackIconUrl may ONLY be http(s):// or safe base64 raster data:image/*.
  // If rejected (e.g. data:image/svg+xml or qi://), fall through to Chrome Favicons DB lookup.
  const safeFallback = sanitizeExternalImageUrl(fallbackIconUrl);
  if (safeFallback) return safeFallback;
  const safePageUrl = sanitizeHttpUrl(url);
  if (!safePageUrl) return "";
  const safeProf = safePathSegment(asText(profile, "Default") || "Default");
  if (!safeProf) return "";
  return `qi://favicon?p=${encodeURIComponent(safeProf)}&u=${encodeURIComponent(safePageUrl)}`;
}

export function extIconSrc(profile: string, extId: string): string {
  const safeProf = safePathSegment(asText(profile, "Default") || "Default");
  const safeExt = safePathSegment(extId);
  if (!safeProf || !safeExt) return "";
  return `qi://ext-icon/${encodeURIComponent(safeProf)}/${encodeURIComponent(safeExt)}`;
}

export function avatarSrc(rootId: string, profileDir: string): string {
  const safeRoot = safePathSegment(rootId);
  const safeProf = safePathSegment(profileDir);
  if (!safeRoot || !safeProf) return "";
  return `qi://avatar/${encodeURIComponent(safeRoot)}/${encodeURIComponent(safeProf)}`;
}

export function formatBytes(bytes: number): string {
  if (!Number.isFinite(bytes) || bytes <= 0) return "0 B";
  const units = ["B", "KB", "MB", "GB"];
  let i = 0;
  let v = bytes;
  while (v >= 1024 && i < units.length - 1) {
    v /= 1024;
    i++;
  }
  return `${v < 10 && i > 0 ? v.toFixed(1) : Math.round(v)} ${units[i]}`;
}

export function timeAgo(unixSec: number): string {
  if (!Number.isFinite(unixSec) || unixSec <= 0) return "";
  const diff = Math.max(0, Math.floor(Date.now() / 1000) - Math.floor(unixSec));
  if (diff < 60) return "just now";
  if (diff < 3600) return `${Math.floor(diff / 60)}m ago`;
  if (diff < 86400) return `${Math.floor(diff / 3600)}h ago`;
  return `${Math.floor(diff / 86400)}d ago`;
}

// Allow full-page Qi tabs (New Tab, Settings, Library, Profiles) to trigger
// floating Sidebar Peek when the pointer touches the left edge of the window.
export function installSidebarEdgePeek(): () => void {
  if (typeof window === "undefined" || typeof location === "undefined") return () => {};
  const path = asText(location.pathname);
  if (
    !path.endsWith("/newtab.html") &&
    !path.endsWith("/settings.html") &&
    !path.endsWith("/library.html") &&
    !path.endsWith("/profiles.html")
  ) {
    return () => {};
  }
  let lastPing = 0;
  const onMove = (e: MouseEvent) => {
    if (e.clientX <= 8 && e.buttons === 0) {
      const now = Date.now();
      if (now - lastPing > 350) {
        lastPing = now;
        invoke("sidebar.peek", { open: true }).catch(() => {});
      }
    }
  };
  window.addEventListener("mousemove", onMove, { passive: true });
  return () => window.removeEventListener("mousemove", onMove);
}

if (typeof window !== "undefined" && typeof location !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  installSidebarEdgePeek();
}
