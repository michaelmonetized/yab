import {
  applyTheme,
  BootstrapState,
  displayHost,
  escapeHtml,
  faviconSrc,
  initialLetter,
  invoke,
  onEvent,
} from "../shared/bridge";
import { Icons } from "../shared/icons";

const clockEl = document.getElementById("clock")!;
const themeNameEl = document.getElementById("theme-name")!;
const profileNameEl = document.getElementById("profile-name")!;
const cardsEl = document.getElementById("cards")!;
const formEl = document.getElementById("search-form") as HTMLFormElement;
const inputEl = document.getElementById("q") as HTMLInputElement;
document.getElementById("search-ico")!.innerHTML = Icons.search(17);

function tickClock() {
  const now = new Date();
  const hh = String(now.getHours()).padStart(2, "0");
  const mm = String(now.getMinutes()).padStart(2, "0");
  clockEl.textContent = `${hh}:${mm}`;
}
tickClock();
setInterval(tickClock, 15000);

formEl.addEventListener("submit", (e) => {
  e.preventDefault();
  const val = inputEl.value.trim();
  if (!val) return;
  invoke("tab.navigate", { url: val });
});

async function renderCards(boot: BootstrapState) {
  const prof = boot.profiles.active_profile || "Default";
  const items: Array<{ url: string; title: string; favicon?: string }> = [];
  const seen = new Set<string>();

  for (const f of boot.workspace.favorites) {
    if (!seen.has(f.url)) {
      seen.add(f.url);
      items.push({ url: f.url, title: f.title, favicon: f.favicon });
    }
  }
  if (!boot.private) {
    const hist = await invoke<Array<{ url: string; title: string }>>("library.history", { query: "" });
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
        if (!h.url || h.url.startsWith("qi://") || h.url.startsWith("chrome://")) continue;
        const host = displayHost(h.url);
        if (!host || skipHost(host) || seen.has(host)) continue;
        const title = (h.title || host).trim();
        if (seenTitles.has(title.toLowerCase())) continue;
        seen.add(host);
        seenTitles.add(title.toLowerCase());
        items.push({ url: h.url, title });
      }
    }
  }

  cardsEl.innerHTML = "";
  for (const item of items.slice(0, 6)) {
    const btn = document.createElement("button");
    btn.className = "card";
    const src = faviconSrc(prof, item.url, item.favicon);
    const letter = escapeHtml(initialLetter(item.url, item.title));
    btn.innerHTML = `
      <div class="card-ico">${src ? `<img src="${escapeHtml(src)}" onerror="this.replaceWith(document.createTextNode('${letter}'))" />` : letter}</div>
      <div class="card-text">
        <div class="card-title">${escapeHtml(item.title || displayHost(item.url))}</div>
        <div class="card-host">${escapeHtml(displayHost(item.url))}</div>
      </div>
    `;
    btn.onclick = (ev) => {
      if (ev.shiftKey) invoke("peek.open", { url: item.url });
      else invoke("tab.navigate", { url: item.url });
    };
    cardsEl.appendChild(btn);
  }
}

function applyBoot(boot: BootstrapState) {
  const sp = boot.workspace.spaces.find((s) => s.id === boot.workspace.active_space_id);
  applyTheme(boot.theme, sp?.color_key);
  themeNameEl.textContent = boot.theme.name;
  const activeRoot = boot.profiles.roots.find((r) => r.active);
  const prof = activeRoot?.profiles.find((p) => p.dir === boot.profiles.active_profile);
  profileNameEl.textContent = boot.private
    ? "Private"
    : `${prof?.name || boot.profiles.active_profile} · ${boot.profiles.active_root_label}`;
  renderCards(boot);
}

async function init() {
  const boot = await invoke<BootstrapState>("app.bootstrap");
  if (boot) applyBoot(boot);
  onEvent<BootstrapState>("state", (next) => applyBoot(next));
  onEvent("theme", (t) => applyTheme(t));
}

init();
