import {
  AcpSnapshot,
  applyTheme,
  BootstrapState,
  escapeHtml,
  extIconSrc,
  invoke,
  onEvent,
} from "../shared/bridge";

const SEARCH_PRESETS: Array<{ label: string; url: string }> = [
  { label: "DuckDuckGo", url: "https://duckduckgo.com/?q={}" },
  { label: "Google", url: "https://www.google.com/search?q={}" },
  { label: "Kagi", url: "https://kagi.com/search?q={}" },
  { label: "Unduck", url: "https://unduck.link?q={}" },
  { label: "Perplexity", url: "https://www.perplexity.ai/search?q={}" },
];

const SHORTCUTS: Array<[string, string]> = [
  ["Address / Command Bar", "Super+L / Ctrl+L / Alt+D / F6"],
  ["New Tab / Switch Tab", "Super+T / Ctrl+T"],
  ["Actions & Commands", "Ctrl+K"],
  ["Pin / Unpin Sidebar", "Super+S / Ctrl+S"],
  ["Cycle Sidebar (Full / Icons / Hidden)", "Super+Shift+B / Ctrl+Shift+B"],
  ["Toggle Chrome Extensions Bar (LastPass)", "Ctrl+Shift+E"],
  ["Link Peek", "Shift+Click link"],
  ["Link Preview Card", "Shift+Hover link"],
  ["Toggle Split View", "Ctrl+Alt+S"],
  ["Toggle Reading Mode", "Ctrl+Alt+R"],
  ["Hide Element on Page (Zap)", "Ctrl+Shift+H"],
  ["AI Agent Panel", "Ctrl+Shift+A"],
  ["Close Tab / Peek", "Super+W / Ctrl+W"],
  ["Close Window", "Super+Shift+W / Ctrl+Shift+W"],
  ["Reopen Closed Tab", "Super+Shift+T / Ctrl+Shift+T"],
  ["Duplicate Tab", "Ctrl+D"],
  ["Pin / Unpin Tab", "Super+Shift+D / Ctrl+Shift+D"],
  ["Add / Remove Favorite", "Super+D"],
  ["Mute / Unmute Tab", "Super+M / Ctrl+M"],
  ["Copy Page URL", "Super+Shift+C / Ctrl+Shift+C"],
  ["Copy Page URL as Markdown", "Super+Alt+Shift+C / Ctrl+Alt+Shift+C"],
  ["Previous / Next Tab", "Super+Alt+Up / Down / Ctrl+Shift+Tab / Ctrl+Tab"],
  ["Tab 1..9 (9 = Last Tab)", "Super+1..9 / Ctrl+1..9 / Alt+1..9"],
  ["Switch Space 1..9", "Ctrl+Alt+1 .. 9"],
  ["Next / Previous Space", "Ctrl+Alt+Right / Left"],
  ["New Space", "Ctrl+Alt+N"],
  ["Back / Forward", "Super+[ / Super+] / Alt+Left / Alt+Right"],
  ["Reload / Hard Reload", "Super+R / Super+Shift+R / Ctrl+R / Ctrl+Shift+R"],
  ["Find in Page", "Super+F / Ctrl+F"],
  ["Find Next / Previous", "Super+J / Super+K / Ctrl+G / Ctrl+Shift+G"],
  ["History", "Super+H / Super+Alt+H / Ctrl+H"],
  ["Downloads", "Super+Shift+E / Ctrl+Shift+J / Ctrl+J"],
  ["Bookmarks / Archive", "Ctrl+Alt+B / Ctrl+Alt+A"],
  ["Chrome Profiles", "Ctrl+Shift+M"],
  ["Chrome Extensions Manager", "Ctrl+Shift+X"],
  ["Settings", "Ctrl+,"],
  ["View Page Source", "Super+Alt+J / Ctrl+U"],
  ["Print Page", "Super+P / Ctrl+P"],
  ["DevTools", "Super+Shift+I / Ctrl+Shift+I / F12"],
  ["New Window / Private Window", "Super+N / Super+Shift+N / Ctrl+N / Ctrl+Shift+N"],
  ["Zoom In / Out / Reset", "Super+= / Super+- / Super+Alt+Shift+0 / Ctrl+= / - / 0"],
  ["Fullscreen", "F11"],
  ["Quit Qi", "Ctrl+Q"],
];

const contentEl = document.getElementById("content")!;
let boot: BootstrapState | null = null;
let acp: AcpSnapshot | null = null;
let section = "general";

function setSection(next: string) {
  const valid = new Set(["general", "peek", "theme", "extensions", "blocking", "agent", "keys"]);
  section = valid.has(next) ? next : "general";
  document.querySelectorAll<HTMLButtonElement>(".nav-btn").forEach((x) => {
    x.classList.toggle("active", x.dataset.sec === section);
  });
  if (section === "agent") {
    invoke<AcpSnapshot>("agent.acp.list", { refresh: false, autoConnect: true }).then((snap) => {
      if (snap) {
        acp = snap;
        render();
      }
    });
  }
  render();
}

document.querySelectorAll<HTMLButtonElement>(".nav-btn").forEach((b) => {
  b.onclick = () => setSection(b.dataset.sec || "general");
});

window.addEventListener("hashchange", () => {
  const h = location.hash.replace(/^#/, "");
  if (h) setSection(h);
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
    const snap = acp || boot.acp;
    const harnesses = snap?.harnesses || [];
    const installed = harnesses.filter((h) => h.installed);
    const missing = harnesses.filter((h) => !h.installed);
    const s = snap?.session;
    const activeId = s?.harness_id || c.agent_acp_harness || installed[0]?.id || "";
    const activeHarness = installed.find((h) => h.id === activeId) || harnesses.find((h) => h.id === activeId);

    const head = document.createElement("div");
    head.className = "sec-head";
    head.innerHTML = `<h2>AI Agent</h2>`;
    const headBtns = document.createElement("div");
    headBtns.className = "sec-head-actions";
    const rescanBtn = document.createElement("button");
    rescanBtn.className = "btn";
    rescanBtn.textContent = "Rescan System";
    rescanBtn.onclick = async () => {
      const next = await invoke<AcpSnapshot>("agent.acp.list", { refresh: true, autoConnect: false });
      if (next) { acp = next; render(); }
    };
    const openPanelBtn = document.createElement("button");
    openPanelBtn.className = "btn primary";
    openPanelBtn.textContent = "Open Agent Panel";
    openPanelBtn.onclick = () => invoke("agent.toggle", { open: true });
    headBtns.append(rescanBtn, openPanelBtn);
    head.appendChild(headBtns);
    contentEl.appendChild(head);

    // Group 1: Active ACP Harness, Default Model, Default Effort
    const g = document.createElement("div");
    g.className = "group";

    // Row: ACP Harness selector
    const rHarness = document.createElement("div");
    rHarness.className = "row";
    const hDataParts: string[] = [];
    if (activeHarness) hDataParts.push(activeHarness.command_display);
    if (s?.agent_version) hDataParts.push(`v${s.agent_version}`);
    rHarness.innerHTML = `
      <div>
        <div class="row-label">ACP Harness</div>
        ${hDataParts.length ? `<div class="row-data">${escapeHtml(hDataParts.join(" · "))}</div>` : ""}
      </div>
    `;
    const hSel = document.createElement("select");
    hSel.className = "ctrl-select";
    if (installed.length === 0) {
      const opt = document.createElement("option");
      opt.value = "";
      opt.textContent = "No ACP installed";
      hSel.appendChild(opt);
      hSel.disabled = true;
    } else {
      for (const h of installed) {
        const opt = document.createElement("option");
        opt.value = h.id;
        opt.textContent = h.name;
        opt.selected = h.id === activeId;
        hSel.appendChild(opt);
      }
      hSel.onchange = async () => {
        const next = await invoke<AcpSnapshot>("agent.acp.selectHarness", { id: hSel.value, force: false });
        if (next) { acp = next; render(); }
      };
    }
    rHarness.appendChild(hSel);
    g.appendChild(rHarness);

    // Row: Default Model (populated dynamically from chosen ACP harness)
    const rModel = document.createElement("div");
    rModel.className = "row";
    rModel.innerHTML = `
      <div>
        <div class="row-label">Default Model</div>
        ${s?.current_model ? `<div class="row-data">${escapeHtml(s.current_model)}</div>` : ""}
      </div>
    `;
    if (s?.status === "connecting") {
      const spin = document.createElement("div");
      spin.className = "inline-status";
      spin.innerHTML = `<span class="spinner"></span><span>Connecting...</span>`;
      rModel.appendChild(spin);
    } else if (s?.status === "ready" && s.models.length > 0) {
      const mSel = document.createElement("select");
      mSel.className = "ctrl-select";
      for (const m of s.models) {
        const opt = document.createElement("option");
        opt.value = m.value;
        opt.textContent = m.name;
        opt.selected = m.value === s.current_model;
        mSel.appendChild(opt);
      }
      mSel.onchange = () => {
        if (acp) acp.session.current_model = mSel.value;
        invoke("agent.acp.setModel", { model: mSel.value });
      };
      rModel.appendChild(mSel);
    } else {
      const badge = document.createElement("span");
      badge.className = "badge off";
      badge.textContent = s?.status === "auth_required" ? "Sign-in required" : "Unavailable";
      rModel.appendChild(badge);
    }
    g.appendChild(rModel);

    // Row: Default Effort (populated dynamically from chosen ACP harness + model)
    const rEffort = document.createElement("div");
    rEffort.className = "row";
    const effortTitle = s?.effort_label ? `Default ${s.effort_label}` : "Default Effort";
    rEffort.innerHTML = `
      <div>
        <div class="row-label">${escapeHtml(effortTitle)}</div>
        ${s?.current_effort ? `<div class="row-data">${escapeHtml(s.current_effort)}</div>` : ""}
      </div>
    `;
    if (s?.status === "connecting") {
      const badge = document.createElement("span");
      badge.className = "badge off";
      badge.textContent = "Loading...";
      rEffort.appendChild(badge);
    } else if (s?.status === "ready" && s.efforts.length > 0) {
      if (s.efforts.length <= 6) {
        const seg = document.createElement("div");
        seg.className = "seg-group";
        for (const e of s.efforts) {
          const btn = document.createElement("button");
          btn.className = "seg-btn" + (e.value === s.current_effort ? " active" : "");
          btn.type = "button";
          btn.textContent = e.name;
          btn.title = e.description || e.value;
          btn.onclick = () => {
            if (acp) acp.session.current_effort = e.value;
            invoke("agent.acp.setEffort", { effort: e.value });
            render();
          };
          seg.appendChild(btn);
        }
        rEffort.appendChild(seg);
      } else {
        const eSel = document.createElement("select");
        eSel.className = "ctrl-select";
        for (const e of s.efforts) {
          const opt = document.createElement("option");
          opt.value = e.value;
          opt.textContent = e.name;
          opt.selected = e.value === s.current_effort;
          eSel.appendChild(opt);
        }
        eSel.onchange = () => {
          if (acp) acp.session.current_effort = eSel.value;
          invoke("agent.acp.setEffort", { effort: eSel.value });
        };
        rEffort.appendChild(eSel);
      }
    } else {
      const badge = document.createElement("span");
      badge.className = "badge off";
      badge.textContent = s?.status === "ready" ? "Auto" : "Unavailable";
      rEffort.appendChild(badge);
    }
    g.appendChild(rEffort);

    // Row: Status
    const rStat = document.createElement("div");
    rStat.className = "row";
    const statusText =
      s?.status === "ready" ? "Connected" :
      s?.status === "connecting" ? "Connecting" :
      s?.status === "auth_required" ? "Sign-in required" :
      s?.status === "error" ? "Error" : "Idle";
    const statusCls =
      s?.status === "ready" ? "" :
      s?.status === "auth_required" ? " warn" :
      s?.status === "error" ? " err" : " off";
    const statusDetail = s?.status === "ready"
      ? [s.agent_name || s.harness_name, s.session_id ? `session ${s.session_id.slice(0, 12)}` : ""].filter(Boolean).join(" · ")
      : [s?.error, s?.auth_hint].filter(Boolean).join(" | ");
    rStat.innerHTML = `
      <div>
        <div class="row-label">Session Status</div>
        ${statusDetail ? `<div class="row-data">${escapeHtml(statusDetail)}</div>` : ""}
      </div>
    `;
    const statRight = document.createElement("div");
    statRight.style.cssText = "display:flex;align-items:center;gap:8px;flex-shrink:0;";
    const stBadge = document.createElement("span");
    stBadge.className = `badge${statusCls}`;
    stBadge.textContent = statusText;
    statRight.appendChild(stBadge);
    if (activeId && (s?.status === "auth_required" || s?.status === "error")) {
      const retry = document.createElement("button");
      retry.className = "btn";
      retry.textContent = "Retry";
      retry.onclick = () => invoke("agent.acp.selectHarness", { id: activeId, force: true });
      statRight.appendChild(retry);
    }
    rStat.appendChild(statRight);
    g.appendChild(rStat);

    // Row: Max Page Characters
    const rMax = document.createElement("div");
    rMax.className = "row";
    rMax.innerHTML = `<div class="row-label">Max Page Characters</div>`;
    const maxInp = document.createElement("input");
    maxInp.className = "ctrl-input";
    maxInp.type = "number";
    maxInp.min = "1000";
    maxInp.max = "100000";
    maxInp.style.minWidth = "130px";
    maxInp.value = String(c.agent_max_page_chars);
    maxInp.onchange = () => savePatch({ agent_max_page_chars: Number(maxInp.value) || 16000 });
    rMax.appendChild(maxInp);
    g.appendChild(rMax);

    contentEl.appendChild(g);

    // Group 2: Installed Official ACPs on this system
    const h3Inst = document.createElement("h3");
    h3Inst.className = "sub-heading";
    h3Inst.textContent = `Installed on This System (${installed.length})`;
    contentEl.appendChild(h3Inst);

    const gInst = document.createElement("div");
    gInst.className = "group";
    if (installed.length === 0) {
      gInst.innerHTML = `<div class="row"><div class="row-data">No official ACP binaries detected on PATH</div></div>`;
    } else {
      for (const h of installed) {
        const isAct = h.id === activeId;
        const row = document.createElement("div");
        row.className = "row";
        const pathLine = `${h.command_display} · ${h.source_path}`;
        const tLabel = h.transport === "native" ? "Native ACP" : h.transport === "custom" ? "Custom ACP" : `Official ACP (${h.transport})`;
        row.innerHTML = `
          <div style="min-width:0;flex:1;">
            <div class="row-label" style="display:flex;align-items:center;gap:8px;">
              <span>${escapeHtml(h.name)}</span>
              <span class="badge off">${escapeHtml(tLabel)}</span>
            </div>
            <div class="row-data">${escapeHtml(pathLine)}</div>
          </div>
        `;
        if (isAct) {
          const b = document.createElement("span");
          b.className = "badge";
          b.textContent = "Active";
          row.appendChild(b);
        } else {
          const useBtn = document.createElement("button");
          useBtn.className = "btn";
          useBtn.textContent = "Use";
          useBtn.onclick = async () => {
            const next = await invoke<AcpSnapshot>("agent.acp.selectHarness", { id: h.id, force: false });
            if (next) { acp = next; render(); }
          };
          row.appendChild(useBtn);
        }
        gInst.appendChild(row);
      }
    }
    contentEl.appendChild(gInst);

    // Group 3: Custom ACP Harness
    const h3Custom = document.createElement("h3");
    h3Custom.className = "sub-heading";
    h3Custom.textContent = "Custom ACP Harness";
    contentEl.appendChild(h3Custom);

    const gCust = document.createElement("div");
    gCust.className = "group";
    const addText = (label: string, val: string, key: string, placeholder: string) => {
      const r = document.createElement("div");
      r.className = "row";
      r.innerHTML = `<div class="row-label">${escapeHtml(label)}</div>`;
      const inp = document.createElement("input");
      inp.className = "ctrl-input";
      inp.value = val;
      inp.placeholder = placeholder;
      inp.onchange = () => savePatch({ [key]: inp.value.trim() });
      r.appendChild(inp);
      gCust.appendChild(r);
    };
    addText("Custom ACP Command", c.agent_acp_custom_command || "", "agent_acp_custom_command", "/usr/local/bin/my-acp");
    addText("Custom ACP Arguments", c.agent_acp_custom_args || "", "agent_acp_custom_args", "--acp");
    contentEl.appendChild(gCust);

    // Group 4: Other Official ACP Registry harnesses not installed
    if (missing.length > 0) {
      const det = document.createElement("details");
      det.className = "missing-acps";
      det.innerHTML = `<summary>Other Supported Official ACPs (${missing.length})</summary>`;
      const gMiss = document.createElement("div");
      gMiss.className = "group";
      gMiss.style.marginTop = "10px";
      for (const h of missing) {
        const row = document.createElement("div");
        row.className = "row";
        row.innerHTML = `
          <div>
            <div class="row-label">${escapeHtml(h.name)}</div>
            <div class="row-data">${escapeHtml(h.command_display)}</div>
          </div>
          <span class="badge off">Not installed</span>
        `;
        gMiss.appendChild(row);
      }
      det.appendChild(gMiss);
      contentEl.appendChild(det);
    }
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
    if (boot.acp) acp = boot.acp;
    const initialHash = location.hash.replace(/^#/, "");
    if (initialHash) {
      setSection(initialHash);
    } else {
      render();
    }
  }
  onEvent<BootstrapState>("state", (next) => {
    boot = next;
    if (next.acp) acp = next.acp;
    applyTheme(boot.theme);
    render();
  });
  onEvent<AcpSnapshot>("agent.acp.state", (next) => {
    acp = next;
    if (section === "agent") render();
  });
  onEvent("theme", (t) => {
    if (boot) { boot.theme = t; applyTheme(t); render(); }
  });
}

init();
