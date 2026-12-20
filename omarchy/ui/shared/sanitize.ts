// Pure, zero-dependency HTML/attribute escaping, URL-scheme validation,
// CSS color/font sanitization, and linear-time inline markdown tokenization
// shared across all privileged qi:// WebUI surfaces.

export const MAX_IMAGE_DATA_URL_BYTES = 512 * 1024;

const CONTROL_CHAR_RE = /[\x00-\x1f\x7f]/;
const ATTR_STRIP_CTRL_RE = /[\x00-\x08\x0b\x0c\x0e-\x1f\x7f]/g;
const RAW_URL_WHITESPACE_OR_CTRL_RE = /[\x00-\x20\x7f\s]/;
const INVISIBLE_UNICODE_RE = /[\uFEFF\u200B-\u200D]/g;
const UNICODE_SCHEME_STRIP_RE = /[\u0000-\u0020\u007f\s\uFEFF\u200B-\u200D]/g;
const HTTP_SCHEME_PREFIX_RE = /^https?:\/\/[^/?#\\]/i;
const RASTER_DATA_URL_RE =
  /^data:image\/(?:png|jpeg|jpg|gif|webp|avif|bmp|x-icon|vnd\.microsoft\.icon);base64,[A-Za-z0-9+/]+={0,2}$/i;
const SAFE_QI_UI_PATH_RE = /^\/[a-z0-9_-]+\.html$/i;
const SAFE_INTERNAL_HOST_RE = /^[a-z0-9][a-z0-9._-]{0,63}$/i;
const SAFE_ABOUT_TOKEN_RE = /^[a-z0-9._-]{1,64}$/i;
const SAFE_CSS_HEX_RE = /^#(?:[0-9a-fA-F]{3}|[0-9a-fA-F]{4}|[0-9a-fA-F]{6}|[0-9a-fA-F]{8})$/;
const SAFE_CSS_FUNC_COLOR_RE =
  /^(?:rgba?|hsla?)\(\s*\d{1,3}(?:\.\d+)?%?(?:\s*,\s*|\s+)\d{1,3}(?:\.\d+)?%?(?:\s*,\s*|\s+)\d{1,3}(?:\.\d+)?%?(?:\s*(?:,|\/)\s*\d{1,3}(?:\.\d+)?%?)?\s*\)$/i;
const SAFE_FONT_FAMILY_RE = /^[A-Za-z0-9 _.+-]{1,128}$/;

// Chromium debug/crash internal hosts (also aliased via about:<host>).
const BLOCKED_INTERNAL_HOSTS = new Set<string>([
  "crash",
  "kill",
  "hang",
  "shorthang",
  "gpucrash",
  "gpuhang",
  "gpuclean",
  "crashdump",
  "crashrust",
  "badcastcrash",
  "inducebrowsercrashforrealz",
  "inducebrowserdcheckforrealz",
  "memory-exhaust",
  "memory-pressure-critical",
  "quit",
  "restart",
  "srcdoc",
]);

const DANGEROUS_SCHEMES = new Set<string>([
  "javascript",
  "vbscript",
  "data",
  "blob",
  "filesystem",
  "chrome-extension",
  "devtools",
  "ftp",
  "ftps",
  "smb",
  "view-source",
]);

const DISPLAY_HIDDEN_SCHEMES = new Set<string>([
  "javascript",
  "vbscript",
  "data",
  "blob",
  "filesystem",
]);

export function asText(value: unknown, fallback = ""): string {
  if (typeof value === "string") return value;
  if (typeof value === "number" && Number.isFinite(value)) return String(value);
  return fallback;
}

export function hasControlChars(s: string): boolean {
  return CONTROL_CHAR_RE.test(s);
}

export function escapeHtml(value: unknown): string {
  return asText(value)
    .replace(/\0/g, "")
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;");
}

export function escapeAttr(value: unknown): string {
  return asText(value)
    .replace(ATTR_STRIP_CTRL_RE, "")
    .replace(/&/g, "&amp;")
    .replace(/</g, "&lt;")
    .replace(/>/g, "&gt;")
    .replace(/"/g, "&quot;")
    .replace(/'/g, "&#39;")
    .replace(/`/g, "&#96;");
}

export function sanitizeEnum<T extends string>(
  value: unknown,
  allowed: readonly T[],
  fallback: T
): T {
  if (typeof value === "string" && (allowed as readonly string[]).includes(value)) {
    return value as T;
  }
  return fallback;
}

export function clampFiniteInt(
  value: unknown,
  min: number,
  max: number,
  fallback: number
): number {
  if (
    value === null ||
    value === undefined ||
    typeof value === "boolean" ||
    (typeof value === "string" && value.trim() === "")
  ) {
    return fallback;
  }
  const n = typeof value === "number" ? value : Number(value);
  if (!Number.isFinite(n)) return fallback;
  return Math.max(min, Math.min(max, Math.round(n)));
}

export function firstGraphemeChar(value: unknown, fallback = "Q"): string {
  const s = asText(value).trim();
  if (!s) return fallback;
  const first = Array.from(s)[0];
  return first || fallback;
}

// Permits ASCII spaces (e.g. Chrome "Profile 1"), hyphens, dots, and unpacked-* names,
// while strictly rejecting traversal, path separators, encoding/query/fragment delimiters,
// '+' (decoded to space by scheme.cc), and control chars.
export function safePathSegment(raw: unknown): string {
  if (typeof raw !== "string") return "";
  if (raw.length === 0 || raw.length > 256) return "";
  if (CONTROL_CHAR_RE.test(raw)) return "";
  if (raw === "." || raw === ".." || raw.includes("..")) return "";
  if (/[\\/%+?#]/.test(raw)) return "";
  if (raw.trim().length === 0) return "";
  return raw;
}

function hasRawTraversalMarkers(raw: string): boolean {
  const lower = raw.toLowerCase();
  return (
    lower.includes("..") ||
    lower.includes("%2e") ||
    lower.includes("\\") ||
    lower.includes("%5c") ||
    lower.includes("%00") ||
    lower.includes("%2f")
  );
}

export function isSafeHttpUrl(raw: unknown): boolean {
  return sanitizeHttpUrl(raw) !== "";
}

export function sanitizeHttpUrl(raw: unknown): string {
  if (typeof raw !== "string") return "";
  const s = raw.trim();
  if (!s || RAW_URL_WHITESPACE_OR_CTRL_RE.test(s)) return "";
  if (!HTTP_SCHEME_PREFIX_RE.test(s)) return "";
  try {
    const u = new URL(s);
    if (u.protocol !== "http:" && u.protocol !== "https:") return "";
    if (!u.hostname) return "";
    return u.href;
  } catch {
    return "";
  }
}

export function isSafeImageDataUrl(raw: unknown): boolean {
  if (typeof raw !== "string") return false;
  if (raw.length === 0 || raw.length > MAX_IMAGE_DATA_URL_BYTES) return false;
  if (RAW_URL_WHITESPACE_OR_CTRL_RE.test(raw)) return false;
  return RASTER_DATA_URL_RE.test(raw);
}

export function isSafeInternalQiUrl(raw: unknown): boolean {
  if (typeof raw !== "string") return false;
  const s = raw.trim();
  if (!s || RAW_URL_WHITESPACE_OR_CTRL_RE.test(s)) return false;
  if (hasRawTraversalMarkers(s) || s.includes("@")) return false;
  if (!/^qi:\/\/ui\//i.test(s)) return false;
  try {
    const u = new URL(s);
    if (u.protocol !== "qi:" || u.hostname.toLowerCase() !== "ui") return false;
    if (u.username || u.password || u.port) return false;
    if (!SAFE_QI_UI_PATH_RE.test(u.pathname)) return false;
    return true;
  } catch {
    return false;
  }
}

export function isSafeChromeUrl(raw: unknown): boolean {
  if (typeof raw !== "string") return false;
  const s = raw.trim();
  if (!s || RAW_URL_WHITESPACE_OR_CTRL_RE.test(s)) return false;
  if (hasRawTraversalMarkers(s) || s.includes("@")) return false;
  if (!/^chrome:\/\/[^/?#\\]/i.test(s)) return false;
  try {
    const u = new URL(s);
    if (u.protocol !== "chrome:") return false;
    if (u.username || u.password || u.port) return false;
    const host = u.hostname.toLowerCase();
    if (!host || !SAFE_INTERNAL_HOST_RE.test(host)) return false;
    if (BLOCKED_INTERNAL_HOSTS.has(host)) return false;
    return true;
  } catch {
    return false;
  }
}

export function isSafeAboutUrl(raw: unknown): boolean {
  if (typeof raw !== "string") return false;
  const s = raw.trim();
  if (!s || RAW_URL_WHITESPACE_OR_CTRL_RE.test(s)) return false;
  if (!/^about:/i.test(s)) return false;
  const token = s.slice(6);
  if (!token || token.startsWith("//") || !SAFE_ABOUT_TOKEN_RE.test(token)) return false;
  if (BLOCKED_INTERNAL_HOSTS.has(token.toLowerCase())) return false;
  return true;
}

// Matches C++ config.cc:405-415: allows file:///... and file://localhost/...
// while rejecting file://evil.com/..., file:////..., file:///\..., and control chars.
export function isSafeLocalFileUrl(raw: unknown): boolean {
  if (typeof raw !== "string") return false;
  const s = raw.trim();
  if (!s || CONTROL_CHAR_RE.test(s)) return false;
  if (!/^file:\/\//i.test(s)) return false;
  const rest = s.slice(7);
  if (!rest) return false;
  if (rest[0] === "/") {
    if (rest.length >= 2 && (rest[1] === "/" || rest[1] === "\\")) return false;
    return true;
  }
  if (rest.length >= 10 && rest.slice(0, 9).toLowerCase() === "localhost" && rest[9] === "/") {
    if (rest.length >= 11 && (rest[10] === "/" || rest[10] === "\\")) return false;
    return true;
  }
  return false;
}

function sanitizeQiImageUrl(raw: string): string {
  if (RAW_URL_WHITESPACE_OR_CTRL_RE.test(raw)) return "";
  if (raw.includes("@")) return "";
  const lower = raw.toLowerCase();

  // qi://favicon?p=<prof>&u=<http(s)-url>
  if (lower.startsWith("qi://favicon?")) {
    try {
      const u = new URL(raw);
      if (u.protocol !== "qi:" || u.hostname.toLowerCase() !== "favicon") return "";
      if (u.username || u.password || u.port || u.hash) return "";
      if (u.pathname && u.pathname !== "/") return "";
      const keys: string[] = [];
      u.searchParams.forEach((_v, k) => keys.push(k));
      if (keys.length !== 2) return "";
      const pVals = u.searchParams.getAll("p");
      const uVals = u.searchParams.getAll("u");
      if (pVals.length !== 1 || uVals.length !== 1) return "";
      const prof = safePathSegment(pVals[0]);
      const target = sanitizeHttpUrl(uVals[0]);
      if (!prof || !target) return "";
      return `qi://favicon?p=${encodeURIComponent(prof)}&u=${encodeURIComponent(target)}`;
    } catch {
      return "";
    }
  }

  // qi://ext-icon/<prof>/<extId> and qi://avatar/<rootId>/<prof>
  if (lower.startsWith("qi://ext-icon/") || lower.startsWith("qi://avatar/")) {
    // Reject traversal, backslash, NUL, and '+' BEFORE WHATWG URL normalization
    // so /Default/foo/../bar or %2e%2e cannot collapse into 2 valid segments.
    if (hasRawTraversalMarkers(raw) || raw.includes("+") || raw.includes("?") || raw.includes("#")) {
      return "";
    }
    try {
      const u = new URL(raw);
      const host = u.hostname.toLowerCase();
      if (u.protocol !== "qi:" || (host !== "ext-icon" && host !== "avatar")) return "";
      if (u.username || u.password || u.port || u.search || u.hash) return "";
      const rawPath = raw.slice(`qi://${host}/`.length);
      const rawSegs = rawPath.split("/");
      if (rawSegs.length !== 2) return "";
      const seg1 = safePathSegment(decodeURIComponent(rawSegs[0]));
      const seg2 = safePathSegment(decodeURIComponent(rawSegs[1]));
      if (!seg1 || !seg2) return "";
      return `qi://${host}/${encodeURIComponent(seg1)}/${encodeURIComponent(seg2)}`;
    } catch {
      return "";
    }
  }

  return "";
}

// Validates external (untrusted website) icon URLs: ONLY http(s):// or safe base64 raster data:image/*.
// Never permits qi://, file://, javascript:, data:image/svg+xml, or data:text/html.
export function sanitizeExternalImageUrl(raw: unknown): string {
  if (typeof raw !== "string") return "";
  const s = raw.trim();
  if (!s) return "";
  if (isSafeImageDataUrl(s)) return s;
  return sanitizeHttpUrl(s);
}

// Validates any <img src> rendered inside qi:// WebUI:
// allows http(s)://, safe base64 raster data:image/*, and strictly validated qi://{favicon,ext-icon,avatar}.
export function sanitizeImageUrl(raw: unknown): string {
  if (typeof raw !== "string") return "";
  const s = raw.trim();
  if (!s) return "";
  if (isSafeImageDataUrl(s)) return s;
  const http = sanitizeHttpUrl(s);
  if (http) return http;
  if (s.toLowerCase().startsWith("qi://")) return sanitizeQiImageUrl(s);
  return "";
}

export interface NavigableUrlOptions {
  allowChrome?: boolean;
  allowQiUi?: boolean;
  allowAbout?: boolean;
  allowLocalFile?: boolean;
}

export function sanitizeNavigableUrl(raw: unknown, opts: NavigableUrlOptions = {}): string {
  if (typeof raw !== "string") return "";
  const s = raw.trim();
  if (!s || CONTROL_CHAR_RE.test(s)) return "";
  const http = sanitizeHttpUrl(s);
  if (http) return http;
  if (opts.allowChrome && isSafeChromeUrl(s)) return s;
  if (opts.allowQiUi && isSafeInternalQiUrl(s)) return s;
  if (opts.allowAbout && isSafeAboutUrl(s)) return s;
  if (opts.allowLocalFile && isSafeLocalFileUrl(s)) return s;
  return "";
}

export function isSafeNavigableUrl(raw: unknown, opts: NavigableUrlOptions = {}): boolean {
  return sanitizeNavigableUrl(raw, opts) !== "";
}

// Checks whether a free-text omnibox/newtab input contains an explicit dangerous/blocked scheme.
// Allows normal search queries (including colon operators like "site:github.com omarchy",
// "std::vector", "what does https:// mean", "how to fix error: ENOENT"), domains, localhost:port,
// http(s)://, safe chrome://, safe qi://ui/*.html, safe about:<token>, and strict local file:/// paths.
export function isBlockedOmniboxInput(raw: unknown): boolean {
  if (typeof raw !== "string") return true;
  const trimmed = raw.trim();
  if (!trimmed) return true;
  if (CONTROL_CHAR_RE.test(trimmed)) return true;

  // Strip invisible zero-width / BOM chars only (preserve ASCII spaces so multi-word prose
  // queries like "what does https:// mean" or "how to fix error: ENOENT" are not mangled).
  const cleaned = trimmed.replace(INVISIBLE_UNICODE_RE, "").trim();
  if (!cleaned) return true;

  const firstDelim = cleaned.search(/[:/?#\\\s]/);
  if (firstDelim <= 0 || cleaned[firstDelim] !== ":") {
    // Plain search query or bare host/path (space or slash before any ':').
    return false;
  }

  const prefix = cleaned.slice(0, firstDelim);
  if (!/^[A-Za-z][A-Za-z0-9+.-]*$/.test(prefix)) {
    return false;
  }

  // Distinguish bare host:port (e.g. localhost:3000) from a URL scheme.
  const afterColon = cleaned.slice(firstDelim + 1);
  if (/^\d+(?:[/?#]|$)/.test(afterColon)) {
    return false;
  }

  const scheme = prefix.toLowerCase();
  const hasWhitespace = /\s/.test(cleaned);
  if (DANGEROUS_SCHEMES.has(scheme)) return true;
  if (scheme === "http" || scheme === "https") {
    if (!afterColon.startsWith("//") && hasWhitespace) return false;
    return !isSafeHttpUrl(cleaned);
  }
  if (scheme === "chrome") {
    if (!afterColon.startsWith("//") && hasWhitespace) return false;
    return !isSafeChromeUrl(cleaned);
  }
  if (scheme === "qi") {
    if (!afterColon.startsWith("//") && hasWhitespace) return false;
    return !isSafeInternalQiUrl(cleaned);
  }
  if (scheme === "about") {
    if (hasWhitespace) return false;
    return !isSafeAboutUrl(cleaned);
  }
  if (scheme === "file") {
    if (!afterColon.startsWith("//") && hasWhitespace) return false;
    return !isSafeLocalFileUrl(cleaned);
  }

  // For unknown prefixes, block authority-style URI schemes (e.g. ssh://, custom://),
  // while permitting search operators & code tokens (site:github.com, filetype:pdf, std::vector).
  return afterColon.startsWith("//");
}

// Validates a custom Search URL Template (Settings -> General):
// - Must use http:// or https:// with no whitespace/control chars/backslashes.
// - Authority must NOT contain '{', '}', or '@' (blocks https://{}, https://{}.evil.com/, userinfo).
// - Supports both `{}` templates (e.g. https://unduck.link?q={}) and prefix templates without `{}`
//   ONLY when a path or query separator is present (e.g. https://duckduckgo.com/?q= or https://unduck.link?q=),
//   rejecting bare hosts like https://example.com where C++ config.cc:709 would concat into the hostname.
export function isSafeSearchTemplateUrl(raw: unknown): boolean {
  if (typeof raw !== "string") return false;
  const s = raw.trim();
  if (!s || RAW_URL_WHITESPACE_OR_CTRL_RE.test(s) || s.includes("\\")) return false;
  if (!HTTP_SCHEME_PREFIX_RE.test(s)) return false;

  const schemeEnd = s.indexOf("://") + 3;
  const afterScheme = s.slice(schemeEnd);
  const authEndIdx = afterScheme.search(/[/?#]/);
  const authority = authEndIdx === -1 ? afterScheme : afterScheme.slice(0, authEndIdx);
  const tail = authEndIdx === -1 ? "" : afterScheme.slice(authEndIdx);

  if (!authority || /[{}\s@]/.test(authority)) return false;

  const hasPlaceholder = s.includes("{}");
  if (!hasPlaceholder) {
    // Prefix mode requires a query or trailing path/param delimiter so queries never append to host.
    if (!tail || (!tail.includes("?") && !tail.endsWith("/") && !tail.endsWith("="))) {
      return false;
    }
  }

  const probe = hasPlaceholder ? s.replaceAll("{}", "q") : `${s}q`;
  try {
    const u = new URL(probe);
    if (u.protocol !== "http:" && u.protocol !== "https:") return false;
    if (!u.hostname || u.username || u.password) return false;
    return true;
  } catch {
    return false;
  }
}

export function sanitizeCssColor(
  raw: unknown,
  fallback = "#89b4fa",
  allowTransparent = false
): string {
  if (typeof raw !== "string") return fallback;
  const s = raw.trim();
  if (!s || CONTROL_CHAR_RE.test(s)) return fallback;
  if (allowTransparent && s.toLowerCase() === "transparent") return "transparent";
  if (SAFE_CSS_HEX_RE.test(s)) return s;
  if (SAFE_CSS_FUNC_COLOR_RE.test(s)) return s;
  return fallback;
}

export function sanitizeCssFontFamily(raw: unknown): string {
  if (typeof raw !== "string") return "";
  const s = raw.trim();
  if (!s || CONTROL_CHAR_RE.test(s)) return "";
  return SAFE_FONT_FAMILY_RE.test(s) ? s : "";
}

export function isDisplayHiddenScheme(raw: string): boolean {
  const compact = raw.replace(UNICODE_SCHEME_STRIP_RE, "");
  const idx = compact.indexOf(":");
  if (idx <= 0) return false;
  const scheme = compact.slice(0, idx).toLowerCase();
  return DISPLAY_HIDDEN_SCHEMES.has(scheme);
}

export interface InlineMdToken {
  kind: "text" | "code" | "strong" | "em";
  text: string;
}

// Single-pass linear-time inline markdown tokenizer:
// - Code spans (`...`) are parsed first and remain opaque so `*` inside code never misnests.
// - Exhausted-delimiter flags guarantee O(n) worst-case runtime on adversarial unclosed `*` / `` ` `` inputs.
export function tokenizeInlineMd(raw: unknown): InlineMdToken[] {
  const s = asText(raw);
  if (!s) return [];
  const out: InlineMdToken[] = [];
  const n = s.length;
  let i = 0;
  let textStart = 0;
  let noMoreBacktick = false;
  let noMoreStrong = false;
  let noMoreEm = false;

  const flushText = (end: number) => {
    if (end > textStart) {
      out.push({ kind: "text", text: s.slice(textStart, end) });
    }
  };

  while (i < n) {
    const ch = s[i];
    if (ch === "`" && !noMoreBacktick) {
      const close = s.indexOf("`", i + 1);
      if (close > i + 1) {
        flushText(i);
        out.push({ kind: "code", text: s.slice(i + 1, close) });
        i = close + 1;
        textStart = i;
        continue;
      }
      if (close === -1) {
        noMoreBacktick = true;
      }
      i++;
      continue;
    }

    if (ch === "*" && s[i + 1] === "*" && !noMoreStrong) {
      const close = s.indexOf("**", i + 2);
      if (close > i + 2) {
        flushText(i);
        out.push({ kind: "strong", text: s.slice(i + 2, close) });
        i = close + 2;
        textStart = i;
        continue;
      }
      if (close === -1) {
        noMoreStrong = true;
      }
      i += 2;
      continue;
    }

    if (ch === "*" && !noMoreEm) {
      const close = s.indexOf("*", i + 1);
      if (close > i + 1) {
        flushText(i);
        out.push({ kind: "em", text: s.slice(i + 1, close) });
        i = close + 1;
        textStart = i;
        continue;
      }
      if (close === -1) {
        noMoreEm = true;
      }
      i++;
      continue;
    }

    i++;
  }

  flushText(n);
  return out;
}

export function tokenizeCodeHint(raw: unknown): Array<{ kind: "text" | "code"; text: string }> {
  const s = asText(raw);
  if (!s) return [];
  const out: Array<{ kind: "text" | "code"; text: string }> = [];
  const n = s.length;
  let i = 0;
  let textStart = 0;

  while (i < n) {
    if (s[i] === "`") {
      const close = s.indexOf("`", i + 1);
      if (close === -1) break;
      if (close > i + 1) {
        if (i > textStart) out.push({ kind: "text", text: s.slice(textStart, i) });
        out.push({ kind: "code", text: s.slice(i + 1, close) });
        i = close + 1;
        textStart = i;
        continue;
      }
    }
    i++;
  }
  if (textStart < n) out.push({ kind: "text", text: s.slice(textStart) });
  return out;
}

export function formatCodeHintHtml(raw: unknown): string {
  return tokenizeCodeHint(raw)
    .map((tok) => (tok.kind === "code" ? `<code>${escapeHtml(tok.text)}</code>` : escapeHtml(tok.text)))
    .join("");
}

export function renderInlineMdHtml(raw: unknown): string {
  return tokenizeInlineMd(raw)
    .map((tok) => {
      const esc = escapeHtml(tok.text);
      if (tok.kind === "code") return `<code>${esc}</code>`;
      if (tok.kind === "strong") return `<strong>${esc}</strong>`;
      if (tok.kind === "em") return `<em>${esc}</em>`;
      return esc;
    })
    .join("");
}

export type MarkdownBlock =
  | { kind: "code"; text: string }
  | { kind: "heading"; level: 1 | 2 | 3; text: string }
  | { kind: "ul"; items: string[] }
  | { kind: "ol"; items: string[] }
  | { kind: "p"; text: string };

export function parseMarkdownBlocks(raw: unknown): MarkdownBlock[] {
  const text = asText(raw);
  if (!text) return [];
  const lines = text.replace(/\r\n/g, "\n").split("\n");
  const blocks: MarkdownBlock[] = [];
  let inCode = false;
  let codeLines: string[] = [];
  let activeList: { kind: "ul" | "ol"; items: string[] } | null = null;

  const flushList = () => {
    if (activeList) {
      blocks.push(activeList);
      activeList = null;
    }
  };

  for (const line of lines) {
    const trimmed = line.trim();
    if (trimmed.startsWith("```")) {
      if (inCode) {
        blocks.push({ kind: "code", text: codeLines.join("\n") });
        codeLines = [];
        inCode = false;
      } else {
        flushList();
        inCode = true;
      }
      continue;
    }
    if (inCode) {
      codeLines.push(line);
      continue;
    }
    if (!trimmed) {
      flushList();
      continue;
    }
    const hMatch = /^(#{1,3})\s+(.+)$/.exec(trimmed);
    if (hMatch) {
      flushList();
      blocks.push({ kind: "heading", level: hMatch[1].length as 1 | 2 | 3, text: hMatch[2] });
      continue;
    }
    const ulMatch = /^[-*•]\s+(.+)$/.exec(trimmed);
    if (ulMatch) {
      if (!activeList || activeList.kind !== "ul") {
        flushList();
        activeList = { kind: "ul", items: [] };
      }
      activeList.items.push(ulMatch[1]);
      continue;
    }
    const olMatch = /^\d+\.\s+(.+)$/.exec(trimmed);
    if (olMatch) {
      if (!activeList || activeList.kind !== "ol") {
        flushList();
        activeList = { kind: "ol", items: [] };
      }
      activeList.items.push(olMatch[1]);
      continue;
    }
    flushList();
    blocks.push({ kind: "p", text: line });
  }

  if (inCode) {
    blocks.push({ kind: "code", text: codeLines.join("\n") });
  }
  flushList();
  return blocks;
}

export function renderMarkdownHtml(raw: unknown): string {
  return parseMarkdownBlocks(raw)
    .map((b) => {
      if (b.kind === "code") return `<pre><code>${escapeHtml(b.text)}</code></pre>`;
      if (b.kind === "heading") return `<h${b.level}>${renderInlineMdHtml(b.text)}</h${b.level}>`;
      if (b.kind === "ul") return `<ul>${b.items.map((it) => `<li>${renderInlineMdHtml(it)}</li>`).join("")}</ul>`;
      if (b.kind === "ol") return `<ol>${b.items.map((it) => `<li>${renderInlineMdHtml(it)}</li>`).join("")}</ol>`;
      return `<p>${renderInlineMdHtml(b.text)}</p>`;
    })
    .join("");
}
