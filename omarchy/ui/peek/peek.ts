import { applyTheme, asText, invoke, onEvent } from "../shared/bridge";
import { clearChildren, el, setIcon, setIconLabel } from "../shared/dom";

export interface PeekState {
  open?: boolean;
  url?: string;
  title?: string;
  host?: string;
  loading?: boolean;
  can_back?: boolean;
  can_fwd?: boolean;
}

export function mountPeek(): () => void {
  const btnBack = document.getElementById("btn-back") as HTMLButtonElement | null;
  const btnFwd = document.getElementById("btn-fwd") as HTMLButtonElement | null;
  const btnReload = document.getElementById("btn-reload") as HTMLButtonElement | null;
  const btnCopy = document.getElementById("btn-copy") as HTMLButtonElement | null;
  const btnSplit = document.getElementById("btn-split") as HTMLButtonElement | null;
  const btnExpand = document.getElementById("btn-expand") as HTMLButtonElement | null;
  const btnClose = document.getElementById("btn-close") as HTMLButtonElement | null;
  const titleEl = document.getElementById("title");
  const hostEl = document.getElementById("host");
  if (
    !btnBack ||
    !btnFwd ||
    !btnReload ||
    !btnCopy ||
    !btnSplit ||
    !btnExpand ||
    !btnClose ||
    !titleEl ||
    !hostEl
  ) {
    return () => {};
  }

  let disposed = false;
  let copyTimer: ReturnType<typeof setTimeout> | null = null;

  function resetCopyButton() {
    if (copyTimer !== null) {
      clearTimeout(copyTimer);
      copyTimer = null;
    }
    setIconLabel(btnCopy!, "copy", 13, "Copy");
  }

  setIcon(btnBack, "back", 14);
  setIcon(btnFwd, "forward", 14);
  setIcon(btnReload, "reload", 13);
  setIconLabel(btnCopy, "copy", 13, "Copy");
  setIconLabel(btnSplit, "split", 13, "Split");
  setIconLabel(btnExpand, "expand", 13, "Open as Tab");
  setIcon(btnClose, "close", 14);

  btnBack.onclick = () => { invoke("peek.back").catch(() => {}); };
  btnFwd.onclick = () => { invoke("peek.forward").catch(() => {}); };
  btnReload.onclick = () => { invoke("peek.reload").catch(() => {}); };
  btnCopy.onclick = () => {
    invoke("peek.copyUrl").catch(() => {});
    if (copyTimer !== null) clearTimeout(copyTimer);
    setIconLabel(btnCopy, "check", 13, "Copied");
    copyTimer = setTimeout(() => {
      copyTimer = null;
      if (!disposed) setIconLabel(btnCopy, "copy", 13, "Copy");
    }, 1100);
  };
  btnSplit.onclick = () => { invoke("peek.openInSplit").catch(() => {}); };
  btnExpand.onclick = () => { invoke("peek.expandToTab").catch(() => {}); };
  btnClose.onclick = () => { invoke("peek.close").catch(() => {}); };

  function update(s: PeekState | null | undefined) {
    if (!s || typeof s !== "object") return;
    const title = asText(s.title);
    const host = asText(s.host);
    titleEl!.textContent = title || host || "Peek";
    hostEl!.textContent = host ? `· ${host}` : "";
    btnBack!.disabled = !s.can_back;
    btnFwd!.disabled = !s.can_fwd;
    if (s.loading) {
      clearChildren(btnReload!);
      btnReload!.appendChild(el("span", "spinner"));
    } else {
      setIcon(btnReload!, "reload", 13);
    }
    if (s.open === false) {
      resetCopyButton();
    }
  }

  const unsubs: Array<() => void> = [
    onEvent("theme", (t) => {
      if (!disposed) applyTheme(t);
    }),
    onEvent<PeekState>("peek", (s) => {
      if (!disposed) update(s);
    }),
  ];

  (async () => {
    try {
      const theme = await invoke("theme.get");
      if (!disposed && theme) applyTheme(theme);
    } catch {
      // ignore RPC failure on bootstrap
    }
  })();

  return () => {
    disposed = true;
    if (copyTimer !== null) {
      clearTimeout(copyTimer);
      copyTimer = null;
    }
    btnBack.onclick = null;
    btnFwd.onclick = null;
    btnReload.onclick = null;
    btnCopy.onclick = null;
    btnSplit.onclick = null;
    btnExpand.onclick = null;
    btnClose.onclick = null;
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountPeek();
}
