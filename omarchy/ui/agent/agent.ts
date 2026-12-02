import {
  AcpHarnessInfo,
  AcpOption,
  AcpSessionState,
  AcpSnapshot,
  applyTheme,
  BootstrapState,
  displayHost,
  escapeHtml,
  invoke,
  onEvent,
} from "../shared/bridge";
import { Icons } from "../shared/icons";

interface ToolItem {
  toolCallId: string;
  kind: string;
  title: string;
  status: string;
  detail: string;
}

interface PermissionItem {
  requestId: string;
  title: string;
  detail: string;
  options: Array<{ optionId: string; name: string; kind: string }>;
  resolved?: string;
}

interface ChatMsg {
  role: "user" | "assistant" | "error";
  content: string;
  thought?: string;
  tools?: ToolItem[];
  permission?: PermissionItem;
  pageHost?: string;
  meta?: string;
}

const messagesEl = document.getElementById("messages")!;
const statusDotEl = document.getElementById("status-dot")!;
const acpBadgeEl = document.getElementById("acp-badge")!;
const harnessBtn = document.getElementById("btn-harness") as HTMLButtonElement;
const harnessNameEl = document.getElementById("harness-name")!;
const installedCountEl = document.getElementById("installed-count")!;
const refreshBtn = document.getElementById("btn-refresh") as HTMLButtonElement;
const optsRowEl = document.getElementById("acp-opts-row")!;
const bannerEl = document.getElementById("acp-banner")!;
const promptsEl = document.getElementById("prompts")!;
const promptEl = document.getElementById("prompt") as HTMLTextAreaElement;
const readPageEl = document.getElementById("read-page") as HTMLInputElement;
const composerTagEl = document.getElementById("composer-tag")!;
const sendBtn = document.getElementById("btn-send") as HTMLButtonElement;
const newBtn = document.getElementById("btn-new") as HTMLButtonElement;
const settingsBtn = document.getElementById("btn-settings") as HTMLButtonElement;
const closeBtn = document.getElementById("btn-close") as HTMLButtonElement;
const popoverLayer = document.getElementById("popover-layer")!;

document.getElementById("ico-sparkle")!.innerHTML = Icons.sparkle(15);
document.getElementById("ico-harness")!.innerHTML = Icons.terminal(14);
document.getElementById("chev-harness")!.innerHTML = Icons.chevronDown(13);
refreshBtn.innerHTML = Icons.reload(13);
settingsBtn.innerHTML = Icons.settings(14);
closeBtn.innerHTML = Icons.close(14);
sendBtn.innerHTML = Icons.send(14);

let boot: BootstrapState | null = null;
let acp: AcpSnapshot = {
  harnesses: [],
  session: {
    harness_id: "",
    harness_name: "",
    status: "idle",
    error: "",
    auth_hint: "",
    agent_name: "",
    agent_version: "",
    session_id: "",
    model_config_id: "",
    current_model: "",
    models: [],
    effort_config_id: "",
    effort_label: "Effort",
    current_effort: "",
    efforts: [],
    busy: false,
  },
};

let history: ChatMsg[] = [];
let busy = false;
let activeReqId = "";
let seq = 1;
let openPicker: null | "harness" | "model" | "effort" = null;
let modelSearchQuery = "";

function installedHarnesses(): AcpHarnessInfo[] {
  return acp.harnesses.filter((h) => h.installed);
}

function activeHarnessInfo(): AcpHarnessInfo | undefined {
  const id = acp.session.harness_id || boot?.config.agent_acp_harness || "";
  if (id) {
    const match = acp.harnesses.find((h) => h.id === id);
    if (match) return match;
  }
  return installedHarnesses()[0];
}

function optionLabel(options: AcpOption[], value: string, fallback = "Default"): string {
  if (!value) return fallback;
  const found = options.find((o) => o.value === value);
  return found?.name || value;
}

function formatCodeHint(text: string): string {
  return escapeHtml(text).replace(/`([^`]+)`/g, "<code>$1</code>");
}

function renderInlineMd(raw: string): string {
  let s = escapeHtml(raw);
  s = s.replace(/`([^`]+)`/g, "<code>$1</code>");
  s = s.replace(/\*\*([^*]+)\*\*/g, "<strong>$1</strong>");
  s = s.replace(/\*([^*]+)\*/g, "<em>$1</em>");
  return s;
}

function renderMarkdown(raw: string): string {
  if (!raw) return "";
  const lines = raw.replace(/\r\n/g, "\n").split("\n");
  const out: string[] = [];
  let inCode = false;
  let codeLines: string[] = [];
  let inUl = false;
  let inOl = false;

  const closeLists = () => {
    if (inUl) { out.push("</ul>"); inUl = false; }
    if (inOl) { out.push("</ol>"); inOl = false; }
  };

  for (const line of lines) {
    if (line.trim().startsWith("```")) {
      if (inCode) {
        out.push(`<pre><code>${escapeHtml(codeLines.join("\n"))}</code></pre>`);
        codeLines = [];
        inCode = false;
      } else {
        closeLists();
        inCode = true;
      }
      continue;
    }
    if (inCode) {
      codeLines.push(line);
      continue;
    }
    const trimmed = line.trim();
    if (!trimmed) {
      closeLists();
      continue;
    }
    const hMatch = /^(#{1,3})\s+(.+)$/.exec(trimmed);
    if (hMatch) {
      closeLists();
      const lvl = hMatch[1].length;
      out.push(`<h${lvl}>${renderInlineMd(hMatch[2])}</h${lvl}>`);
      continue;
    }
    const ulMatch = /^[-*•]\s+(.+)$/.exec(trimmed);
    if (ulMatch) {
      if (inOl) { out.push("</ol>"); inOl = false; }
      if (!inUl) { out.push("<ul>"); inUl = true; }
      out.push(`<li>${renderInlineMd(ulMatch[1])}</li>`);
      continue;
    }
    const olMatch = /^\d+\.\s+(.+)$/.exec(trimmed);
    if (olMatch) {
      if (inUl) { out.push("</ul>"); inUl = false; }
      if (!inOl) { out.push("<ol>"); inOl = true; }
      out.push(`<li>${renderInlineMd(olMatch[1])}</li>`);
      continue;
    }
    closeLists();
    out.push(`<p>${renderInlineMd(line)}</p>`);
  }
  if (inCode) {
    out.push(`<pre><code>${escapeHtml(codeLines.join("\n"))}</code></pre>`);
  }
  closeLists();
  return out.join("");
}

function closePopover() {
  if (!openPicker) return;
  openPicker = null;
  modelSearchQuery = "";
  popoverLayer.innerHTML = "";
  harnessBtn.classList.remove("open");
  harnessBtn.setAttribute("aria-expanded", "false");
  renderAcpControls();
}

function positionPopover(pop: HTMLElement, rect: DOMRect, alignRight = false) {
  const width = Math.max(rect.width, openPicker === "effort" ? 196 : Math.min(window.innerWidth - 20, 356));
  const rawLeft = alignRight ? rect.right - width : rect.left;
  const left = Math.max(10, Math.min(window.innerWidth - width - 10, rawLeft));
  const top = Math.min(window.innerHeight - 160, rect.bottom + 5);
  pop.style.width = `${width}px`;
  pop.style.left = `${left}px`;
  pop.style.top = `${top}px`;
  pop.style.maxHeight = `${Math.max(150, window.innerHeight - top - 14)}px`;
}

function openHarnessPopover() {
  if (openPicker === "harness") {
    closePopover();
    return;
  }
  openPicker = "harness";
  harnessBtn.classList.add("open");
  harnessBtn.setAttribute("aria-expanded", "true");
  popoverLayer.innerHTML = "";

  const installed = installedHarnesses();
  const missingCount = acp.harnesses.length - installed.length;
  const activeId = acp.session.harness_id || activeHarnessInfo()?.id || "";

  const pop = document.createElement("div");
  pop.className = "acp-popover";

  const head = document.createElement("div");
  head.className = "acp-pop-head";
  head.innerHTML = `<span class="acp-pop-title">Installed ACPs (${installed.length})</span>`;
  const setLink = document.createElement("button");
  setLink.className = "acp-pop-link";
  setLink.textContent = "Settings";
  setLink.onclick = () => {
    closePopover();
    invoke("agent.openSettings");
  };
  head.appendChild(setLink);
  pop.appendChild(head);

  const list = document.createElement("div");
  list.className = "acp-pop-list";

  if (installed.length === 0) {
    const empty = document.createElement("div");
    empty.style.cssText = "padding:12px;font-size:12px;color:var(--fg-muted);text-align:center;";
    empty.textContent = "No official ACP binaries found in PATH.";
    list.appendChild(empty);
  } else {
    for (const h of installed) {
      const isSelected = h.id === activeId;
      const item = document.createElement("button");
      item.className = "acp-pop-item" + (isSelected ? " selected" : "");
      item.type = "button";
      const sub = h.transport === "npx" || h.transport === "bunx"
        ? `${h.command_display} · ${h.source_path}`
        : `${h.command_display} · ${h.source_path}`;
      const badgeText = h.transport === "native" ? "Native" : h.transport === "custom" ? "Custom" : h.transport;
      item.innerHTML = `
        <div class="acp-pop-item-main">
          <div class="acp-pop-item-row">
            <span class="acp-pop-item-name">${escapeHtml(h.name)}</span>
            <span class="acp-pop-badge">${escapeHtml(badgeText)}</span>
          </div>
          <div class="acp-pop-item-sub" title="${escapeHtml(sub)}">${escapeHtml(sub)}</div>
        </div>
        <span class="acp-pop-check">${isSelected ? Icons.check(14) : ""}</span>
      `;
      item.onclick = () => {
        closePopover();
        if (h.id !== acp.session.harness_id || acp.session.status !== "ready") {
          history = [];
          renderMessages();
          invoke("agent.acp.selectHarness", { id: h.id, force: h.id === acp.session.harness_id });
        }
      };
      list.appendChild(item);
    }
  }
  pop.appendChild(list);

  if (missingCount > 0) {
    const foot = document.createElement("div");
    foot.className = "acp-pop-foot";
    foot.innerHTML = `<span>${missingCount} more official ACPs supported</span>`;
    pop.appendChild(foot);
  }

  popoverLayer.appendChild(pop);
  positionPopover(pop, harnessBtn.getBoundingClientRect(), false);
}

function openModelPopover(anchor: HTMLElement) {
  if (openPicker === "model") {
    closePopover();
    return;
  }
  const rect = anchor.getBoundingClientRect();
  openPicker = "model";
  modelSearchQuery = "";
  renderAcpControls();
  popoverLayer.innerHTML = "";

  const s = acp.session;
  const pop = document.createElement("div");
  pop.className = "acp-popover";

  const head = document.createElement("div");
  head.className = "acp-pop-head";
  head.innerHTML = `<span class="acp-pop-title">Default Model (${s.models.length})</span>`;
  pop.appendChild(head);

  let searchInput: HTMLInputElement | null = null;
  if (s.models.length > 6) {
    const sw = document.createElement("div");
    sw.className = "acp-pop-search-wrap";
    searchInput = document.createElement("input");
    searchInput.className = "acp-pop-search";
    searchInput.placeholder = "Filter models...";
    searchInput.value = modelSearchQuery;
    sw.appendChild(searchInput);
    pop.appendChild(sw);
  }

  const list = document.createElement("div");
  list.className = "acp-pop-list";
  pop.appendChild(list);

  const drawItems = () => {
    list.innerHTML = "";
    const q = modelSearchQuery.trim().toLowerCase();
    const filtered = q
      ? s.models.filter((m) =>
          m.name.toLowerCase().includes(q) ||
          m.value.toLowerCase().includes(q) ||
          (m.group && m.group.toLowerCase().includes(q))
        )
      : s.models;
    if (filtered.length === 0) {
      const empty = document.createElement("div");
      empty.style.cssText = "padding:12px;font-size:12px;color:var(--fg-muted);text-align:center;";
      empty.textContent = "No matching models";
      list.appendChild(empty);
      return;
    }
    for (const m of filtered) {
      const isSelected = m.value === s.current_model;
      const item = document.createElement("button");
      item.className = "acp-pop-item" + (isSelected ? " selected" : "");
      item.type = "button";
      item.title = m.description || m.value;
      item.innerHTML = `
        <div class="acp-pop-item-main">
          <div class="acp-pop-item-row">
            <span class="acp-pop-item-name">${escapeHtml(m.name)}</span>
          </div>
          <div class="acp-pop-item-sub">${escapeHtml(m.value)}</div>
        </div>
        <span class="acp-pop-check">${isSelected ? Icons.check(14) : ""}</span>
      `;
      item.onclick = () => {
        closePopover();
        if (m.value !== s.current_model) {
          acp.session.current_model = m.value;
          renderAcpControls();
          invoke("agent.acp.setModel", { model: m.value });
        }
      };
      list.appendChild(item);
    }
  };
  drawItems();

  if (searchInput) {
    searchInput.oninput = () => {
      modelSearchQuery = searchInput!.value;
      drawItems();
    };
    setTimeout(() => searchInput!.focus(), 0);
  }

  popoverLayer.appendChild(pop);
  positionPopover(pop, rect, false);
}

function openEffortPopover(anchor: HTMLElement) {
  if (openPicker === "effort") {
    closePopover();
    return;
  }
  const rect = anchor.getBoundingClientRect();
  openPicker = "effort";
  renderAcpControls();
  popoverLayer.innerHTML = "";

  const s = acp.session;
  const pop = document.createElement("div");
  pop.className = "acp-popover";

  const head = document.createElement("div");
  head.className = "acp-pop-head";
  head.innerHTML = `<span class="acp-pop-title">Default ${escapeHtml(s.effort_label || "Effort")}</span>`;
  pop.appendChild(head);

  const list = document.createElement("div");
  list.className = "acp-pop-list";
  for (const e of s.efforts) {
    const isSelected = e.value === s.current_effort;
    const item = document.createElement("button");
    item.className = "acp-pop-item" + (isSelected ? " selected" : "");
    item.type = "button";
    item.title = e.description || e.name;
    item.innerHTML = `
      <div class="acp-pop-item-main">
        <div class="acp-pop-item-row">
          <span class="acp-pop-item-name">${escapeHtml(e.name)}</span>
        </div>
        <div class="acp-pop-item-sub">${escapeHtml(e.value)}</div>
      </div>
      <span class="acp-pop-check">${isSelected ? Icons.check(14) : ""}</span>
    `;
    item.onclick = () => {
      closePopover();
      if (e.value !== s.current_effort) {
        acp.session.current_effort = e.value;
        renderAcpControls();
        invoke("agent.acp.setEffort", { effort: e.value });
      }
    };
    list.appendChild(item);
  }
  pop.appendChild(list);

  popoverLayer.appendChild(pop);
  positionPopover(pop, rect, true);
}

function renderAcpControls() {
  const s = acp.session;
  const installed = installedHarnesses();
  const active = activeHarnessInfo();

  statusDotEl.className = `status-dot ${s.status}`;
  statusDotEl.title = s.status === "ready"
    ? `${s.agent_name || s.harness_name}${s.agent_version ? " v" + s.agent_version : ""}`
    : s.status;

  acpBadgeEl.textContent = s.agent_version ? `ACP v${s.agent_version}` : "ACP";

  harnessNameEl.textContent = s.harness_name || active?.name || (installed.length ? "Select ACP" : "No ACP Installed");
  installedCountEl.textContent = `${installed.length} installed`;
  promptEl.placeholder = s.harness_name ? `Ask ${s.harness_name} about this page...` : "Ask about this page...";

  // Row 2: Model & Effort selectors (revealed after harness is chosen)
  optsRowEl.innerHTML = "";
  if (s.status === "connecting") {
    const bar = document.createElement("div");
    bar.className = "acp-connecting-bar";
    bar.innerHTML = `<span class="spinner"></span><span>Connecting to ${escapeHtml(s.harness_name || active?.name || "ACP")}...</span>`;
    optsRowEl.appendChild(bar);
  } else if (s.status === "ready") {
    const modelBtn = document.createElement("button");
    modelBtn.className = "acp-opt-btn model-btn" + (openPicker === "model" ? " open" : "");
    modelBtn.type = "button";
    modelBtn.disabled = s.models.length === 0 || busy;
    const modelLabel = optionLabel(s.models, s.current_model, "Default");
    modelBtn.title = `Default model: ${s.current_model || modelLabel}`;
    modelBtn.innerHTML = `
      <span class="acp-opt-label">Model</span>
      <span class="acp-opt-val">${escapeHtml(modelLabel)}</span>
      <span class="acp-chev">${Icons.chevronDown(12)}</span>
    `;
    modelBtn.onclick = (ev) => {
      ev.stopPropagation();
      openModelPopover(modelBtn);
    };
    optsRowEl.appendChild(modelBtn);

    const effortBtn = document.createElement("button");
    effortBtn.className = "acp-opt-btn effort-btn" + (openPicker === "effort" ? " open" : "");
    effortBtn.type = "button";
    const hasEfforts = s.efforts.length > 0;
    effortBtn.disabled = !hasEfforts || busy;
    const effortText = hasEfforts ? optionLabel(s.efforts, s.current_effort, "Default") : "Auto";
    effortBtn.title = hasEfforts
      ? `Default ${s.effort_label || "effort"}: ${s.current_effort || effortText}`
      : "Active model uses automatic reasoning effort";
    effortBtn.innerHTML = `
      <span class="acp-opt-label">Effort</span>
      <span class="acp-opt-val">${escapeHtml(effortText)}</span>
      <span class="acp-chev">${hasEfforts ? Icons.chevronDown(12) : ""}</span>
    `;
    effortBtn.onclick = (ev) => {
      ev.stopPropagation();
      if (hasEfforts) openEffortPopover(effortBtn);
    };
    optsRowEl.appendChild(effortBtn);
  } else if (installed.length === 0) {
    const bar = document.createElement("div");
    bar.className = "acp-connecting-bar";
    bar.textContent = "Install an official ACP CLI or add a custom ACP in Settings.";
    optsRowEl.appendChild(bar);
  }

  // Auth / error banner
  if (s.status === "auth_required" || s.status === "error") {
    bannerEl.className = "acp-banner" + (s.status === "error" ? " error" : "");
    const title = s.status === "auth_required"
      ? `${s.harness_name || "ACP"} sign-in required`
      : `${s.harness_name || "ACP"} unavailable`;
    bannerEl.innerHTML = `
      <div class="acp-banner-head">
        <span class="acp-banner-title">${escapeHtml(title)}</span>
        <button class="btn-retry" id="btn-retry-acp" type="button">Retry</button>
      </div>
      ${s.error ? `<div class="acp-banner-msg">${escapeHtml(s.error)}</div>` : ""}
      ${s.auth_hint ? `<div class="acp-banner-hint">${formatCodeHint(s.auth_hint)}</div>` : ""}
    `;
    bannerEl.querySelector("#btn-retry-acp")?.addEventListener("click", () => {
      const hid = s.harness_id || active?.id || "";
      if (hid) invoke("agent.acp.selectHarness", { id: hid, force: true });
    });
  } else {
    bannerEl.className = "acp-banner hidden";
    bannerEl.innerHTML = "";
  }

  // Composer summary tag + Send/Stop button state
  if (s.status === "ready") {
    const mName = optionLabel(s.models, s.current_model, "");
    const eName = s.efforts.length > 0 ? optionLabel(s.efforts, s.current_effort, "") : "";
    composerTagEl.textContent = [s.harness_name, mName, eName].filter(Boolean).join(" · ");
  } else {
    composerTagEl.textContent = s.harness_name || "";
  }

  if (busy) {
    sendBtn.className = "send-btn stop";
    sendBtn.innerHTML = Icons.stop(13);
    sendBtn.title = "Stop generation";
    sendBtn.disabled = false;
  } else {
    sendBtn.className = "send-btn";
    sendBtn.innerHTML = Icons.send(14);
    sendBtn.title = "Send (Enter)";
    sendBtn.disabled = installed.length === 0;
  }
}

function renderMessages() {
  messagesEl.innerHTML = "";
  const s = acp.session;
  promptsEl.classList.toggle("hidden", history.length > 0);

  if (history.length === 0) {
    const empty = document.createElement("div");
    empty.className = "empty-state";
    const mName = s.status === "ready" ? optionLabel(s.models, s.current_model, "") : "";
    const eName = s.status === "ready" && s.efforts.length > 0
      ? optionLabel(s.efforts, s.current_effort, "")
      : "";
    const chips: string[] = [];
    if (s.harness_name) chips.push(s.harness_name);
    if (mName) chips.push(mName);
    if (eName) chips.push(`Effort: ${eName}`);
    empty.innerHTML = `
      <div class="empty-icon">${Icons.sparkle(16)}</div>
      <div class="empty-title">${escapeHtml(s.harness_name || "Official ACP Agent")}</div>
      <div class="empty-meta">
        ${chips.map((c) => `<span class="empty-chip">${escapeHtml(c)}</span>`).join("")}
      </div>
    `;
    messagesEl.appendChild(empty);
    return;
  }

  for (let i = 0; i < history.length; i++) {
    const m = history[i];
    const isLast = i === history.length - 1;
    const el = document.createElement("div");
    el.className = `msg ${m.role}`;

    if (m.role === "user") {
      if (m.pageHost) {
        const chip = document.createElement("div");
        chip.className = "msg-ctx-chip";
        chip.textContent = m.pageHost;
        el.appendChild(chip);
        el.appendChild(document.createTextNode("\n"));
      }
      el.appendChild(document.createTextNode(m.content));
    } else if (m.role === "error") {
      el.textContent = m.content;
    } else {
      if (m.thought) {
        const det = document.createElement("details");
        det.className = "thought-box";
        if (isLast && busy && !m.content) det.open = true;
        det.innerHTML = `<summary>Thinking</summary><div class="thought-text">${escapeHtml(m.thought)}</div>`;
        el.appendChild(det);
      }
      if (m.tools && m.tools.length > 0) {
        const tlist = document.createElement("div");
        tlist.className = "tool-list";
        for (const t of m.tools) {
          const tp = document.createElement("div");
          tp.className = "tool-pill";
          const dotCls = t.status === "completed" ? "completed" : t.status === "failed" ? "failed" : "";
          const label = t.title || t.detail || t.kind || "Tool";
          tp.title = t.detail || label;
          tp.innerHTML = `<span class="tool-dot ${dotCls}"></span><span class="tool-title">${escapeHtml(label)}</span>`;
          tlist.appendChild(tp);
        }
        el.appendChild(tlist);
      }
      if (m.permission && !m.permission.resolved) {
        const p = m.permission;
        const card = document.createElement("div");
        card.className = "perm-card";
        card.innerHTML = `
          <div class="perm-title">${escapeHtml(p.title)}</div>
          ${p.detail ? `<div class="perm-detail">${escapeHtml(p.detail)}</div>` : ""}
        `;
        const acts = document.createElement("div");
        acts.className = "perm-actions";
        for (const opt of p.options) {
          const b = document.createElement("button");
          b.className = "perm-btn" + (opt.kind.includes("allow") ? " primary" : "");
          b.type = "button";
          b.textContent = opt.name;
          b.onclick = () => {
            p.resolved = opt.name;
            invoke("agent.acp.respondPermission", { requestId: p.requestId, optionId: opt.optionId, cancelled: false });
            renderMessages();
          };
          acts.appendChild(b);
        }
        const deny = document.createElement("button");
        deny.className = "perm-btn";
        deny.type = "button";
        deny.textContent = "Cancel";
        deny.onclick = () => {
          p.resolved = "Cancelled";
          invoke("agent.acp.respondPermission", { requestId: p.requestId, optionId: "", cancelled: true });
          renderMessages();
        };
        acts.appendChild(deny);
        card.appendChild(acts);
        el.appendChild(card);
      }

      if (m.content) {
        const body = document.createElement("div");
        body.className = "md-body";
        body.innerHTML = renderMarkdown(m.content);
        el.appendChild(body);
      } else if (isLast && busy) {
        const dots = document.createElement("div");
        dots.className = "typing-dots";
        dots.innerHTML = "<span></span><span></span><span></span>";
        el.appendChild(dots);
      }

      if (m.meta && (!isLast || !busy)) {
        const meta = document.createElement("div");
        meta.className = "msg-meta";
        meta.textContent = m.meta;
        el.appendChild(meta);
      }
    }

    messagesEl.appendChild(el);
  }
  messagesEl.scrollTop = messagesEl.scrollHeight;
}

async function sendPrompt(text: string) {
  const q = text.trim();
  if (!q || busy) return;
  closePopover();
  busy = true;
  promptEl.value = "";

  let pageCtx = "";
  let pageHost = "";
  if (readPageEl.checked) {
    const page = await invoke<{ private?: boolean; title?: string; url?: string; selection?: string; text?: string }>("agent.readPage");
    if (page && !page.private && page.url) {
      pageHost = displayHost(page.url);
      pageCtx =
        `Active page title: ${page.title || ""}\nURL: ${page.url}\n` +
        (page.selection ? `Selected text:\n${page.selection}\n` : "") +
        (page.text ? `Visible page text:\n${page.text}` : "");
    }
  }

  const s = acp.session;
  const mLabel = optionLabel(s.models, s.current_model, "");
  const eLabel = s.efforts.length > 0 ? optionLabel(s.efforts, s.current_effort, "") : "";
  const metaTag = [s.harness_name, mLabel, eLabel].filter(Boolean).join(" · ");

  history.push({ role: "user", content: q, pageHost });
  history.push({ role: "assistant", content: "", thought: "", tools: [], meta: metaTag });
  renderAcpControls();
  renderMessages();

  activeReqId = `req-${seq++}`;
  await invoke("agent.acp.prompt", { reqId: activeReqId, text: q, pageContext: pageCtx });
}

harnessBtn.onclick = (e) => {
  e.stopPropagation();
  openHarnessPopover();
};

refreshBtn.onclick = async () => {
  refreshBtn.classList.add("spinning");
  const snap = await invoke<AcpSnapshot>("agent.acp.list", { refresh: true, autoConnect: false });
  if (snap) {
    acp = snap;
    renderAcpControls();
    renderMessages();
  }
  setTimeout(() => refreshBtn.classList.remove("spinning"), 320);
};

sendBtn.onclick = () => {
  if (busy) {
    invoke("agent.acp.cancel");
    return;
  }
  sendPrompt(promptEl.value);
};

promptEl.addEventListener("keydown", (e) => {
  if (e.key === "Enter" && !e.shiftKey) {
    e.preventDefault();
    sendPrompt(promptEl.value);
  }
});

newBtn.onclick = () => {
  if (busy) {
    invoke("agent.acp.cancel");
    busy = false;
  }
  history = [];
  invoke("agent.acp.newSession");
  renderAcpControls();
  renderMessages();
};

settingsBtn.onclick = () => invoke("agent.openSettings");
closeBtn.onclick = () => invoke("agent.toggle", { open: false });

document.querySelectorAll<HTMLButtonElement>(".prompt-chip").forEach((btn) => {
  btn.onclick = () => sendPrompt(btn.dataset.q || "");
});

document.addEventListener("click", (e) => {
  if (!openPicker) return;
  const target = e.target as HTMLElement;
  if (target.closest(".acp-popover") || target.closest("#btn-harness") || target.closest(".acp-opt-btn")) {
    return;
  }
  closePopover();
});
document.addEventListener("keydown", (e) => {
  if (e.key === "Escape" && openPicker) {
    e.stopPropagation();
    closePopover();
  }
});

function applyAcpSnapshot(snap: AcpSnapshot | null | undefined) {
  if (!snap) return;
  acp = snap;
  renderAcpControls();
  renderMessages();
}

async function init() {
  boot = await invoke<BootstrapState>("app.bootstrap");
  if (boot) {
    applyTheme(boot.theme);
    if (boot.acp) applyAcpSnapshot(boot.acp);
    else {
      const snap = await invoke<AcpSnapshot>("agent.acp.list", { refresh: false, autoConnect: boot.agent_open });
      applyAcpSnapshot(snap);
    }
  }

  onEvent("theme", (t) => applyTheme(t));

  onEvent<BootstrapState>("opened", (b) => {
    boot = b;
    applyTheme(b.theme);
    if (b.acp) applyAcpSnapshot(b.acp);
    promptEl.focus();
  });

  onEvent<AcpSnapshot>("agent.acp.state", (snap) => {
    applyAcpSnapshot(snap);
  });

  onEvent<{ reqId: string; delta: string }>("agent.delta", (ev) => {
    if (ev.reqId !== activeReqId) return;
    const last = history[history.length - 1];
    if (last && last.role === "assistant") {
      last.content += ev.delta;
      renderMessages();
    }
  });

  onEvent<{ reqId: string; delta: string }>("agent.thought", (ev) => {
    if (ev.reqId !== activeReqId) return;
    const last = history[history.length - 1];
    if (last && last.role === "assistant") {
      last.thought = (last.thought || "") + ev.delta;
      renderMessages();
    }
  });

  onEvent<{ reqId: string; tool: ToolItem }>("agent.tool", (ev) => {
    if (ev.reqId !== activeReqId || !ev.tool) return;
    const last = history[history.length - 1];
    if (last && last.role === "assistant") {
      if (!last.tools) last.tools = [];
      const existing = last.tools.find((t) => t.toolCallId === ev.tool.toolCallId);
      if (existing) {
        if (ev.tool.title) existing.title = ev.tool.title;
        if (ev.tool.status) existing.status = ev.tool.status;
        if (ev.tool.detail) existing.detail = ev.tool.detail;
      } else {
        last.tools.push(ev.tool);
      }
      renderMessages();
    }
  });

  onEvent<{ reqId: string; permission: PermissionItem }>("agent.permission", (ev) => {
    if (ev.reqId !== activeReqId || !ev.permission) return;
    const last = history[history.length - 1];
    if (last && last.role === "assistant") {
      last.permission = ev.permission;
      renderMessages();
    }
  });

  onEvent<{ reqId: string; ok: boolean; stopReason?: string; error: string }>("agent.done", (ev) => {
    if (ev.reqId !== activeReqId) return;
    busy = false;
    if (!ev.ok) {
      const last = history[history.length - 1];
      if (last && last.role === "assistant" && !last.content) {
        last.role = "error";
        last.content = ev.error || "ACP request failed";
      } else {
        history.push({ role: "error", content: ev.error || "ACP request failed" });
      }
    }
    renderAcpControls();
    renderMessages();
  });
}

init();
