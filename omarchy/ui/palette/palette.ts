import {
  applyTheme,
  asText,
  faviconSrc,
  initialLetter,
  invoke,
  isBlockedOmniboxInput,
  OmarchyTheme,
  onEvent,
  sanitizeNavigableUrl,
} from "../shared/bridge";
import { clearChildren, createSafeIconImg, el, setIcon, setIconLabel } from "../shared/dom";
import { createSvgIcon } from "../shared/icons";
import { sanitizeEnum } from "../shared/sanitize";

export interface PaletteRow {
  kind: "tab" | "action" | "bookmark" | "history" | "url" | "search";
  id: string;
  title: string;
  subtitle: string;
  url: string;
  shortcut: string;
  badge: string;
}

const VALID_MODES = ["url", "newtab", "actions"] as const;
type PaletteMode = (typeof VALID_MODES)[number];
const VALID_ROW_KINDS = ["tab", "action", "bookmark", "history", "url", "search"] as const;

function sanitizeRow(raw: unknown): PaletteRow | null {
  if (!raw || typeof raw !== "object") return null;
  const r = raw as Record<string, unknown>;
  return {
    kind: sanitizeEnum(r.kind, VALID_ROW_KINDS, "url"),
    id: asText(r.id),
    title: asText(r.title),
    subtitle: asText(r.subtitle),
    url: asText(r.url),
    shortcut: asText(r.shortcut),
    badge: asText(r.badge),
  };
}

export function mountPalette(): () => void {
  const inputEl = document.getElementById("input") as HTMLInputElement | null;
  const resultsEl = document.getElementById("results");
  const modePillEl = document.getElementById("mode-pill");
  const modeIcoEl = document.getElementById("mode-ico");
  const extBtnEl = document.getElementById("btn-ext");
  const toggleActionsBtn = document.getElementById("toggle-actions");
  if (!inputEl || !resultsEl || !modePillEl || !modeIcoEl || !extBtnEl || !toggleActionsBtn) {
    return () => {};
  }

  let disposed = false;
  let mode: PaletteMode = "url";
  let rows: PaletteRow[] = [];
  let selected = 0;
  let activeProfile = "Default";
  let querySeq = 0;
  let lastRenderedQuery = "";

  setIcon(modeIcoEl, "search", 17);
  setIconLabel(extBtnEl, "puzzle", 14, "Extensions");

  function syncModeUi() {
    if (mode === "actions") {
      modePillEl!.classList.remove("hidden");
      inputEl!.placeholder = "Search actions and commands...";
    } else if (mode === "newtab") {
      modePillEl!.classList.add("hidden");
      inputEl!.placeholder = "Search, enter URL, or switch tab...";
    } else {
      modePillEl!.classList.add("hidden");
      inputEl!.placeholder = "Search or enter URL...";
    }
  }

  function buildRowIcon(r: PaletteRow): Node {
    if (r.kind === "action") return createSvgIcon("sparkle", 13);
    if (r.kind === "search") return createSvgIcon("search", 13);
    if (r.kind === "url") return createSvgIcon("globe", 13);
    if (r.kind === "bookmark") return createSvgIcon("bookmark", 13);
    const src = faviconSrc(activeProfile, r.url);
    const letter = initialLetter(r.url, r.title);
    return createSafeIconImg(src, letter, { wrapPlainSpan: true, errorUsesTextNode: true });
  }

  function updateSelectedClass(scrollIntoView: boolean) {
    if (rows.length === 0) return;
    const children = resultsEl!.children;
    for (let i = 0; i < children.length; i++) {
      const child = children[i] as HTMLElement | undefined;
      if (child) child.classList.toggle("selected", i === selected);
    }
    if (scrollIntoView) {
      const selEl = children[selected] as HTMLElement | undefined;
      selEl?.scrollIntoView?.({ block: "nearest" });
    }
  }

  function renderRows() {
    if (selected >= rows.length) selected = Math.max(0, rows.length - 1);
    clearChildren(resultsEl!);
    if (rows.length === 0) {
      resultsEl!.appendChild(
        el("div", "empty", "Type a URL, search query, or press Tab for Actions")
      );
      return;
    }

    const frag = document.createDocumentFragment();
    rows.forEach((r, idx) => {
      const rowEl = el("div", "row" + (idx === selected ? " selected" : ""));

      const ico = el("div", "row-ico");
      ico.appendChild(buildRowIcon(r));
      rowEl.appendChild(ico);

      const main = el("div", "row-main");
      main.appendChild(el("div", "row-title", r.title));
      if (r.subtitle) main.appendChild(el("div", "row-sub", r.subtitle));
      rowEl.appendChild(main);

      const right = el("div", "row-right");
      if (r.badge) right.appendChild(el("span", "row-badge", r.badge));
      if (r.shortcut) right.appendChild(el("kbd", undefined, r.shortcut));
      rowEl.appendChild(right);

      rowEl.onmouseenter = () => {
        if (selected !== idx) {
          selected = idx;
          updateSelectedClass(false);
        }
      };
      rowEl.onclick = (e) => {
        activateRow(r, e.shiftKey, e.altKey);
      };
      frag.appendChild(rowEl);
    });
    resultsEl!.appendChild(frag);
    const selEl = resultsEl!.children[selected] as HTMLElement | undefined;
    selEl?.scrollIntoView?.({ block: "nearest" });
  }

  function resolveSafeRowUrl(r: PaletteRow): string {
    if (r.kind === "bookmark" || r.kind === "history") {
      return sanitizeNavigableUrl(r.url);
    }
    if (r.kind === "search") {
      return sanitizeNavigableUrl(r.url, { allowLocalFile: true });
    }
    if (r.kind === "url") {
      return sanitizeNavigableUrl(r.url, {
        allowChrome: true,
        allowQiUi: true,
        allowAbout: true,
        allowLocalFile: true,
      });
    }
    return "";
  }

  async function activateRow(r: PaletteRow | undefined, asPeek: boolean, forceNewTab: boolean) {
    try {
      if (!r) {
        const q = inputEl!.value.trim();
        if (!q) {
          await invoke("palette.close");
          return;
        }
        if (isBlockedOmniboxInput(q)) return;
        await invoke("palette.close");
        if (asPeek) await invoke("peek.open", { url: q });
        else if (mode === "newtab" || forceNewTab) await invoke("tab.create", { url: q });
        else await invoke("tab.navigate", { url: q });
        return;
      }

      if (r.kind === "action") {
        await invoke("palette.execAction", { id: r.id });
        return;
      }
      if (r.kind === "tab") {
        await invoke("palette.close");
        await invoke("tab.select", { id: r.id });
        return;
      }

      const safeUrl = resolveSafeRowUrl(r);
      if (!safeUrl) return;
      await invoke("palette.close");
      if (asPeek) {
        await invoke("peek.open", { url: safeUrl });
      } else if (mode === "newtab" || forceNewTab) {
        await invoke("tab.create", { url: safeUrl });
      } else {
        await invoke("tab.navigate", { url: safeUrl });
      }
    } catch {
      // ignore RPC failure
    }
  }

  async function queryNow(): Promise<boolean> {
    const seq = ++querySeq;
    const q = inputEl!.value;
    let res: unknown = null;
    try {
      res = await invoke<PaletteRow[]>("palette.query", { query: q, mode });
    } catch {
      res = null;
    }
    if (disposed || seq !== querySeq) return false;
    lastRenderedQuery = q;
    rows = Array.isArray(res) ? (res.map(sanitizeRow).filter(Boolean) as PaletteRow[]) : [];
    selected = 0;
    renderRows();
    return true;
  }

  const onInput = () => {
    queryNow();
  };

  const onKeyDown = (e: KeyboardEvent) => {
    if (e.key === "Escape") {
      e.preventDefault();
      querySeq++;
      if (mode === "actions" && inputEl.value.trim() === "") {
        mode = "url";
        syncModeUi();
        queryNow();
      } else {
        invoke("palette.close").catch(() => {});
      }
      return;
    }
    if (e.key === "Tab" && inputEl.value.trim() === "") {
      e.preventDefault();
      mode = mode === "actions" ? "url" : "actions";
      syncModeUi();
      queryNow();
      return;
    }
    if (e.key === "Backspace" && mode === "actions" && inputEl.value === "") {
      e.preventDefault();
      mode = "url";
      syncModeUi();
      queryNow();
      return;
    }
    if (e.key === "ArrowDown" || (e.ctrlKey && e.key.toLowerCase() === "n")) {
      e.preventDefault();
      if (rows.length > 0) {
        selected = (selected + 1) % rows.length;
        updateSelectedClass(true);
      }
      return;
    }
    if (e.key === "ArrowUp" || (e.ctrlKey && e.key.toLowerCase() === "p")) {
      e.preventDefault();
      if (rows.length > 0) {
        selected = (selected + rows.length - 1) % rows.length;
        updateSelectedClass(true);
      }
      return;
    }
    if (e.key === "Enter") {
      e.preventDefault();
      const asPeek = e.shiftKey;
      const forceNewTab = e.altKey;
      if (lastRenderedQuery !== inputEl.value) {
        queryNow().then((current) => {
          if (current && !disposed) activateRow(rows[selected], asPeek, forceNewTab);
        });
      } else {
        activateRow(rows[selected], asPeek, forceNewTab);
      }
    }
  };

  const onToggleActions = () => {
    mode = mode === "actions" ? "url" : "actions";
    syncModeUi();
    inputEl.focus();
    queryNow();
  };

  const onExtClick = async () => {
    try {
      await invoke("palette.close");
      await invoke("ext.toggleBar", { open: true });
    } catch {
      // ignore RPC failure
    }
  };

  inputEl.addEventListener("input", onInput);
  inputEl.addEventListener("keydown", onKeyDown);
  toggleActionsBtn.addEventListener("click", onToggleActions);
  extBtnEl.addEventListener("click", onExtClick);

  const unsubs: Array<() => void> = [
    onEvent<OmarchyTheme>("theme", (t) => {
      if (!disposed) applyTheme(t);
    }),
    onEvent<{
      mode?: PaletteMode;
      url?: string;
      theme?: OmarchyTheme;
      results?: PaletteRow[];
    }>("open", (ev) => {
      if (disposed || !ev || typeof ev !== "object") return;
      if (ev.theme) applyTheme(ev.theme);
      mode = sanitizeEnum(ev.mode, VALID_MODES, "url");
      syncModeUi();
      inputEl.value = mode === "url" ? asText(ev.url) : "";
      lastRenderedQuery = "";
      querySeq++;
      rows = Array.isArray(ev.results)
        ? (ev.results.map(sanitizeRow).filter(Boolean) as PaletteRow[])
        : [];
      selected = 0;
      renderRows();
      inputEl.focus();
      if (mode === "url" && inputEl.value) inputEl.select();
    }),
  ];

  (async () => {
    try {
      const boot = await invoke("app.bootstrap");
      if (disposed || !boot || typeof boot !== "object") return;
      if (boot.theme) applyTheme(boot.theme);
      if (typeof boot.profiles?.active_profile === "string" && boot.profiles.active_profile) {
        activeProfile = boot.profiles.active_profile;
      }
    } catch {
      // ignore RPC failure on bootstrap
    }
  })();

  return () => {
    disposed = true;
    querySeq++;
    inputEl.removeEventListener("input", onInput);
    inputEl.removeEventListener("keydown", onKeyDown);
    toggleActionsBtn.removeEventListener("click", onToggleActions);
    extBtnEl.removeEventListener("click", onExtClick);
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountPalette();
}
