import {
  applyTheme,
  BootstrapState,
  displayHost,
  escapeHtml,
  extIconSrc,
  faviconSrc,
  FolderItem,
  initialLetter,
  invoke,
  onEvent,
  spaceColorHex,
  SpaceItem,
  TabModel,
} from "../shared/bridge";
import { Icons } from "../shared/icons";

const COLOR_KEYS = ["accent", "blue", "magenta", "green", "cyan", "yellow", "orange", "red"];

let state: BootstrapState | null = null;
let copiedUrl = false;
let copyTimer: number | null = null;
let leaveTimer: number | null = null;
let openMenuEl: HTMLElement | null = null;
let openPopover: null | { kind: "space"; editId?: string } | { kind: "site" } | { kind: "folder"; spaceId: string; editId?: string } = null;
let dragTabId: string | null = null;
let resizing = false;

const appEl = document.getElementById("app")!;

function activeSpace(): SpaceItem | undefined {
  if (!state) return undefined;
  return state.workspace.spaces.find((s) => s.id === state!.workspace.active_space_id) || state.workspace.spaces[0];
}

function activeTab(): TabModel | undefined {
  if (!state) return undefined;
  return state.workspace.tabs.find((t) => t.id === state!.workspace.active_tab_id);
}

function closeMenus() {
  if (openMenuEl) { openMenuEl.remove(); openMenuEl = null; }
}

function showContextMenu(x: number, y: number, items: Array<{ label?: string; shortcut?: string; danger?: boolean; sep?: boolean; header?: string; onClick?: () => void }>) {
  closeMenus();
  const menu = document.createElement("div");
  menu.className = "ctx-menu";
  for (const item of items) {
    if (item.sep) {
      const sep = document.createElement("div");
      sep.className = "ctx-sep";
      menu.appendChild(sep);
      continue;
    }
    if (item.header) {
      const h = document.createElement("div");
      h.className = "ctx-label";
      h.textContent = item.header;
      menu.appendChild(h);
      continue;
    }
    const btn = document.createElement("button");
    btn.className = "ctx-item" + (item.danger ? " danger" : "");
    btn.innerHTML = `<span>${escapeHtml(item.label || "")}</span>${item.shortcut ? `<kbd>${escapeHtml(item.shortcut)}</kbd>` : ""}`;
    btn.onclick = (e) => {
      e.stopPropagation();
      closeMenus();
      item.onClick?.();
    };
    menu.appendChild(btn);
  }
  document.body.appendChild(menu);
  const r = menu.getBoundingClientRect();
  const left = Math.min(window.innerWidth - r.width - 6, Math.max(6, x));
  const top = Math.min(window.innerHeight - r.height - 6, Math.max(6, y));
  menu.style.left = `${left}px`;
  menu.style.top = `${top}px`;
  openMenuEl = menu;
}

document.addEventListener("click", () => closeMenus());
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape") {
    closeMenus();
    if (openPopover) { openPopover = null; render(); }
  }
});

// Sidebar Peek hover leave grace
document.addEventListener("mouseenter", () => {
  if (leaveTimer) { clearTimeout(leaveTimer); leaveTimer = null; }
});
document.addEventListener("mouseleave", () => {
  if (!state || state.sidebar.pinned || !state.sidebar.peeking) return;
  if (openMenuEl || openPopover || resizing) return;
  leaveTimer = window.setTimeout(() => {
    invoke("sidebar.peek", { open: false });
  }, 190);
});

function renderFaviconHtml(profile: string, url: string, title: string, iconUrl?: string): string {
  const src = faviconSrc(profile, url, iconUrl);
  const letter = escapeHtml(initialLetter(url, title));
  if (!src) return `<span>${letter}</span>`;
  return `<img src="${escapeHtml(src)}" onerror="this.replaceWith(document.createTextNode('${letter}'))" />`;
}

function renderTabRow(tab: TabModel, profile: string): HTMLElement {
  const isActive = state!.workspace.active_tab_id === tab.id;
  const isSplit = state!.workspace.split_tab_id === tab.id;
  const row = document.createElement("div");
  row.className = "tab-row" +
    (isActive ? " active" : "") +
    (isSplit ? " split" : "") +
    (tab.sleeping && !isActive ? " sleeping" : "");
  row.draggable = true;
  row.title = `${tab.title || tab.url}\n${tab.url}`;

  const iconHtml = tab.loading
    ? `<span class="spinner"></span>`
    : `<span class="tab-ico">${renderFaviconHtml(profile, tab.url, tab.title, tab.favicon)}</span>`;

  const showReset = tab.pinned && tab.pinned_url && tab.url !== tab.pinned_url;

  row.innerHTML = `
    ${iconHtml}
    <span class="tab-title">${escapeHtml(tab.title || displayHost(tab.url) || "New Tab")}</span>
    <span class="tab-actions">
      ${tab.muted ? `<button class="tab-act-btn always" data-act="mute" title="Unmute">${Icons.mute(12)}</button>` : ""}
      ${isSplit ? `<button class="tab-act-btn always" data-act="unsplit" title="Exit Split View">${Icons.split(12)}</button>` : ""}
      ${showReset ? `<button class="tab-act-btn always" data-act="reset" title="Back to pinned address">${Icons.reset(12)}</button>` : ""}
      <button class="tab-act-btn" data-act="close" title="${tab.pinned ? "Unload tab" : "Close tab"}">${Icons.close(12)}</button>
    </span>
  `;

  row.onclick = (e) => {
    const btn = (e.target as HTMLElement).closest("[data-act]") as HTMLElement | null;
    if (btn) {
      e.stopPropagation();
      const act = btn.dataset.act;
      if (act === "close") invoke("tab.close", { id: tab.id });
      else if (act === "mute") invoke("tab.mute", { id: tab.id });
      else if (act === "reset") invoke("tab.resetPinned", { id: tab.id });
      else if (act === "unsplit") invoke("split.close");
      return;
    }
    invoke("tab.select", { id: tab.id });
  };

  row.onauxclick = (e) => {
    if (e.button === 1) {
      e.preventDefault();
      invoke("tab.close", { id: tab.id });
    }
  };

  row.oncontextmenu = (e) => {
    e.preventDefault();
    const otherSpaces = state!.workspace.spaces.filter((s) => s.id !== tab.space_id);
    const items: any[] = [
      { label: tab.pinned ? "Unpin Tab" : "Pin Tab", shortcut: "Ctrl+D", onClick: () => invoke("tab.pin", { id: tab.id }) },
      ...(showReset ? [{ label: "Back to Pinned URL", onClick: () => invoke("tab.resetPinned", { id: tab.id }) }] : []),
      { label: "Add to Favorites", onClick: () => invoke("fav.add", { url: tab.url, title: tab.title, favicon: tab.favicon }) },
      { label: isSplit ? "Close Split View" : "Open in Split View", shortcut: "Ctrl+Alt+S", onClick: () => invoke("split.toggle", { tab_id: tab.id }) },
      { label: "Duplicate Tab", onClick: () => invoke("tab.duplicate", { id: tab.id }) },
      { label: tab.muted ? "Unmute Tab" : "Mute Tab", shortcut: "Ctrl+M", onClick: () => invoke("tab.mute", { id: tab.id }) },
      { label: "Copy URL", shortcut: "Ctrl+Shift+C", onClick: () => invoke("tab.copyUrl", { url: tab.url }) },
      { label: "Open in Chrome Host (Extensions)", onClick: () => invoke("tab.openInChromeHost", { id: tab.id }) },
    ];
    if (otherSpaces.length > 0) {
      items.push({ sep: true }, { header: "Move to Space" });
      for (const sp of otherSpaces) {
        items.push({
          label: sp.name,
          onClick: () => invoke("tab.move", { id: tab.id, space_id: sp.id, folder_id: "", pinned: tab.pinned }),
        });
      }
    }
    items.push({ sep: true }, { label: tab.pinned ? "Unload Tab" : "Close Tab", shortcut: "Ctrl+W", danger: !tab.pinned, onClick: () => invoke("tab.close", { id: tab.id }) });
    showContextMenu(e.clientX, e.clientY, items);
  };

  row.ondragstart = (e) => {
    dragTabId = tab.id;
    row.classList.add("dragging");
    e.dataTransfer?.setData("text/plain", tab.id);
  };
  row.ondragend = () => {
    dragTabId = null;
    row.classList.remove("dragging");
  };
  row.ondragover = (e) => {
    if (!dragTabId || dragTabId === tab.id) return;
    e.preventDefault();
    row.classList.add("drag-over");
  };
  row.ondragleave = () => row.classList.remove("drag-over");
  row.ondrop = (e) => {
    e.preventDefault();
    row.classList.remove("drag-over");
    if (!dragTabId || dragTabId === tab.id) return;
    const idx = state!.workspace.tabs.findIndex((t) => t.id === tab.id);
    invoke("tab.move", { id: dragTabId, space_id: tab.space_id, folder_id: tab.folder_id, pinned: tab.pinned, index: idx });
  };

  return row;
}

function renderFolderTree(spaceId: string, parentId: string, profile: string): DocumentFragment {
  const frag = document.createDocumentFragment();
  const folders = state!.workspace.folders.filter((f) => f.space_id === spaceId && f.parent_id === parentId);
  for (const folder of folders) {
    const childTabs = state!.workspace.tabs.filter((t) => t.space_id === spaceId && t.folder_id === folder.id);
    const childFolders = state!.workspace.folders.filter((f) => f.space_id === spaceId && f.parent_id === folder.id);

    const row = document.createElement("div");
    row.className = "folder-row";
    row.innerHTML = `
      ${folder.collapsed ? Icons.chevronRight(12) : Icons.chevronDown(12)}
      ${folder.collapsed ? Icons.folder(14) : Icons.folderOpen(14)}
      <span class="folder-name">${escapeHtml(folder.name)}</span>
      <span class="folder-count">${childTabs.length + childFolders.length}</span>
    `;
    row.onclick = () => invoke("folder.toggle", { id: folder.id });
    row.oncontextmenu = (e) => {
      e.preventDefault();
      showContextMenu(e.clientX, e.clientY, [
        { label: "New Tab in Folder", onClick: () => invoke("tab.create", { url: "qi://ui/newtab.html", pinned: true, folder_id: folder.id, space_id: spaceId }) },
        { label: "Rename Folder", onClick: () => { openPopover = { kind: "folder", spaceId, editId: folder.id }; render(); } },
        { sep: true },
        { label: "Delete Folder", danger: true, onClick: () => invoke("folder.delete", { id: folder.id }) },
      ]);
    };
    row.ondragover = (e) => {
      if (!dragTabId) return;
      e.preventDefault();
      row.classList.add("drag-over");
    };
    row.ondragleave = () => row.classList.remove("drag-over");
    row.ondrop = (e) => {
      e.preventDefault();
      row.classList.remove("drag-over");
      if (!dragTabId) return;
      invoke("tab.move", { id: dragTabId, space_id: spaceId, folder_id: folder.id, pinned: true });
    };
    frag.appendChild(row);

    if (!folder.collapsed) {
      const box = document.createElement("div");
      box.className = "folder-children";
      box.appendChild(renderFolderTree(spaceId, folder.id, profile));
      for (const tab of childTabs) box.appendChild(renderTabRow(tab, profile));
      frag.appendChild(box);
    }
  }
  return frag;
}

function renderPopover(): HTMLElement | null {
  if (!openPopover || !state) return null;
  const pop = document.createElement("div");
  pop.className = "popover";

  if (openPopover.kind === "site") {
    pop.style.top = "86px";
    const s = state.site;
    pop.innerHTML = `
      <div class="pop-title">
        <span>${escapeHtml(s.host || "This Page")}</span>
        <button class="icon-btn" id="pop-close">${Icons.close(13)}</button>
      </div>
      <div style="display:flex;justify-content:space-between;align-items:center;font-size:12px;">
        <span>Ad & Tracker Blocking</span>
        <button class="btn-ghost" id="pop-block">${s.allowed ? "Paused on Site" : `Active (${s.blocked})`}</button>
      </div>
      <div style="display:flex;justify-content:space-between;align-items:center;font-size:12px;">
        <span>Hidden Elements (${s.hidden_count})</span>
        <div style="display:flex;gap:4px;">
          <button class="btn-ghost" id="pop-zap">Hide Element</button>
          ${s.hidden_count > 0 ? `<button class="btn-ghost" id="pop-clear-hidden">Restore</button>` : ""}
        </div>
      </div>
      <div style="display:flex;gap:6px;flex-wrap:wrap;">
        <button class="btn-ghost" id="pop-reader">${Icons.book(13)}&nbsp;Reader</button>
        <button class="btn-ghost" id="pop-devtools">DevTools</button>
      </div>
    `;
    pop.querySelector("#pop-close")!.addEventListener("click", () => { openPopover = null; render(); });
    pop.querySelector("#pop-block")!.addEventListener("click", () => { invoke("blocker.toggleSite", { host: s.host }); });
    pop.querySelector("#pop-zap")!.addEventListener("click", () => { openPopover = null; render(); invoke("tab.startZap"); });
    pop.querySelector("#pop-clear-hidden")?.addEventListener("click", () => { invoke("tab.clearHidden", { host: s.host }); });
    pop.querySelector("#pop-reader")!.addEventListener("click", () => { openPopover = null; render(); invoke("tab.toggleReader"); });
    pop.querySelector("#pop-devtools")!.addEventListener("click", () => { openPopover = null; render(); invoke("tab.devtools"); });
    return pop;
  }

  if (openPopover.kind === "folder") {
    pop.style.top = "140px";
    const edit = openPopover.editId ? state.workspace.folders.find((f) => f.id === openPopover!.editId) : null;
    pop.innerHTML = `
      <div class="pop-title"><span>${edit ? "Rename Folder" : "New Folder"}</span></div>
      <input class="pop-input" id="fld-name" placeholder="Folder name" value="${escapeHtml(edit?.name || "")}" />
      <div class="pop-actions">
        <button class="btn-ghost" id="pop-cancel">Cancel</button>
        <button class="btn-primary" id="pop-save">${edit ? "Save" : "Create"}</button>
      </div>
    `;
    const inp = pop.querySelector("#fld-name") as HTMLInputElement;
    const submit = () => {
      const name = inp.value.trim();
      if (!name) return;
      if (edit) invoke("folder.rename", { id: edit.id, name });
      else invoke("folder.create", { space_id: (openPopover as any).spaceId, name });
      openPopover = null;
      render();
    };
    pop.querySelector("#pop-cancel")!.addEventListener("click", () => { openPopover = null; render(); });
    pop.querySelector("#pop-save")!.addEventListener("click", submit);
    inp.addEventListener("keydown", (e) => { if (e.key === "Enter") submit(); });
    setTimeout(() => inp.focus(), 0);
    return pop;
  }

  if (openPopover.kind === "space") {
    pop.style.bottom = "52px";
    const edit = openPopover.editId ? state.workspace.spaces.find((s) => s.id === openPopover!.editId) : null;
    let chosenColor = edit?.color_key || COLOR_KEYS[state.workspace.spaces.length % COLOR_KEYS.length];
    const activeRoot = state.profiles.roots.find((r) => r.active) || state.profiles.roots[0];
    const profList = activeRoot?.profiles || [{ dir: "Default", name: "Default" }];
    const currentProf = edit?.profile || state.profiles.active_profile || "Default";

    pop.innerHTML = `
      <div class="pop-title"><span>${edit ? "Edit Space" : "New Space"}</span></div>
      <input class="pop-input" id="sp-name" placeholder="Space name (Work, Personal...)" value="${escapeHtml(edit?.name || "")}" />
      <input class="pop-input" id="sp-icon" placeholder="Icon or emoji (optional)" value="${escapeHtml(edit?.icon || "")}" maxlength="4" />
      <div class="swatch-row" id="sp-swatches"></div>
      <select class="pop-select" id="sp-prof">
        ${profList.map((p) => `<option value="${escapeHtml(p.dir)}" ${p.dir === currentProf ? "selected" : ""}>Profile: ${escapeHtml(p.name)} (${escapeHtml(p.dir)})</option>`).join("")}
      </select>
      <div class="pop-actions">
        ${edit && state.workspace.spaces.length > 1 ? `<button class="btn-ghost" style="margin-right:auto;color:var(--red)" id="pop-del">Delete</button>` : ""}
        <button class="btn-ghost" id="pop-cancel">Cancel</button>
        <button class="btn-primary" id="pop-save">${edit ? "Save" : "Create"}</button>
      </div>
    `;

    const swRow = pop.querySelector("#sp-swatches")!;
    const drawSwatches = () => {
      swRow.innerHTML = "";
      for (const ck of COLOR_KEYS) {
        const b = document.createElement("button");
        b.className = "swatch" + (ck === chosenColor ? " selected" : "");
        b.style.background = spaceColorHex(state!.theme, ck);
        b.title = ck;
        b.onclick = () => { chosenColor = ck; drawSwatches(); };
        swRow.appendChild(b);
      }
    };
    drawSwatches();

    const nameInp = pop.querySelector("#sp-name") as HTMLInputElement;
    const iconInp = pop.querySelector("#sp-icon") as HTMLInputElement;
    const profSel = pop.querySelector("#sp-prof") as HTMLSelectElement;
    const submit = () => {
      const name = nameInp.value.trim() || "Space";
      const icon = iconInp.value.trim() || name[0].toUpperCase();
      if (edit) {
        invoke("space.update", { id: edit.id, name, icon, color_key: chosenColor, profile: profSel.value });
      } else {
        invoke("space.create", { name, icon, color_key: chosenColor, profile: profSel.value });
      }
      openPopover = null;
      render();
    };
    pop.querySelector("#pop-cancel")!.addEventListener("click", () => { openPopover = null; render(); });
    pop.querySelector("#pop-save")!.addEventListener("click", submit);
    pop.querySelector("#pop-del")?.addEventListener("click", () => {
      if (edit) invoke("space.delete", { id: edit.id });
      openPopover = null;
      render();
    });
    nameInp.addEventListener("keydown", (e) => { if (e.key === "Enter") submit(); });
    setTimeout(() => nameInp.focus(), 0);
    return pop;
  }

  return null;
}

function render() {
  if (!state) return;
  const sp = activeSpace();
  const tab = activeTab();
  const profile = sp?.profile || state.profiles.active_profile || "Default";
  const isIcons = state.sidebar.mode === "icons" && !state.sidebar.peeking;
  const isFloating = !state.sidebar.pinned && state.sidebar.peeking;

  applyTheme(state.theme, sp?.color_key);

  appEl.className = "sidebar" + (isIcons ? " icons-mode" : "") + (isFloating ? " floating" : "");
  appEl.innerHTML = "";

  // 1. Top Nav Row
  const topNav = document.createElement("div");
  topNav.className = "top-nav";
  topNav.innerHTML = `
    <div class="top-nav-group">
      <button class="icon-btn ${state.sidebar.pinned ? "active" : ""}" id="btn-pin-side" title="${state.sidebar.pinned ? "Unpin sidebar (Ctrl+S)" : "Pin sidebar (Ctrl+S)"}">${Icons.sidebar(15)}</button>
    </div>
    <div class="top-nav-group top-nav-nav">
      <button class="icon-btn" id="btn-back" ${tab?.can_back ? "" : "disabled"} title="Back (Alt+Left)">${Icons.back(15)}</button>
      <button class="icon-btn" id="btn-fwd" ${tab?.can_fwd ? "" : "disabled"} title="Forward (Alt+Right)">${Icons.forward(15)}</button>
      <button class="icon-btn" id="btn-reload" title="${tab?.loading ? "Stop" : "Reload (Ctrl+R)"}">${tab?.loading ? Icons.close(14) : Icons.reload(14)}</button>
    </div>
  `;
  topNav.querySelector("#btn-pin-side")!.addEventListener("click", () => invoke("sidebar.togglePin"));
  topNav.querySelector("#btn-back")!.addEventListener("click", () => invoke("tab.back"));
  topNav.querySelector("#btn-fwd")!.addEventListener("click", () => invoke("tab.forward"));
  topNav.querySelector("#btn-reload")!.addEventListener("click", () => invoke(tab?.loading ? "tab.stop" : "tab.reload"));
  appEl.appendChild(topNav);

  // 2. Quiet URL Pill
  const urlWrap = document.createElement("div");
  urlWrap.className = "url-wrap";
  const hostText = tab ? displayHost(tab.url) : "Search or enter URL";
  urlWrap.innerHTML = `
    <div class="url-pill" id="url-pill" title="${escapeHtml(tab?.url || "")}">
      <span class="url-host">${escapeHtml(hostText)}</span>
      <div class="url-pill-actions">
        <button class="pill-btn" id="btn-copy" title="Copy URL (Ctrl+Shift+C)">${copiedUrl ? Icons.check(13) : Icons.copy(13)}</button>
        <button class="pill-btn ${state.site.blocked > 0 && !state.site.allowed ? "active" : ""}" id="btn-site" title="Site controls">
          ${Icons.shield(13)}
          ${state.site.blocked > 0 && !state.site.allowed ? `<span class="pill-badge">${state.site.blocked > 99 ? "99" : state.site.blocked}</span>` : ""}
        </button>
        <button class="pill-btn ${state.ext_bar_open ? "active" : ""}" id="btn-ext" title="Chrome Extensions Bar (Ctrl+Shift+E)">${Icons.puzzle(13)}</button>
      </div>
    </div>
  `;
  urlWrap.querySelector("#url-pill")!.addEventListener("click", (e) => {
    if ((e.target as HTMLElement).closest("button")) return;
    invoke("palette.open", { mode: "url" });
  });
  urlWrap.querySelector("#btn-copy")!.addEventListener("click", (e) => {
    e.stopPropagation();
    invoke("tab.copyUrl");
    copiedUrl = true;
    render();
    if (copyTimer) clearTimeout(copyTimer);
    copyTimer = window.setTimeout(() => { copiedUrl = false; render(); }, 1200);
  });
  urlWrap.querySelector("#btn-site")!.addEventListener("click", (e) => {
    e.stopPropagation();
    openPopover = openPopover?.kind === "site" ? null : { kind: "site" };
    render();
  });
  urlWrap.querySelector("#btn-ext")!.addEventListener("click", (e) => {
    e.stopPropagation();
    invoke("ext.toggleBar");
  });
  appEl.appendChild(urlWrap);

  // 3. Snapshot notice (when Chromium is also open)
  if (state.profiles.snapshot) {
    const snap = document.createElement("div");
    snap.className = "snapshot-bar";
    snap.title = state.profiles.snapshot_reason;
    snap.innerHTML = `<span>Snapshot · ${escapeHtml(state.profiles.active_root_label)} open</span>`;
    appEl.appendChild(snap);
  }

  // 4. Compact Chrome Extensions strip (real icons from active Chrome profile!)
  const enabledExts = state.extensions.filter((e) => e.enabled);
  if (state.config.show_sidebar_extensions && enabledExts.length > 0) {
    const strip = document.createElement("div");
    strip.className = "ext-strip";
    for (const ext of enabledExts.slice(0, 8)) {
      const btn = document.createElement("button");
      btn.className = "ext-chip" + (state.ext_bar_open ? " open" : "");
      btn.title = `${ext.name}: click to open Chrome extensions bar`;
      btn.innerHTML = ext.has_icon
        ? `<img src="${escapeHtml(extIconSrc(profile, ext.id))}" alt="" />`
        : `<span class="ext-chip-fallback">${escapeHtml(ext.name[0]?.toUpperCase() || "E")}</span>`;
      btn.onclick = () => invoke("ext.toggleBar", { open: true });
      btn.oncontextmenu = (e) => {
        e.preventDefault();
        showContextMenu(e.clientX, e.clientY, [
          { header: ext.name },
          { label: "Show Extensions Toolbar", shortcut: "Ctrl+Shift+E", onClick: () => invoke("ext.toggleBar", { open: true }) },
          { label: "Manage Extensions", shortcut: "Ctrl+Shift+X", onClick: () => invoke("ext.openManager") },
          { label: "Chrome Web Store", onClick: () => invoke("ext.openWebStore") },
        ]);
      };
      strip.appendChild(btn);
    }
    appEl.appendChild(strip);
  }

  // 5. Favorites Grid (Arc Essentials)
  const favGrid = document.createElement("div");
  favGrid.className = "fav-grid";
  favGrid.ondragover = (e) => {
    if (!dragTabId) return;
    e.preventDefault();
    favGrid.classList.add("drag-over");
  };
  favGrid.ondragleave = () => favGrid.classList.remove("drag-over");
  favGrid.ondrop = (e) => {
    e.preventDefault();
    favGrid.classList.remove("drag-over");
    if (!dragTabId) return;
    const dragged = state!.workspace.tabs.find((t) => t.id === dragTabId);
    if (dragged) invoke("fav.add", { url: dragged.url, title: dragged.title, favicon: dragged.favicon });
  };
  if (state.workspace.favorites.length > 0) {
    for (const fav of state.workspace.favorites) {
      const tile = document.createElement("button");
      const isCur = tab && tab.url === fav.url;
      tile.className = "fav-tile" + (isCur ? " active" : "");
      tile.title = `${fav.title}\n${fav.url}`;
      const src = faviconSrc(profile, fav.url, fav.favicon);
      const letter = escapeHtml(initialLetter(fav.url, fav.title));
      tile.innerHTML = src
        ? `<img src="${escapeHtml(src)}" onerror="this.replaceWith(Object.assign(document.createElement('span'),{className:'fav-letter',textContent:'${letter}'}))" />`
        : `<span class="fav-letter">${letter}</span>`;
      tile.onclick = () => invoke("fav.open", { url: fav.url });
      tile.oncontextmenu = (e) => {
        e.preventDefault();
        showContextMenu(e.clientX, e.clientY, [
          { label: "Open in Peek", onClick: () => invoke("peek.open", { url: fav.url }) },
          { label: "Copy URL", onClick: () => invoke("tab.copyUrl", { url: fav.url }) },
          { sep: true },
          { label: "Remove Favorite", danger: true, onClick: () => invoke("fav.remove", { id: fav.id }) },
        ]);
      };
      favGrid.appendChild(tile);
    }
    appEl.appendChild(favGrid);
  }

  // 6. Active Space Header
  if (sp) {
    const sh = document.createElement("div");
    sh.className = "space-header";
    const profObj = state.profiles.roots
      .find((r) => r.active)
      ?.profiles.find((p) => p.dir === sp.profile);
    sh.innerHTML = `
      <div class="space-title">
        <span class="space-dot"></span>
        <span class="space-name">${escapeHtml(sp.name)}</span>
        <span class="space-profile-tag">${escapeHtml(profObj?.name || sp.profile)}</span>
      </div>
      <button class="icon-btn" id="btn-sp-menu" title="Space options">${Icons.dots(14)}</button>
    `;
    sh.querySelector("#btn-sp-menu")!.addEventListener("click", (e) => {
      e.stopPropagation();
      const r = (e.currentTarget as HTMLElement).getBoundingClientRect();
      showContextMenu(r.left - 140, r.bottom + 4, [
        { label: "New Folder", onClick: () => { openPopover = { kind: "folder", spaceId: sp.id }; render(); } },
        { label: "Edit Space & Profile", onClick: () => { openPopover = { kind: "space", editId: sp.id }; render(); } },
        { label: "New Space", onClick: () => { openPopover = { kind: "space" }; render(); } },
        { sep: true },
        { label: "Bookmark Current Tab to Favorites", onClick: () => invoke("fav.add") },
        { label: "Clear Today's Tabs", onClick: () => invoke("tab.clearToday", { space_id: sp.id }) },
      ]);
    });
    appEl.appendChild(sh);
  }

  // 7. Scrollable Tabs (Folders -> Pinned -> Divider + New Tab -> Today)
  const scroll = document.createElement("div");
  scroll.className = "tab-scroll";
  const spaceId = sp?.id || "";

  // Pinned drop zone
  const pinnedZone = document.createElement("div");
  pinnedZone.className = "section-drop";
  pinnedZone.ondragover = (e) => {
    if (!dragTabId) return;
    e.preventDefault();
    pinnedZone.classList.add("drag-over");
  };
  pinnedZone.ondragleave = () => pinnedZone.classList.remove("drag-over");
  pinnedZone.ondrop = (e) => {
    e.preventDefault();
    pinnedZone.classList.remove("drag-over");
    if (!dragTabId) return;
    invoke("tab.move", { id: dragTabId, space_id: spaceId, folder_id: "", pinned: true });
  };
  pinnedZone.appendChild(renderFolderTree(spaceId, "", profile));
  const pinnedTabs = state.workspace.tabs.filter((t) => t.space_id === spaceId && t.pinned && !t.folder_id);
  for (const pt of pinnedTabs) pinnedZone.appendChild(renderTabRow(pt, profile));
  scroll.appendChild(pinnedZone);

  // Divider + Clear
  const todayTabs = state.workspace.tabs.filter((t) => t.space_id === spaceId && !t.pinned);
  const div = document.createElement("div");
  div.className = "today-divider";
  div.innerHTML = `<div class="today-line"></div>${todayTabs.length > 1 ? `<button class="clear-btn" id="btn-clear" title="Archive inactive Today tabs">Clear</button>` : ""}`;
  div.querySelector("#btn-clear")?.addEventListener("click", () => invoke("tab.clearToday", { space_id: spaceId }));
  scroll.appendChild(div);

  // New Tab Button
  const newBtn = document.createElement("button");
  newBtn.className = "new-tab-btn";
  newBtn.innerHTML = `${Icons.plus(14)}<span>New Tab</span><kbd>Ctrl+T</kbd>`;
  newBtn.onclick = () => invoke("palette.open", { mode: "newtab" });
  scroll.appendChild(newBtn);

  // Today drop zone
  const todayZone = document.createElement("div");
  todayZone.className = "section-drop";
  todayZone.style.flex = "1";
  todayZone.ondragover = (e) => {
    if (!dragTabId) return;
    e.preventDefault();
    todayZone.classList.add("drag-over");
  };
  todayZone.ondragleave = () => todayZone.classList.remove("drag-over");
  todayZone.ondrop = (e) => {
    e.preventDefault();
    todayZone.classList.remove("drag-over");
    if (!dragTabId) return;
    invoke("tab.move", { id: dragTabId, space_id: spaceId, folder_id: "", pinned: false });
  };
  for (const tt of todayTabs) todayZone.appendChild(renderTabRow(tt, profile));
  scroll.appendChild(todayZone);
  appEl.appendChild(scroll);

  // Hover status URL pill (when hovering a link on the web page)
  if (state.hover_url) {
    const hv = document.createElement("div");
    hv.className = "hover-url";
    hv.textContent = state.hover_url;
    appEl.appendChild(hv);
  }

  // 8. Footer: Downloads | Spaces | +Space | Profiles | Settings | Agent
  const activeDls = state.downloads.filter((d) => d.state === 0).length;
  const footer = document.createElement("div");
  footer.className = "footer";

  const dlBtn = document.createElement("button");
  dlBtn.className = "icon-btn dl-btn";
  dlBtn.title = "Library: Downloads, History, Bookmarks, Archive";
  dlBtn.innerHTML = `${Icons.download(15)}${activeDls > 0 ? `<span class="dl-dot"></span>` : ""}`;
  dlBtn.onclick = () => invoke("tab.create", { url: "qi://ui/library.html#downloads" });
  footer.appendChild(dlBtn);

  const switcher = document.createElement("div");
  switcher.className = "space-switcher";
  for (const s of state.workspace.spaces) {
    const b = document.createElement("button");
    b.className = "sp-pill" + (s.id === sp?.id ? " active" : "");
    b.style.setProperty("--sp-c", spaceColorHex(state.theme, s.color_key));
    b.title = `${s.name} (${s.profile})`;
    b.textContent = s.icon || s.name[0]?.toUpperCase() || "S";
    b.onclick = () => invoke("space.select", { id: s.id });
    b.oncontextmenu = (e) => {
      e.preventDefault();
      openPopover = { kind: "space", editId: s.id };
      render();
    };
    b.ondragover = (e) => {
      if (!dragTabId) return;
      e.preventDefault();
      b.classList.add("drag-over");
    };
    b.ondragleave = () => b.classList.remove("drag-over");
    b.ondrop = (e) => {
      e.preventDefault();
      b.classList.remove("drag-over");
      if (!dragTabId) return;
      invoke("tab.move", { id: dragTabId, space_id: s.id, folder_id: "", pinned: false });
    };
    switcher.appendChild(b);
  }
  const addSp = document.createElement("button");
  addSp.className = "icon-btn";
  addSp.style.width = "24px";
  addSp.style.height = "24px";
  addSp.title = "New Space (Ctrl+Alt+N)";
  addSp.innerHTML = Icons.plus(13);
  addSp.onclick = () => { openPopover = { kind: "space" }; render(); };
  switcher.appendChild(addSp);
  footer.appendChild(switcher);

  const profBtn = document.createElement("button");
  profBtn.className = "icon-btn";
  profBtn.title = "Chrome Profiles (Ctrl+Shift+M)";
  profBtn.innerHTML = Icons.user(15);
  profBtn.onclick = () => invoke("tab.create", { url: "qi://ui/profiles.html" });
  footer.appendChild(profBtn);

  const setBtn = document.createElement("button");
  setBtn.className = "icon-btn";
  setBtn.title = "Settings (Ctrl+,)";
  setBtn.innerHTML = Icons.settings(15);
  setBtn.onclick = () => invoke("tab.create", { url: "qi://ui/settings.html" });
  footer.appendChild(setBtn);

  const aiBtn = document.createElement("button");
  aiBtn.className = "icon-btn" + (state.agent_open ? " active" : "");
  aiBtn.title = "AI Agent Panel (Ctrl+Shift+A)";
  aiBtn.innerHTML = Icons.sparkle(15);
  aiBtn.onclick = () => invoke("agent.toggle");
  footer.appendChild(aiBtn);

  appEl.appendChild(footer);

  // Popover if open
  const pop = renderPopover();
  if (pop) appEl.appendChild(pop);

  // Right-edge resize handle (pinned full mode)
  if (state.sidebar.pinned && !isIcons) {
    const handle = document.createElement("div");
    handle.className = "resize-handle";
    handle.onmousedown = (e) => {
      e.preventDefault();
      resizing = true;
      const startX = e.screenX;
      const startW = state!.sidebar.width;
      const onMove = (ev: MouseEvent) => {
        const w = Math.max(200, Math.min(420, startW + (ev.screenX - startX)));
        invoke("sidebar.resize", { width: Math.round(w) });
      };
      const onUp = () => {
        resizing = false;
        window.removeEventListener("mousemove", onMove);
        window.removeEventListener("mouseup", onUp);
      };
      window.addEventListener("mousemove", onMove);
      window.addEventListener("mouseup", onUp);
    };
    appEl.appendChild(handle);
  }
}

async function init() {
  state = await invoke<BootstrapState>("app.bootstrap");
  if (state) render();

  onEvent<BootstrapState>("state", (next) => {
    state = next;
    render();
  });
  onEvent("theme", (t) => {
    if (state) {
      state.theme = t;
      render();
    }
  });
  onEvent("downloads", (dls) => {
    if (state) {
      state.downloads = dls;
      render();
    }
  });
  onEvent<{ url: string }>("hover", (h) => {
    if (state) {
      state.hover_url = h.url || "";
      render();
    }
  });
}

init();
