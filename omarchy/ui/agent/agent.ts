import {
  AcpHarnessInfo,
  AcpOption,
  AcpSessionState,
  AcpSnapshot,
  applyTheme,
  asText,
  BootstrapState,
  displayHost,
  invoke,
  onEvent,
} from "../shared/bridge";
import {
  clearChildren,
  el,
  renderCodeHintInto,
  renderMarkdownInto,
  safeClosest,
  setIcon,
} from "../shared/dom";
import { createSvgIcon } from "../shared/icons";
import { sanitizeEnum } from "../shared/sanitize";

interface ToolItem {
  toolCallId: string;
  kind: string;
  title: string;
  status: string;
  detail: string;
}

interface PermissionOption {
  optionId: string;
  name: string;
  kind: string;
}

interface PermissionItem {
  requestId: string;
  title: string;
  detail: string;
  options: PermissionOption[];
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

const VALID_ACP_STATUSES = ["idle", "connecting", "ready", "auth_required", "error"] as const;
const READ_PAGE_TIMEOUT_MS = 5000;
const MAX_ACP_ID_LEN = 128;
const MAX_PERMISSION_OPTIONS = 32;
const MAX_RESOLVED_PERM_IDS = 256;

function isValidAcpId(raw: unknown): raw is string {
  if (typeof raw !== "string") return false;
  if (raw.length === 0 || raw.length > MAX_ACP_ID_LEN) return false;
  if (/[\x00-\x1f\x7f\uFEFF\u200B-\u200D\s]/.test(raw)) return false;
  if (raw.includes("/") || raw.includes("\\") || raw.includes("..")) return false;
  return true;
}

function emptyAcpSnapshot(): AcpSnapshot {
  return {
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
}

function normalizeOptions(raw: unknown): AcpOption[] {
  if (!Array.isArray(raw)) return [];
  const out: AcpOption[] = [];
  for (const item of raw) {
    if (!item || typeof item !== "object") continue;
    const o = item as Record<string, unknown>;
    out.push({
      value: asText(o.value),
      name: asText(o.name) || asText(o.value),
      description: asText(o.description),
      group: asText(o.group),
    });
  }
  return out;
}

export function normalizeAcpSnapshot(raw: unknown): AcpSnapshot {
  const base = emptyAcpSnapshot();
  if (!raw || typeof raw !== "object") return base;
  const r = raw as Record<string, unknown>;
  const harnesses: AcpHarnessInfo[] = [];
  if (Array.isArray(r.harnesses)) {
    for (const item of r.harnesses) {
      if (!item || typeof item !== "object") continue;
      const h = item as Record<string, unknown>;
      harnesses.push({
        id: asText(h.id),
        name: asText(h.name) || asText(h.id),
        registry_id: asText(h.registry_id),
        installed: Boolean(h.installed),
        transport: asText(h.transport),
        command_display: asText(h.command_display),
        source_path: asText(h.source_path),
        auth_hint: asText(h.auth_hint),
      });
    }
  }
  const s = r.session && typeof r.session === "object" ? (r.session as Record<string, unknown>) : {};
  const session: AcpSessionState = {
    harness_id: asText(s.harness_id),
    harness_name: asText(s.harness_name),
    status: sanitizeEnum(s.status, VALID_ACP_STATUSES, "idle"),
    error: asText(s.error),
    auth_hint: asText(s.auth_hint),
    agent_name: asText(s.agent_name),
    agent_version: asText(s.agent_version),
    session_id: asText(s.session_id),
    model_config_id: asText(s.model_config_id),
    current_model: asText(s.current_model),
    models: normalizeOptions(s.models),
    effort_config_id: asText(s.effort_config_id),
    effort_label: asText(s.effort_label, "Effort") || "Effort",
    current_effort: asText(s.current_effort),
    efforts: normalizeOptions(s.efforts),
    busy: Boolean(s.busy),
  };
  return { harnesses, session };
}

function normalizeTool(raw: unknown): ToolItem | null {
  if (!raw || typeof raw !== "object") return null;
  const t = raw as Record<string, unknown>;
  return {
    toolCallId: asText(t.toolCallId),
    kind: asText(t.kind),
    title: asText(t.title),
    status: asText(t.status),
    detail: asText(t.detail),
  };
}

function normalizePermission(raw: unknown): PermissionItem | null {
  if (!raw || typeof raw !== "object") return null;
  const p = raw as Record<string, unknown>;
  if (!isValidAcpId(p.requestId)) return null;
  const options: PermissionOption[] = [];
  const seenOptionIds = new Set<string>();
  if (Array.isArray(p.options)) {
    for (const opt of p.options) {
      if (options.length >= MAX_PERMISSION_OPTIONS) break;
      if (!opt || typeof opt !== "object") continue;
      const o = opt as Record<string, unknown>;
      if (!isValidAcpId(o.optionId) || seenOptionIds.has(o.optionId)) continue;
      seenOptionIds.add(o.optionId);
      options.push({
        optionId: o.optionId,
        name: asText(o.name) || o.optionId,
        kind: asText(o.kind),
      });
    }
  }
  if (options.length === 0) return null;
  return {
    requestId: p.requestId,
    title: asText(p.title) || "Permission requested",
    detail: asText(p.detail),
    options,
  };
}

export function mountAgent(): () => void {
  const messagesEl = document.getElementById("messages");
  const statusDotEl = document.getElementById("status-dot");
  const acpBadgeEl = document.getElementById("acp-badge");
  const harnessBtn = document.getElementById("btn-harness") as HTMLButtonElement | null;
  const harnessNameEl = document.getElementById("harness-name");
  const installedCountEl = document.getElementById("installed-count");
  const refreshBtn = document.getElementById("btn-refresh") as HTMLButtonElement | null;
  const optsRowEl = document.getElementById("acp-opts-row");
  const bannerEl = document.getElementById("acp-banner");
  const promptsEl = document.getElementById("prompts");
  const promptEl = document.getElementById("prompt") as HTMLTextAreaElement | null;
  const readPageEl = document.getElementById("read-page") as HTMLInputElement | null;
  const composerTagEl = document.getElementById("composer-tag");
  const sendBtn = document.getElementById("btn-send") as HTMLButtonElement | null;
  const newBtn = document.getElementById("btn-new") as HTMLButtonElement | null;
  const settingsBtn = document.getElementById("btn-settings") as HTMLButtonElement | null;
  const closeBtn = document.getElementById("btn-close") as HTMLButtonElement | null;
  const popoverLayer = document.getElementById("popover-layer");
  const icoSparkle = document.getElementById("ico-sparkle");
  const icoHarness = document.getElementById("ico-harness");
  const chevHarness = document.getElementById("chev-harness");

  if (
    !messagesEl ||
    !statusDotEl ||
    !acpBadgeEl ||
    !harnessBtn ||
    !harnessNameEl ||
    !installedCountEl ||
    !refreshBtn ||
    !optsRowEl ||
    !bannerEl ||
    !promptsEl ||
    !promptEl ||
    !readPageEl ||
    !composerTagEl ||
    !sendBtn ||
    !newBtn ||
    !settingsBtn ||
    !closeBtn ||
    !popoverLayer ||
    !icoSparkle ||
    !icoHarness ||
    !chevHarness
  ) {
    return () => {};
  }

  setIcon(icoSparkle, "sparkle", 15);
  setIcon(icoHarness, "terminal", 14);
  setIcon(chevHarness, "chevronDown", 13);
  setIcon(refreshBtn, "reload", 13);
  setIcon(settingsBtn, "settings", 14);
  setIcon(closeBtn, "close", 14);
  setIcon(sendBtn, "send", 14);

  let disposed = false;
  let boot: BootstrapState | null = null;
  let acp: AcpSnapshot = emptyAcpSnapshot();
  let history: ChatMsg[] = [];
  let busy = false;
  let activeReqId = "";
  let promptCancelled = false;
  let seq = 1;
  let promptGen = 0;
  const resolvedPermissionIds = new Set<string>();
  let openPicker: null | "harness" | "model" | "effort" = null;
  let modelSearchQuery = "";
  let spinTimer: ReturnType<typeof setTimeout> | null = null;
  let searchFocusTimer: ReturnType<typeof setTimeout> | null = null;

  function markPermissionResolved(requestId: string) {
    if (!isValidAcpId(requestId)) return;
    if (resolvedPermissionIds.has(requestId)) return;
    if (resolvedPermissionIds.size >= MAX_RESOLVED_PERM_IDS) {
      const oldest = resolvedPermissionIds.values().next().value;
      if (oldest !== undefined) resolvedPermissionIds.delete(oldest);
    }
    resolvedPermissionIds.add(requestId);
  }

  function clearPendingPermissions(reason: string) {
    const label = reason || "Cancelled";
    for (const m of history) {
      if (m.permission && !m.permission.resolved) {
        m.permission.resolved = label;
        markPermissionResolved(m.permission.requestId);
      }
    }
  }

  function installedHarnesses(): AcpHarnessInfo[] {
    return acp.harnesses.filter((h) => h.installed);
  }

  function activeHarnessInfo(): AcpHarnessInfo | undefined {
    const id = acp.session.harness_id || asText(boot?.config?.agent_acp_harness);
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

  function closePopover(rerender = true) {
    if (!openPicker) return;
    openPicker = null;
    modelSearchQuery = "";
    clearChildren(popoverLayer!);
    harnessBtn!.classList.remove("open");
    harnessBtn!.setAttribute("aria-expanded", "false");
    if (rerender) renderAcpControls();
  }

  function positionPopover(pop: HTMLElement, rect: DOMRect, alignRight = false) {
    const width = Math.max(rect.width, openPicker === "effort" ? 196 : Math.min(window.innerWidth - 20, 356));
    const rawLeft = alignRight ? rect.right - width : rect.left;
    const left = Math.max(10, Math.min(window.innerWidth - width - 10, rawLeft));
    const top = Math.max(10, Math.min(window.innerHeight - 160, rect.bottom + 5));
    pop.style.width = `${width}px`;
    pop.style.left = `${left}px`;
    pop.style.top = `${top}px`;
    pop.style.maxHeight = `${Math.max(150, window.innerHeight - top - 14)}px`;
  }

  function cancelInFlightSessionWork() {
    promptGen++;
    clearPendingPermissions("Cancelled");
    promptCancelled = false;
    if (busy) {
      if (activeReqId) {
        invoke("agent.acp.cancel").catch(() => {});
      }
      busy = false;
    }
    activeReqId = "";
  }

  function openHarnessPopover() {
    if (openPicker === "harness") {
      closePopover();
      return;
    }
    openPicker = "harness";
    harnessBtn!.classList.add("open");
    harnessBtn!.setAttribute("aria-expanded", "true");
    clearChildren(popoverLayer!);

    const installed = installedHarnesses();
    const missingCount = acp.harnesses.length - installed.length;
    const activeId = acp.session.harness_id || activeHarnessInfo()?.id || "";

    const pop = el("div", "acp-popover");

    const head = el("div", "acp-pop-head");
    head.appendChild(el("span", "acp-pop-title", `Installed ACPs (${installed.length})`));
    const setLink = el("button", "acp-pop-link", "Settings");
    setLink.type = "button";
    setLink.onclick = () => {
      closePopover();
      invoke("agent.openSettings").catch(() => {});
    };
    head.appendChild(setLink);
    pop.appendChild(head);

    const list = el("div", "acp-pop-list");
    if (installed.length === 0) {
      const empty = el("div", undefined, "No official ACP binaries found in PATH.");
      empty.style.padding = "12px";
      empty.style.fontSize = "12px";
      empty.style.color = "var(--fg-muted)";
      empty.style.textAlign = "center";
      list.appendChild(empty);
    } else {
      for (const h of installed) {
        const isSelected = h.id === activeId;
        const item = el("button", "acp-pop-item" + (isSelected ? " selected" : ""));
        item.type = "button";
        const sub = `${h.command_display} · ${h.source_path}`;
        const badgeText = h.transport === "native" ? "Native" : h.transport === "custom" ? "Custom" : h.transport;

        const main = el("div", "acp-pop-item-main");
        const row = el("div", "acp-pop-item-row");
        row.appendChild(el("span", "acp-pop-item-name", h.name));
        row.appendChild(el("span", "acp-pop-badge", badgeText));
        main.appendChild(row);
        const subEl = el("div", "acp-pop-item-sub", sub);
        subEl.title = sub;
        main.appendChild(subEl);
        item.appendChild(main);

        const check = el("span", "acp-pop-check");
        if (isSelected) check.appendChild(createSvgIcon("check", 14));
        item.appendChild(check);

        item.onclick = () => {
          closePopover();
          if (h.id !== acp.session.harness_id || acp.session.status !== "ready") {
            cancelInFlightSessionWork();
            resolvedPermissionIds.clear();
            history = [];
            renderAcpControls();
            renderMessages();
            invoke("agent.acp.selectHarness", { id: h.id, force: h.id === acp.session.harness_id }).catch(
              () => {}
            );
          }
        };
        list.appendChild(item);
      }
    }
    pop.appendChild(list);

    if (missingCount > 0) {
      const foot = el("div", "acp-pop-foot");
      foot.appendChild(el("span", undefined, `${missingCount} more official ACPs supported`));
      pop.appendChild(foot);
    }

    popoverLayer!.appendChild(pop);
    positionPopover(pop, harnessBtn!.getBoundingClientRect(), false);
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
    clearChildren(popoverLayer!);

    const s = acp.session;
    const pop = el("div", "acp-popover");

    const head = el("div", "acp-pop-head");
    head.appendChild(el("span", "acp-pop-title", `Default Model (${s.models.length})`));
    pop.appendChild(head);

    let searchInput: HTMLInputElement | null = null;
    if (s.models.length > 6) {
      const sw = el("div", "acp-pop-search-wrap");
      searchInput = el("input", "acp-pop-search") as HTMLInputElement;
      searchInput.placeholder = "Filter models...";
      searchInput.value = modelSearchQuery;
      sw.appendChild(searchInput);
      pop.appendChild(sw);
    }

    const list = el("div", "acp-pop-list");
    pop.appendChild(list);

    const drawItems = () => {
      clearChildren(list);
      const q = modelSearchQuery.trim().toLowerCase();
      const filtered = q
        ? s.models.filter(
            (m) =>
              m.name.toLowerCase().includes(q) ||
              m.value.toLowerCase().includes(q) ||
              (m.group && m.group.toLowerCase().includes(q))
          )
        : s.models;
      if (filtered.length === 0) {
        const empty = el("div", undefined, "No matching models");
        empty.style.padding = "12px";
        empty.style.fontSize = "12px";
        empty.style.color = "var(--fg-muted)";
        empty.style.textAlign = "center";
        list.appendChild(empty);
        return;
      }
      for (const m of filtered) {
        const isSelected = m.value === s.current_model;
        const item = el("button", "acp-pop-item" + (isSelected ? " selected" : ""));
        item.type = "button";
        item.title = m.description || m.value;

        const main = el("div", "acp-pop-item-main");
        const row = el("div", "acp-pop-item-row");
        row.appendChild(el("span", "acp-pop-item-name", m.name));
        main.appendChild(row);
        main.appendChild(el("div", "acp-pop-item-sub", m.value));
        item.appendChild(main);

        const check = el("span", "acp-pop-check");
        if (isSelected) check.appendChild(createSvgIcon("check", 14));
        item.appendChild(check);

        item.onclick = () => {
          closePopover();
          if (m.value !== acp.session.current_model) {
            acp.session.current_model = m.value;
            renderAcpControls();
            invoke("agent.acp.setModel", { model: m.value }).catch(() => {});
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
      if (searchFocusTimer !== null) clearTimeout(searchFocusTimer);
      searchFocusTimer = setTimeout(() => {
        searchFocusTimer = null;
        if (!disposed) searchInput?.focus();
      }, 0);
    }

    popoverLayer!.appendChild(pop);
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
    clearChildren(popoverLayer!);

    const s = acp.session;
    const pop = el("div", "acp-popover");

    const head = el("div", "acp-pop-head");
    head.appendChild(el("span", "acp-pop-title", `Default ${s.effort_label || "Effort"}`));
    pop.appendChild(head);

    const list = el("div", "acp-pop-list");
    for (const e of s.efforts) {
      const isSelected = e.value === s.current_effort;
      const item = el("button", "acp-pop-item" + (isSelected ? " selected" : ""));
      item.type = "button";
      item.title = e.description || e.name;

      const main = el("div", "acp-pop-item-main");
      const row = el("div", "acp-pop-item-row");
      row.appendChild(el("span", "acp-pop-item-name", e.name));
      main.appendChild(row);
      main.appendChild(el("div", "acp-pop-item-sub", e.value));
      item.appendChild(main);

      const check = el("span", "acp-pop-check");
      if (isSelected) check.appendChild(createSvgIcon("check", 14));
      item.appendChild(check);

      item.onclick = () => {
        closePopover();
        if (e.value !== acp.session.current_effort) {
          acp.session.current_effort = e.value;
          renderAcpControls();
          invoke("agent.acp.setEffort", { effort: e.value }).catch(() => {});
        }
      };
      list.appendChild(item);
    }
    pop.appendChild(list);

    popoverLayer!.appendChild(pop);
    positionPopover(pop, rect, true);
  }

  function renderAcpControls() {
    const s = acp.session;
    const installed = installedHarnesses();
    const active = activeHarnessInfo();

    const safeStatus = sanitizeEnum(s.status, VALID_ACP_STATUSES, "idle");
    statusDotEl!.className = `status-dot ${safeStatus}`;
    statusDotEl!.title =
      safeStatus === "ready"
        ? `${s.agent_name || s.harness_name}${s.agent_version ? " v" + s.agent_version : ""}`
        : safeStatus;

    acpBadgeEl!.textContent = s.agent_version ? `ACP v${s.agent_version}` : "ACP";

    harnessNameEl!.textContent =
      s.harness_name || active?.name || (installed.length ? "Select ACP" : "No ACP Installed");
    installedCountEl!.textContent = `${installed.length} installed`;
    promptEl!.placeholder = s.harness_name
      ? `Ask ${s.harness_name} about this page...`
      : "Ask about this page...";

    // Row 2: Model & Effort selectors
    clearChildren(optsRowEl!);
    if (safeStatus === "connecting") {
      const bar = el("div", "acp-connecting-bar");
      bar.appendChild(el("span", "spinner"));
      bar.appendChild(el("span", undefined, `Connecting to ${s.harness_name || active?.name || "ACP"}...`));
      optsRowEl!.appendChild(bar);
    } else if (safeStatus === "ready") {
      const modelBtn = el("button", "acp-opt-btn model-btn" + (openPicker === "model" ? " open" : "")) as HTMLButtonElement;
      modelBtn.type = "button";
      modelBtn.disabled = s.models.length === 0 || busy;
      const modelLabel = optionLabel(s.models, s.current_model, "Default");
      modelBtn.title = `Default model: ${s.current_model || modelLabel}`;
      modelBtn.appendChild(el("span", "acp-opt-label", "Model"));
      modelBtn.appendChild(el("span", "acp-opt-val", modelLabel));
      const mChev = el("span", "acp-chev");
      mChev.appendChild(createSvgIcon("chevronDown", 12));
      modelBtn.appendChild(mChev);
      modelBtn.onclick = (ev) => {
        ev.stopPropagation();
        openModelPopover(modelBtn);
      };
      optsRowEl!.appendChild(modelBtn);

      const effortBtn = el("button", "acp-opt-btn effort-btn" + (openPicker === "effort" ? " open" : "")) as HTMLButtonElement;
      effortBtn.type = "button";
      const hasEfforts = s.efforts.length > 0;
      effortBtn.disabled = !hasEfforts || busy;
      const effortText = hasEfforts ? optionLabel(s.efforts, s.current_effort, "Default") : "Auto";
      effortBtn.title = hasEfforts
        ? `Default ${s.effort_label || "effort"}: ${s.current_effort || effortText}`
        : "Active model uses automatic reasoning effort";
      effortBtn.appendChild(el("span", "acp-opt-label", "Effort"));
      effortBtn.appendChild(el("span", "acp-opt-val", effortText));
      const eChev = el("span", "acp-chev");
      if (hasEfforts) eChev.appendChild(createSvgIcon("chevronDown", 12));
      effortBtn.appendChild(eChev);
      effortBtn.onclick = (ev) => {
        ev.stopPropagation();
        if (hasEfforts) openEffortPopover(effortBtn);
      };
      optsRowEl!.appendChild(effortBtn);
    } else if (installed.length === 0) {
      optsRowEl!.appendChild(
        el("div", "acp-connecting-bar", "Install an official ACP CLI or add a custom ACP in Settings.")
      );
    }

    // Auth / error banner
    clearChildren(bannerEl!);
    if (safeStatus === "auth_required" || safeStatus === "error") {
      bannerEl!.className = "acp-banner" + (safeStatus === "error" ? " error" : "");
      const title =
        safeStatus === "auth_required"
          ? `${s.harness_name || "ACP"} sign-in required`
          : `${s.harness_name || "ACP"} unavailable`;
      const bHead = el("div", "acp-banner-head");
      bHead.appendChild(el("span", "acp-banner-title", title));
      const retryBtn = el("button", "btn-retry", "Retry");
      retryBtn.id = "btn-retry-acp";
      retryBtn.type = "button";
      retryBtn.addEventListener("click", () => {
        const hid = s.harness_id || active?.id || "";
        if (hid) invoke("agent.acp.selectHarness", { id: hid, force: true }).catch(() => {});
      });
      bHead.appendChild(retryBtn);
      bannerEl!.appendChild(bHead);

      if (s.error) {
        bannerEl!.appendChild(el("div", "acp-banner-msg", s.error));
      }
      if (s.auth_hint) {
        const hintEl = el("div", "acp-banner-hint");
        renderCodeHintInto(hintEl, s.auth_hint);
        bannerEl!.appendChild(hintEl);
      }
    } else {
      bannerEl!.className = "acp-banner hidden";
    }

    // Composer summary tag + Send/Stop button state
    if (safeStatus === "ready") {
      const mName = optionLabel(s.models, s.current_model, "");
      const eName = s.efforts.length > 0 ? optionLabel(s.efforts, s.current_effort, "") : "";
      composerTagEl!.textContent = [s.harness_name, mName, eName].filter(Boolean).join(" · ");
    } else {
      composerTagEl!.textContent = s.harness_name || "";
    }

    if (busy) {
      sendBtn!.className = "send-btn stop";
      setIcon(sendBtn!, "stop", 13);
      sendBtn!.title = "Stop generation";
      sendBtn!.disabled = false;
    } else {
      sendBtn!.className = "send-btn";
      setIcon(sendBtn!, "send", 14);
      sendBtn!.title = "Send (Enter)";
      sendBtn!.disabled = installed.length === 0;
    }
  }

  function renderMessages() {
    clearChildren(messagesEl!);
    const s = acp.session;
    promptsEl!.classList.toggle("hidden", history.length > 0);

    if (history.length === 0) {
      const empty = el("div", "empty-state");
      const mName = s.status === "ready" ? optionLabel(s.models, s.current_model, "") : "";
      const eName =
        s.status === "ready" && s.efforts.length > 0
          ? optionLabel(s.efforts, s.current_effort, "")
          : "";
      const chips: string[] = [];
      if (s.harness_name) chips.push(s.harness_name);
      if (mName) chips.push(mName);
      if (eName) chips.push(`Effort: ${eName}`);

      const emptyIco = el("div", "empty-icon");
      emptyIco.appendChild(createSvgIcon("sparkle", 16));
      empty.appendChild(emptyIco);
      empty.appendChild(el("div", "empty-title", s.harness_name || "Official ACP Agent"));
      const meta = el("div", "empty-meta");
      for (const chip of chips) meta.appendChild(el("span", "empty-chip", chip));
      empty.appendChild(meta);
      messagesEl!.appendChild(empty);
      return;
    }

    const frag = document.createDocumentFragment();
    for (let i = 0; i < history.length; i++) {
      const m = history[i];
      const isLast = i === history.length - 1;
      const role = sanitizeEnum(m.role, ["user", "assistant", "error"] as const, "assistant");
      const msgEl = el("div", `msg ${role}`);

      if (role === "user") {
        if (m.pageHost) {
          msgEl.appendChild(el("div", "msg-ctx-chip", m.pageHost));
          msgEl.appendChild(document.createTextNode("\n"));
        }
        msgEl.appendChild(document.createTextNode(m.content));
      } else if (role === "error") {
        msgEl.textContent = m.content;
      } else {
        if (m.thought) {
          const det = el("details", "thought-box") as HTMLDetailsElement;
          if (isLast && busy && !m.content) det.open = true;
          det.appendChild(el("summary", undefined, "Thinking"));
          det.appendChild(el("div", "thought-text", m.thought));
          msgEl.appendChild(det);
        }
        if (m.tools && m.tools.length > 0) {
          const tlist = el("div", "tool-list");
          for (const t of m.tools) {
            const tp = el("div", "tool-pill");
            const dotCls = t.status === "completed" ? "completed" : t.status === "failed" ? "failed" : "";
            const label = t.title || t.detail || t.kind || "Tool";
            tp.title = t.detail || label;
            tp.appendChild(el("span", dotCls ? `tool-dot ${dotCls}` : "tool-dot"));
            tp.appendChild(el("span", "tool-title", label));
            tlist.appendChild(tp);
          }
          msgEl.appendChild(tlist);
        }
        if (m.permission && !m.permission.resolved) {
          const p = m.permission;
          const card = el("div", "perm-card");
          card.appendChild(el("div", "perm-title", p.title));
          if (p.detail) card.appendChild(el("div", "perm-detail", p.detail));
          const acts = el("div", "perm-actions");
          for (const opt of p.options) {
            const b = el("button", "perm-btn" + (asText(opt.kind).includes("allow") ? " primary" : ""), opt.name);
            b.type = "button";
            b.onclick = () => {
              if (disposed || p.resolved || resolvedPermissionIds.has(p.requestId)) return;
              if (!isValidAcpId(p.requestId) || !p.options.some((o) => o.optionId === opt.optionId)) {
                return;
              }
              p.resolved = opt.name || opt.optionId || "Resolved";
              markPermissionResolved(p.requestId);
              invoke("agent.acp.respondPermission", {
                requestId: p.requestId,
                optionId: opt.optionId,
                cancelled: false,
              }).catch(() => {});
              renderMessages();
            };
            acts.appendChild(b);
          }
          const deny = el("button", "perm-btn", "Cancel");
          deny.type = "button";
          deny.onclick = () => {
            if (disposed || p.resolved || resolvedPermissionIds.has(p.requestId)) return;
            if (!isValidAcpId(p.requestId)) return;
            p.resolved = "Cancelled";
            markPermissionResolved(p.requestId);
            invoke("agent.acp.respondPermission", {
              requestId: p.requestId,
              optionId: "",
              cancelled: true,
            }).catch(() => {});
            renderMessages();
          };
          acts.appendChild(deny);
          card.appendChild(acts);
          msgEl.appendChild(card);
        }

        if (m.content) {
          const body = el("div", "md-body");
          renderMarkdownInto(body, m.content);
          msgEl.appendChild(body);
        } else if (isLast && busy) {
          const dots = el("div", "typing-dots");
          dots.append(el("span"), el("span"), el("span"));
          msgEl.appendChild(dots);
        }

        if (m.meta && (!isLast || !busy)) {
          msgEl.appendChild(el("div", "msg-meta", m.meta));
        }
      }

      frag.appendChild(msgEl);
    }
    messagesEl!.appendChild(frag);
    messagesEl!.scrollTop = messagesEl!.scrollHeight;
  }

  async function readPageBounded(): Promise<{
    private?: boolean;
    title?: string;
    url?: string;
    selection?: string;
    text?: string;
  } | null> {
    let timer: ReturnType<typeof setTimeout> | null = null;
    try {
      const timeoutP = new Promise<null>((resolve) => {
        timer = setTimeout(() => resolve(null), READ_PAGE_TIMEOUT_MS);
      });
      const res = await Promise.race([
        invoke<{ private?: boolean; title?: string; url?: string; selection?: string; text?: string }>(
          "agent.readPage"
        ),
        timeoutP,
      ]);
      return res && typeof res === "object" ? res : null;
    } catch {
      return null;
    } finally {
      if (timer !== null) clearTimeout(timer);
    }
  }

  async function sendPrompt(text: string) {
    const q = asText(text).trim();
    if (!q || busy) return;
    closePopover();
    busy = true;
    activeReqId = "";
    promptCancelled = false;
    const gen = ++promptGen;
    promptEl!.value = "";
    // Show Stop button immediately while optional agent.readPage runs.
    renderAcpControls();

    let pageCtx = "";
    let pageHost = "";
    if (readPageEl!.checked) {
      const page = await readPageBounded();
      if (disposed || gen !== promptGen) return;
      if (page && !page.private && asText(page.url)) {
        const pUrl = asText(page.url);
        const pTitle = asText(page.title);
        const pSel = asText(page.selection);
        const pText = asText(page.text);
        pageHost = displayHost(pUrl);
        pageCtx =
          `Active page title: ${pTitle}\nURL: ${pUrl}\n` +
          (pSel ? `Selected text:\n${pSel}\n` : "") +
          (pText ? `Visible page text:\n${pText}` : "");
      }
    }

    if (disposed || gen !== promptGen) return;
    const s = acp.session;
    const mLabel = optionLabel(s.models, s.current_model, "");
    const eLabel = s.efforts.length > 0 ? optionLabel(s.efforts, s.current_effort, "") : "";
    const metaTag = [s.harness_name, mLabel, eLabel].filter(Boolean).join(" · ");

    history.push({ role: "user", content: q, pageHost });
    history.push({ role: "assistant", content: "", thought: "", tools: [], meta: metaTag });
    renderAcpControls();
    renderMessages();

    const reqId = `req-${seq++}`;
    activeReqId = reqId;
    try {
      await invoke("agent.acp.prompt", { reqId, text: q, pageContext: pageCtx });
    } catch (err) {
      if (disposed || gen !== promptGen || activeReqId !== reqId) return;
      clearPendingPermissions("Failed");
      promptCancelled = false;
      busy = false;
      activeReqId = "";
      const errMsg = err instanceof Error ? err.message : "ACP request failed";
      const last = history[history.length - 1];
      if (last && last.role === "assistant" && !last.content) {
        last.role = "error";
        last.content = errMsg;
      } else {
        history.push({ role: "error", content: errMsg });
      }
      renderAcpControls();
      renderMessages();
    }
  }

  harnessBtn.onclick = (e) => {
    e.stopPropagation();
    openHarnessPopover();
  };

  refreshBtn.onclick = async () => {
    refreshBtn.classList.add("spinning");
    try {
      const snap = await invoke<AcpSnapshot>("agent.acp.list", { refresh: true, autoConnect: false });
      if (!disposed && snap) {
        applyAcpSnapshot(snap);
      }
    } catch {
      // ignore RPC failure
    } finally {
      if (spinTimer !== null) clearTimeout(spinTimer);
      spinTimer = setTimeout(() => {
        spinTimer = null;
        if (!disposed) refreshBtn.classList.remove("spinning");
      }, 320);
    }
  };

  sendBtn.onclick = () => {
    if (busy) {
      if (activeReqId) {
        promptCancelled = true;
        clearPendingPermissions("Cancelled");
        renderMessages();
        invoke("agent.acp.cancel").catch(() => {});
      } else {
        // Extraction (agent.readPage) still in flight before ACP prompt started.
        promptGen++;
        promptCancelled = false;
        clearPendingPermissions("Cancelled");
        busy = false;
        renderAcpControls();
      }
      return;
    }
    sendPrompt(promptEl.value);
  };

  const onPromptKeyDown = (e: KeyboardEvent) => {
    if (e.key === "Enter" && !e.shiftKey) {
      e.preventDefault();
      sendPrompt(promptEl.value);
    }
  };
  promptEl.addEventListener("keydown", onPromptKeyDown);

  newBtn.onclick = () => {
    cancelInFlightSessionWork();
    resolvedPermissionIds.clear();
    history = [];
    invoke("agent.acp.newSession").catch(() => {});
    renderAcpControls();
    renderMessages();
  };

  settingsBtn.onclick = () => { invoke("agent.openSettings").catch(() => {}); };
  closeBtn.onclick = () => { invoke("agent.toggle", { open: false }).catch(() => {}); };

  const promptChips = Array.from(document.querySelectorAll<HTMLButtonElement>(".prompt-chip"));
  for (const btn of promptChips) {
    btn.onclick = () => sendPrompt(btn.dataset.q || "");
  }

  const onDocClick = (e: MouseEvent) => {
    if (!openPicker) return;
    if (
      safeClosest(e.target, ".acp-popover") ||
      safeClosest(e.target, "#btn-harness") ||
      safeClosest(e.target, ".acp-opt-btn")
    ) {
      return;
    }
    closePopover();
  };
  const onDocKeyDown = (e: KeyboardEvent) => {
    if (e.key === "Escape" && openPicker) {
      e.stopPropagation();
      closePopover();
    }
  };
  document.addEventListener("click", onDocClick);
  document.addEventListener("keydown", onDocKeyDown);

  function applyAcpSnapshot(snap: AcpSnapshot | null | undefined) {
    if (!snap || typeof snap !== "object" || disposed) return;
    const prevStatus = acp.session.status;
    const prevHarnessId = acp.session.harness_id;
    const prevSessionId = acp.session.session_id;
    acp = normalizeAcpSnapshot(snap);
    if (
      (openPicker === "model" || openPicker === "effort") &&
      (acp.session.status !== "ready" || acp.session.harness_id !== prevHarnessId)
    ) {
      closePopover(false);
    }
    const harnessRotated = Boolean(prevHarnessId && acp.session.harness_id !== prevHarnessId);
    const sessionRotated = Boolean(prevSessionId && acp.session.session_id !== prevSessionId);
    const terminalOrReset =
      acp.session.status === "error" ||
      acp.session.status === "auth_required" ||
      acp.session.status === "idle" ||
      (prevStatus === "ready" && acp.session.status === "connecting");
    if (terminalOrReset || harnessRotated || sessionRotated) {
      promptGen++;
      busy = false;
      activeReqId = "";
      promptCancelled = false;
      clearPendingPermissions("Closed");
      if (harnessRotated || sessionRotated) {
        resolvedPermissionIds.clear();
      }
    }
    renderAcpControls();
    renderMessages();
  }

  const unsubs: Array<() => void> = [
    onEvent("theme", (t) => {
      if (!disposed) applyTheme(t);
    }),
    onEvent<BootstrapState>("opened", (b) => {
      if (disposed || !b || typeof b !== "object") return;
      boot = b;
      applyTheme(b.theme);
      if (b.acp) applyAcpSnapshot(b.acp);
      promptEl.focus();
    }),
    onEvent<AcpSnapshot>("agent.acp.state", (snap) => {
      applyAcpSnapshot(snap);
    }),
    onEvent<{ reqId?: string; delta?: string }>("agent.delta", (ev) => {
      if (disposed || !ev || typeof ev !== "object" || !activeReqId || ev.reqId !== activeReqId) return;
      const chunk = asText(ev.delta);
      if (!chunk) return;
      const last = history[history.length - 1];
      if (last && last.role === "assistant") {
        last.content += chunk;
        renderMessages();
      }
    }),
    onEvent<{ reqId?: string; delta?: string }>("agent.thought", (ev) => {
      if (disposed || !ev || typeof ev !== "object" || !activeReqId || ev.reqId !== activeReqId) return;
      const chunk = asText(ev.delta);
      if (!chunk) return;
      const last = history[history.length - 1];
      if (last && last.role === "assistant") {
        last.thought = (last.thought || "") + chunk;
        renderMessages();
      }
    }),
    onEvent<{ reqId?: string; tool?: ToolItem }>("agent.tool", (ev) => {
      if (disposed || !ev || typeof ev !== "object" || !activeReqId || ev.reqId !== activeReqId) return;
      const tool = normalizeTool(ev.tool);
      if (!tool) return;
      const last = history[history.length - 1];
      if (last && last.role === "assistant") {
        if (!last.tools) last.tools = [];
        const existing = tool.toolCallId
          ? last.tools.find((t) => t.toolCallId === tool.toolCallId)
          : undefined;
        if (existing) {
          if (tool.title) existing.title = tool.title;
          if (tool.status) existing.status = tool.status;
          if (tool.detail) existing.detail = tool.detail;
        } else {
          last.tools.push(tool);
        }
        renderMessages();
      }
    }),
    onEvent<{ reqId?: string; permission?: PermissionItem }>("agent.permission", (ev) => {
      if (disposed || promptCancelled || !ev || typeof ev !== "object" || !activeReqId || ev.reqId !== activeReqId) {
        return;
      }
      const perm = normalizePermission(ev.permission);
      if (!perm) return;
      if (resolvedPermissionIds.has(perm.requestId)) return;
      const last = history[history.length - 1];
      if (last && last.role === "assistant") {
        if (last.permission && !last.permission.resolved) {
          if (last.permission.requestId === perm.requestId) return;
          last.permission.resolved = "Superseded";
          markPermissionResolved(last.permission.requestId);
        }
        last.permission = perm;
        renderMessages();
      }
    }),
    onEvent<{ reqId?: string; ok?: boolean; stopReason?: string; error?: string }>("agent.done", (ev) => {
      if (disposed || !ev || typeof ev !== "object" || !activeReqId || ev.reqId !== activeReqId) return;
      clearPendingPermissions(ev.ok ? "Completed" : "Failed");
      promptCancelled = false;
      busy = false;
      activeReqId = "";
      if (!ev.ok) {
        const errMsg = asText(ev.error) || "ACP request failed";
        const last = history[history.length - 1];
        if (last && last.role === "assistant" && !last.content) {
          last.role = "error";
          last.content = errMsg;
        } else {
          history.push({ role: "error", content: errMsg });
        }
      }
      renderAcpControls();
      renderMessages();
    }),
  ];

  (async () => {
    try {
      const b = await invoke<BootstrapState>("app.bootstrap");
      if (disposed || !b || typeof b !== "object") return;
      boot = b;
      applyTheme(boot.theme);
      if (boot.acp) {
        applyAcpSnapshot(boot.acp);
      } else {
        const snap = await invoke<AcpSnapshot>("agent.acp.list", {
          refresh: false,
          autoConnect: Boolean(boot.agent_open),
        });
        if (!disposed && snap) applyAcpSnapshot(snap);
      }
    } catch {
      // ignore RPC failure on bootstrap
    }
  })();

  return () => {
    disposed = true;
    promptGen++;
    promptCancelled = false;
    clearPendingPermissions("Disposed");
    resolvedPermissionIds.clear();
    if (spinTimer !== null) clearTimeout(spinTimer);
    if (searchFocusTimer !== null) clearTimeout(searchFocusTimer);
    promptEl.removeEventListener("keydown", onPromptKeyDown);
    document.removeEventListener("click", onDocClick);
    document.removeEventListener("keydown", onDocKeyDown);
    harnessBtn.onclick = null;
    refreshBtn.onclick = null;
    sendBtn.onclick = null;
    newBtn.onclick = null;
    settingsBtn.onclick = null;
    closeBtn.onclick = null;
    for (const btn of promptChips) btn.onclick = null;
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountAgent();
}
