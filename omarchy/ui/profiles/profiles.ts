import { applyTheme, avatarSrc, BootstrapState, escapeHtml, invoke, onEvent } from "../shared/bridge";

const appEl = document.getElementById("app")!;
let boot: BootstrapState | null = null;

function render() {
  if (!boot) return;
  applyTheme(boot.theme);
  const ps = boot.profiles;
  const activeSpace = boot.workspace.spaces.find((s) => s.id === boot!.workspace.active_space_id);

  appEl.innerHTML = `<h1>Chrome Profiles</h1>`;
  if (ps.snapshot) {
    const note = document.createElement("div");
    note.className = "snap-note";
    note.textContent = ps.snapshot_reason || "Running on a safe profile snapshot.";
    appEl.appendChild(note);
  }

  for (const root of ps.roots) {
    const sec = document.createElement("section");
    sec.className = "root-section";
    sec.innerHTML = `
      <div class="root-head">
        <span class="root-title">${escapeHtml(root.label)}${root.active ? (ps.snapshot ? " (snapshot)" : " (live)") : ""}</span>
        <span class="root-path">${escapeHtml(root.dir)}</span>
      </div>
      ${root.lock_holder ? `<div class="lock-warn">In use by ${escapeHtml(root.lock_holder)}</div>` : ""}
    `;

    for (const p of root.profiles) {
      const isActive = root.active && p.dir === ps.active_profile;
      const card = document.createElement("div");
      card.className = "prof-card" + (isActive ? " active" : "");
      const avBg = p.color || boot.theme.colors.accent || "#89b4fa";
      const avHtml = p.has_picture
        ? `<img src="${escapeHtml(avatarSrc(root.id, p.dir))}" />`
        : escapeHtml((p.name[0] || "?").toUpperCase());

      card.innerHTML = `
        <div class="avatar" style="background:${escapeHtml(avBg)}">${avHtml}</div>
        <div class="prof-info">
          <div class="prof-name">${escapeHtml(p.name)}</div>
          <div class="prof-meta">${escapeHtml(p.gaia_name ? `${p.gaia_name} · ` : "")}${escapeHtml(p.dir)}</div>
        </div>
        <div class="prof-actions"></div>
      `;
      const actions = card.querySelector(".prof-actions")!;
      if (root.active && activeSpace && activeSpace.profile !== p.dir) {
        const bindBtn = document.createElement("button");
        bindBtn.className = "btn";
        bindBtn.textContent = `Use in ${activeSpace.name}`;
        bindBtn.onclick = () =>
          invoke("space.update", {
            id: activeSpace.id,
            name: activeSpace.name,
            icon: activeSpace.icon,
            color_key: activeSpace.color_key,
            profile: p.dir,
          });
        actions.appendChild(bindBtn);
      }
      const openBtn = document.createElement("button");
      openBtn.className = "btn primary";
      openBtn.textContent = "Open Window";
      openBtn.onclick = () => invoke("profile.openWindow", { root: root.id, dir: p.dir });
      actions.appendChild(openBtn);
      sec.appendChild(card);
    }
    appEl.appendChild(sec);
  }
}

async function init() {
  boot = await invoke<BootstrapState>("app.bootstrap");
  if (boot) render();
  onEvent<BootstrapState>("state", (next) => { boot = next; render(); });
  onEvent("theme", (t) => { if (boot) { boot.theme = t; render(); } });
}

init();
