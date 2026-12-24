import { applyTheme, asText, invoke, onEvent, OmarchyTheme } from "../shared/bridge";
import { clearChildren, el } from "../shared/dom";

export interface PermissionPromptPayload {
  open: boolean;
  reqId?: number;
  origin?: string;
  topOrigin?: string;
  isMedia?: boolean;
  canAllowOnce?: boolean;
  canRemember?: boolean;
  isX11ScreenShare?: boolean;
  labels?: string[];
}

// Ignore clicks for 500ms after a prompt appears to prevent clickjacking.
export const CLICK_GUARD_MS = 500;

export function mountPermission(nowFn: () => number = () => Date.now()): () => void {
  const rootEl = document.getElementById("perm-root");
  if (!rootEl) return () => {};

  let disposed = false;
  let current: PermissionPromptPayload | null = null;
  let shownAt = 0;

  function respond(decision: "allow" | "allow_once" | "block" | "dismiss") {
    if (!current || !current.open || typeof current.reqId !== "number" || current.reqId <= 0) return;
    if (decision !== "dismiss" && nowFn() - shownAt < CLICK_GUARD_MS) return;
    const reqId = current.reqId;
    current = { open: false };
    render();
    invoke("permission.respond", { reqId, decision }).catch(() => {});
  }

  function setPrompt(next: PermissionPromptPayload | null) {
    if (!next || typeof next !== "object" || !next.open) {
      current = { open: false };
      render();
      return;
    }
    const prevId = current?.open ? current.reqId : 0;
    current = next;
    if (next.reqId !== prevId) {
      shownAt = nowFn();
    }
    render();
  }

  function render() {
    if (disposed) return;
    clearChildren(rootEl!);
    if (!current || !current.open) return;

    const card = el("div", "perm-card");

    const head = el("div", "perm-head");
    const headLeft = el("div");
    headLeft.appendChild(el("div", "perm-origin", asText(current.origin) || "Unknown site"));
    const topOrigin = asText(current.topOrigin);
    if (topOrigin) {
      headLeft.appendChild(el("div", "perm-sub", `Embedded in ${topOrigin}`));
    }
    head.appendChild(headLeft);

    const dismissBtn = el("button", "perm-close", "x");
    dismissBtn.type = "button";
    dismissBtn.id = "perm-dismiss";
    dismissBtn.title = "Dismiss";
    dismissBtn.onclick = () => respond("dismiss");
    head.appendChild(dismissBtn);
    card.appendChild(head);

    const caps = el("div", "perm-caps");
    const labels = Array.isArray(current.labels) ? current.labels : [];
    for (const rawLabel of labels) {
      const text = asText(rawLabel).trim();
      if (!text) continue;
      caps.appendChild(el("span", "perm-pill", text));
    }
    if (caps.children.length === 0) {
      caps.appendChild(el("span", "perm-pill", "Site Permission"));
    }
    card.appendChild(caps);

    const actions = el("div", "perm-actions");
    const blockBtn = el("button", "perm-btn danger", "Block");
    blockBtn.type = "button";
    blockBtn.id = "perm-block";
    blockBtn.onclick = () => respond("block");
    actions.appendChild(blockBtn);

    if (current.canAllowOnce) {
      const onceBtn = el("button", "perm-btn", "Allow once");
      onceBtn.type = "button";
      onceBtn.id = "perm-allow-once";
      onceBtn.onclick = () => respond("allow_once");
      actions.appendChild(onceBtn);
    }

    if (current.canRemember !== false) {
      const allowBtn = el("button", "perm-btn primary", "Allow");
      allowBtn.type = "button";
      allowBtn.id = "perm-allow";
      allowBtn.onclick = () => respond("allow");
      actions.appendChild(allowBtn);
    }

    card.appendChild(actions);
    rootEl!.appendChild(card);
  }

  const unsubs: Array<() => void> = [
    onEvent<PermissionPromptPayload>("prompt", (payload) => {
      if (!disposed) setPrompt(payload);
    }),
    onEvent<OmarchyTheme>("theme", (t) => {
      if (!disposed) applyTheme(t);
    }),
  ];

  (async () => {
    try {
      const t = await invoke<OmarchyTheme>("theme.get");
      if (!disposed && t) applyTheme(t);
    } catch {
      // ignore
    }
    try {
      const p = await invoke<PermissionPromptPayload>("permission.current");
      if (!disposed && p) setPrompt(p);
    } catch {
      // ignore
    }
  })();

  return () => {
    disposed = true;
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountPermission();
}
