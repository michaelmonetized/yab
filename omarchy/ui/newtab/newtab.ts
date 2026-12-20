import {
  applyTheme,
  asText,
  BootstrapState,
  displayHost,
  faviconSrc,
  initialLetter,
  invoke,
  isBlockedOmniboxInput,
  onEvent,
  sanitizeNavigableUrl,
} from "../shared/bridge";
import { clearChildren, createSafeIconImg, el, setIcon } from "../shared/dom";

export function mountNewtab(): () => void {
  const clockEl = document.getElementById("clock");
  const themeNameEl = document.getElementById("theme-name");
  const profileNameEl = document.getElementById("profile-name");
  const cardsEl = document.getElementById("cards");
  const formEl = document.getElementById("search-form") as HTMLFormElement | null;
  const inputEl = document.getElementById("q") as HTMLInputElement | null;
  const searchIcoEl = document.getElementById("search-ico");
  if (!clockEl || !themeNameEl || !profileNameEl || !cardsEl || !formEl || !inputEl || !searchIcoEl) {
    return () => {};
  }

  let disposed = false;
  let cardsSeq = 0;

  setIcon(searchIcoEl, "search", 17);

  function tickClock() {
    if (disposed) return;
    const now = new Date();
    const hh = String(now.getHours()).padStart(2, "0");
    const mm = String(now.getMinutes()).padStart(2, "0");
    clockEl!.textContent = `${hh}:${mm}`;
  }
  tickClock();
  const clockTimer = setInterval(tickClock, 15000);

  const onSubmit = (e: Event) => {
    e.preventDefault();
    const val = inputEl.value.trim();
    if (!val || isBlockedOmniboxInput(val)) return;
    invoke("tab.navigate", { url: val }).catch(() => {});
  };
  formEl.addEventListener("submit", onSubmit);

  async function renderCards(boot: BootstrapState) {
    const seq = ++cardsSeq;
    const prof = asText(boot.profiles?.active_profile) || "Default";
    const items: Array<{ url: string; title: string; favicon?: string }> = [];
    const seen = new Set<string>();

    const favorites = Array.isArray(boot.workspace?.favorites) ? boot.workspace.favorites : [];
    for (const f of favorites) {
      if (!f || typeof f !== "object") continue;
      const safeUrl = sanitizeNavigableUrl(f.url);
      if (!safeUrl || seen.has(safeUrl)) continue;
      seen.add(safeUrl);
      items.push({ url: safeUrl, title: asText(f.title), favicon: asText(f.favicon) });
    }

    if (!boot.private) {
      let hist: Array<{ url?: string; title?: string }> | null = null;
      try {
        hist = await invoke<Array<{ url?: string; title?: string }>>("library.history", { query: "" });
      } catch {
        hist = null;
      }
      if (disposed || seq !== cardsSeq) return;

      const seenTitles = new Set<string>(items.map((i) => i.title.toLowerCase()));
      const skipHost = (h: string) =>
        h === "accounts.google.com" ||
        h === "accounts.youtube.com" ||
        h === "gds.google.com" ||
        h === "ogs.google.com" ||
        h.startsWith("auth.") ||
        h.startsWith("login.");

      if (Array.isArray(hist)) {
        for (const h of hist) {
          if (items.length >= 6) break;
          if (!h || typeof h !== "object") continue;
          const safeUrl = sanitizeNavigableUrl(h.url);
          if (!safeUrl) continue;
          const host = displayHost(safeUrl);
          if (!host || skipHost(host) || seen.has(host)) continue;
          const title = (asText(h.title) || host).trim();
          if (seenTitles.has(title.toLowerCase())) continue;
          seen.add(host);
          seenTitles.add(title.toLowerCase());
          items.push({ url: safeUrl, title });
        }
      }
    }

    if (disposed || seq !== cardsSeq) return;
    const frag = document.createDocumentFragment();
    for (const item of items.slice(0, 6)) {
      const btn = el("button", "card");
      btn.type = "button";
      const src = faviconSrc(prof, item.url, item.favicon);
      const letter = initialLetter(item.url, item.title);
      const ico = el("div", "card-ico");
      ico.appendChild(createSafeIconImg(src, letter));
      btn.appendChild(ico);

      const textWrap = el("div", "card-text");
      textWrap.appendChild(el("div", "card-title", item.title || displayHost(item.url)));
      textWrap.appendChild(el("div", "card-host", displayHost(item.url)));
      btn.appendChild(textWrap);

      btn.onclick = (ev) => {
        const targetUrl = sanitizeNavigableUrl(item.url);
        if (!targetUrl) return;
        if (ev.shiftKey) invoke("peek.open", { url: targetUrl }).catch(() => {});
        else invoke("tab.navigate", { url: targetUrl }).catch(() => {});
      };
      frag.appendChild(btn);
    }
    clearChildren(cardsEl!);
    cardsEl!.appendChild(frag);
  }

  function applyBoot(boot: BootstrapState | null | undefined) {
    if (disposed || !boot || typeof boot !== "object") return;
    const spaces = Array.isArray(boot.workspace?.spaces) ? boot.workspace.spaces : [];
    const sp = spaces.find((s) => s && s.id === boot.workspace?.active_space_id);
    applyTheme(boot.theme, sp?.color_key);
    themeNameEl!.textContent = asText(boot.theme?.name);

    const roots = Array.isArray(boot.profiles?.roots) ? boot.profiles.roots : [];
    const activeRoot = roots.find((r) => r && r.active);
    const activeRootProfiles = Array.isArray(activeRoot?.profiles) ? activeRoot!.profiles : [];
    const activeProfDir = asText(boot.profiles?.active_profile) || "Default";
    const prof = activeRootProfiles.find((p) => p && p.dir === activeProfDir);
    profileNameEl!.textContent = boot.private
      ? "Private"
      : `${asText(prof?.name) || activeProfDir} · ${asText(boot.profiles?.active_root_label)}`;
    renderCards(boot);
  }

  const unsubs: Array<() => void> = [
    onEvent<BootstrapState>("state", (next) => applyBoot(next)),
    onEvent("theme", (t) => {
      if (!disposed) applyTheme(t);
    }),
  ];

  (async () => {
    try {
      const boot = await invoke<BootstrapState>("app.bootstrap");
      if (!disposed && boot) applyBoot(boot);
    } catch {
      // ignore RPC failure on bootstrap
    }
  })();

  return () => {
    disposed = true;
    clearInterval(clockTimer);
    formEl.removeEventListener("submit", onSubmit);
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountNewtab();
}
