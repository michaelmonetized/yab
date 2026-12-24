import {
  applyTheme,
  asText,
  BootstrapState,
  displayHost,
  extIconSrc,
  faviconSrc,
  firstGraphemeChar,
  FolderItem,
  initialLetter,
  invoke,
  isSafeHttpUrl,
  onEvent,
  sanitizeExternalImageUrl,
  sanitizeNavigableUrl,
  spaceColorHex,
  SpaceItem,
  TabModel,
} from "../shared/bridge";
import { clearChildren, createSafeIconImg, el, safeClosest } from "../shared/dom";
import { createSvgIcon } from "../shared/icons";

const COLOR_KEYS = ["accent", "blue", "magenta", "green", "cyan", "yellow", "orange", "red"];
const MAX_FOLDER_DEPTH = 32;

interface ContextMenuItem {
  label?: string;
  shortcut?: string;
  danger?: boolean;
  sep?: boolean;
  header?: string;
  onClick?: () => void;
}

export function mountSidebar(): () => void {
  const appEl = document.getElementById("app");
  if (!appEl) return () => {};

  let disposed = false;
  let state: BootstrapState | null = null;
  let copiedUrl = false;
  let copyTimer: ReturnType<typeof setTimeout> | null = null;
  let leaveTimer: ReturnType<typeof setTimeout> | null = null;
  let openMenuEl: HTMLElement | null = null;
  let openPopover:
    | null
    | { kind: "space"; editId?: string }
    | { kind: "site" }
    | { kind: "folder"; spaceId: string; editId?: string } = null;
  let dragTabId: string | null = null;
  let resizing = false;
  let activeResizeCleanup: (() => void) | null = null;
  let focusTimer: ReturnType<typeof setTimeout> | null = null;
  let hoverEl: HTMLElement | null = null;

  function spacesList(): SpaceItem[] {
    return Array.isArray(state?.workspace?.spaces)
      ? state!.workspace.spaces.filter((s) => s && typeof s === "object")
      : [];
  }

  function tabsList(): TabModel[] {
    return Array.isArray(state?.workspace?.tabs)
      ? state!.workspace.tabs.filter((t) => t && typeof t === "object")
      : [];
  }

  function foldersList(): FolderItem[] {
    return Array.isArray(state?.workspace?.folders)
      ? state!.workspace.folders.filter((f) => f && typeof f === "object")
      : [];
  }

  function activeSpace(): SpaceItem | undefined {
    if (!state) return undefined;
    const spaces = spacesList();
    return spaces.find((s) => s.id === state!.workspace?.active_space_id) || spaces[0];
  }

  function activeTab(): TabModel | undefined {
    if (!state) return undefined;
    return tabsList().find((t) => t.id === state!.workspace?.active_tab_id);
  }

  function closeMenus() {
    if (openMenuEl) {
      openMenuEl.remove();
      openMenuEl = null;
    }
  }

  function syncHoverUrlEl(anchor?: Element | null) {
    const hoverUrl = asText(state?.hover_url);
    if (!hoverUrl) {
      if (hoverEl) {
        hoverEl.remove();
        hoverEl = null;
      }
      return;
    }
    if (!hoverEl || hoverEl.parentNode !== appEl) {
      hoverEl = el("div", "hover-url");
      if (anchor && anchor.parentNode === appEl) {
        appEl!.insertBefore(hoverEl, anchor);
      } else {
        const footer = appEl!.querySelector(".footer");
        if (footer && footer.parentNode === appEl) appEl!.insertBefore(hoverEl, footer);
        else appEl!.appendChild(hoverEl);
      }
    }
    hoverEl.textContent = hoverUrl;
  }

  function showContextMenu(x: number, y: number, items: ContextMenuItem[]) {
    closeMenus();
    const menu = el("div", "ctx-menu");
    for (const item of items) {
      if (item.sep) {
        menu.appendChild(el("div", "ctx-sep"));
        continue;
      }
      if (item.header) {
        menu.appendChild(el("div", "ctx-label", asText(item.header)));
        continue;
      }
      const btn = el("button", "ctx-item" + (item.danger ? " danger" : ""));
      btn.type = "button";
      btn.appendChild(el("span", undefined, asText(item.label)));
      if (item.shortcut) btn.appendChild(el("kbd", undefined, asText(item.shortcut)));
      btn.onclick = (e) => {
        e.stopPropagation();
        closeMenus();
        item.onClick?.();
      };
      menu.appendChild(btn);
    }
    document.body.appendChild(menu);
    const r = menu.getBoundingClientRect();
    const left = Math.max(6, Math.min(x, window.innerWidth - r.width - 6));
    const top = Math.max(6, Math.min(y, window.innerHeight - r.height - 6));
    menu.style.left = `${left}px`;
    menu.style.top = `${top}px`;
    openMenuEl = menu;
  }

  const onDocClick = () => closeMenus();
  const onDocKeyDown = (e: KeyboardEvent) => {
    if (e.key === "Escape") {
      closeMenus();
      if (openPopover) {
        openPopover = null;
        render();
      }
    }
  };
  const onDocMouseEnter = () => {
    if (leaveTimer !== null) {
      clearTimeout(leaveTimer);
      leaveTimer = null;
    }
  };
  const onDocMouseLeave = () => {
    if (!state?.sidebar || state.sidebar.pinned || !state.sidebar.peeking) return;
    if (openMenuEl || openPopover || resizing) return;
    if (leaveTimer !== null) clearTimeout(leaveTimer);
    leaveTimer = setTimeout(() => {
      leaveTimer = null;
      if (!disposed) invoke("sidebar.peek", { open: false }).catch(() => {});
    }, 190);
  };

  document.addEventListener("click", onDocClick);
  document.addEventListener("keydown", onDocKeyDown);
  document.addEventListener("mouseenter", onDocMouseEnter);
  document.addEventListener("mouseleave", onDocMouseLeave);

  function addSafeFav(url: unknown, title: unknown, favicon?: unknown) {
    const safeUrl = sanitizeNavigableUrl(url);
    if (!safeUrl) return;
    const safeFav = sanitizeExternalImageUrl(favicon);
    invoke("fav.add", { url: safeUrl, title: asText(title), favicon: safeFav }).catch(() => {});
  }

  function renderTabRow(tab: TabModel, profile: string): HTMLElement {
    const tabId = asText(tab.id);
    const tabUrl = asText(tab.url);
    const tabTitle = asText(tab.title);
    const tabPinnedUrl = asText(tab.pinned_url);
    const isActive = state!.workspace?.active_tab_id === tabId;
    const isSplit = state!.workspace?.split_tab_id === tabId;
    const row = el(
      "div",
      "tab-row" +
        (isActive ? " active" : "") +
        (isSplit ? " split" : "") +
        (tab.sleeping && !isActive ? " sleeping" : "")
    );
    row.draggable = true;
    row.title = `${tabTitle || tabUrl}\n${tabUrl}`;

    if (tab.loading) {
      row.appendChild(el("span", "spinner"));
    } else {
      const ico = el("span", "tab-ico");
      const src = faviconSrc(profile, tabUrl, asText(tab.favicon));
      const letter = initialLetter(tabUrl, tabTitle);
      ico.appendChild(createSafeIconImg(src, letter, { wrapPlainSpan: true, errorUsesTextNode: true }));
      row.appendChild(ico);
    }

    row.appendChild(el("span", "tab-title", tabTitle || displayHost(tabUrl) || "New Tab"));

    const showReset = Boolean(tab.pinned && tabPinnedUrl && tabUrl !== tabPinnedUrl);
    const actions = el("span", "tab-actions");
    const addActBtn = (act: string, title: string, icon: "mute" | "split" | "reset" | "close", always: boolean) => {
      const b = el("button", "tab-act-btn" + (always ? " always" : ""));
      b.type = "button";
      b.dataset.act = act;
      b.title = title;
      b.appendChild(createSvgIcon(icon, 12));
      actions.appendChild(b);
    };
    if (tab.media_video || tab.media_audio) {
      const dot = el("span", "media-dot");
      dot.title =
        tab.media_video && tab.media_audio
          ? "Camera/screen and microphone active"
          : tab.media_video
            ? "Camera or screen share active"
            : "Microphone active";
      actions.appendChild(dot);
    }
    if (tab.muted) addActBtn("mute", "Unmute", "mute", true);
    if (isSplit) addActBtn("unsplit", "Exit Split View", "split", true);
    if (showReset) addActBtn("reset", "Back to pinned address", "reset", true);
    addActBtn("close", tab.pinned ? "Unload tab" : "Close tab", "close", false);
    row.appendChild(actions);

    row.onclick = (e) => {
      const btn = safeClosest(e.target, "[data-act]") as HTMLElement | null;
      if (btn) {
        e.stopPropagation();
        const act = btn.dataset.act;
        if (act === "close") invoke("tab.close", { id: tabId }).catch(() => {});
        else if (act === "mute") invoke("tab.mute", { id: tabId }).catch(() => {});
        else if (act === "reset") invoke("tab.resetPinned", { id: tabId }).catch(() => {});
        else if (act === "unsplit") invoke("split.close").catch(() => {});
        return;
      }
      invoke("tab.select", { id: tabId }).catch(() => {});
    };

    row.onauxclick = (e) => {
      if (e.button === 1) {
        e.preventDefault();
        invoke("tab.close", { id: tabId }).catch(() => {});
      }
    };

    row.oncontextmenu = (e) => {
      e.preventDefault();
      const otherSpaces = spacesList().filter((s) => s.id !== tab.space_id);
      const items: ContextMenuItem[] = [
        { label: tab.pinned ? "Unpin Tab" : "Pin Tab", shortcut: "Super+Shift+D", onClick: () => { invoke("tab.pin", { id: tabId }).catch(() => {}); } },
        ...(showReset
          ? [{ label: "Back to Pinned URL", onClick: () => { invoke("tab.resetPinned", { id: tabId }).catch(() => {}); } }]
          : []),
        { label: "Add to Favorites", onClick: () => addSafeFav(tabUrl, tabTitle, tab.favicon) },
        {
          label: isSplit ? "Close Split View" : "Open in Split View",
          shortcut: "Super+Shift+S",
          onClick: () => { invoke("split.toggle", { tab_id: tabId }).catch(() => {}); },
        },
        { label: "Duplicate Tab", shortcut: "Super+Alt+T", onClick: () => { invoke("tab.duplicate", { id: tabId }).catch(() => {}); } },
        { label: tab.muted ? "Unmute Tab" : "Mute Tab", shortcut: "Super+M", onClick: () => { invoke("tab.mute", { id: tabId }).catch(() => {}); } },
        { label: "Copy URL", shortcut: "Super+Shift+C", onClick: () => { invoke("tab.copyUrl", { url: tabUrl }).catch(() => {}); } },
        { label: "Open in Chrome Host (Extensions)", onClick: () => { invoke("tab.openInChromeHost", { id: tabId }).catch(() => {}); } },
      ];
      if (otherSpaces.length > 0) {
        items.push({ sep: true }, { header: "Move to Space" });
        for (const sp of otherSpaces) {
          items.push({
            label: asText(sp.name),
            onClick: () => {
              invoke("tab.move", { id: tabId, space_id: sp.id, folder_id: "", pinned: Boolean(tab.pinned) }).catch(
                () => {}
              );
            },
          });
        }
      }
      items.push(
        { sep: true },
        {
          label: tab.pinned ? "Unload Tab" : "Close Tab",
          shortcut: "Super+W",
          danger: !tab.pinned,
          onClick: () => { invoke("tab.close", { id: tabId }).catch(() => {}); },
        }
      );
      showContextMenu(e.clientX, e.clientY, items);
    };

    row.ondragstart = (e) => {
      dragTabId = tabId;
      row.classList.add("dragging");
      e.dataTransfer?.setData("text/plain", tabId);
    };
    row.ondragend = () => {
      dragTabId = null;
      row.classList.remove("dragging");
    };
    row.ondragover = (e) => {
      if (!dragTabId || dragTabId === tabId) return;
      e.preventDefault();
      row.classList.add("drag-over");
    };
    row.ondragleave = () => row.classList.remove("drag-over");
    row.ondrop = (e) => {
      e.preventDefault();
      row.classList.remove("drag-over");
      if (!dragTabId || dragTabId === tabId) return;
      const idx = tabsList().findIndex((t) => t.id === tabId);
      invoke("tab.move", {
        id: dragTabId,
        space_id: tab.space_id,
        folder_id: tab.folder_id,
        pinned: Boolean(tab.pinned),
        index: idx,
      }).catch(() => {});
    };

    return row;
  }

  function renderFolderTree(
    spaceId: string,
    parentId: string,
    profile: string,
    visited: Set<string>,
    depth: number
  ): DocumentFragment {
    const frag = document.createDocumentFragment();
    if (depth > MAX_FOLDER_DEPTH) return frag;
    const allFolders = foldersList();
    const allTabs = tabsList();
    const folders = allFolders.filter(
      (f) => f.id && asText(f.space_id) === spaceId && asText(f.parent_id) === parentId
    );
    for (const folder of folders) {
      const folderId = asText(folder.id);
      if (!folderId || visited.has(folderId)) continue;
      visited.add(folderId);

      const childTabs = allTabs.filter((t) => asText(t.space_id) === spaceId && asText(t.folder_id) === folderId);
      const childFolders = allFolders.filter(
        (f) => f.id && asText(f.space_id) === spaceId && asText(f.parent_id) === folderId
      );

      const row = el("div", "folder-row");
      row.appendChild(createSvgIcon(folder.collapsed ? "chevronRight" : "chevronDown", 12));
      row.appendChild(createSvgIcon(folder.collapsed ? "folder" : "folderOpen", 14));
      row.appendChild(el("span", "folder-name", asText(folder.name)));
      row.appendChild(el("span", "folder-count", String(childTabs.length + childFolders.length)));

      row.onclick = () => { invoke("folder.toggle", { id: folderId }).catch(() => {}); };
      row.oncontextmenu = (e) => {
        e.preventDefault();
        showContextMenu(e.clientX, e.clientY, [
          {
            label: "New Tab in Folder",
            onClick: () => {
              invoke("tab.create", {
                url: "qi://ui/newtab.html",
                pinned: true,
                folder_id: folderId,
                space_id: spaceId,
              }).catch(() => {});
            },
          },
          {
            label: "Rename Folder",
            onClick: () => {
              openPopover = { kind: "folder", spaceId, editId: folderId };
              render();
            },
          },
          { sep: true },
          {
            label: "Delete Folder",
            danger: true,
            onClick: () => { invoke("folder.delete", { id: folderId }).catch(() => {}); },
          },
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
        invoke("tab.move", { id: dragTabId, space_id: spaceId, folder_id: folderId, pinned: true }).catch(() => {});
      };
      frag.appendChild(row);

      if (!folder.collapsed) {
        const box = el("div", "folder-children");
        box.appendChild(renderFolderTree(spaceId, folderId, profile, visited, depth + 1));
        for (const tab of childTabs) box.appendChild(renderTabRow(tab, profile));
        frag.appendChild(box);
      }
    }
    return frag;
  }

  function scheduleFocus(inp: HTMLInputElement) {
    if (focusTimer !== null) clearTimeout(focusTimer);
    focusTimer = setTimeout(() => {
      focusTimer = null;
      if (!disposed) inp.focus();
    }, 0);
  }

  function renderPopover(): HTMLElement | null {
    if (!openPopover || !state) return null;
    const pop = el("div", "popover");

    if (openPopover.kind === "site") {
      pop.style.top = "86px";
      const s = state.site && typeof state.site === "object"
        ? state.site
        : { host: "", blocked: 0, allowed: false, hidden_count: 0 };
      const host = asText(s.host);
      const blocked = typeof s.blocked === "number" && Number.isFinite(s.blocked) ? s.blocked : 0;
      const hiddenCount = typeof s.hidden_count === "number" && Number.isFinite(s.hidden_count) ? s.hidden_count : 0;

      const titleRow = el("div", "pop-title");
      titleRow.appendChild(el("span", undefined, host || "This Page"));
      const closeBtn = el("button", "icon-btn");
      closeBtn.type = "button";
      closeBtn.id = "pop-close";
      closeBtn.appendChild(createSvgIcon("close", 13));
      closeBtn.addEventListener("click", () => { openPopover = null; render(); });
      titleRow.appendChild(closeBtn);
      pop.appendChild(titleRow);

      const blockRow = el("div");
      blockRow.style.display = "flex";
      blockRow.style.justifyContent = "space-between";
      blockRow.style.alignItems = "center";
      blockRow.style.fontSize = "12px";
      blockRow.appendChild(el("span", undefined, "Ad & Tracker Blocking"));
      const blockBtn = el("button", "btn-ghost", s.allowed ? "Paused on Site" : `Active (${blocked})`);
      blockBtn.type = "button";
      blockBtn.id = "pop-block";
      blockBtn.addEventListener("click", () => { invoke("blocker.toggleSite", { host }).catch(() => {}); });
      blockRow.appendChild(blockBtn);
      pop.appendChild(blockRow);

      const hiddenRow = el("div");
      hiddenRow.style.display = "flex";
      hiddenRow.style.justifyContent = "space-between";
      hiddenRow.style.alignItems = "center";
      hiddenRow.style.fontSize = "12px";
      hiddenRow.appendChild(el("span", undefined, `Hidden Elements (${hiddenCount})`));
      const hiddenBtns = el("div");
      hiddenBtns.style.display = "flex";
      hiddenBtns.style.gap = "4px";
      const zapBtn = el("button", "btn-ghost", "Hide Element");
      zapBtn.type = "button";
      zapBtn.id = "pop-zap";
      zapBtn.addEventListener("click", () => {
        openPopover = null;
        render();
        invoke("tab.startZap").catch(() => {});
      });
      hiddenBtns.appendChild(zapBtn);
      if (hiddenCount > 0) {
        const clearBtn = el("button", "btn-ghost", "Restore");
        clearBtn.type = "button";
        clearBtn.id = "pop-clear-hidden";
        clearBtn.addEventListener("click", () => { invoke("tab.clearHidden", { host }).catch(() => {}); });
        hiddenBtns.appendChild(clearBtn);
      }
      hiddenRow.appendChild(hiddenBtns);
      pop.appendChild(hiddenRow);

      const extraRow = el("div");
      extraRow.style.display = "flex";
      extraRow.style.gap = "6px";
      extraRow.style.flexWrap = "wrap";
      const readerBtn = el("button", "btn-ghost");
      readerBtn.type = "button";
      readerBtn.id = "pop-reader";
      readerBtn.appendChild(createSvgIcon("book", 13));
      readerBtn.appendChild(document.createTextNode("\u00A0Reader"));
      readerBtn.addEventListener("click", () => {
        openPopover = null;
        render();
        invoke("tab.toggleReader").catch(() => {});
      });
      const devBtn = el("button", "btn-ghost", "DevTools");
      devBtn.type = "button";
      devBtn.id = "pop-devtools";
      devBtn.addEventListener("click", () => {
        openPopover = null;
        render();
        invoke("tab.devtools").catch(() => {});
      });
      const permBtn = el("button", "btn-ghost", "Site Permissions");
      permBtn.type = "button";
      permBtn.id = "pop-permissions";
      permBtn.addEventListener("click", () => {
        openPopover = null;
        render();
        invoke("tab.create", { url: "qi://ui/settings.html#privacy" }).catch(() => {});
      });
      extraRow.append(readerBtn, devBtn, permBtn);
      pop.appendChild(extraRow);
      return pop;
    }

    if (openPopover.kind === "folder") {
      const folderPop = openPopover;
      pop.style.top = "140px";
      const edit = folderPop.editId ? foldersList().find((f) => f.id === folderPop.editId) : null;

      const titleRow = el("div", "pop-title");
      titleRow.appendChild(el("span", undefined, edit ? "Rename Folder" : "New Folder"));
      pop.appendChild(titleRow);

      const inp = el("input", "pop-input") as HTMLInputElement;
      inp.id = "fld-name";
      inp.placeholder = "Folder name";
      inp.value = asText(edit?.name);
      pop.appendChild(inp);

      const actions = el("div", "pop-actions");
      const cancelBtn = el("button", "btn-ghost", "Cancel");
      cancelBtn.type = "button";
      cancelBtn.id = "pop-cancel";
      const saveBtn = el("button", "btn-primary", edit ? "Save" : "Create");
      saveBtn.type = "button";
      saveBtn.id = "pop-save";
      actions.append(cancelBtn, saveBtn);
      pop.appendChild(actions);

      const submit = () => {
        const name = inp.value.trim();
        if (!name) return;
        if (edit) invoke("folder.rename", { id: edit.id, name }).catch(() => {});
        else invoke("folder.create", { space_id: folderPop.spaceId, name }).catch(() => {});
        openPopover = null;
        render();
      };
      cancelBtn.addEventListener("click", () => { openPopover = null; render(); });
      saveBtn.addEventListener("click", submit);
      inp.addEventListener("keydown", (e) => { if (e.key === "Enter") submit(); });
      scheduleFocus(inp);
      return pop;
    }

    if (openPopover.kind === "space") {
      const spacePop = openPopover;
      pop.style.bottom = "52px";
      const spaces = spacesList();
      const edit = spacePop.editId ? spaces.find((s) => s.id === spacePop.editId) : null;
      let chosenColor = asText(edit?.color_key) || COLOR_KEYS[spaces.length % COLOR_KEYS.length];
      const roots = Array.isArray(state.profiles?.roots) ? state.profiles.roots : [];
      const activeRoot = roots.find((r) => r && r.active) || roots[0];
      const profList =
        Array.isArray(activeRoot?.profiles) && activeRoot!.profiles.length > 0
          ? activeRoot!.profiles
          : [{ dir: "Default", name: "Default" }];
      const currentProf = asText(edit?.profile) || asText(state.profiles?.active_profile) || "Default";

      const titleRow = el("div", "pop-title");
      titleRow.appendChild(el("span", undefined, edit ? "Edit Space" : "New Space"));
      pop.appendChild(titleRow);

      const nameInp = el("input", "pop-input") as HTMLInputElement;
      nameInp.id = "sp-name";
      nameInp.placeholder = "Space name (Work, Personal...)";
      nameInp.value = asText(edit?.name);
      pop.appendChild(nameInp);

      const iconInp = el("input", "pop-input") as HTMLInputElement;
      iconInp.id = "sp-icon";
      iconInp.placeholder = "Icon or emoji (optional)";
      iconInp.value = asText(edit?.icon);
      iconInp.maxLength = 4;
      pop.appendChild(iconInp);

      const swRow = el("div", "swatch-row");
      swRow.id = "sp-swatches";
      pop.appendChild(swRow);

      const profSel = el("select", "pop-select") as HTMLSelectElement;
      profSel.id = "sp-prof";
      for (const p of profList) {
        if (!p || typeof p !== "object") continue;
        const pDir = asText(p.dir);
        const pName = asText(p.name) || pDir;
        const opt = el("option", undefined, `Profile: ${pName} (${pDir})`) as HTMLOptionElement;
        opt.value = pDir;
        opt.selected = pDir === currentProf;
        profSel.appendChild(opt);
      }
      pop.appendChild(profSel);

      const actions = el("div", "pop-actions");
      if (edit && spaces.length > 1) {
        const delBtn = el("button", "btn-ghost", "Delete");
        delBtn.type = "button";
        delBtn.id = "pop-del";
        delBtn.style.marginRight = "auto";
        delBtn.style.color = "var(--red)";
        delBtn.addEventListener("click", () => {
          invoke("space.delete", { id: edit.id }).catch(() => {});
          openPopover = null;
          render();
        });
        actions.appendChild(delBtn);
      }
      const cancelBtn = el("button", "btn-ghost", "Cancel");
      cancelBtn.type = "button";
      cancelBtn.id = "pop-cancel";
      const saveBtn = el("button", "btn-primary", edit ? "Save" : "Create");
      saveBtn.type = "button";
      saveBtn.id = "pop-save";
      actions.append(cancelBtn, saveBtn);
      pop.appendChild(actions);

      const drawSwatches = () => {
        clearChildren(swRow);
        for (const ck of COLOR_KEYS) {
          const b = el("button", "swatch" + (ck === chosenColor ? " selected" : ""));
          b.type = "button";
          b.style.background = spaceColorHex(state!.theme, ck);
          b.title = ck;
          b.onclick = () => {
            chosenColor = ck;
            drawSwatches();
          };
          swRow.appendChild(b);
        }
      };
      drawSwatches();

      const submit = () => {
        const name = nameInp.value.trim() || "Space";
        const icon = iconInp.value.trim() || firstGraphemeChar(name, "S").toUpperCase();
        if (edit) {
          invoke("space.update", {
            id: edit.id,
            name,
            icon,
            color_key: chosenColor,
            profile: profSel.value,
          }).catch(() => {});
        } else {
          invoke("space.create", {
            name,
            icon,
            color_key: chosenColor,
            profile: profSel.value,
          }).catch(() => {});
        }
        openPopover = null;
        render();
      };
      cancelBtn.addEventListener("click", () => { openPopover = null; render(); });
      saveBtn.addEventListener("click", submit);
      nameInp.addEventListener("keydown", (e) => { if (e.key === "Enter") submit(); });
      scheduleFocus(nameInp);
      return pop;
    }

    return null;
  }

  function render() {
    if (!state || disposed) return;
    const prevScrollEl = appEl!.querySelector(".tab-scroll") as HTMLElement | null;
    const prevScrollTop = prevScrollEl ? prevScrollEl.scrollTop : 0;

    const sp = activeSpace();
    const tab = activeTab();
    const sidebarState = state.sidebar || { pinned: true, mode: "full", width: 260, peeking: false };
    const cfg = state.config || ({} as BootstrapState["config"]);
    const site = state.site || { host: "", blocked: 0, allowed: false, hidden_count: 0 };
    const profiles = state.profiles || {
      active_root: "",
      active_root_label: "",
      active_data_dir: "",
      active_profile: "Default",
      snapshot: false,
      snapshot_reason: "",
      roots: [],
    };
    const profile = asText(sp?.profile) || asText(profiles.active_profile) || "Default";
    const isIcons = sidebarState.mode === "icons" && !sidebarState.peeking;
    const isFloating = !sidebarState.pinned && Boolean(sidebarState.peeking);

    applyTheme(state.theme, sp?.color_key);

    appEl!.className = "sidebar" + (isIcons ? " icons-mode" : "") + (isFloating ? " floating" : "");
    clearChildren(appEl!);
    hoverEl = null;

    // 1. Top Nav Row
    const topNav = el("div", "top-nav");
    const grpPin = el("div", "top-nav-group");
    const pinBtn = el("button", "icon-btn" + (sidebarState.pinned ? " active" : ""));
    pinBtn.type = "button";
    pinBtn.id = "btn-pin-side";
    pinBtn.title = sidebarState.pinned ? "Unpin sidebar (Super+S)" : "Pin sidebar (Super+S)";
    pinBtn.appendChild(createSvgIcon("sidebar", 15));
    pinBtn.addEventListener("click", () => { invoke("sidebar.togglePin").catch(() => {}); });
    grpPin.appendChild(pinBtn);

    const grpNav = el("div", "top-nav-group top-nav-nav");
    const backBtn = el("button", "icon-btn") as HTMLButtonElement;
    backBtn.type = "button";
    backBtn.id = "btn-back";
    backBtn.disabled = !tab?.can_back;
    backBtn.title = "Back (Super+Delete / Super+[)";
    backBtn.appendChild(createSvgIcon("back", 15));
    backBtn.addEventListener("click", () => { invoke("tab.back").catch(() => {}); });

    const fwdBtn = el("button", "icon-btn") as HTMLButtonElement;
    fwdBtn.type = "button";
    fwdBtn.id = "btn-fwd";
    fwdBtn.disabled = !tab?.can_fwd;
    fwdBtn.title = "Forward (Super+\\ / Super+])";
    fwdBtn.appendChild(createSvgIcon("forward", 15));
    fwdBtn.addEventListener("click", () => { invoke("tab.forward").catch(() => {}); });

    const reloadBtn = el("button", "icon-btn");
    reloadBtn.type = "button";
    reloadBtn.id = "btn-reload";
    reloadBtn.title = tab?.loading ? "Stop" : "Reload (Super+R)";
    reloadBtn.appendChild(createSvgIcon(tab?.loading ? "close" : "reload", 14));
    reloadBtn.addEventListener("click", () => {
      invoke(tab?.loading ? "tab.stop" : "tab.reload").catch(() => {});
    });
    grpNav.append(backBtn, fwdBtn, reloadBtn);
    topNav.append(grpPin, grpNav);
    appEl!.appendChild(topNav);

    // 2. Quiet URL Pill
    const urlWrap = el("div", "url-wrap");
    const hostText = tab ? displayHost(tab.url) : "Search or enter URL";
    const urlPill = el("div", "url-pill");
    urlPill.id = "url-pill";
    urlPill.title = asText(tab?.url);
    const urlHostEl = el("span", "url-host");
    if (site.media_video || site.media_audio) {
      const mdot = el("span", "media-pill-dot");
      mdot.title =
        site.media_video && site.media_audio
          ? "Camera/screen and microphone active"
          : site.media_video
            ? "Camera or screen share active"
            : "Microphone active";
      urlHostEl.appendChild(mdot);
    }
    urlHostEl.appendChild(document.createTextNode(hostText));
    urlPill.appendChild(urlHostEl);

    const pillActions = el("div", "url-pill-actions");
    const copyBtn = el("button", "pill-btn");
    copyBtn.type = "button";
    copyBtn.id = "btn-copy";
    copyBtn.title = "Copy URL (Super+Shift+C)";
    copyBtn.appendChild(createSvgIcon(copiedUrl ? "check" : "copy", 13));
    copyBtn.addEventListener("click", (e) => {
      e.stopPropagation();
      invoke("tab.copyUrl").catch(() => {});
      copiedUrl = true;
      render();
      if (copyTimer !== null) clearTimeout(copyTimer);
      copyTimer = setTimeout(() => {
        copyTimer = null;
        copiedUrl = false;
        if (!disposed) render();
      }, 1200);
    });

    const blockedCount = typeof site.blocked === "number" && Number.isFinite(site.blocked) ? site.blocked : 0;
    const siteBtn = el("button", "pill-btn" + (blockedCount > 0 && !site.allowed ? " active" : ""));
    siteBtn.type = "button";
    siteBtn.id = "btn-site";
    siteBtn.title = "Site controls";
    siteBtn.appendChild(createSvgIcon("shield", 13));
    if (blockedCount > 0 && !site.allowed) {
      siteBtn.appendChild(el("span", "pill-badge", blockedCount > 99 ? "99" : String(blockedCount)));
    }
    siteBtn.addEventListener("click", (e) => {
      e.stopPropagation();
      openPopover = openPopover?.kind === "site" ? null : { kind: "site" };
      render();
    });

    const extBtn = el("button", "pill-btn" + (state.ext_bar_open ? " active" : ""));
    extBtn.type = "button";
    extBtn.id = "btn-ext";
    extBtn.title = "Chrome Extensions Bar (Super+Shift+E)";
    extBtn.appendChild(createSvgIcon("puzzle", 13));
    extBtn.addEventListener("click", (e) => {
      e.stopPropagation();
      invoke("ext.toggleBar").catch(() => {});
    });

    pillActions.append(copyBtn, siteBtn, extBtn);
    urlPill.appendChild(pillActions);
    urlPill.addEventListener("click", (e) => {
      if (safeClosest(e.target, "button")) return;
      invoke("palette.open", { mode: "url" }).catch(() => {});
    });
    urlWrap.appendChild(urlPill);
    appEl!.appendChild(urlWrap);

    // 3. Snapshot notice
    if (profiles.snapshot) {
      const snap = el("div", "snapshot-bar");
      snap.title = asText(profiles.snapshot_reason);
      snap.appendChild(el("span", undefined, `Snapshot · ${asText(profiles.active_root_label)} open`));
      appEl!.appendChild(snap);
    }

    // 4. Compact Chrome Extensions strip
    const enabledExts = Array.isArray(state.extensions)
      ? state.extensions.filter((e) => e && typeof e === "object" && e.enabled)
      : [];
    if (cfg.show_sidebar_extensions && enabledExts.length > 0) {
      const strip = el("div", "ext-strip");
      for (const ext of enabledExts.slice(0, 8)) {
        const extName = asText(ext.name);
        const extId = asText(ext.id);
        const btn = el("button", "ext-chip" + (state.ext_bar_open ? " open" : ""));
        btn.type = "button";
        btn.title = `${extName}: click to open Chrome extensions bar`;
        const fallbackLetter = firstGraphemeChar(extName, "E").toUpperCase();
        if (ext.has_icon) {
          btn.appendChild(
            createSafeIconImg(extIconSrc(profile, extId), fallbackLetter, {
              fallbackClass: "ext-chip-fallback",
            })
          );
        } else {
          btn.appendChild(el("span", "ext-chip-fallback", fallbackLetter));
        }
        btn.onclick = () => { invoke("ext.toggleBar", { open: true }).catch(() => {}); };
        btn.oncontextmenu = (e) => {
          e.preventDefault();
          showContextMenu(e.clientX, e.clientY, [
            { header: extName },
            { label: "Show Extensions Toolbar", shortcut: "Super+Shift+E", onClick: () => { invoke("ext.toggleBar", { open: true }).catch(() => {}); } },
            { label: "Manage Extensions", shortcut: "Super+Shift+X", onClick: () => { invoke("ext.openManager").catch(() => {}); } },
            { label: "Chrome Web Store", onClick: () => { invoke("ext.openWebStore").catch(() => {}); } },
          ]);
        };
        strip.appendChild(btn);
      }
      appEl!.appendChild(strip);
    }

    // 5. Favorites Grid (Arc Essentials)
    const favGrid = el("div", "fav-grid");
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
      const dragged = tabsList().find((t) => t.id === dragTabId);
      if (dragged) addSafeFav(dragged.url, dragged.title, dragged.favicon);
    };
    const favorites = Array.isArray(state.workspace?.favorites)
      ? state.workspace.favorites.filter((f) => f && typeof f === "object")
      : [];
    if (favorites.length > 0) {
      for (const fav of favorites) {
        const favUrl = asText(fav.url);
        const favTitle = asText(fav.title);
        const favId = asText(fav.id);
        const tile = el("button", "fav-tile" + (tab && tab.url === favUrl ? " active" : ""));
        tile.type = "button";
        tile.title = `${favTitle}\n${favUrl}`;
        const src = faviconSrc(profile, favUrl, asText(fav.favicon));
        const letter = initialLetter(favUrl, favTitle);
        tile.appendChild(createSafeIconImg(src, letter, { fallbackClass: "fav-letter" }));
        tile.onclick = () => {
          const safeUrl = sanitizeNavigableUrl(favUrl);
          if (safeUrl) invoke("fav.open", { url: safeUrl }).catch(() => {});
        };
        tile.oncontextmenu = (e) => {
          e.preventDefault();
          showContextMenu(e.clientX, e.clientY, [
            {
              label: "Open in Peek",
              onClick: () => {
                const safeUrl = sanitizeNavigableUrl(favUrl);
                if (safeUrl) invoke("peek.open", { url: safeUrl }).catch(() => {});
              },
            },
            { label: "Copy URL", onClick: () => { invoke("tab.copyUrl", { url: favUrl }).catch(() => {}); } },
            { sep: true },
            { label: "Remove Favorite", danger: true, onClick: () => { invoke("fav.remove", { id: favId }).catch(() => {}); } },
          ]);
        };
        favGrid.appendChild(tile);
      }
      appEl!.appendChild(favGrid);
    }

    // 6. Active Space Header
    if (sp) {
      const sh = el("div", "space-header");
      const roots = Array.isArray(profiles.roots) ? profiles.roots : [];
      const activeRoot = roots.find((r) => r && r.active);
      const profObj = Array.isArray(activeRoot?.profiles)
        ? activeRoot!.profiles.find((p) => p && p.dir === sp.profile)
        : undefined;

      const spTitle = el("div", "space-title");
      spTitle.appendChild(el("span", "space-dot"));
      spTitle.appendChild(el("span", "space-name", asText(sp.name)));
      spTitle.appendChild(el("span", "space-profile-tag", asText(profObj?.name) || asText(sp.profile)));
      sh.appendChild(spTitle);

      const spMenuBtn = el("button", "icon-btn");
      spMenuBtn.type = "button";
      spMenuBtn.id = "btn-sp-menu";
      spMenuBtn.title = "Space options";
      spMenuBtn.appendChild(createSvgIcon("dots", 14));
      spMenuBtn.addEventListener("click", (e) => {
        e.stopPropagation();
        const r = (e.currentTarget as HTMLElement).getBoundingClientRect();
        showContextMenu(r.left - 140, r.bottom + 4, [
          { label: "New Folder", onClick: () => { openPopover = { kind: "folder", spaceId: sp.id }; render(); } },
          { label: "Edit Space & Profile", onClick: () => { openPopover = { kind: "space", editId: sp.id }; render(); } },
          { label: "New Space", onClick: () => { openPopover = { kind: "space" }; render(); } },
          { sep: true },
          {
            label: "Bookmark Current Tab to Favorites",
            onClick: () => {
              const cur = activeTab();
              if (cur && isSafeHttpUrl(cur.url)) {
                invoke("fav.add").catch(() => {});
              }
            },
          },
          { label: "Clear Today's Tabs", onClick: () => { invoke("tab.clearToday", { space_id: sp.id }).catch(() => {}); } },
        ]);
      });
      sh.appendChild(spMenuBtn);
      appEl!.appendChild(sh);
    }

    // 7. Scrollable Tabs (Folders -> Pinned -> Divider + New Tab -> Today)
    const scroll = el("div", "tab-scroll");
    const spaceId = asText(sp?.id);
    const allTabs = tabsList();

    const pinnedZone = el("div", "section-drop");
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
      invoke("tab.move", { id: dragTabId, space_id: spaceId, folder_id: "", pinned: true }).catch(() => {});
    };
    pinnedZone.appendChild(renderFolderTree(spaceId, "", profile, new Set<string>(), 0));
    const pinnedTabs = allTabs.filter((t) => asText(t.space_id) === spaceId && t.pinned && !asText(t.folder_id));
    for (const pt of pinnedTabs) pinnedZone.appendChild(renderTabRow(pt, profile));
    scroll.appendChild(pinnedZone);

    // Divider + Clear
    const todayTabs = allTabs.filter((t) => asText(t.space_id) === spaceId && !t.pinned);
    const divider = el("div", "today-divider");
    divider.appendChild(el("div", "today-line"));
    if (todayTabs.length > 1) {
      const clearBtn = el("button", "clear-btn", "Clear");
      clearBtn.type = "button";
      clearBtn.id = "btn-clear";
      clearBtn.title = "Archive inactive Today tabs";
      clearBtn.addEventListener("click", () => { invoke("tab.clearToday", { space_id: spaceId }).catch(() => {}); });
      divider.appendChild(clearBtn);
    }
    scroll.appendChild(divider);

    // New Tab Button
    const newBtn = el("button", "new-tab-btn");
    newBtn.type = "button";
    newBtn.appendChild(createSvgIcon("plus", 14));
    newBtn.appendChild(el("span", undefined, "New Tab"));
    newBtn.appendChild(el("kbd", undefined, "Super+T"));
    newBtn.onclick = () => { invoke("palette.open", { mode: "newtab" }).catch(() => {}); };
    scroll.appendChild(newBtn);

    // Today drop zone
    const todayZone = el("div", "section-drop");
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
      invoke("tab.move", { id: dragTabId, space_id: spaceId, folder_id: "", pinned: false }).catch(() => {});
    };
    for (const tt of todayTabs) todayZone.appendChild(renderTabRow(tt, profile));
    scroll.appendChild(todayZone);
    appEl!.appendChild(scroll);
    scroll.scrollTop = prevScrollTop;

    // 8. Footer: Downloads | Spaces | +Space | Profiles | Settings | Agent
    const downloads = Array.isArray(state.downloads) ? state.downloads : [];
    const activeDls = downloads.filter((d) => d && d.state === 0).length;
    const footer = el("div", "footer");

    const dlBtn = el("button", "icon-btn dl-btn");
    dlBtn.type = "button";
    dlBtn.title = "Library: Downloads, History, Bookmarks, Archive";
    dlBtn.appendChild(createSvgIcon("download", 15));
    if (activeDls > 0) dlBtn.appendChild(el("span", "dl-dot"));
    dlBtn.onclick = () => { invoke("tab.create", { url: "qi://ui/library.html#downloads" }).catch(() => {}); };
    footer.appendChild(dlBtn);

    const switcher = el("div", "space-switcher");
    for (const s of spacesList()) {
      const b = el("button", "sp-pill" + (s.id === sp?.id ? " active" : ""));
      b.type = "button";
      b.style.setProperty("--sp-c", spaceColorHex(state.theme, asText(s.color_key)));
      b.title = `${asText(s.name)} (${asText(s.profile)})`;
      b.textContent = asText(s.icon) || firstGraphemeChar(s.name, "S").toUpperCase();
      b.onclick = () => { invoke("space.select", { id: s.id }).catch(() => {}); };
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
        invoke("tab.move", { id: dragTabId, space_id: s.id, folder_id: "", pinned: false }).catch(() => {});
      };
      switcher.appendChild(b);
    }
    const addSp = el("button", "icon-btn");
    addSp.type = "button";
    addSp.style.width = "24px";
    addSp.style.height = "24px";
    addSp.title = "New Space (Super+Alt+N)";
    addSp.appendChild(createSvgIcon("plus", 13));
    addSp.onclick = () => { openPopover = { kind: "space" }; render(); };
    switcher.appendChild(addSp);
    footer.appendChild(switcher);

    const profBtn = el("button", "icon-btn");
    profBtn.type = "button";
    profBtn.title = "Chrome Profiles (Super+Shift+M)";
    profBtn.appendChild(createSvgIcon("user", 15));
    profBtn.onclick = () => { invoke("tab.create", { url: "qi://ui/profiles.html" }).catch(() => {}); };
    footer.appendChild(profBtn);

    const setBtn = el("button", "icon-btn");
    setBtn.type = "button";
    setBtn.title = "Settings (Super+.)";
    setBtn.appendChild(createSvgIcon("settings", 15));
    setBtn.onclick = () => { invoke("tab.create", { url: "qi://ui/settings.html" }).catch(() => {}); };
    footer.appendChild(setBtn);

    const aiBtn = el("button", "icon-btn" + (state.agent_open ? " active" : ""));
    aiBtn.type = "button";
    aiBtn.title = "AI Agent Panel (Super+Shift+A)";
    aiBtn.appendChild(createSvgIcon("sparkle", 15));
    aiBtn.onclick = () => { invoke("agent.toggle").catch(() => {}); };
    footer.appendChild(aiBtn);

    appEl!.appendChild(footer);

    // Sync Hover URL pill right before footer (shared with "hover" event handler)
    syncHoverUrlEl(footer);

    // Popover if open
    const pop = renderPopover();
    if (pop) appEl!.appendChild(pop);

    // Right-edge resize handle (pinned full mode)
    if (sidebarState.pinned && !isIcons) {
      const handle = el("div", "resize-handle");
      handle.onmousedown = (e) => {
        e.preventDefault();
        activeResizeCleanup?.();
        resizing = true;
        const startX = e.screenX;
        const startW = typeof sidebarState.width === "number" && Number.isFinite(sidebarState.width)
          ? sidebarState.width
          : 260;
        const finishResize = () => {
          resizing = false;
          window.removeEventListener("mousemove", onMove);
          window.removeEventListener("mouseup", finishResize);
          window.removeEventListener("blur", finishResize);
          if (activeResizeCleanup === finishResize) activeResizeCleanup = null;
        };
        const onMove = (ev: MouseEvent) => {
          if (ev.buttons === 0) {
            finishResize();
            return;
          }
          const w = Math.max(200, Math.min(420, startW + (ev.screenX - startX)));
          invoke("sidebar.resize", { width: Math.round(w) }).catch(() => {});
        };
        activeResizeCleanup = finishResize;
        window.addEventListener("mousemove", onMove);
        window.addEventListener("mouseup", finishResize);
        window.addEventListener("blur", finishResize);
      };
      appEl!.appendChild(handle);
    }
  }

  const unsubs: Array<() => void> = [
    onEvent<BootstrapState>("state", (next) => {
      if (disposed || !next || typeof next !== "object") return;
      state = next;
      render();
    }),
    onEvent("theme", (t) => {
      if (disposed || !state || !t || typeof t !== "object") return;
      state.theme = t;
      render();
    }),
    onEvent("downloads", (dls) => {
      if (disposed || !state || !Array.isArray(dls)) return;
      state.downloads = dls;
      render();
    }),
    onEvent<{ url?: string }>("hover", (h) => {
      if (disposed || !state) return;
      state.hover_url = h && typeof h === "object" ? asText(h.url) : "";
      syncHoverUrlEl();
    }),
  ];

  (async () => {
    try {
      const b = await invoke<BootstrapState>("app.bootstrap");
      if (!disposed && b && typeof b === "object") {
        state = b;
        render();
      }
    } catch {
      // ignore RPC failure on bootstrap
    }
  })();

  return () => {
    disposed = true;
    closeMenus();
    activeResizeCleanup?.();
    if (copyTimer !== null) clearTimeout(copyTimer);
    if (leaveTimer !== null) clearTimeout(leaveTimer);
    if (focusTimer !== null) clearTimeout(focusTimer);
    document.removeEventListener("click", onDocClick);
    document.removeEventListener("keydown", onDocKeyDown);
    document.removeEventListener("mouseenter", onDocMouseEnter);
    document.removeEventListener("mouseleave", onDocMouseLeave);
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountSidebar();
}
