import {
  AcpSnapshot,
  applyTheme,
  asText,
  BootstrapState,
  extIconSrc,
  firstGraphemeChar,
  invoke,
  isSafeSearchTemplateUrl,
  onEvent,
  PermissionDecision,
  PermissionsSnapshot,
  sanitizeCssColor,
} from "../shared/bridge";
import { clearChildren, createSafeIconImg, el } from "../shared/dom";
import { clampFiniteInt, sanitizeEnum } from "../shared/sanitize";

const SEARCH_PRESETS: Array<{ label: string; url: string }> = [
  { label: "DuckDuckGo", url: "https://duckduckgo.com/?q={}" },
  { label: "Google", url: "https://www.google.com/search?q={}" },
  { label: "Kagi", url: "https://kagi.com/search?q={}" },
  { label: "Unduck", url: "https://unduck.link?q={}" },
  { label: "Perplexity", url: "https://www.perplexity.ai/search?q={}" },
];

const FALLBACK_SHORTCUTS: Array<[string, string]> = [
  ["Address / Command Bar", "Super+L / F6"],
  ["New Tab", "Super+T"],
  ["Actions & Commands", "Super+K"],
  ["Toggle Sidebar", "Super+S"],
  ["Cycle Sidebar (Full / Icons / Hidden)", "Super+Shift+B"],
  ["Toggle Chrome Extensions Bar (LastPass)", "Super+Shift+E"],
  ["Link Peek", "Shift+Click link"],
  ["Link Preview Card", "Shift+Hover link"],
  ["Toggle Split View", "Super+Shift+S"],
  ["Toggle Reading Mode", "Super+Alt+R"],
  ["Hide Element on Page (Boost Zap)", "Super+Shift+H"],
  ["Toggle AI Agent Panel", "Super+Shift+A"],
  ["Close Tab / Peek", "Super+W"],
  ["Close Window", "Super+Q / Super+Shift+W"],
  ["Reopen Closed Tab", "Super+Shift+T"],
  ["Duplicate Current Tab", "Super+Alt+T"],
  ["Pin / Unpin Current Tab", "Super+Shift+D"],
  ["Add / Remove Favorite", "Super+D"],
  ["Mute / Unmute Current Tab", "Super+M"],
  ["Copy Current URL", "Super+Shift+C"],
  ["Copy URL as Markdown", "Super+Alt+Shift+C"],
  ["Next / Previous Tab", "Super+Alt+J / Super+Alt+K"],
  ["Tab 1..9 (9 = Last Tab)", "Super+1..9"],
  ["Next / Previous Space", "Super+Alt+Right / Super+Alt+Left"],
  ["New Space", "Super+Alt+N"],
  ["Back / Forward", "Super+Delete / Super+\\ (or Super+[ / Super+])"],
  ["Reload Page", "Super+R"],
  ["Hard Reload (Bypass Cache)", "Super+Shift+R"],
  ["Find in Page", "Super+F"],
  ["Find Next Match", "Super+J"],
  ["Find Previous Match", "Super+Shift+J"],
  ["Open History", "Super+H"],
  ["Open Downloads", "Super+Shift+O"],
  ["Open Bookmarks", "Super+Alt+B"],
  ["Open Archived Tabs", "Super+Shift+Y"],
  ["Switch Chrome Profile", "Super+Shift+M"],
  ["Manage Chrome Extensions", "Super+Shift+X"],
  ["Open Settings", "Super+."],
  ["View Page Source", "Super+U"],
  ["Print Page", "Super+P"],
  ["Toggle Developer Tools", "Super+Shift+I / F12"],
  ["New Window", "Super+N"],
  ["New Private Window", "Super+Shift+N"],
  ["Zoom In / Out / Reset", "Super+= / Super+- / Super+Alt+Shift+0"],
  ["Toggle Fullscreen", "F11"],
];

const PERM_DECISIONS = ["ask", "allow", "block"] as const;
const PERM_CAPABILITIES: Array<{
  key: "camera" | "microphone" | "notifications" | "screen_share";
  label: string;
}> = [
  { key: "camera", label: "Camera" },
  { key: "microphone", label: "Microphone" },
  { key: "notifications", label: "Notifications" },
  { key: "screen_share", label: "Screen Share" },
];

const VALID_SECTIONS = [
  "general",
  "peek",
  "theme",
  "extensions",
  "blocking",
  "privacy",
  "agent",
  "keys",
] as const;
type Section = (typeof VALID_SECTIONS)[number];

export function mountSettings(): () => void {
  const contentEl = document.getElementById("content");
  if (!contentEl) return () => {};

  let disposed = false;
  let boot: BootstrapState | null = null;
  let acp: AcpSnapshot | null = null;
  let perms: PermissionsSnapshot | null = null;
  let section: Section = "general";
  let acpReqSeq = 0;
  let permReqSeq = 0;
  let renderGen = 0;

  function sanitizeInlineError(raw: unknown): string {
    const s = asText(raw)
      .replace(/[\x00-\x1f\x7f\uFEFF\u200B-\u200D]/g, " ")
      .replace(/\s+/g, " ")
      .trim();
    if (!s) return "Invalid configuration value";
    return s.length > 200 ? s.slice(0, 200) : s;
  }

  async function savePatch(patch: Record<string, any>) {
    try {
      await invoke("config.update", patch);
    } catch {
      // ignore RPC failure
    }
  }

  function makeToggle(on: boolean, onToggle: (next: boolean) => void): HTMLElement {
    const b = el("button", "toggle" + (on ? " on" : ""));
    b.type = "button";
    b.onclick = () => onToggle(!on);
    return b;
  }

  function setSection(next: string) {
    section = sanitizeEnum(next, VALID_SECTIONS, "general");
    document.querySelectorAll<HTMLButtonElement>(".nav-btn").forEach((x) => {
      x.classList.toggle("active", x.dataset.sec === section);
    });
    if (section === "agent") {
      const seq = ++acpReqSeq;
      invoke<AcpSnapshot>("agent.acp.list", { refresh: false, autoConnect: true })
        .then((snap) => {
          if (disposed || seq !== acpReqSeq || section !== "agent") return;
          if (snap && typeof snap === "object") {
            acp = snap;
            render();
          }
        })
        .catch(() => {});
    }
    if (section === "privacy") {
      const seq = ++permReqSeq;
      invoke<PermissionsSnapshot>("permissions.list")
        .then((snap) => {
          if (disposed || seq !== permReqSeq || section !== "privacy") return;
          if (snap && typeof snap === "object") {
            perms = snap;
            render();
          }
        })
        .catch(() => {});
    }
    render();
  }

  const navButtons = Array.from(document.querySelectorAll<HTMLButtonElement>(".nav-btn"));
  for (const b of navButtons) {
    b.onclick = () => setSection(b.dataset.sec || "general");
  }

  const onHashChange = () => {
    const h = typeof location !== "undefined" ? asText(location.hash).replace(/^#/, "") : "";
    if (h) setSection(h);
  };
  window.addEventListener("hashchange", onHashChange);

  function render() {
    if (!boot || disposed) return;
    renderGen++;
    const c = boot.config || ({} as BootstrapState["config"]);
    const t = boot.theme || ({ name: "", font: "", source: "", dark: true, colors: {} } as BootstrapState["theme"]);
    clearChildren(contentEl!);

    if (section === "general") {
      contentEl!.appendChild(el("h2", undefined, "General"));
      const g = el("div", "group");

      const currentSearch = asText(c.search) || SEARCH_PRESETS[0].url;

      // Search engine
      const rSearch = el("div", "row");
      const rSearchLeft = el("div");
      rSearchLeft.appendChild(el("div", "row-label", "Search Engine"));
      rSearch.appendChild(rSearchLeft);
      const sel = el("select", "ctrl-select") as HTMLSelectElement;
      const matched = SEARCH_PRESETS.some((p) => p.url === currentSearch);
      for (const p of SEARCH_PRESETS) {
        const opt = el("option", undefined, p.label) as HTMLOptionElement;
        opt.value = p.url;
        opt.selected = p.url === currentSearch;
        sel.appendChild(opt);
      }
      if (!matched) {
        const opt = el("option", undefined, "Custom") as HTMLOptionElement;
        opt.value = currentSearch;
        opt.selected = true;
        sel.appendChild(opt);
      }
      sel.onchange = () => {
        const nextUrl = sel.value.trim();
        if (!isSafeSearchTemplateUrl(nextUrl)) {
          sel.value = currentSearch;
          return;
        }
        savePatch({ search: nextUrl });
      };
      rSearch.appendChild(sel);
      g.appendChild(rSearch);

      // Search template
      const rTmpl = el("div", "row");
      const rTmplLeft = el("div");
      rTmplLeft.appendChild(el("div", "row-label", "Search URL Template"));
      rTmpl.appendChild(rTmplLeft);
      const inp = el("input", "ctrl-input") as HTMLInputElement;
      inp.value = currentSearch;
      inp.onchange = () => {
        const nextUrl = inp.value.trim();
        if (!isSafeSearchTemplateUrl(nextUrl)) {
          inp.value = currentSearch;
          return;
        }
        savePatch({ search: nextUrl });
      };
      rTmpl.appendChild(inp);
      g.appendChild(rTmpl);

      // Sidebar pinned
      const rPin = el("div", "row");
      const rPinLeft = el("div");
      rPinLeft.appendChild(el("div", "row-label", "Pin Sidebar Open"));
      rPin.appendChild(rPinLeft);
      rPin.appendChild(
        makeToggle(Boolean(c.sidebar_pinned), (v) =>
          savePatch({ sidebar_pinned: v, sidebar_mode: v ? "full" : "hidden" })
        )
      );
      g.appendChild(rPin);

      // Auto-archive hours
      const archiveHours = clampFiniteInt(c.archive_after_hours, 0, 720, 0);
      const rArch = el("div", "row");
      const rArchLeft = el("div");
      rArchLeft.appendChild(el("div", "row-label", "Auto-Archive Today's Tabs (Hours)"));
      rArchLeft.appendChild(el("div", "row-data", archiveHours === 0 ? "Off" : `${archiveHours}h`));
      rArch.appendChild(rArchLeft);
      const archInp = el("input", "ctrl-input") as HTMLInputElement;
      archInp.type = "number";
      archInp.min = "0";
      archInp.max = "720";
      archInp.style.minWidth = "110px";
      archInp.value = String(archiveHours);
      archInp.onchange = () => {
        const clamped = clampFiniteInt(archInp.value, 0, 720, 0);
        archInp.value = String(clamped);
        savePatch({ archive_after_hours: clamped });
      };
      rArch.appendChild(archInp);
      g.appendChild(rArch);

      contentEl!.appendChild(g);
      return;
    }

    if (section === "peek") {
      contentEl!.appendChild(el("h2", undefined, "Peek & Browsing"));
      const g = el("div", "group");

      const addSwitch = (label: string, val: boolean, key: string) => {
        const r = el("div", "row");
        r.appendChild(el("div", "row-label", label));
        r.appendChild(makeToggle(val, (v) => savePatch({ [key]: v })));
        g.appendChild(r);
      };
      addSwitch("Link Peek (Shift+Click)", Boolean(c.peek_enabled), "peek_enabled");
      addSwitch(
        "External Links from Pinned Tabs Open in Peek",
        Boolean(c.peek_external_from_pinned),
        "peek_external_from_pinned"
      );
      addSwitch("Link Preview Cards (Shift+Hover)", Boolean(c.link_preview_cards), "link_preview_cards");
      addSwitch(
        "Show Extension Icons in Sidebar",
        Boolean(c.show_sidebar_extensions),
        "show_sidebar_extensions"
      );
      contentEl!.appendChild(g);
      return;
    }

    if (section === "theme") {
      contentEl!.appendChild(el("h2", undefined, "Omarchy Theme"));
      const info = el("div", "group");
      const addInfoRow = (label: string, val: string) => {
        const r = el("div", "row");
        r.appendChild(el("div", "row-label", label));
        r.appendChild(el("div", "row-data", val));
        info.appendChild(r);
      };
      addInfoRow("Active Theme", `${asText(t.name)} (${t.dark ? "dark" : "light"})`);
      addInfoRow("Monospace Font", asText(t.font));
      addInfoRow("Source", asText(t.source));
      contentEl!.appendChild(info);

      const gridWrap = el("div", "group");
      const grid = el("div", "palette-grid");
      const colors = t.colors && typeof t.colors === "object" ? Object.entries(t.colors) : [];
      for (const [k, hex] of colors) {
        const card = el("div", "swatch-card");
        const dot = el("span", "swatch-dot");
        dot.style.background = sanitizeCssColor(hex, "transparent", true);
        card.appendChild(dot);
        const textWrap = el("div");
        textWrap.appendChild(el("div", "swatch-key", asText(k)));
        textWrap.appendChild(el("div", "swatch-hex", asText(hex)));
        card.appendChild(textWrap);
        grid.appendChild(card);
      }
      gridWrap.appendChild(grid);
      contentEl!.appendChild(gridWrap);
      return;
    }

    if (section === "extensions") {
      contentEl!.appendChild(el("h2", undefined, "Chrome Extensions"));
      const bar = el("div");
      bar.style.display = "flex";
      bar.style.gap = "8px";
      bar.style.marginBottom = "16px";
      bar.style.flexWrap = "wrap";
      const b1 = el("button", "btn primary", "Toggle Extensions Bar (Super+Shift+E)");
      b1.type = "button";
      b1.onclick = () => { invoke("ext.toggleBar", { open: true }).catch(() => {}); };
      const b2 = el("button", "btn", "Open chrome://extensions");
      b2.type = "button";
      b2.onclick = () => { invoke("ext.openManager").catch(() => {}); };
      const b3 = el("button", "btn", "Chrome Web Store");
      b3.type = "button";
      b3.onclick = () => { invoke("ext.openWebStore").catch(() => {}); };
      bar.append(b1, b2, b3);
      contentEl!.appendChild(bar);

      const g = el("div", "group");
      const prof = asText(boot.profiles?.active_profile) || "Default";
      const exts = Array.isArray(boot.extensions) ? boot.extensions : [];
      if (exts.length === 0) {
        const r = el("div", "row");
        r.appendChild(el("div", "row-data", `No extensions installed in ${prof}`));
        g.appendChild(r);
      } else {
        for (const e of exts) {
          if (!e || typeof e !== "object") continue;
          const eName = asText(e.name);
          const eId = asText(e.id);
          const eVer = asText(e.version);
          const row = el("div", "ext-row");

          const ico = el("div", "ext-ico");
          const initial = firstGraphemeChar(eName, "E").toUpperCase();
          if (e.has_icon) {
            ico.appendChild(createSafeIconImg(extIconSrc(prof, eId), initial));
          } else {
            ico.textContent = initial;
          }
          row.appendChild(ico);

          const info = el("div", "ext-info");
          info.appendChild(el("div", "ext-name", eName));
          info.appendChild(el("div", "ext-meta", `${eVer}${e.unpacked ? " · unpacked" : ""} · ${eId}`));
          row.appendChild(info);

          row.appendChild(el("span", "badge" + (e.enabled ? "" : " off"), e.enabled ? "Enabled" : "Disabled"));
          g.appendChild(row);
        }
      }
      contentEl!.appendChild(g);
      return;
    }

    if (section === "blocking") {
      contentEl!.appendChild(el("h2", undefined, "Blocking & Hidden Elements"));
      const g = el("div", "group");
      const r = el("div", "row");
      r.appendChild(el("div", "row-label", "Built-In Ad & Tracker Blocker"));
      r.appendChild(makeToggle(Boolean(c.blocker_enabled), (v) => savePatch({ blocker_enabled: v })));
      g.appendChild(r);
      contentEl!.appendChild(g);

      const hiddenEntries =
        boot.hidden_all && typeof boot.hidden_all === "object"
          ? Object.entries(boot.hidden_all)
          : [];
      const g2 = el("div", "group");
      if (hiddenEntries.length === 0) {
        const emptyRow = el("div", "row");
        emptyRow.appendChild(
          el("div", "row-data", "No hidden elements (press Super+Shift+H on any page to hide an element)")
        );
        g2.appendChild(emptyRow);
      } else {
        for (const [host, sels] of hiddenEntries) {
          const count = Array.isArray(sels) ? sels.length : 0;
          const row = el("div", "row");
          const left = el("div");
          left.appendChild(el("div", "row-label", asText(host)));
          left.appendChild(el("div", "row-data", `${count} hidden rule(s)`));
          row.appendChild(left);
          const clr = el("button", "btn danger", "Restore");
          clr.type = "button";
          clr.onclick = () => { invoke("tab.clearHidden", { host: asText(host) }).catch(() => {}); };
          row.appendChild(clr);
          g2.appendChild(row);
        }
      }
      contentEl!.appendChild(g2);
      return;
    }

    if (section === "privacy") {
      const head = el("div", "sec-head");
      head.appendChild(el("h2", undefined, "Privacy & Security"));
      const headBtns = el("div", "sec-head-actions");
      const btnPrivacy = el("button", "btn", "chrome://settings/privacy");
      btnPrivacy.type = "button";
      btnPrivacy.onclick = () => {
        invoke("permissions.openChromeSettings", { page: "privacy" }).catch(() => {});
      };
      const btnContent = el("button", "btn", "chrome://settings/content");
      btnContent.type = "button";
      btnContent.onclick = () => {
        invoke("permissions.openChromeSettings", { page: "content" }).catch(() => {});
      };
      const btnResetAll = el("button", "btn danger", "Reset All");
      btnResetAll.type = "button";
      btnResetAll.onclick = async () => {
        try {
          const next = await invoke<PermissionsSnapshot>("permissions.resetAll");
          if (!disposed && next && typeof next === "object") {
            perms = next;
            render();
          }
        } catch {
          // ignore
        }
      };
      headBtns.append(btnPrivacy, btnContent, btnResetAll);
      head.appendChild(headBtns);
      contentEl!.appendChild(head);

      const snap: PermissionsSnapshot = perms || {
        profile: asText(boot.profiles?.active_profile) || "Default",
        private: Boolean(boot.private),
        snapshot: Boolean(boot.profiles?.snapshot),
        wayland: boot.wayland !== false,
        defaults: { camera: "ask", microphone: "ask", notifications: "ask", screen_share: "ask" },
        sites: [],
      };

      const makeDecisionSelect = (
        value: PermissionDecision,
        allowAllowOption: boolean,
        onChange: (next: PermissionDecision) => void
      ): HTMLSelectElement => {
        const sel = el("select", "ctrl-select") as HTMLSelectElement;
        const opts: Array<{ v: PermissionDecision; label: string }> = allowAllowOption
          ? [
              { v: "ask", label: "Ask" },
              { v: "allow", label: "Allow" },
              { v: "block", label: "Block" },
            ]
          : [
              { v: "ask", label: "Ask" },
              { v: "block", label: "Block" },
            ];
        const safeVal = sanitizeEnum(value, PERM_DECISIONS, "ask");
        const effectiveVal = !allowAllowOption && safeVal === "allow" ? "ask" : safeVal;
        for (const o of opts) {
          const opt = el("option", undefined, o.label) as HTMLOptionElement;
          opt.value = o.v;
          opt.selected = o.v === effectiveVal;
          sel.appendChild(opt);
        }
        sel.onchange = () => {
          onChange(sanitizeEnum(sel.value, PERM_DECISIONS, "ask"));
        };
        return sel;
      };

      // Profile persistence state row (data only)
      const gMeta = el("div", "group");
      const rProf = el("div", "row");
      rProf.appendChild(el("div", "row-label", "Profile"));
      const modeText = snap.private
        ? "Private (session only)"
        : snap.snapshot
          ? `${asText(snap.profile)} (snapshot, session only)`
          : asText(snap.profile) || "Default";
      rProf.appendChild(el("div", "row-data", modeText));
      gMeta.appendChild(rProf);

      const rCap = el("div", "row");
      rCap.appendChild(el("div", "row-label", "Screen Capture"));
      rCap.appendChild(el("div", "row-data", snap.wayland ? "Wayland PipeWire Portal" : "X11"));
      gMeta.appendChild(rCap);
      contentEl!.appendChild(gMeta);

      // Default Permissions
      contentEl!.appendChild(el("h3", "sub-heading", "Default Site Permissions"));
      const gDef = el("div", "group");
      for (const cap of PERM_CAPABILITIES) {
        const row = el("div", "row");
        row.appendChild(el("div", "row-label", cap.label));
        const cur = sanitizeEnum(snap.defaults?.[cap.key], PERM_DECISIONS, "ask");
        const allowOption = cap.key !== "screen_share" || snap.wayland;
        const sel = makeDecisionSelect(cur, allowOption, async (val) => {
          try {
            const next = await invoke<PermissionsSnapshot>("permissions.setDefault", {
              type: cap.key,
              value: val,
            });
            if (!disposed && next && typeof next === "object") {
              perms = next;
              render();
            }
          } catch {
            // ignore
          }
        });
        if (snap.private && cap.key !== "screen_share") sel.disabled = true;
        row.appendChild(sel);
        gDef.appendChild(row);
      }
      contentEl!.appendChild(gDef);

      // Add site rule
      contentEl!.appendChild(el("h3", "sub-heading", "Site Permissions"));
      const gAdd = el("div", "group");
      const addRow = el("div", "perm-add-row");
      const origInp = el("input", "ctrl-input") as HTMLInputElement;
      origInp.id = "perm-add-origin";
      origInp.placeholder = "https://meet.google.com";
      const typeSel = el("select", "ctrl-select") as HTMLSelectElement;
      typeSel.id = "perm-add-type";
      for (const cap of PERM_CAPABILITIES) {
        const opt = el("option", undefined, cap.label) as HTMLOptionElement;
        opt.value = cap.key;
        typeSel.appendChild(opt);
      }
      const valSel = el("select", "ctrl-select") as HTMLSelectElement;
      valSel.id = "perm-add-value";
      const rebuildAddValueOptions = () => {
        const allowAllowed = typeSel.value !== "screen_share" || snap.wayland;
        const prev = valSel.value;
        while (valSel.firstChild) valSel.removeChild(valSel.firstChild);
        const opts: ReadonlyArray<readonly [PermissionDecision, string]> = allowAllowed
          ? [
              ["allow", "Allow"],
              ["block", "Block"],
              ["ask", "Ask"],
            ]
          : [
              ["block", "Block"],
              ["ask", "Ask"],
            ];
        for (const [v, lbl] of opts) {
          const opt = el("option", undefined, lbl) as HTMLOptionElement;
          opt.value = v;
          if (v === prev) opt.selected = true;
          valSel.appendChild(opt);
        }
      };
      typeSel.onchange = rebuildAddValueOptions;
      rebuildAddValueOptions();
      const addBtn = el("button", "btn primary", "Add Site");
      addBtn.type = "button";
      addBtn.id = "perm-add-btn";
      addBtn.onclick = async () => {
        const origin = origInp.value.trim();
        if (!origin) return;
        try {
          const next = await invoke<PermissionsSnapshot>("permissions.setSite", {
            origin,
            type: typeSel.value,
            value: valSel.value,
          });
          if (!disposed && next && typeof next === "object") {
            origInp.value = "";
            perms = next;
            render();
          }
        } catch {
          // invalid origin rejected by native validator
        }
      };
      addRow.append(origInp, typeSel, valSel, addBtn);
      gAdd.appendChild(addRow);
      contentEl!.appendChild(gAdd);

      // Configured sites list
      const sites = Array.isArray(snap.sites)
        ? snap.sites.filter((s) => s && typeof s === "object" && asText(s.origin))
        : [];
      const gSites = el("div", "group");
      if (sites.length === 0) {
        const empty = el("div", "row");
        empty.appendChild(el("div", "row-data", "No site permission rules"));
        gSites.appendChild(empty);
      } else {
        for (const site of sites) {
          const origin = asText(site.origin);
          const sRow = el("div", "perm-site-row");
          const sHead = el("div", "perm-site-head");
          sHead.appendChild(el("div", "perm-site-origin", origin));
          const resetBtn = el("button", "btn danger", "Reset");
          resetBtn.type = "button";
          resetBtn.onclick = async () => {
            try {
              const next = await invoke<PermissionsSnapshot>("permissions.resetSite", { origin });
              if (!disposed && next && typeof next === "object") {
                perms = next;
                render();
              }
            } catch {
              // ignore
            }
          };
          sHead.appendChild(resetBtn);
          sRow.appendChild(sHead);

          const grid = el("div", "perm-site-grid");
          for (const cap of PERM_CAPABILITIES) {
            const cell = el("div", "perm-cell");
            cell.appendChild(el("span", "perm-cell-label", cap.label));
            const cur = sanitizeEnum(site[cap.key], PERM_DECISIONS, "ask");
            const allowOption = cap.key !== "screen_share" || snap.wayland;
            cell.appendChild(
              makeDecisionSelect(cur, allowOption, async (val) => {
                try {
                  const next = await invoke<PermissionsSnapshot>("permissions.setSite", {
                    origin,
                    type: cap.key,
                    value: val,
                  });
                  if (!disposed && next && typeof next === "object") {
                    perms = next;
                    render();
                  }
                } catch {
                  // ignore
                }
              })
            );
            grid.appendChild(cell);
          }
          sRow.appendChild(grid);
          gSites.appendChild(sRow);
        }
      }
      contentEl!.appendChild(gSites);
      return;
    }

    if (section === "agent") {
      const snap = acp || boot.acp;
      const harnesses = Array.isArray(snap?.harnesses) ? snap!.harnesses.filter((h) => h && typeof h === "object") : [];
      const installed = harnesses.filter((h) => Boolean(h.installed));
      const missing = harnesses.filter((h) => !h.installed);
      const s = snap?.session && typeof snap.session === "object" ? snap.session : undefined;
      const models = Array.isArray(s?.models) ? s!.models.filter((m) => m && typeof m === "object") : [];
      const efforts = Array.isArray(s?.efforts) ? s!.efforts.filter((e) => e && typeof e === "object") : [];
      const activeId = asText(s?.harness_id) || asText(c.agent_acp_harness) || asText(installed[0]?.id);
      const activeHarness =
        installed.find((h) => asText(h.id) === activeId) ||
        harnesses.find((h) => asText(h.id) === activeId);

      const head = el("div", "sec-head");
      head.appendChild(el("h2", undefined, "AI Agent"));
      const headBtns = el("div", "sec-head-actions");
      const rescanBtn = el("button", "btn", "Rescan System");
      rescanBtn.type = "button";
      rescanBtn.onclick = async () => {
        const seq = ++acpReqSeq;
        try {
          const next = await invoke<AcpSnapshot>("agent.acp.list", { refresh: true, autoConnect: false });
          if (!disposed && seq === acpReqSeq && next && typeof next === "object") {
            acp = next;
            if (section === "agent") render();
          }
        } catch {
          // ignore RPC failure
        }
      };
      const openPanelBtn = el("button", "btn primary", "Open Agent Panel");
      openPanelBtn.type = "button";
      openPanelBtn.onclick = () => { invoke("agent.toggle", { open: true }).catch(() => {}); };
      headBtns.append(rescanBtn, openPanelBtn);
      head.appendChild(headBtns);
      contentEl!.appendChild(head);

      const selectHarnessSafe = async (id: string, force: boolean) => {
        const seq = ++acpReqSeq;
        try {
          const next = await invoke<AcpSnapshot>("agent.acp.selectHarness", { id, force });
          if (!disposed && seq === acpReqSeq && next && typeof next === "object") {
            acp = next;
            if (section === "agent") render();
          }
        } catch {
          // ignore RPC failure
        }
      };

      // Group 1: Active ACP Harness, Default Model, Default Effort
      const g = el("div", "group");

      // Row: ACP Harness selector
      const rHarness = el("div", "row");
      const hDataParts: string[] = [];
      if (activeHarness && asText(activeHarness.command_display)) {
        hDataParts.push(asText(activeHarness.command_display));
      }
      if (asText(s?.agent_version)) hDataParts.push(`v${asText(s?.agent_version)}`);
      const rHarnessLeft = el("div");
      rHarnessLeft.appendChild(el("div", "row-label", "ACP Harness"));
      if (hDataParts.length) {
        rHarnessLeft.appendChild(el("div", "row-data", hDataParts.join(" · ")));
      }
      rHarness.appendChild(rHarnessLeft);

      const hSel = el("select", "ctrl-select") as HTMLSelectElement;
      if (installed.length === 0) {
        const opt = el("option", undefined, "No ACP installed") as HTMLOptionElement;
        opt.value = "";
        hSel.appendChild(opt);
        hSel.disabled = true;
      } else {
        for (const h of installed) {
          const hid = asText(h.id);
          const opt = el("option", undefined, asText(h.name) || hid) as HTMLOptionElement;
          opt.value = hid;
          opt.selected = hid === activeId;
          hSel.appendChild(opt);
        }
        hSel.onchange = () => {
          selectHarnessSafe(hSel.value, false);
        };
      }
      rHarness.appendChild(hSel);
      g.appendChild(rHarness);

      // Row: Default Model
      const rModel = el("div", "row");
      const rModelLeft = el("div");
      rModelLeft.appendChild(el("div", "row-label", "Default Model"));
      const curModel = asText(s?.current_model);
      if (curModel) rModelLeft.appendChild(el("div", "row-data", curModel));
      rModel.appendChild(rModelLeft);
      if (s?.status === "connecting") {
        const spin = el("div", "inline-status");
        spin.appendChild(el("span", "spinner"));
        spin.appendChild(el("span", undefined, "Connecting..."));
        rModel.appendChild(spin);
      } else if (s?.status === "ready" && models.length > 0) {
        const mSel = el("select", "ctrl-select") as HTMLSelectElement;
        for (const m of models) {
          const mv = asText(m.value);
          const opt = el("option", undefined, asText(m.name) || mv) as HTMLOptionElement;
          opt.value = mv;
          opt.selected = mv === curModel;
          mSel.appendChild(opt);
        }
        mSel.onchange = () => {
          if (acp?.session) acp.session.current_model = mSel.value;
          invoke("agent.acp.setModel", { model: mSel.value }).catch(() => {});
        };
        rModel.appendChild(mSel);
      } else {
        rModel.appendChild(
          el("span", "badge off", s?.status === "auth_required" ? "Sign-in required" : "Unavailable")
        );
      }
      g.appendChild(rModel);

      // Row: Default Effort
      const rEffort = el("div", "row");
      const effortTitle = asText(s?.effort_label) ? `Default ${asText(s?.effort_label)}` : "Default Effort";
      const curEffort = asText(s?.current_effort);
      const rEffortLeft = el("div");
      rEffortLeft.appendChild(el("div", "row-label", effortTitle));
      if (curEffort) rEffortLeft.appendChild(el("div", "row-data", curEffort));
      rEffort.appendChild(rEffortLeft);
      if (s?.status === "connecting") {
        rEffort.appendChild(el("span", "badge off", "Loading..."));
      } else if (s?.status === "ready" && efforts.length > 0) {
        if (efforts.length <= 6) {
          const seg = el("div", "seg-group");
          for (const e of efforts) {
            const ev = asText(e.value);
            const en = asText(e.name) || ev;
            const btn = el("button", "seg-btn" + (ev === curEffort ? " active" : ""), en);
            btn.type = "button";
            btn.title = asText(e.description) || ev;
            btn.onclick = () => {
              if (acp?.session) acp.session.current_effort = ev;
              invoke("agent.acp.setEffort", { effort: ev }).catch(() => {});
              render();
            };
            seg.appendChild(btn);
          }
          rEffort.appendChild(seg);
        } else {
          const eSel = el("select", "ctrl-select") as HTMLSelectElement;
          for (const e of efforts) {
            const ev = asText(e.value);
            const opt = el("option", undefined, asText(e.name) || ev) as HTMLOptionElement;
            opt.value = ev;
            opt.selected = ev === curEffort;
            eSel.appendChild(opt);
          }
          eSel.onchange = () => {
            if (acp?.session) acp.session.current_effort = eSel.value;
            invoke("agent.acp.setEffort", { effort: eSel.value }).catch(() => {});
          };
          rEffort.appendChild(eSel);
        }
      } else {
        rEffort.appendChild(el("span", "badge off", s?.status === "ready" ? "Auto" : "Unavailable"));
      }
      g.appendChild(rEffort);

      // Row: Status
      const rStat = el("div", "row");
      const statusText =
        s?.status === "ready"
          ? "Connected"
          : s?.status === "connecting"
            ? "Connecting"
            : s?.status === "auth_required"
              ? "Sign-in required"
              : s?.status === "error"
                ? "Error"
                : "Idle";
      const statusCls =
        s?.status === "ready"
          ? ""
          : s?.status === "auth_required"
            ? " warn"
            : s?.status === "error"
              ? " err"
              : " off";
      const sessionId = asText(s?.session_id);
      const statusDetail =
        s?.status === "ready"
          ? [asText(s.agent_name) || asText(s.harness_name), sessionId ? `session ${sessionId.slice(0, 12)}` : ""]
              .filter(Boolean)
              .join(" · ")
          : [asText(s?.error), asText(s?.auth_hint)].filter(Boolean).join(" | ");
      const rStatLeft = el("div");
      rStatLeft.appendChild(el("div", "row-label", "Session Status"));
      if (statusDetail) rStatLeft.appendChild(el("div", "row-data", statusDetail));
      rStat.appendChild(rStatLeft);

      const statRight = el("div");
      statRight.style.display = "flex";
      statRight.style.alignItems = "center";
      statRight.style.gap = "8px";
      statRight.style.flexShrink = "0";
      statRight.appendChild(el("span", `badge${statusCls}`, statusText));
      if (activeId && (s?.status === "auth_required" || s?.status === "error")) {
        const retry = el("button", "btn", "Retry");
        retry.type = "button";
        retry.onclick = () => { selectHarnessSafe(activeId, true); };
        statRight.appendChild(retry);
      }
      rStat.appendChild(statRight);
      g.appendChild(rStat);

      // Row: Max Page Characters
      const maxChars = clampFiniteInt(c.agent_max_page_chars, 1000, 100000, 16000);
      const rMax = el("div", "row");
      rMax.appendChild(el("div", "row-label", "Max Page Characters"));
      const maxInp = el("input", "ctrl-input") as HTMLInputElement;
      maxInp.type = "number";
      maxInp.min = "1000";
      maxInp.max = "100000";
      maxInp.style.minWidth = "130px";
      maxInp.value = String(maxChars);
      maxInp.onchange = () => {
        const clamped = clampFiniteInt(maxInp.value, 1000, 100000, 16000);
        maxInp.value = String(clamped);
        savePatch({ agent_max_page_chars: clamped });
      };
      rMax.appendChild(maxInp);
      g.appendChild(rMax);

      contentEl!.appendChild(g);

      // Group 2: Installed Official ACPs on this system
      contentEl!.appendChild(el("h3", "sub-heading", `Installed on This System (${installed.length})`));
      const gInst = el("div", "group");
      if (installed.length === 0) {
        const rEmpty = el("div", "row");
        rEmpty.appendChild(el("div", "row-data", "No official ACP binaries detected on PATH"));
        gInst.appendChild(rEmpty);
      } else {
        for (const h of installed) {
          const hid = asText(h.id);
          const isAct = hid === activeId;
          const row = el("div", "row");
          const pathLine = `${asText(h.command_display)} · ${asText(h.source_path)}`;
          const transport = asText(h.transport);
          const tLabel =
            transport === "native"
              ? "Native ACP"
              : transport === "custom"
                ? "Custom ACP"
                : `Official ACP (${transport})`;

          const left = el("div");
          left.style.minWidth = "0";
          left.style.flex = "1";
          const lbl = el("div", "row-label");
          lbl.style.display = "flex";
          lbl.style.alignItems = "center";
          lbl.style.gap = "8px";
          lbl.appendChild(el("span", undefined, asText(h.name)));
          lbl.appendChild(el("span", "badge off", tLabel));
          left.appendChild(lbl);
          left.appendChild(el("div", "row-data", pathLine));
          row.appendChild(left);

          if (isAct) {
            row.appendChild(el("span", "badge", "Active"));
          } else {
            const useBtn = el("button", "btn", "Use");
            useBtn.type = "button";
            useBtn.onclick = () => { selectHarnessSafe(hid, false); };
            row.appendChild(useBtn);
          }
          gInst.appendChild(row);
        }
      }
      contentEl!.appendChild(gInst);

      // Group 3: Custom ACP Harness
      contentEl!.appendChild(el("h3", "sub-heading", "Custom ACP Harness"));
      const gCust = el("div", "group");
      const addText = (label: string, val: string, key: string, placeholder: string) => {
        const r = el("div", "row");
        r.appendChild(el("div", "row-label", label));
        const inp = el("input", "ctrl-input") as HTMLInputElement;
        let savedVal = val;
        let reqSeq = 0;
        const myRenderGen = renderGen;
        inp.value = savedVal;
        inp.placeholder = placeholder;
        inp.onchange = async () => {
          const rawVal = asText(inp.value);
          // Do not let .trim() strip leading/trailing control or invisible chars before backend validation.
          const hasCtrlOrInvis = /[\x00-\x1f\x7f\uFEFF\u200B-\u200D]/.test(rawVal);
          const nextVal = hasCtrlOrInvis ? rawVal : rawVal.trim();
          const mySeq = ++reqSeq;
          try {
            const res = await invoke<Record<string, unknown>>("config.update", { [key]: nextVal });
            if (disposed || myRenderGen !== renderGen || mySeq !== reqSeq) return;
            const confirmed =
              res && typeof res === "object" && typeof res[key] === "string"
                ? (res[key] as string)
                : nextVal;
            savedVal = confirmed;
            if (boot?.config && typeof boot.config === "object") {
              (boot.config as Record<string, unknown>)[key] = confirmed;
            }
            inp.value = confirmed;
            inp.title = "";
          } catch (err) {
            if (disposed || myRenderGen !== renderGen || mySeq !== reqSeq) return;
            inp.value = savedVal;
            const msg = err instanceof Error ? err.message : asText(err);
            inp.title = sanitizeInlineError(msg);
          }
        };
        r.appendChild(inp);
        gCust.appendChild(r);
      };
      addText("Custom ACP Command", asText(c.agent_acp_custom_command), "agent_acp_custom_command", "/usr/local/bin/my-acp");
      addText("Custom ACP Arguments", asText(c.agent_acp_custom_args), "agent_acp_custom_args", "--acp");
      contentEl!.appendChild(gCust);

      // Group 4: Other Official ACP Registry harnesses not installed
      if (missing.length > 0) {
        const det = el("details", "missing-acps");
        det.appendChild(el("summary", undefined, `Other Supported Official ACPs (${missing.length})`));
        const gMiss = el("div", "group");
        gMiss.style.marginTop = "10px";
        for (const h of missing) {
          const row = el("div", "row");
          const left = el("div");
          left.appendChild(el("div", "row-label", asText(h.name)));
          left.appendChild(el("div", "row-data", asText(h.command_display)));
          row.appendChild(left);
          row.appendChild(el("span", "badge off", "Not installed"));
          gMiss.appendChild(row);
        }
        det.appendChild(gMiss);
        contentEl!.appendChild(det);
      }
      return;
    }

    if (section === "keys") {
      contentEl!.appendChild(el("h2", undefined, "Keyboard Shortcuts"));
      const g = el("div", "group");
      const tbl = el("table", "keys-table");
      const rows: Array<[string, string]> =
        Array.isArray(boot.shortcuts) && boot.shortcuts.length > 0
          ? boot.shortcuts
              .filter((r) => r && typeof r === "object")
              .map((r) => [asText(r.label), asText(r.keys)])
          : FALLBACK_SHORTCUTS;
      for (const [label, keys] of rows) {
        const tr = el("tr");
        tr.appendChild(el("td", undefined, label));
        const tdKeys = el("td");
        tdKeys.appendChild(el("kbd", undefined, keys));
        tr.appendChild(tdKeys);
        tbl.appendChild(tr);
      }
      g.appendChild(tbl);
      contentEl!.appendChild(g);
    }
  }

  const unsubs: Array<() => void> = [
    onEvent<BootstrapState>("state", (next) => {
      if (disposed || !next || typeof next !== "object") return;
      boot = next;
      if (next.acp && typeof next.acp === "object") acp = next.acp;
      applyTheme(boot.theme);
      render();
    }),
    onEvent<AcpSnapshot>("agent.acp.state", (next) => {
      if (disposed || !next || typeof next !== "object") return;
      acp = next;
      if (section === "agent") render();
    }),
    onEvent<PermissionsSnapshot>("permissions", (next) => {
      if (disposed || !next || typeof next !== "object") return;
      perms = next;
      if (section === "privacy") render();
    }),
    onEvent("theme", (t) => {
      if (disposed || !t || typeof t !== "object") return;
      if (boot) {
        boot.theme = t;
        applyTheme(t);
        render();
      } else {
        applyTheme(t);
      }
    }),
  ];

  (async () => {
    try {
      const b = await invoke<BootstrapState>("app.bootstrap");
      if (disposed || !b || typeof b !== "object") return;
      boot = b;
      applyTheme(boot.theme);
      if (boot.acp && typeof boot.acp === "object") acp = boot.acp;
      const initialHash = typeof location !== "undefined" ? asText(location.hash).replace(/^#/, "") : "";
      if (initialHash) {
        setSection(initialHash);
      } else {
        render();
      }
    } catch {
      // ignore RPC failure on bootstrap
    }
  })();

  return () => {
    disposed = true;
    acpReqSeq++;
    window.removeEventListener("hashchange", onHashChange);
    for (const b of navButtons) b.onclick = null;
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountSettings();
}
