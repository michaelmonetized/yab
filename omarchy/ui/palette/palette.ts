import {
  applyTheme,
  escapeHtml,
  faviconSrc,
  initialLetter,
  invoke,
  OmarchyTheme,
  onEvent,
} from "../shared/bridge";
import { Icons } from "../shared/icons";

interface PaletteRow {
  kind: "tab" | "action" | "bookmark" | "history" | "url" | "search";
  id: string;
  title: string;
  subtitle: string;
  url: string;
  shortcut: string;
  badge: string;
}

const inputEl = document.getElementById("input") as HTMLInputElement;
const resultsEl = document.getElementById("results")!;
const modePillEl = document.getElementById("mode-pill")!;
const modeIcoEl = document.getElementById("mode-ico")!;
const extBtnEl = document.getElementById("btn-ext")!;
const toggleActionsBtn = document.getElementById("toggle-actions")!;

let mode: "url" | "newtab" | "actions" = "url";
let rows: PaletteRow[] = [];
let selected = 0;
let activeProfile = "Default";
let querySeq = 0;
let lastRenderedQuery = "";

modeIcoEl.innerHTML = Icons.search(17);
extBtnEl.innerHTML = `${Icons.puzzle(14)}<span>Extensions</span>`;

function syncModeUi() {
  if (mode === "actions") {
    modePillEl.classList.remove("hidden");
    inputEl.placeholder = "Search actions and commands...";
  } else if (mode === "newtab") {
    modePillEl.classList.add("hidden");
    inputEl.placeholder = "Search, enter URL, or switch tab...";
  } else {
    modePillEl.classList.add("hidden");
    inputEl.placeholder = "Search or enter URL...";
  }
}

function rowIcon(r: PaletteRow): string {
  if (r.kind === "action") return Icons.sparkle(13);
  if (r.kind === "search") return Icons.search(13);
  if (r.kind === "url") return Icons.globe(13);
  if (r.kind === "bookmark") return Icons.bookmark(13);
  const src = faviconSrc(activeProfile, r.url);
  const letter = escapeHtml(initialLetter(r.url, r.title));
  if (!src) return `<span>${letter}</span>`;
  return `<img src="${escapeHtml(src)}" onerror="this.replaceWith(document.createTextNode('${letter}'))" />`;
}

function renderRows() {
  if (selected >= rows.length) selected = Math.max(0, rows.length - 1);
  if (rows.length === 0) {
    resultsEl.innerHTML = `<div class="empty">Type a URL, search query, or press Tab for Actions</div>`;
    return;
  }
  resultsEl.innerHTML = "";
  rows.forEach((r, idx) => {
    const el = document.createElement("div");
    el.className = "row" + (idx === selected ? " selected" : "");
    el.innerHTML = `
      <div class="row-ico">${rowIcon(r)}</div>
      <div class="row-main">
        <div class="row-title">${escapeHtml(r.title)}</div>
        ${r.subtitle ? `<div class="row-sub">${escapeHtml(r.subtitle)}</div>` : ""}
      </div>
      <div class="row-right">
        ${r.badge ? `<span class="row-badge">${escapeHtml(r.badge)}</span>` : ""}
        ${r.shortcut ? `<kbd>${escapeHtml(r.shortcut)}</kbd>` : ""}
      </div>
    `;
    el.onmouseenter = () => {
      if (selected !== idx) {
        selected = idx;
        renderRows();
      }
    };
    el.onclick = (e) => activateRow(r, e.shiftKey, e.altKey);
    resultsEl.appendChild(el);
  });
  const selEl = resultsEl.children[selected] as HTMLElement | undefined;
  selEl?.scrollIntoView({ block: "nearest" });
}

async function activateRow(r: PaletteRow | undefined, asPeek: boolean, forceNewTab: boolean) {
  if (!r) {
    const q = inputEl.value.trim();
    if (!q) { await invoke("palette.close"); return; }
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
  await invoke("palette.close");
  if (asPeek) {
    await invoke("peek.open", { url: r.url });
  } else if (mode === "newtab" || forceNewTab) {
    await invoke("tab.create", { url: r.url });
  } else {
    await invoke("tab.navigate", { url: r.url });
  }
}

async function queryNow() {
  const seq = ++querySeq;
  const q = inputEl.value;
  const res = await invoke<PaletteRow[]>("palette.query", { query: q, mode });
  if (seq !== querySeq) return;
  lastRenderedQuery = q;
  rows = Array.isArray(res) ? res : [];
  selected = 0;
  renderRows();
}

inputEl.addEventListener("input", () => { queryNow(); });

inputEl.addEventListener("keydown", (e) => {
  if (e.key === "Escape") {
    e.preventDefault();
    if (mode === "actions" && inputEl.value.trim() === "") {
      mode = "url";
      syncModeUi();
      queryNow();
    } else {
      invoke("palette.close");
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
    if (rows.length) { selected = (selected + 1) % rows.length; renderRows(); }
    return;
  }
  if (e.key === "ArrowUp" || (e.ctrlKey && e.key.toLowerCase() === "p")) {
    e.preventDefault();
    if (rows.length) { selected = (selected + rows.length - 1) % rows.length; renderRows(); }
    return;
  }
  if (e.key === "Enter") {
    e.preventDefault();
    const asPeek = e.shiftKey;
    const forceNewTab = e.altKey;
    if (lastRenderedQuery !== inputEl.value) {
      queryNow().then(() => activateRow(rows[selected], asPeek, forceNewTab));
    } else {
      activateRow(rows[selected], asPeek, forceNewTab);
    }
  }
});

toggleActionsBtn.addEventListener("click", () => {
  mode = mode === "actions" ? "url" : "actions";
  syncModeUi();
  inputEl.focus();
  queryNow();
});

extBtnEl.addEventListener("click", async () => {
  await invoke("palette.close");
  await invoke("ext.toggleBar", { open: true });
});

async function init() {
  const boot = await invoke("app.bootstrap");
  if (boot?.theme) applyTheme(boot.theme);
  if (boot?.profiles?.active_profile) activeProfile = boot.profiles.active_profile;

  onEvent<OmarchyTheme>("theme", (t) => applyTheme(t));
  onEvent<{ mode: "url" | "newtab" | "actions"; url: string; theme: OmarchyTheme; results: PaletteRow[] }>(
    "open",
    (ev) => {
      if (ev.theme) applyTheme(ev.theme);
      mode = ev.mode || "url";
      syncModeUi();
      inputEl.value = mode === "url" ? (ev.url || "") : "";
      lastRenderedQuery = "";
      querySeq++;
      rows = Array.isArray(ev.results) ? ev.results : [];
      selected = 0;
      renderRows();
      inputEl.focus();
      if (mode === "url" && inputEl.value) inputEl.select();
    }
  );
}

init();
