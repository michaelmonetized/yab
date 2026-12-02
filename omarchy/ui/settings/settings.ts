import { applyTheme, BootstrapState, escapeHtml, extIconSrc, invoke, onEvent } from "../shared/bridge";

const SEARCH_PRESETS: Array<{ label: string; url: string }> = [
  { label: "DuckDuckGo", url: "https://duckduckgo.com/?q={}" },
  { label: "Google", url: "https://www.google.com/search?q={}" },
  { label: "Kagi", url: "https://kagi.com/search?q={}" },
  { label: "Unduck", url: "https://unduck.link?q={}" },
  { label: "Perplexity", url: "https://www.perplexity.ai/search?q={}" },
];

const SHORTCUTS: Array<[string, string]> = [
  ["Address / Command Bar", "Ctrl+L / Alt+D / F6"],
  ["New Tab / Switch Tab", "Ctrl+T"],
  ["Actions & Commands", "Ctrl+K"],
  ["Pin / Unpin Sidebar", "Ctrl+S"],
  ["Cycle Sidebar (Full / Icons / Hidden)", "Ctrl+Shift+B"],
  ["Toggle Chrome Extensions Bar (LastPass)", "Ctrl+Shift+E"],
  ["Link Peek", "Shift+Click link"],
  ["Link Preview Card", "Shift+Hover link"],
  ["Toggle Split View", "Ctrl+Alt+S"],
  ["Toggle Reading Mode", "Ctrl+Alt+R"],
  ["Hide Element on Page (Zap)", "Ctrl+Shift+H"],
  ["AI Agent Panel", "Ctrl+Shift+A"],
  ["Close Tab / Peek", "Ctrl+W"],
  ["Reopen Closed Tab", "Ctrl+Shift+T"],
  ["Pin / Unpin Tab", "Ctrl+D"],
  ["Mute / Unmute Tab", "Ctrl+M"],
  ["Copy Page URL", "Ctrl+Shift+C"],
  ["Switch Space 1..9", "Ctrl+Alt+1 .. 9"],
  ["Next / Previous Space", "Ctrl+Alt+Right / Left"],
  ["New Space", "Ctrl+Alt+N"],
  ["Next / Previous Tab", "Ctrl+Tab / Ctrl+Shift+Tab"],
  ["Tab 1..9", "Ctrl+1 .. 9 / Alt+1 .. 9"],
  ["Back / Forward", "Alt+Left / Alt+Right"],
  ["Reload / Hard Reload", "Ctrl+R / Ctrl+Shift+R"],
  ["Find in Page", "Ctrl+F"],
  ["History / Bookmarks / Downloads / Archive", "Ctrl+H / Ctrl+Alt+B / Ctrl+Shift+J / Ctrl+Alt+A"],
  ["Chrome Profiles", "Ctrl+Shift+M"],
  ["Chrome Extensions Manager", "Ctrl+Shift+X"],
  ["Settings", "Ctrl+,"],
  ["DevTools", "F12 / Ctrl+Shift+I"],
  ["New Window / Private Window", "Ctrl+N / Ctrl+Shift+N"],
  ["Zoom In / Out / Reset", "Ctrl+= / Ctrl+- / Ctrl+0"],
  ["Fullscreen", "F11"],
  ["Quit Qi", "Ctrl+Q"],
];

const contentEl = document.getElementById("content")!;
let boot: BootstrapState | null = null;
let section = "general";

document.querySelectorAll<HTMLButtonElement>(".nav-btn").forEach((b) => {
  b.onclick = () => {
    section = b.dataset.sec || "general";
    document.querySelectorAll(".nav-btn").forEach((x) => x.classList.toggle("active", x === b));
    render();
  };
});

async function savePatch(patch: Record<string, any>) {
  await invoke("config.update", patch);
}

function makeToggle(on: boolean, onToggle: (next: boolean) => void): HTMLElement {
  const b = document.createElement("button");
  b.className = "toggle" + (on ? " on" : "");
  b.onclick = () => onToggle(!on);
  return b;
}

function render() {
  if (!boot) return;
  const c = boot.config;
  const t = boot.theme;
  contentEl.innerHTML = "";

  if (section === "general") {
    contentEl.innerHTML = `<h2>General</h2>`;
    const g = document.createElement("div");
    g.className = "group";

    // Search engine
    const rSearch = document.createElement("div");
    rSearch.className = "row";
    rSearch.innerHTML = `<div><div class="row-label">Search Engine</div></div>`;
    const sel = document.createElement("select");
    sel.className = "ctrl-select";
    const matched = SEARCH_PRESETS.some((p) => p.url === c.search);
    for (const p of SEARCH_PRESETS) {
      const opt = document.createElement("option");
      opt.value = p.url;
      opt.textContent = p.label;
      opt.selected = p.url === c.search;
      sel.appendChild(opt);
    }
    if (!matched) {
      const opt = document.createElement("option");
      opt.value = c.search;
      opt.textContent = "Custom";
      opt.selected = true;
      sel.appendChild(opt);
    }
    sel.onchange = () => savePatch({ search: sel.value });
    rSearch.appendChild(sel);
    g.appendChild(rSearch);

    // Search template
    const rTmpl = document.createElement("div");
    rTmpl.className = "row";
    rTmpl.innerHTML = `<div><div class="row-label">Search URL Template</div></div>`;
    const inp = document.createElement("input");
    inp.className = "ctrl-input";
    inp.value = c.search;
    inp.onchange = () => savePatch({ search: inp.value.trim() });
    rTmpl.appendChild(inp);
    g.appendChild(rTmpl);

    // Sidebar pinned
    const rPin = document.createElement("div");
    rPin.className = "row";
    rPin.innerHTML = `<div><div class="row-label">Pin Sidebar Open</div></div>`;
    rPin.appendChild(makeToggle(c.sidebar_pinned, (v) => savePatch({ sidebar_pinned: v, sidebar_mode: v ? "full" : "hidden" })));
    g.appendChild(rPin);

    // Auto-archive hours
    const rArch = document.createElement("div");
    rArch.className = "row";
    rArch.innerHTML = `<div><div class="row-label">Auto-Archive Today's Tabs (Hours)</div><div class="row-data">${c.archive_after_hours === 0 ? "Off" : `${c.archive_after_hours}h`}</div></div>`;
    const archInp = document.createElement("input");
    archInp.type = "number";
    archInp.min = "0";
    archInp.max = "720";
    archInp.className = "ctrl-input";
    archInp.style.minWidth = "110px";
    archInp.value = String(c.archive_after_hours);
    archInp.onchange = () => savePatch({ archive_after_hours: Number(archInp.value) || 0 });
    rArch.appendChild(archInp);
    g.appendChild(rArch);

    contentEl.appendChild(g);
    return;
  }

  if (section === "peek") {
    contentEl.innerHTML = `<h2>Peek & Browsing</h2>`;
    const g = document.createElement("div");
    g.className = "group";

    const addSwitch = (label: string, val: boolean, key: string) => {
      const r = document.createElement("div");
      r.className = "row";
      r.innerHTML = `<div class="row-label">${escapeHtml(label)}</div>`;
      r.appendChild(makeToggle(val, (v) => savePatch({ [key]: v })));
      g.appendChild(r);
    };
    addSwitch("Link Peek (Shift+Click)", c.peek_enabled, "peek_enabled");
    addSwitch("External Links from Pinned Tabs Open in Peek", c.peek_external_from_pinned, "peek_external_from_pinned");
    addSwitch("Link Preview Cards (Shift+Hover)", c.link_preview_cards, "link_preview_cards");
    addSwitch("Show Extension Icons in Sidebar", c.show_sidebar_extensions, "show_sidebar_extensions");
    contentEl.appendChild(g);
    return;
  }

  if (section === "theme") {
    contentEl.innerHTML = `<h2>Omarchy Theme</h2>`;
    const info = document.createElement("div");
    info.className = "group";
    info.innerHTML = `
      <div class="row"><div class="row-label">Active Theme</div><div class="row-data">${escapeHtml(t.name)} (${t.dark ? "dark" : "light"})</div></div>
      <div class="row"><div class="row-label">Monospace Font</div><div class="row-data">${escapeHtml(t.font)}</div></div>
      <div class="row"><div class="row-label">Source</div><div class="row-data">${escapeHtml(t.source)}</div></div>
    `;
    contentEl.appendChild(info);

    const gridWrap = document.createElement("div");
    gridWrap.className = "group";
    const grid = document.createElement("div");
    grid.className = "palette-grid";
    for (const [k, hex] of Object.entries(t.colors)) {
      const card = document.createElement("div");
      card.className = "swatch-card";
      card.innerHTML = `
        <span class="swatch-dot" style="background:${escapeHtml(hex)}"></span>
        <div><div class="swatch-key">${escapeHtml(k)}</div><div class="swatch-hex">${escapeHtml(hex)}</div></div>
      `;
      grid.appendChild(card);
    }
    gridWrap.appendChild(grid);
    contentEl.appendChild(gridWrap);
    return;
  }

  if (section === "extensions") {
    contentEl.innerHTML = `<h2>Chrome Extensions</h2>`;
    const bar = document.createElement("div");
    bar.style.cssText = "display:flex;gap:8px;margin-bottom:16px;flex-wrap:wrap;";
    const b1 = document.createElement("button");
    b1.className = "btn primary";
    b1.textContent = "Toggle Extensions Bar (Ctrl+Shift+E)";
    b1.onclick = () => invoke("ext.toggleBar", { open: true });
    const b2 = document.createElement("button");
    b2.className = "btn";
    b2.textContent = "Open chrome://extensions";
    b2.onclick = () => invoke("ext.openManager");
    const b3 = document.createElement("button");
    b3.className = "btn";
    b3.textContent = "Chrome Web Store";
    b3.onclick = () => invoke("ext.openWebStore");
    bar.append(b1, b2, b3);
    contentEl.appendChild(bar);

    const g = document.createElement("div");
    g.className = "group";
    const prof = boot.profiles.active_profile || "Default";
    if (boot.extensions.length === 0) {
      g.innerHTML = `<div class="row"><div class="row-data">No extensions installed in ${escapeHtml(prof)}</div></div>`;
    } else {
      for (const e of boot.extensions) {
        const row = document.createElement("div");
        row.className = "ext-row";
        row.innerHTML = `
          <div class="ext-ico">${e.has_icon ? `<img src="${escapeHtml(extIconSrc(prof, e.id))}" />` : escapeHtml(e.name[0] || "E")}</div>
          <div class="ext-info">
            <div class="ext-name">${escapeHtml(e.name)}</div>
            <div class="ext-meta">${escapeHtml(e.version || "")}${e.unpacked ? " · unpacked" : ""} · ${escapeHtml(e.id)}</div>
          </div>
          <span class="badge ${e.enabled ? "" : "off"}">${e.enabled ? "Enabled" : "Disabled"}</span>
        `;
        g.appendChild(row);
      }
    }
    contentEl.appendChild(g);
    return;
  }

  if (section === "blocking") {
    contentEl.innerHTML = `<h2>Blocking & Hidden Elements</h2>`;
    const g = document.createElement("div");
    g.className = "group";
    const r = document.createElement("div");
    r.className = "row";
    r.innerHTML = `<div class="row-label">Built-In Ad & Tracker Blocker</div>`;
    r.appendChild(makeToggle(c.blocker_enabled, (v) => savePatch({ blocker_enabled: v })));
    g.appendChild(r);
    contentEl.appendChild(g);

    const hiddenEntries = Object.entries(boot.hidden_all || {});
    const g2 = document.createElement("div");
    g2.className = "group";
    if (hiddenEntries.length === 0) {
      g2.innerHTML = `<div class="row"><div class="row-data">No hidden elements (press Ctrl+Shift+H on any page to hide an element)</div></div>`;
    } else {
      for (const [host, sels] of hiddenEntries) {
        const row = document.createElement("div");
        row.className = "row";
        row.innerHTML = `<div><div class="row-label">${escapeHtml(host)}</div><div class="row-data">${sels.length} hidden rule(s)</div></div>`;
        const clr = document.createElement("button");
        clr.className = "btn danger";
        clr.textContent = "Restore";
        clr.onclick = () => invoke("tab.clearHidden", { host });
        row.appendChild(clr);
        g2.appendChild(row);
      }
    }
    contentEl.appendChild(g2);
    return;
  }

  if (section === "agent") {
    contentEl.innerHTML = `<h2>AI Agent</h2>`;
    const g = document.createElement("div");
    g.className = "group";

    const addInput = (label: string, val: string, key: string, type = "text") => {
      const r = document.createElement("div");
      r.className = "row";
      r.innerHTML = `<div class="row-label">${escapeHtml(label)}</div>`;
      const inp = document.createElement("input");
      inp.className = "ctrl-input";
      inp.type = type;
      inp.value = val;
      inp.onchange = () => savePatch({ [key]: type === "number" ? Number(inp.value) : inp.value.trim() });
      r.appendChild(inp);
      g.appendChild(r);
    };
    addInput("API Endpoint", c.agent_endpoint, "agent_endpoint");
    addInput("Model", c.agent_model, "agent_model");
    addInput("API Key Environment Variable", c.agent_api_key_env, "agent_api_key_env");
    addInput("Max Page Characters", String(c.agent_max_page_chars), "agent_max_page_chars", "number");

    const rStat = document.createElement("div");
    rStat.className = "row";
    rStat.innerHTML = `<div class="row-label">Key Status</div><span class="badge ${c.agent_has_key ? "" : "off"}">${c.agent_has_key ? "Ready" : "Not configured"}</span>`;
    g.appendChild(rStat);
    contentEl.appendChild(g);
    return;
  }

  if (section === "keys") {
    contentEl.innerHTML = `<h2>Keyboard Shortcuts</h2>`;
    const g = document.createElement("div");
    g.className = "group";
    const tbl = document.createElement("table");
    tbl.className = "keys-table";
    for (const [label, keys] of SHORTCUTS) {
      const tr = document.createElement("tr");
      tr.innerHTML = `<td>${escapeHtml(label)}</td><td><kbd>${escapeHtml(keys)}</kbd></td>`;
      tbl.appendChild(tr);
    }
    g.appendChild(tbl);
    contentEl.appendChild(g);
  }
}

async function init() {
  boot = await invoke<BootstrapState>("app.bootstrap");
  if (boot) {
    applyTheme(boot.theme);
    render();
  }
  onEvent<BootstrapState>("state", (next) => {
    boot = next;
    applyTheme(boot.theme);
    render();
  });
  onEvent("theme", (t) => {
    if (boot) { boot.theme = t; applyTheme(t); render(); }
  });
}

init();
