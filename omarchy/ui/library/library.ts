import {
  applyTheme,
  BootstrapState,
  displayHost,
  escapeHtml,
  faviconSrc,
  formatBytes,
  initialLetter,
  invoke,
  onEvent,
  timeAgo,
} from "../shared/bridge";
import { Icons } from "../shared/icons";

type LibTab = "history" | "bookmarks" | "downloads" | "archive";

const filterEl = document.getElementById("filter") as HTMLInputElement;
const listEl = document.getElementById("list")!;
const headActionsEl = document.getElementById("head-actions")!;

document.getElementById("nav-history")!.innerHTML = `${Icons.clock(15)}<span>History</span>`;
document.getElementById("nav-bookmarks")!.innerHTML = `${Icons.bookmark(15)}<span>Bookmarks</span>`;
document.getElementById("nav-downloads")!.innerHTML = `${Icons.download(15)}<span>Downloads</span>`;
document.getElementById("nav-archive")!.innerHTML = `${Icons.archive(15)}<span>Archive</span>`;

let boot: BootstrapState | null = null;
let currentTab: LibTab = (location.hash.replace("#", "") as LibTab) || "history";
if (!["history", "bookmarks", "downloads", "archive"].includes(currentTab)) currentTab = "history";

function setTab(tab: LibTab) {
  currentTab = tab;
  location.hash = tab;
  document.querySelectorAll<HTMLButtonElement>(".nav-item").forEach((b) => {
    b.classList.toggle("active", b.dataset.tab === tab);
  });
  render();
}

document.querySelectorAll<HTMLButtonElement>(".nav-item").forEach((b) => {
  b.onclick = () => setTab(b.dataset.tab as LibTab);
});
filterEl.addEventListener("input", () => render());
window.addEventListener("hashchange", () => {
  const h = location.hash.replace("#", "") as LibTab;
  if (["history", "bookmarks", "downloads", "archive"].includes(h)) setTab(h);
});

async function render() {
  if (!boot) return;
  const q = filterEl.value.trim();
  const prof = boot.profiles.active_profile || "Default";
  headActionsEl.innerHTML = "";
  listEl.innerHTML = "";

  if (currentTab === "history") {
    const rows = await invoke<Array<{ url: string; title: string; visits: number; last_visit: number }>>("library.history", { query: q });
    if (!rows || rows.length === 0) {
      listEl.innerHTML = `<div class="empty">No history matches</div>`;
      return;
    }
    for (const r of rows) {
      const el = document.createElement("div");
      el.className = "item";
      const src = faviconSrc(prof, r.url);
      const letter = escapeHtml(initialLetter(r.url, r.title));
      el.innerHTML = `
        <div class="item-ico">${src ? `<img src="${escapeHtml(src)}" onerror="this.replaceWith(document.createTextNode('${letter}'))" />` : letter}</div>
        <div class="item-main">
          <div class="item-title">${escapeHtml(r.title || r.url)}</div>
          <div class="item-url">${escapeHtml(r.url)}</div>
        </div>
        <span class="item-meta">${timeAgo(r.last_visit)}</span>
      `;
      el.onclick = (e) => {
        if (e.shiftKey) invoke("peek.open", { url: r.url });
        else invoke("tab.create", { url: r.url });
      };
      listEl.appendChild(el);
    }
    return;
  }

  if (currentTab === "bookmarks") {
    interface BmNode { id: string; title: string; url: string; folder: string; is_folder: boolean; children: BmNode[]; }
    const roots = await invoke<BmNode[]>("library.bookmarks");
    const ql = q.toLowerCase();
    let count = 0;

    const walk = (nodes: BmNode[], groupTitle: string) => {
      const links = nodes.filter((n) => !n.is_folder && (!ql || n.title.toLowerCase().includes(ql) || n.url.toLowerCase().includes(ql)));
      if (links.length > 0) {
        const hd = document.createElement("div");
        hd.className = "folder-hd";
        hd.textContent = groupTitle;
        listEl.appendChild(hd);
        for (const b of links) {
          count++;
          const el = document.createElement("div");
          el.className = "item";
          const src = faviconSrc(prof, b.url);
          const letter = escapeHtml(initialLetter(b.url, b.title));
          el.innerHTML = `
            <div class="item-ico">${src ? `<img src="${escapeHtml(src)}" onerror="this.replaceWith(document.createTextNode('${letter}'))" />` : letter}</div>
            <div class="item-main">
              <div class="item-title">${escapeHtml(b.title || displayHost(b.url))}</div>
              <div class="item-url">${escapeHtml(b.url)}</div>
            </div>
            <div class="item-btns">
              <button class="btn-sm" data-fav="1">Add to Favorites</button>
            </div>
          `;
          el.onclick = (e) => {
            if ((e.target as HTMLElement).closest("[data-fav]")) {
              e.stopPropagation();
              invoke("fav.add", { url: b.url, title: b.title });
              return;
            }
            if (e.shiftKey) invoke("peek.open", { url: b.url });
            else invoke("tab.create", { url: b.url });
          };
          listEl.appendChild(el);
        }
      }
      for (const n of nodes) {
        if (n.is_folder && n.children?.length) {
          walk(n.children, groupTitle ? `${groupTitle} / ${n.title}` : n.title);
        }
      }
    };
    if (Array.isArray(roots)) walk(roots, "");
    if (count === 0) listEl.innerHTML = `<div class="empty">No bookmarks found</div>`;
    return;
  }

  if (currentTab === "downloads") {
    const dls = boot.downloads.filter((d) => !q || d.filename.toLowerCase().includes(q.toLowerCase()));
    if (dls.length === 0) {
      listEl.innerHTML = `<div class="empty">No downloads yet</div>`;
      return;
    }
    for (const d of dls) {
      const pct = d.total > 0 ? Math.min(100, Math.round((d.received / d.total) * 100)) : 0;
      const status = d.state === 1 ? "Complete" : d.state === 2 ? "Canceled" : `${pct}%`;
      const el = document.createElement("div");
      el.className = "item";
      el.innerHTML = `
        <div class="item-ico">${Icons.download(14)}</div>
        <div class="item-main">
          <div class="item-title">${escapeHtml(d.filename)}</div>
          <div class="item-url">${formatBytes(d.received)}${d.total > 0 ? ` / ${formatBytes(d.total)}` : ""} · ${status}</div>
          ${d.state === 0 ? `<div class="progress-bar"><div class="progress-fill" style="width:${pct}%"></div></div>` : ""}
        </div>
        <div class="item-btns">
          ${d.state === 1 ? `<button class="btn-sm" data-open="1">Open</button><button class="btn-sm" data-reveal="1">Folder</button>` : ""}
        </div>
      `;
      el.querySelector("[data-open]")?.addEventListener("click", (e) => { e.stopPropagation(); invoke("download.open", { path: d.full_path }); });
      el.querySelector("[data-reveal]")?.addEventListener("click", (e) => { e.stopPropagation(); invoke("download.reveal", { path: d.full_path }); });
      listEl.appendChild(el);
    }
    return;
  }

  if (currentTab === "archive") {
    if (boot.workspace.archive.length > 0) {
      const clearBtn = document.createElement("button");
      clearBtn.className = "btn-sm danger";
      clearBtn.textContent = "Clear Archive";
      clearBtn.onclick = () => invoke("tab.clearArchive");
      headActionsEl.appendChild(clearBtn);
    }
    const items = boot.workspace.archive.filter(
      (a) => !q || a.title.toLowerCase().includes(q.toLowerCase()) || a.url.toLowerCase().includes(q.toLowerCase())
    );
    if (items.length === 0) {
      listEl.innerHTML = `<div class="empty">Archive is empty</div>`;
      return;
    }
    for (const a of items) {
      const el = document.createElement("div");
      el.className = "item";
      const src = faviconSrc(prof, a.url);
      const letter = escapeHtml(initialLetter(a.url, a.title));
      el.innerHTML = `
        <div class="item-ico">${src ? `<img src="${escapeHtml(src)}" onerror="this.replaceWith(document.createTextNode('${letter}'))" />` : letter}</div>
        <div class="item-main">
          <div class="item-title">${escapeHtml(a.title || a.url)}</div>
          <div class="item-url">${escapeHtml(a.space_name || "")} · ${escapeHtml(displayHost(a.url))}</div>
        </div>
        <span class="item-meta">${timeAgo(a.archived_at)}</span>
        <div class="item-btns">
          <button class="btn-sm" data-restore="1">Restore</button>
        </div>
      `;
      el.querySelector("[data-restore]")!.addEventListener("click", (e) => {
        e.stopPropagation();
        invoke("tab.restoreArchived", { id: a.id });
      });
      el.onclick = () => invoke("tab.restoreArchived", { id: a.id });
      listEl.appendChild(el);
    }
  }
}

async function init() {
  boot = await invoke<BootstrapState>("app.bootstrap");
  if (boot) {
    applyTheme(boot.theme);
    setTab(currentTab);
  }
  onEvent<BootstrapState>("state", (next) => {
    boot = next;
    applyTheme(boot.theme);
    render();
  });
  onEvent("downloads", (dls) => {
    if (boot) { boot.downloads = dls; if (currentTab === "downloads") render(); }
  });
  onEvent("theme", (t) => applyTheme(t));
}

init();
