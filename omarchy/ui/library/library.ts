import {
  applyTheme,
  asText,
  BootstrapState,
  displayHost,
  faviconSrc,
  formatBytes,
  initialLetter,
  invoke,
  onEvent,
  sanitizeNavigableUrl,
  timeAgo,
} from "../shared/bridge";
import { clearChildren, createSafeIconImg, el, safeClosest, setIconLabel } from "../shared/dom";
import { createSvgIcon } from "../shared/icons";
import { clampFiniteInt, sanitizeEnum } from "../shared/sanitize";

const VALID_LIB_TABS = ["history", "bookmarks", "downloads", "archive"] as const;
type LibTab = (typeof VALID_LIB_TABS)[number];

interface BmNode {
  id?: string;
  title?: string;
  url?: string;
  folder?: string;
  is_folder?: boolean;
  children?: BmNode[];
}

export function mountLibrary(): () => void {
  const filterEl = document.getElementById("filter") as HTMLInputElement | null;
  const listEl = document.getElementById("list");
  const headActionsEl = document.getElementById("head-actions");
  const navHistory = document.getElementById("nav-history");
  const navBookmarks = document.getElementById("nav-bookmarks");
  const navDownloads = document.getElementById("nav-downloads");
  const navArchive = document.getElementById("nav-archive");
  if (
    !filterEl ||
    !listEl ||
    !headActionsEl ||
    !navHistory ||
    !navBookmarks ||
    !navDownloads ||
    !navArchive
  ) {
    return () => {};
  }

  setIconLabel(navHistory, "clock", 15, "History");
  setIconLabel(navBookmarks, "bookmark", 15, "Bookmarks");
  setIconLabel(navDownloads, "download", 15, "Downloads");
  setIconLabel(navArchive, "archive", 15, "Archive");

  let disposed = false;
  let boot: BootstrapState | null = null;
  let renderSeq = 0;

  const parseHashTab = (): LibTab => {
    const raw = typeof location !== "undefined" ? asText(location.hash).replace(/^#/, "") : "";
    return sanitizeEnum(raw, VALID_LIB_TABS, "history");
  };
  let currentTab: LibTab = parseHashTab();

  function syncNavActive() {
    document.querySelectorAll<HTMLButtonElement>(".nav-item").forEach((b) => {
      b.classList.toggle("active", b.dataset.tab === currentTab);
    });
  }

  function setTab(tab: LibTab, updateHash = true) {
    currentTab = sanitizeEnum(tab, VALID_LIB_TABS, "history");
    if (updateHash && typeof location !== "undefined" && location.hash !== `#${currentTab}`) {
      location.hash = currentTab;
    }
    syncNavActive();
    render();
  }

  const navButtons = Array.from(document.querySelectorAll<HTMLButtonElement>(".nav-item"));
  for (const b of navButtons) {
    b.onclick = () => {
      const next = sanitizeEnum(b.dataset.tab, VALID_LIB_TABS, "history");
      setTab(next, true);
    };
  }

  const onFilterInput = () => {
    render();
  };
  const onHashChange = () => {
    const raw = typeof location !== "undefined" ? asText(location.hash).replace(/^#/, "") : "";
    if ((VALID_LIB_TABS as readonly string[]).includes(raw) && raw !== currentTab) {
      setTab(raw as LibTab, false);
    }
  };
  filterEl.addEventListener("input", onFilterInput);
  window.addEventListener("hashchange", onHashChange);

  function commitList(frag: DocumentFragment, actionsFrag?: DocumentFragment) {
    clearChildren(headActionsEl!);
    if (actionsFrag) headActionsEl!.appendChild(actionsFrag);
    clearChildren(listEl!);
    listEl!.appendChild(frag);
  }

  async function render() {
    if (!boot || disposed) return;
    const seq = ++renderSeq;
    const q = filterEl!.value.trim();
    const prof = asText(boot.profiles?.active_profile) || "Default";

    if (currentTab === "history") {
      let rows: Array<{ url?: string; title?: string; visits?: number; last_visit?: number }> | null = null;
      try {
        rows = await invoke<Array<{ url?: string; title?: string; visits?: number; last_visit?: number }>>(
          "library.history",
          { query: q }
        );
      } catch {
        rows = null;
      }
      if (disposed || seq !== renderSeq) return;

      const frag = document.createDocumentFragment();
      if (!Array.isArray(rows) || rows.length === 0) {
        frag.appendChild(el("div", "empty", "No history matches"));
        commitList(frag);
        return;
      }
      for (const r of rows) {
        if (!r || typeof r !== "object") continue;
        const urlStr = asText(r.url);
        const titleStr = asText(r.title);
        const row = el("div", "item");

        const ico = el("div", "item-ico");
        ico.appendChild(createSafeIconImg(faviconSrc(prof, urlStr), initialLetter(urlStr, titleStr)));
        row.appendChild(ico);

        const main = el("div", "item-main");
        main.appendChild(el("div", "item-title", titleStr || urlStr));
        main.appendChild(el("div", "item-url", urlStr));
        row.appendChild(main);

        row.appendChild(el("span", "item-meta", timeAgo(Number(r.last_visit))));
        row.onclick = (e) => {
          const safeUrl = sanitizeNavigableUrl(urlStr);
          if (!safeUrl) return;
          if (e.shiftKey) invoke("peek.open", { url: safeUrl }).catch(() => {});
          else invoke("tab.create", { url: safeUrl }).catch(() => {});
        };
        frag.appendChild(row);
      }
      commitList(frag);
      return;
    }

    if (currentTab === "bookmarks") {
      let roots: BmNode[] | null = null;
      try {
        roots = await invoke<BmNode[]>("library.bookmarks");
      } catch {
        roots = null;
      }
      if (disposed || seq !== renderSeq) return;

      const ql = q.toLowerCase();
      let count = 0;
      const frag = document.createDocumentFragment();
      const visited = new Set<object>();
      const MAX_DEPTH = 32;

      const walk = (nodes: BmNode[], groupTitle: string, depth: number) => {
        if (!Array.isArray(nodes) || depth > MAX_DEPTH) return;
        const links = nodes.filter((n) => {
          if (!n || typeof n !== "object" || n.is_folder) return false;
          const t = asText(n.title).toLowerCase();
          const u = asText(n.url).toLowerCase();
          return !ql || t.includes(ql) || u.includes(ql);
        });
        if (links.length > 0) {
          frag.appendChild(el("div", "folder-hd", groupTitle));
          for (const b of links) {
            count++;
            const urlStr = asText(b.url);
            const titleStr = asText(b.title);
            const row = el("div", "item");

            const ico = el("div", "item-ico");
            ico.appendChild(createSafeIconImg(faviconSrc(prof, urlStr), initialLetter(urlStr, titleStr)));
            row.appendChild(ico);

            const main = el("div", "item-main");
            main.appendChild(el("div", "item-title", titleStr || displayHost(urlStr)));
            main.appendChild(el("div", "item-url", urlStr));
            row.appendChild(main);

            const btns = el("div", "item-btns");
            const favBtn = el("button", "btn-sm", "Add to Favorites");
            favBtn.type = "button";
            favBtn.dataset.fav = "1";
            btns.appendChild(favBtn);
            row.appendChild(btns);

            row.onclick = (e) => {
              const safeUrl = sanitizeNavigableUrl(urlStr);
              if (safeClosest(e.target, "[data-fav]")) {
                e.stopPropagation();
                if (safeUrl) invoke("fav.add", { url: safeUrl, title: titleStr }).catch(() => {});
                return;
              }
              if (!safeUrl) return;
              if (e.shiftKey) invoke("peek.open", { url: safeUrl }).catch(() => {});
              else invoke("tab.create", { url: safeUrl }).catch(() => {});
            };
            frag.appendChild(row);
          }
        }
        for (const n of nodes) {
          if (!n || typeof n !== "object" || !n.is_folder || !Array.isArray(n.children) || n.children.length === 0) {
            continue;
          }
          if (visited.has(n)) continue;
          visited.add(n);
          const nTitle = asText(n.title);
          walk(n.children, groupTitle ? `${groupTitle} / ${nTitle}` : nTitle, depth + 1);
        }
      };

      if (Array.isArray(roots)) walk(roots, "", 0);
      if (count === 0) frag.appendChild(el("div", "empty", "No bookmarks found"));
      commitList(frag);
      return;
    }

    if (currentTab === "downloads") {
      const allDls = Array.isArray(boot.downloads) ? boot.downloads : [];
      const ql = q.toLowerCase();
      const dls = allDls.filter((d) => d && typeof d === "object" && (!ql || asText(d.filename).toLowerCase().includes(ql)));
      const frag = document.createDocumentFragment();
      if (dls.length === 0) {
        frag.appendChild(el("div", "empty", "No downloads yet"));
        commitList(frag);
        return;
      }
      for (const d of dls) {
        const total = typeof d.total === "number" && Number.isFinite(d.total) ? d.total : 0;
        const received = typeof d.received === "number" && Number.isFinite(d.received) ? d.received : 0;
        const pct = total > 0 ? clampFiniteInt((received / total) * 100, 0, 100, 0) : 0;
        const status = d.state === 1 ? "Complete" : d.state === 2 ? "Canceled" : `${pct}%`;

        const row = el("div", "item");
        const ico = el("div", "item-ico");
        ico.appendChild(createSvgIcon("download", 14));
        row.appendChild(ico);

        const main = el("div", "item-main");
        main.appendChild(el("div", "item-title", asText(d.filename)));
        const meta = `${formatBytes(received)}${total > 0 ? ` / ${formatBytes(total)}` : ""} · ${status}`;
        main.appendChild(el("div", "item-url", meta));
        if (d.state === 0) {
          const bar = el("div", "progress-bar");
          const fill = el("div", "progress-fill");
          fill.style.width = `${pct}%`;
          bar.appendChild(fill);
          main.appendChild(bar);
        }
        row.appendChild(main);

        const btns = el("div", "item-btns");
        if (d.state === 1) {
          const fullPath = asText(d.full_path);
          const openBtn = el("button", "btn-sm", "Open");
          openBtn.type = "button";
          openBtn.dataset.open = "1";
          openBtn.addEventListener("click", (e) => {
            e.stopPropagation();
            invoke("download.open", { path: fullPath }).catch(() => {});
          });
          const revBtn = el("button", "btn-sm", "Folder");
          revBtn.type = "button";
          revBtn.dataset.reveal = "1";
          revBtn.addEventListener("click", (e) => {
            e.stopPropagation();
            invoke("download.reveal", { path: fullPath }).catch(() => {});
          });
          btns.append(openBtn, revBtn);
        }
        row.appendChild(btns);
        frag.appendChild(row);
      }
      commitList(frag);
      return;
    }

    if (currentTab === "archive") {
      const archive = Array.isArray(boot.workspace?.archive) ? boot.workspace.archive : [];
      const actionsFrag = document.createDocumentFragment();
      if (archive.length > 0) {
        const clearBtn = el("button", "btn-sm danger", "Clear Archive");
        clearBtn.type = "button";
        clearBtn.onclick = () => { invoke("tab.clearArchive").catch(() => {}); };
        actionsFrag.appendChild(clearBtn);
      }
      const ql = q.toLowerCase();
      const items = archive.filter(
        (a) =>
          a &&
          typeof a === "object" &&
          (!ql || asText(a.title).toLowerCase().includes(ql) || asText(a.url).toLowerCase().includes(ql))
      );
      const frag = document.createDocumentFragment();
      if (items.length === 0) {
        frag.appendChild(el("div", "empty", "Archive is empty"));
        commitList(frag, actionsFrag);
        return;
      }
      for (const a of items) {
        const urlStr = asText(a.url);
        const titleStr = asText(a.title);
        const idStr = asText(a.id);
        const row = el("div", "item");

        const ico = el("div", "item-ico");
        ico.appendChild(createSafeIconImg(faviconSrc(prof, urlStr), initialLetter(urlStr, titleStr)));
        row.appendChild(ico);

        const main = el("div", "item-main");
        main.appendChild(el("div", "item-title", titleStr || urlStr));
        main.appendChild(el("div", "item-url", `${asText(a.space_name)} · ${displayHost(urlStr)}`));
        row.appendChild(main);

        row.appendChild(el("span", "item-meta", timeAgo(Number(a.archived_at))));

        const btns = el("div", "item-btns");
        const restoreBtn = el("button", "btn-sm", "Restore");
        restoreBtn.type = "button";
        restoreBtn.dataset.restore = "1";
        restoreBtn.addEventListener("click", (e) => {
          e.stopPropagation();
          invoke("tab.restoreArchived", { id: idStr }).catch(() => {});
        });
        btns.appendChild(restoreBtn);
        row.appendChild(btns);

        row.onclick = () => { invoke("tab.restoreArchived", { id: idStr }).catch(() => {}); };
        frag.appendChild(row);
      }
      commitList(frag, actionsFrag);
    }
  }

  const unsubs: Array<() => void> = [
    onEvent<BootstrapState>("state", (next) => {
      if (disposed || !next || typeof next !== "object") return;
      const prevProfile = asText(boot?.profiles?.active_profile);
      const nextProfile = asText(next.profiles?.active_profile);
      boot = next;
      applyTheme(boot.theme);
      if (currentTab === "archive" || nextProfile !== prevProfile) {
        render();
      }
    }),
    onEvent("downloads", (dls) => {
      if (disposed || !boot || !Array.isArray(dls)) return;
      boot.downloads = dls;
      if (currentTab === "downloads") render();
    }),
    onEvent("theme", (t) => {
      if (!disposed) applyTheme(t);
    }),
  ];

  (async () => {
    try {
      const b = await invoke<BootstrapState>("app.bootstrap");
      if (!disposed && b && typeof b === "object") {
        boot = b;
        applyTheme(boot.theme);
        setTab(currentTab, false);
      }
    } catch {
      // ignore RPC failure on bootstrap
    }
  })();

  return () => {
    disposed = true;
    filterEl.removeEventListener("input", onFilterInput);
    window.removeEventListener("hashchange", onHashChange);
    for (const b of navButtons) b.onclick = null;
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountLibrary();
}
