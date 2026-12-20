import { applyTheme, invoke, onEvent } from "../shared/bridge";
import { setIcon } from "../shared/dom";

export function mountFind(): () => void {
  const input = document.getElementById("q") as HTMLInputElement | null;
  const countEl = document.getElementById("count");
  const prevBtn = document.getElementById("prev");
  const nextBtn = document.getElementById("next");
  const closeBtn = document.getElementById("close");
  if (!input || !countEl || !prevBtn || !nextBtn || !closeBtn) return () => {};

  setIcon(prevBtn, "back", 14);
  setIcon(nextBtn, "forward", 14);
  setIcon(closeBtn, "close", 14);

  let disposed = false;

  function search(forward: boolean, next: boolean) {
    invoke("find.query", { text: input!.value, forward, next }).catch(() => {});
  }

  const onInput = () => {
    if (!input.value) countEl.textContent = "";
    search(true, false);
  };
  const onKeyDown = (e: KeyboardEvent) => {
    if (e.key === "Escape") {
      e.preventDefault();
      invoke("find.close").catch(() => {});
    } else if (e.key === "Enter") {
      e.preventDefault();
      search(!e.shiftKey, true);
    }
  };

  input.addEventListener("input", onInput);
  input.addEventListener("keydown", onKeyDown);
  prevBtn.onclick = () => search(false, true);
  nextBtn.onclick = () => search(true, true);
  closeBtn.onclick = () => {
    invoke("find.close").catch(() => {});
  };

  const unsubs: Array<() => void> = [
    onEvent("theme", (t) => {
      if (!disposed) applyTheme(t);
    }),
    onEvent("open", () => {
      if (disposed) return;
      input.focus();
      input.select();
    }),
    onEvent<{ count?: number; active?: number }>("result", (r) => {
      if (disposed || !r || typeof r !== "object") return;
      const count = typeof r.count === "number" && Number.isFinite(r.count) && r.count > 0 ? Math.floor(r.count) : 0;
      const active = typeof r.active === "number" && Number.isFinite(r.active) && r.active >= 0 ? Math.floor(r.active) : 0;
      countEl.textContent = input.value ? (count > 0 ? `${active}/${count}` : "0/0") : "";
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
    input.removeEventListener("input", onInput);
    input.removeEventListener("keydown", onKeyDown);
    prevBtn.onclick = null;
    nextBtn.onclick = null;
    closeBtn.onclick = null;
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountFind();
}
