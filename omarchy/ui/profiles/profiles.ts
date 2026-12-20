import {
  applyTheme,
  asText,
  avatarSrc,
  BootstrapState,
  firstGraphemeChar,
  invoke,
  onEvent,
  ProfilesPayload,
  sanitizeCssColor,
} from "../shared/bridge";
import { clearChildren, createSafeIconImg, el } from "../shared/dom";

export function mountProfiles(): () => void {
  const appEl = document.getElementById("app");
  if (!appEl) return () => {};

  let disposed = false;
  let boot: BootstrapState | null = null;
  let liveProfiles: ProfilesPayload | null = null;

  function render() {
    if (!boot || disposed) return;
    applyTheme(boot.theme);
    const ps = liveProfiles || boot.profiles;
    if (!ps || typeof ps !== "object") return;
    const spaces = Array.isArray(boot.workspace?.spaces) ? boot.workspace.spaces : [];
    const activeSpace = spaces.find((s) => s && s.id === boot!.workspace?.active_space_id);
    const roots = Array.isArray(ps.roots) ? ps.roots : [];

    clearChildren(appEl!);
    appEl!.appendChild(el("h1", undefined, "Chrome Profiles"));

    if (ps.snapshot) {
      const baseReason = asText(ps.snapshot_reason) || "Running on a safe profile snapshot.";
      appEl!.appendChild(
        el("div", "snap-note", `${baseReason} Snapshot window tabs are not restored on exit.`)
      );
    }

    const accentFallback = sanitizeCssColor(boot.theme?.colors?.accent, "#89b4fa");

    for (const root of roots) {
      if (!root || typeof root !== "object") continue;
      const sec = el("section", "root-section");
      const ks = asText(root.keyring_status);
      const statusParts: string[] = [];
      const lockHolder = asText(root.lock_holder);
      if (lockHolder) statusParts.push(`In use by ${lockHolder}`);
      if (ks === "portal-isolated") {
        statusParts.push("Portal-isolated: cookies unreadable outside sandbox");
      } else if (ks === "sandboxed (snapshot only)") {
        statusParts.push("Sandboxed Flatpak/Snap: opens as snapshot");
      } else if (ks === "locked") {
        statusParts.push("Keyring locked: unlock keyring for sign-ins");
      } else if (
        ks &&
        ks !== "unlocked" &&
        ks !== "v10/basic" &&
        ks !== "basic" &&
        ks !== "kwallet" &&
        ks !== "qi-default"
      ) {
        statusParts.push(`Keyring: ${ks}`);
      }

      const head = el("div", "root-head");
      const rootLabel = asText(root.label);
      const rootStateSuffix = root.active ? (ps.snapshot ? " (snapshot)" : " (live)") : "";
      head.appendChild(el("span", "root-title", `${rootLabel}${rootStateSuffix}`));
      head.appendChild(el("span", "root-path", asText(root.dir)));
      sec.appendChild(head);

      if (statusParts.length) {
        sec.appendChild(el("div", "lock-warn", statusParts.join(" · ")));
      }

      const profiles = Array.isArray(root.profiles) ? root.profiles : [];
      for (const p of profiles) {
        if (!p || typeof p !== "object") continue;
        const pDir = asText(p.dir);
        const pName = asText(p.name);
        const pGaia = asText(p.gaia_name);
        const isActive = Boolean(root.active) && pDir === asText(ps.active_profile);
        const card = el("div", "prof-card" + (isActive ? " active" : ""));

        const avBg = sanitizeCssColor(p.color, accentFallback);
        const avatarEl = el("div", "avatar");
        avatarEl.style.background = avBg;
        const initial = firstGraphemeChar(pName, "?").toUpperCase();
        if (p.has_picture) {
          avatarEl.appendChild(createSafeIconImg(avatarSrc(asText(root.id), pDir), initial));
        } else {
          avatarEl.textContent = initial;
        }
        card.appendChild(avatarEl);

        const info = el("div", "prof-info");
        info.appendChild(el("div", "prof-name", pName));
        info.appendChild(el("div", "prof-meta", `${pGaia ? `${pGaia} · ` : ""}${pDir}`));
        card.appendChild(info);

        const actions = el("div", "prof-actions");
        if (root.active && activeSpace && activeSpace.profile !== pDir) {
          const bindBtn = el("button", "btn", `Use in ${asText(activeSpace.name)}`);
          bindBtn.type = "button";
          bindBtn.onclick = () => {
            invoke("space.update", {
              id: activeSpace.id,
              name: activeSpace.name,
              icon: activeSpace.icon,
              color_key: activeSpace.color_key,
              profile: pDir,
            }).catch(() => {});
          };
          actions.appendChild(bindBtn);
        }
        const openBtn = el("button", "btn primary");
        openBtn.type = "button";
        const opensSnapshot = Boolean(lockHolder || root.force_snapshot);
        openBtn.textContent = !root.active && opensSnapshot ? "Open Snapshot" : "Open Window";
        openBtn.onclick = () => {
          invoke("profile.openWindow", { root: asText(root.id), dir: pDir, root_dir: asText(root.dir) }).catch(
            () => {}
          );
        };
        actions.appendChild(openBtn);
        card.appendChild(actions);
        sec.appendChild(card);
      }
      appEl!.appendChild(sec);
    }
  }

  const unsubs: Array<() => void> = [
    onEvent<BootstrapState>("state", (next) => {
      if (disposed || !next || typeof next !== "object") return;
      boot = next;
      if (next.profiles && typeof next.profiles === "object") {
        if (Array.isArray(next.profiles.roots) && next.profiles.roots.length > 0) {
          liveProfiles = next.profiles;
        } else if (liveProfiles) {
          liveProfiles = {
            ...liveProfiles,
            active_profile: asText(next.profiles.active_profile, liveProfiles.active_profile),
            snapshot: Boolean(next.profiles.snapshot),
            snapshot_reason: asText(next.profiles.snapshot_reason, liveProfiles.snapshot_reason),
          };
        }
      }
      render();
    }),
    onEvent("theme", (t) => {
      if (disposed || !t || typeof t !== "object") return;
      if (boot) {
        boot.theme = t;
        render();
      } else {
        applyTheme(t);
      }
    }),
  ];

  (async () => {
    try {
      const b = await invoke<BootstrapState>("app.bootstrap");
      if (!disposed && b && typeof b === "object") {
        boot = b;
        render();
      }
    } catch {
      // ignore RPC failure on bootstrap
    }
    try {
      const refreshed = await invoke<ProfilesPayload>("profile.list");
      if (!disposed && refreshed && typeof refreshed === "object") {
        liveProfiles = refreshed;
        render();
      }
    } catch {
      // ignore RPC failure on profile refresh
    }
  })();

  return () => {
    disposed = true;
    for (const u of unsubs) u();
  };
}

if (typeof document !== "undefined" && typeof (globalThis as any).Bun === "undefined") {
  mountProfiles();
}
