import { describe, expect, test } from "bun:test";
import { createTestHarness, flushMicrotasks, TestHarness } from "./dom_stub";
import { mountAgent } from "../agent/agent";
import { mountFind } from "../find/find";
import { mountLibrary } from "../library/library";
import { mountNewtab } from "../newtab/newtab";
import { mountPalette } from "../palette/palette";
import { mountPeek } from "../peek/peek";
import { CLICK_GUARD_MS, mountPermission } from "../permission/permission";
import { mountProfiles } from "../profiles/profiles";
import { mountSettings } from "../settings/settings";
import { mountSidebar } from "../sidebar/sidebar";

const XSS = `'"><img src=x onerror=alert(1)><script>alert(2)</script>`;

function makeBaseBoot(overrides: Record<string, any> = {}): any {
  return {
    theme: {
      name: `Theme ${XSS}`,
      source: "/tmp/theme",
      font: 'JetBrainsMono"; } body { background: url(https://evil.test) } /*',
      dark: true,
      colors: {
        background: "#101214",
        accent: "#89b4fa",
        red: "red; background-image: url(https://evil.test/leak)",
      },
    },
    config: {
      search: "https://duckduckgo.com/?q={}",
      sidebar_pinned: true,
      sidebar_mode: "full",
      sidebar_width: 260,
      peek_enabled: true,
      peek_external_from_pinned: false,
      link_preview_cards: true,
      archive_after_hours: 24,
      blocker_enabled: true,
      show_sidebar_extensions: true,
      agent_acp_harness: "h1",
      agent_acp_model: "m1",
      agent_acp_effort: "high",
      agent_acp_custom_command: "",
      agent_acp_custom_args: "",
      agent_endpoint: "",
      agent_model: "",
      agent_api_key_env: "",
      agent_max_page_chars: 16000,
      agent_has_key: false,
    },
    workspace: {
      active_space_id: "sp1",
      active_tab_id: "t1",
      split_tab_id: "",
      split_ratio: 0.5,
      spaces: [{ id: "sp1", name: `Work ${XSS}`, icon: "", color_key: "accent", profile: "Profile 1" }],
      favorites: [
        {
          id: "fav-bad",
          url: "javascript:alert(1)",
          title: "'Evil Fav",
          favicon: "data:image/svg+xml,<svg onload=alert(1)>",
        },
        {
          id: "fav-ok",
          url: "https://github.com/omacom/omarchy",
          title: "\\Slash Title",
          favicon: "data:image/png;base64,iVBORw0KGgo=",
        },
      ],
      folders: [
        { id: "", space_id: "sp1", parent_id: "", name: "EmptyIdTrap", collapsed: false },
        { id: "f1", space_id: "sp1", parent_id: "", name: `Folder ${XSS}`, collapsed: false },
        { id: "f2", space_id: "sp1", parent_id: "f1", name: "Child", collapsed: false },
        { id: "f3", space_id: "sp1", parent_id: "f2", name: "CycleBack", collapsed: false },
      ],
      tabs: [
        {
          id: "t1",
          space_id: "sp1",
          folder_id: "",
          url: "https://example.com/page",
          pinned_url: "",
          title: `'${XSS}`,
          favicon: "qi://avatar/chromium/Default",
          pinned: false,
          muted: false,
          loading: false,
          can_back: true,
          can_fwd: false,
          sleeping: false,
          blocked_count: 3,
          last_active: 1700000000,
        },
      ],
      archive: [
        {
          id: "arch1",
          url: "javascript:alert(1)",
          title: `Archived ${XSS}`,
          space_id: "sp1",
          space_name: "Work",
          archived_at: 1700000000,
        },
      ],
    },
    sidebar: { pinned: true, mode: "full", width: 260, peeking: false },
    ext_bar_open: false,
    agent_open: true,
    private: false,
    focused_pane: "main",
    hover_url: "",
    profiles: {
      active_root: "chromium",
      active_root_label: "Chromium",
      active_data_dir: "/tmp/chromium",
      active_profile: "Profile 1",
      snapshot: false,
      snapshot_reason: "",
      roots: [
        {
          id: "chromium",
          label: `Chromium ${XSS}`,
          dir: "/tmp/chromium",
          active: true,
          lock_holder: "",
          keyring_status: "basic",
          profiles: [
            {
              dir: "Profile 1",
              name: `🚀 ${XSS}`,
              gaia_name: "user@example.com",
              has_picture: true,
              color: "red; background-image: url(https://evil.test/steal)",
            },
          ],
        },
      ],
    },
    extensions: [
      {
        id: "unpacked-demo",
        name: `Ext ${XSS}`,
        version: "1.0",
        description: "",
        popup: "",
        has_icon: true,
        enabled: true,
        pinned: false,
        unpacked: true,
      },
    ],
    downloads: [
      {
        id: 1,
        filename: `dl ${XSS}.zip`,
        full_path: "/tmp/a.zip",
        url: "https://example.com/a.zip",
        received: NaN,
        total: 100,
        state: 0,
        updated_at: 1700000000,
      },
    ],
    site: { host: `evil.test ${XSS}`, blocked: 5, allowed: false, hidden_count: 1 },
    hidden_all: { "example.com": [".ad"], "bad.test": null as any },
    ...overrides,
  };
}

function assertDomHardened(h: TestHarness) {
  expect(h.doc.innerHtmlWrites.length).toBe(0);
  for (const node of h.allElements()) {
    expect(node.tagName.toLowerCase()).not.toBe("script");
    for (const [k, v] of node.attrs.entries()) {
      expect(k.toLowerCase().startsWith("on")).toBe(false);
      if (k.toLowerCase() === "src" || k.toLowerCase() === "href") {
        expect(v.toLowerCase()).not.toMatch(/^(?:javascript|vbscript|file):/);
        expect(v.toLowerCase()).not.toMatch(/^data:(?:text\/html|image\/svg\+xml)/);
      }
    }
    const bg = node.style.getPropertyValue("background");
    if (bg) {
      expect(bg.toLowerCase()).not.toContain("url(");
      expect(bg).not.toContain(";");
    }
  }
}

describe("All 9 privileged qi:// WebUI pages — XSS, scheme, CSS & robustness regressions", () => {
  test("1. agent.ts: XSS in harness/model/thought/tool/permission/markdown + malformed events + stop during readPage", async () => {
    const h = createTestHarness("agent");
    let resolveReadPage: ((v: any) => void) | null = null;
    const snap = {
      harnesses: [
        {
          id: "h1",
          name: `Harness ${XSS}`,
          registry_id: "r1",
          installed: true,
          transport: "native",
          command_display: `cmd ${XSS}`,
          source_path: `/usr/bin/${XSS}`,
          auth_hint: `Run \`login ${XSS}\``,
        },
      ],
      session: {
        harness_id: "h1",
        harness_name: `Harness ${XSS}`,
        status: "ready",
        error: `Err ${XSS}`,
        auth_hint: `Run \`auth ${XSS}\``,
        agent_name: `Agent ${XSS}`,
        agent_version: "1.0",
        session_id: "sess-1",
        model_config_id: "m",
        current_model: "m1",
        models: [{ value: "m1", name: `Model ${XSS}`, description: "", group: "" }],
        effort_config_id: "e",
        effort_label: `Effort ${XSS}`,
        current_effort: "high",
        efforts: [{ value: "high", name: `High ${XSS}`, description: "", group: "" }],
        busy: false,
      },
    };
    h.setInvokeHandler((method) => {
      if (method === "app.bootstrap") return makeBaseBoot({ acp: snap });
      if (method === "agent.readPage") return new Promise((r) => { resolveReadPage = r; });
      return null;
    });

    const unmount = mountAgent();
    try {
      await flushMicrotasks();
      assertDomHardened(h);

      // Invalid status enum injection attempt cannot inject arbitrary class names
      h.emit("agent.acp.state", {
        harnesses: snap.harnesses,
        session: { ...snap.session, status: "ready evil-class" },
      });
      expect(h.doc.getElementById("status-dot")!.className).toBe("status-dot idle");

      // Restore ready & start prompt; verify Stop cancels while agent.readPage is still pending
      h.emit("agent.acp.state", snap);
      const promptEl = h.doc.getElementById("prompt")! as any;
      const sendBtn = h.doc.getElementById("btn-send")! as any;
      promptEl.value = "Summarize this page";
      sendBtn.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(sendBtn.classList.contains("stop")).toBe(true);
      // Click Stop during pending readPage -> cancels without sending agent.acp.prompt
      sendBtn.dispatchEvent({ type: "click" });
      resolveReadPage!({ url: "https://example.com", title: "Ex", text: "Hello" });
      await flushMicrotasks();
      expect(h.invokes.some((c) => c.method === "agent.acp.prompt")).toBe(false);
      expect(sendBtn.classList.contains("stop")).toBe(false);

      // Also verify ACP error event during pending readPage invalidates promptGen
      resolveReadPage = null;
      promptEl.value = "Will fail mid-read";
      sendBtn.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      h.emit("agent.acp.state", {
        harnesses: snap.harnesses,
        session: { ...snap.session, status: "error", error: "process crashed" },
      });
      resolveReadPage!({ url: "https://example.com", title: "Ex", text: "Hello" });
      await flushMicrotasks();
      expect(h.invokes.some((c) => c.method === "agent.acp.prompt")).toBe(false);
      expect(sendBtn.classList.contains("stop")).toBe(false);
      h.emit("agent.acp.state", snap);

      // Now send a real prompt and stream XSS/malformed payloads
      h.setInvokeHandler((method) => {
        if (method === "agent.readPage") return { url: "javascript:alert(1)", title: XSS, text: "body" };
        return null;
      });
      promptEl.value = `Question ${XSS}`;
      sendBtn.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      const promptCall = h.invokes.find((c) => c.method === "agent.acp.prompt");
      expect(promptCall).toBeDefined();
      const reqId = promptCall!.params!.reqId;

      h.emit("agent.delta", null);
      h.emit("agent.thought", { reqId, delta: `Thought ${XSS}` });
      h.emit("agent.tool", { reqId, tool: { toolCallId: "", title: `Tool1 ${XSS}`, status: "running" } });
      h.emit("agent.tool", { reqId, tool: { toolCallId: "", title: `Tool2 ${XSS}`, status: "completed" } });
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "p1",
          title: `Perm ${XSS}`,
          detail: `Detail ${XSS}`,
          options: [{ optionId: "o1", name: `Allow ${XSS}`, kind: undefined }],
        },
      });
      h.emit("agent.delta", { reqId, delta: `# Title ${XSS}\n\`a*b\` *em* **bold**` });
      h.emit("agent.done", { reqId, ok: true });
      await flushMicrotasks();

      assertDomHardened(h);
      // Empty toolCallId must not overwrite prior tool
      expect(h.doc.querySelectorAll(".tool-pill").length).toBe(2);
      // Dangerous javascript: active page URL must not render as ctx chip host
      expect(h.doc.querySelectorAll(".msg-ctx-chip").length).toBe(0);
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("2. palette.ts: blocks dangerous row/omnibox schemes, allows safe chrome/qi/file/search, guards stale Enter", async () => {
    const h = createTestHarness("palette");
    let resolveStaleQuery: ((v: any) => void) | null = null;
    h.setInvokeHandler((method, params) => {
      if (method === "app.bootstrap") return makeBaseBoot();
      if (method === "palette.query") {
        if (params?.query === "slow") return new Promise((r) => { resolveStaleQuery = r; });
        return [];
      }
      return null;
    });

    const unmount = mountPalette();
    try {
      await flushMicrotasks();
      h.emit("open", {
        mode: "url",
        url: "",
        results: [
          { kind: "bookmark", id: "b1", title: `'${XSS}`, subtitle: "sub", url: "javascript:alert(1)", shortcut: "", badge: "" },
          { kind: "history", id: "h1", title: "Local", subtitle: "", url: "file:///etc/passwd", shortcut: "", badge: "" },
          { kind: "url", id: "u1", title: "Crash", subtitle: "", url: "chrome://crash", shortcut: "", badge: "" },
          { kind: "url", id: "u2", title: "AboutCrash", subtitle: "", url: "about:kill", shortcut: "", badge: "" },
          { kind: "url", id: "u3", title: "GoodExt", subtitle: "", url: "chrome://extensions", shortcut: "", badge: "" },
          { kind: "bookmark", id: "b2", title: "GoodSite", subtitle: "", url: "https://example.com/", shortcut: "", badge: "" },
        ],
      });
      assertDomHardened(h);

      const renderedRows = h.doc.querySelectorAll(".row");
      expect(renderedRows.length).toBe(6);

      // Clicking dangerous rows (javascript:, file: in history, chrome://crash, about:kill) must NOT navigate
      for (const idx of [0, 1, 2, 3]) {
        renderedRows[idx].dispatchEvent({ type: "click" });
      }
      await flushMicrotasks();
      expect(h.invokes.filter((c) => ["tab.navigate", "tab.create", "peek.open"].includes(c.method)).length).toBe(0);

      // Clicking valid chrome://extensions & https://example.com MUST navigate
      renderedRows[4].dispatchEvent({ type: "click" });
      renderedRows[5].dispatchEvent({ type: "click" });
      await flushMicrotasks();
      const navs = h.invokes.filter((c) => c.method === "tab.navigate").map((c) => c.params?.url);
      expect(navs).toEqual(["chrome://extensions", "https://example.com/"]);

      // Raw fallback dangerous scheme blocked on Enter
      const input = h.doc.getElementById("input")! as any;
      h.emit("open", { mode: "url", url: "", results: [] });
      input.value = "javascript:alert(1)";
      input.dispatchEvent({ type: "keydown", key: "Enter" });
      await flushMicrotasks();
      expect(h.invokes.some((c) => c.params?.url === "javascript:alert(1)")).toBe(false);

      // Stale Enter cancelled by Escape before query resolves
      input.value = "slow";
      input.dispatchEvent({ type: "keydown", key: "Enter" });
      input.dispatchEvent({ type: "keydown", key: "Escape" });
      resolveStaleQuery!([{ kind: "url", id: "s1", title: "Late", subtitle: "", url: "https://late.example/", shortcut: "", badge: "" }]);
      await flushMicrotasks();
      expect(h.invokes.some((c) => c.params?.url === "https://late.example/")).toBe(false);
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("3. library.ts: zero inline onerror, blocks dangerous history/bookmark schemes, guards cyclic bookmarks & NaN progress", async () => {
    const h = createTestHarness("library", { hash: "#history" });
    const cyclicFolder: any = { id: "", title: `Folder ${XSS}`, is_folder: true, children: [] };
    cyclicFolder.children.push(
      { id: "bm-bad", title: `'Evil ${XSS}`, url: "javascript:alert(1)", is_folder: false, children: [] },
      { id: "bm-file", title: "FileBM", url: "file:///etc/passwd", is_folder: false, children: [] },
      { id: "bm-ok", title: "GoodBM", url: "https://example.com/docs", is_folder: false, children: [] },
      cyclicFolder
    );
    h.setInvokeHandler((method) => {
      if (method === "app.bootstrap") return makeBaseBoot();
      if (method === "library.history") {
        return [
          { url: "javascript:alert(1)", title: `'${XSS}`, visits: 1, last_visit: 1700000000 },
          { url: "https://example.com/", title: "'Quoted", visits: 2, last_visit: 1700000000 },
        ];
      }
      if (method === "library.bookmarks") return [cyclicFolder];
      return null;
    });

    const unmount = mountLibrary();
    try {
      await flushMicrotasks();
      assertDomHardened(h);

      const histItems = h.doc.querySelectorAll(".item");
      expect(histItems.length).toBe(2);
      // Clicking javascript: history item does NOT open tab
      histItems[0].dispatchEvent({ type: "click" });
      // Clicking https: history item DOES open tab
      histItems[1].dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(h.invokes.filter((c) => c.method === "tab.create").map((c) => c.params?.url)).toEqual([
        "https://example.com/",
      ]);

      // Switch to Bookmarks -> handles cyclic folder without stack overflow, blocks bad fav.add & open
      h.doc.getElementById("nav-bookmarks")!.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      assertDomHardened(h);
      const bmItems = h.doc.querySelectorAll(".item");
      expect(bmItems.length).toBe(3);
      bmItems[0].dispatchEvent({ type: "click" });
      bmItems[1].dispatchEvent({ type: "click" });
      bmItems[2].dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(h.invokes.filter((c) => c.method === "tab.create").map((c) => c.params?.url)).toEqual([
        "https://example.com/",
        "https://example.com/docs",
      ]);

      // Downloads tab with NaN received -> clamped to 0%
      h.doc.getElementById("nav-downloads")!.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      assertDomHardened(h);
      expect(h.doc.querySelector(".progress-fill")!.style.getPropertyValue("width")).toBe("0%");

      // Archive tab
      h.doc.getElementById("nav-archive")!.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      assertDomHardened(h);
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("4. sidebar.ts: zero inline onerror, guards folder cycles, blocks bad favs, preserves popover on hover", async () => {
    const boot = makeBaseBoot();
    // Create an actual reachable cycle f1 -> f2 -> f3 -> f1
    boot.workspace.folders.push({ id: "f1", space_id: "sp1", parent_id: "f3", name: "Loop", collapsed: false });
    const h = createTestHarness("sidebar");
    h.setInvokeHandler((method) => (method === "app.bootstrap" ? boot : null));

    const unmount = mountSidebar();
    try {
      await flushMicrotasks();
      assertDomHardened(h);
      // Empty-id folder skipped and cyclic f1->f2->f3->f1 terminates cleanly at 3 unique folders
      expect(h.doc.querySelectorAll(".folder-row").length).toBe(3);

      // Clicking javascript: favorite must NOT invoke fav.open; https favorite MUST invoke fav.open
      const favTiles = h.doc.querySelectorAll(".fav-tile");
      expect(favTiles.length).toBe(2);
      favTiles[0].dispatchEvent({ type: "click" });
      favTiles[1].dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(h.invokes.filter((c) => c.method === "fav.open").map((c) => c.params?.url)).toEqual([
        "https://github.com/omacom/omarchy",
      ]);

      // Hover event updates .hover-url in place without rebuilding #app or creating duplicates
      h.emit("hover", { url: `https://example.com/${XSS}` });
      h.emit("hover", { url: "https://example.com/second" });
      expect(h.doc.querySelectorAll(".hover-url").length).toBe(1);
      expect(h.doc.querySelector(".hover-url")!.textContent).toBe("https://example.com/second");
      h.emit("hover", { url: "" });
      expect(h.doc.querySelectorAll(".hover-url").length).toBe(0);

      // Site popover preserves \u00A0Reader spacing and escapes host safely
      h.doc.getElementById("btn-site")!.dispatchEvent({ type: "click" });
      expect(h.doc.getElementById("pop-reader")!.textContent).toBe("\u00A0Reader");
      assertDomHardened(h);

      // Resize handle cleans up on window blur
      const handle = h.doc.querySelector(".resize-handle")!;
      handle.dispatchEvent({ type: "mousedown", screenX: 260 });
      h.win.dispatchEvent({ type: "blur" });
      h.win.dispatchEvent({ type: "mousemove", screenX: 300, buttons: 1 });
      expect(h.invokes.some((c) => c.method === "sidebar.resize")).toBe(false);
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("5. newtab.ts: filters dangerous cards, blocks dangerous search submit, renders favorites when history rejects", async () => {
    const h = createTestHarness("newtab");
    h.setInvokeHandler((method) => {
      if (method === "app.bootstrap") return makeBaseBoot();
      if (method === "library.history") return Promise.reject(new Error("db locked"));
      return null;
    });

    const unmount = mountNewtab();
    try {
      await flushMicrotasks();
      assertDomHardened(h);

      // Only safe https favorite rendered (javascript: favorite filtered out) even though history rejected
      const cards = h.doc.querySelectorAll(".card");
      expect(cards.length).toBe(1);
      cards[0].dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(h.invokes.filter((c) => c.method === "tab.navigate").map((c) => c.params?.url)).toEqual([
        "https://github.com/omacom/omarchy",
      ]);

      // Search form rejects javascript: and data: while allowing normal & colon search queries
      const input = h.doc.getElementById("q")! as any;
      const form = h.doc.getElementById("search-form")!;
      input.value = "javascript:alert(1)";
      form.dispatchEvent({ type: "submit" });
      input.value = "data:text/html,<script>1</script>";
      form.dispatchEvent({ type: "submit" });
      input.value = "site:github.com omarchy";
      form.dispatchEvent({ type: "submit" });
      input.value = "what does https:// mean";
      form.dispatchEvent({ type: "submit" });
      await flushMicrotasks();
      expect(h.invokes.filter((c) => c.method === "tab.navigate").map((c) => c.params?.url)).toEqual([
        "https://github.com/omacom/omarchy",
        "site:github.com omarchy",
        "what does https:// mean",
      ]);
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("6. profiles.ts: sanitizes CSS p.color, falls back avatar img safely, reconciles state updates", async () => {
    const h = createTestHarness("profiles");
    h.setInvokeHandler((method) => {
      if (method === "app.bootstrap") return makeBaseBoot();
      if (method === "profile.list") return Promise.reject(new Error("busy"));
      return null;
    });

    const unmount = mountProfiles();
    try {
      await flushMicrotasks();
      assertDomHardened(h);
      const av = h.doc.querySelector(".avatar")!;
      expect(av.style.getPropertyValue("background")).toBe("#89b4fa");
      const img = av.querySelector("img")!;
      img.dispatchEvent({ type: "error" });
      expect(av.textContent).toBe("🚀");
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("7. settings.ts: rejects dangerous search templates, clamps numbers, sanitizes theme swatches & privacy tab", async () => {
    const h = createTestHarness("settings");
    const mockPerms = {
      profile: `Default ${XSS}`,
      private: false,
      snapshot: false,
      wayland: true,
      defaults: { camera: "ask", microphone: "ask", notifications: "ask", screen_share: "ask" },
      sites: [
        {
          origin: `https://meet.google.com`,
          camera: "allow",
          microphone: "allow",
          notifications: "ask",
          screen_share: "ask",
        },
      ],
    };
    h.setInvokeHandler((method) => {
      if (method === "app.bootstrap") return makeBaseBoot();
      if (method === "permissions.list" || method === "permissions.setSite" || method === "permissions.setDefault") {
        return mockPerms;
      }
      return null;
    });

    const unmount = mountSettings();
    try {
      await flushMicrotasks();
      assertDomHardened(h);

      const inputs = h.doc.querySelectorAll(".ctrl-input");
      const searchInput = inputs[0] as any;
      const archiveInput = inputs[1] as any;

      // Reject javascript: search URL template and revert input value
      searchInput.value = "javascript:alert('{}')";
      searchInput.dispatchEvent({ type: "change" });
      expect(searchInput.value).toBe("https://duckduckgo.com/?q={}");
      expect(h.invokes.some((c) => c.method === "config.update")).toBe(false);

      // Accept Unduck preset-style URL (?q={} directly after host)
      searchInput.value = "https://unduck.link?q={}";
      searchInput.dispatchEvent({ type: "change" });
      expect(h.invokes.find((c) => c.method === "config.update")?.params?.search).toBe("https://unduck.link?q={}");

      // Clamp archive hours > 720 back to 720 and sync DOM value
      archiveInput.value = "99999";
      archiveInput.dispatchEvent({ type: "change" });
      expect(archiveInput.value).toBe("720");

      // Theme section sanitizes hostile CSS color
      h.doc.querySelectorAll(".nav-btn").find((b) => b.dataset.sec === "theme")!.dispatchEvent({ type: "click" });
      assertDomHardened(h);

      // Extensions & Blocking sections handle malformed hidden_all cleanly
      h.doc.querySelectorAll(".nav-btn").find((b) => b.dataset.sec === "extensions")!.dispatchEvent({ type: "click" });
      h.doc.querySelectorAll(".nav-btn").find((b) => b.dataset.sec === "blocking")!.dispatchEvent({ type: "click" });
      assertDomHardened(h);

      // Privacy & Security tab loads permissions, escapes XSS, and handles add site RPC
      h.doc.querySelectorAll(".nav-btn").find((b) => b.dataset.sec === "privacy")!.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      assertDomHardened(h);
      const addOrigin = h.doc.getElementById("perm-add-origin")! as any;
      addOrigin.value = "https://webcamtests.com";
      h.doc.getElementById("perm-add-btn")!.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(h.invokes.some((c) => c.method === "permissions.setSite" && c.params?.origin === "https://webcamtests.com")).toBe(true);
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("8. peek.ts: guards null/malformed payloads and resets Copied state on close", async () => {
    const h = createTestHarness("peek");
    const unmount = mountPeek();
    try {
      await flushMicrotasks();
      h.emit("peek", null);
      h.emit("peek", { open: true, title: XSS, host: "example.com", loading: true, can_back: true, can_fwd: false });
      assertDomHardened(h);
      expect(h.doc.getElementById("title")!.textContent).toBe(XSS);

      const copyBtn = h.doc.getElementById("btn-copy")!;
      copyBtn.dispatchEvent({ type: "click" });
      expect(copyBtn.textContent).toBe("Copied");
      h.emit("peek", { open: false, title: "", host: "", loading: false });
      expect(copyBtn.textContent).toBe("Copy");
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("9. find.ts: guards null/NaN/negative result payloads without throwing", async () => {
    const h = createTestHarness("find");
    const unmount = mountFind();
    try {
      await flushMicrotasks();
      const input = h.doc.getElementById("q")! as any;
      input.value = "needle";
      h.emit("result", null);
      h.emit("result", { active: NaN, count: -5 });
      expect(h.doc.getElementById("count")!.textContent).toBe("0/0");
      h.emit("result", { active: 2.9, count: 7.4 });
      expect(h.doc.getElementById("count")!.textContent).toBe("2/7");
      assertDomHardened(h);
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("10. permission.ts: escapes XSS, pulls permission.current on mount, enforces 500ms clickjacking guard", async () => {
    const h = createTestHarness("permission");
    let fakeNow = 1000;
    const promptPayload = {
      open: true,
      reqId: 42,
      origin: `https://meet.google.com/${XSS}`,
      topOrigin: `https://host.example/${XSS}`,
      isMedia: true,
      canAllowOnce: true,
      canRemember: true,
      labels: [`Camera ${XSS}`, "Microphone"],
    };
    h.setInvokeHandler((method) => {
      if (method === "permission.current") return promptPayload;
      return null;
    });

    const unmount = mountPermission(() => fakeNow);
    try {
      await flushMicrotasks();
      assertDomHardened(h);
      expect(h.doc.querySelector(".perm-origin")!.textContent).toBe(promptPayload.origin);

      // Early click within CLICK_GUARD_MS is ignored
      fakeNow += CLICK_GUARD_MS - 10;
      h.doc.getElementById("perm-allow")!.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(h.invokes.some((c) => c.method === "permission.respond")).toBe(false);

      // After CLICK_GUARD_MS, click succeeds
      fakeNow += 20;
      h.doc.getElementById("perm-allow")!.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(h.invokes.find((c) => c.method === "permission.respond")?.params).toEqual({
        reqId: 42,
        decision: "allow",
      });
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("11. settings.ts (#agent): custom cmd/args validation rejection, revert, rapid-edit race, clamping & XSS", async () => {
    const h = createTestHarness("settings", { hash: "#agent" });
    const acpSnap = {
      harnesses: [
        {
          id: "h1",
          name: `Harness ${XSS}`,
          registry_id: "r1",
          installed: true,
          transport: "native",
          command_display: `cmd ${XSS}`,
          source_path: `/usr/bin/${XSS}`,
          auth_hint: `Run \`auth ${XSS}\``,
        },
        {
          id: "custom",
          name: `Custom ${XSS}`,
          registry_id: "",
          installed: true,
          transport: "custom",
          command_display: `/usr/local/bin/my-acp`,
          source_path: `/usr/local/bin/my-acp`,
          auth_hint: "",
        },
      ],
      session: {
        harness_id: "h1",
        harness_name: `Harness ${XSS}`,
        status: "ready evil-class",
        error: `Err ${XSS}`,
        auth_hint: `Run \`login ${XSS}\``,
        agent_name: `Agent ${XSS}`,
        agent_version: "1.0",
        session_id: "sess-abc123456789",
        model_config_id: "m",
        current_model: "m1",
        models: [{ value: "m1", name: `Model ${XSS}`, description: "", group: "" }],
        effort_config_id: "e",
        effort_label: `Effort ${XSS}`,
        current_effort: "high",
        efforts: [{ value: "high", name: `High ${XSS}`, description: "", group: "" }],
        busy: false,
      },
    };

    let deferredReject: ((err: Error) => void) | null = null;
    const savedConfig: Record<string, any> = {
      agent_acp_custom_command: "",
      agent_acp_custom_args: "",
      agent_max_page_chars: 16000,
    };

    const rejectCustomCmd = (cmd: string): string | null => {
      if (cmd === "") return null;
      if (/[\x00-\x1f\x7f\uFEFF\u200B-\u200D]/.test(cmd)) return `Control chars rejected ${XSS}\r\nline2`;
      if (/\s/.test(cmd)) return "Must be a single executable";
      if (/[;|&$`<>()'"]/.test(cmd)) return "Disallowed shell characters";
      if (cmd.includes("..")) return "Path traversal rejected";
      const base = cmd.split("/").pop() || "";
      if (base === "sh" || base === "bash") return "Shell wrapper rejected";
      return null;
    };
    const rejectCustomArgs = (args: string): string | null => {
      if (args === "") return null;
      if (/[\x00-\x1f\x7f\uFEFF\u200B-\u200D]/.test(args)) return `Invalid control chars ${XSS}\x07`;
      if (args.endsWith("\\") || (args.split('"').length - 1) % 2 === 1) {
        return "Unterminated quote or trailing escape";
      }
      return null;
    };

    const bootWithPoisonedKeyCmd = makeBaseBoot({ acp: acpSnap });
    bootWithPoisonedKeyCmd.config.agent_api_key_command = "pass show secret/openai";

    h.setInvokeHandler((method, params) => {
      if (method === "app.bootstrap") return bootWithPoisonedKeyCmd;
      if (method === "agent.acp.list") return acpSnap;
      if (method === "config.update") {
        if (params && "agent_acp_custom_command" in params) {
          const val = String(params.agent_acp_custom_command);
          if (val === "slow-reject") {
            return new Promise((_res, rej) => {
              deferredReject = rej;
            });
          }
          const err = rejectCustomCmd(val);
          if (err) return Promise.reject(new Error(err));
          savedConfig.agent_acp_custom_command = val;
          return { ...bootWithPoisonedKeyCmd.config, ...savedConfig };
        }
        if (params && "agent_acp_custom_args" in params) {
          const val = String(params.agent_acp_custom_args);
          const err = rejectCustomArgs(val);
          if (err) return Promise.reject(new Error(err));
          savedConfig.agent_acp_custom_args = val;
          return { ...bootWithPoisonedKeyCmd.config, ...savedConfig };
        }
        if (params && "agent_max_page_chars" in params) {
          savedConfig.agent_max_page_chars = params.agent_max_page_chars;
          return { ...bootWithPoisonedKeyCmd.config, ...savedConfig };
        }
        return { ...bootWithPoisonedKeyCmd.config, ...savedConfig };
      }
      return null;
    });

    const unmount = mountSettings();
    try {
      await flushMicrotasks();
      assertDomHardened(h);

      // Confirm agent_api_key_command never renders in DOM
      const allText = h.allElements()
        .map((n) => n.textContent + " " + ((n as any).value || ""))
        .join(" ");
      expect(allText).not.toContain("pass show secret/openai");

      // Invalid status enum cannot inject arbitrary badge classes
      const badges = h.doc.querySelectorAll(".badge");
      for (const b of badges) {
        expect(b.className).not.toContain("evil-class");
      }

      // Locate #agent inputs: [0] max_page_chars, [1] custom command, [2] custom args
      const inputs = h.doc.querySelectorAll(".ctrl-input");
      expect(inputs.length).toBe(3);
      const maxCharsInp = inputs[0] as any;
      const cmdInp = inputs[1] as any;
      const argsInp = inputs[2] as any;

      // 1) Clamp agent_max_page_chars on low, high, and non-numeric values
      maxCharsInp.value = "500";
      maxCharsInp.dispatchEvent({ type: "change" });
      expect(maxCharsInp.value).toBe("1000");
      maxCharsInp.value = "999999";
      maxCharsInp.dispatchEvent({ type: "change" });
      expect(maxCharsInp.value).toBe("100000");
      maxCharsInp.value = "abc";
      maxCharsInp.dispatchEvent({ type: "change" });
      expect(maxCharsInp.value).toBe("16000");

      // 2) Valid custom command save updates savedVal and clears title
      cmdInp.value = "  /usr/local/bin/my-acp  ";
      cmdInp.dispatchEvent({ type: "change" });
      await flushMicrotasks();
      expect(cmdInp.value).toBe("/usr/local/bin/my-acp");
      expect(cmdInp.title).toBe("");

      // 3) Unsafe custom command rejection matrix reverts to LAST SAVED value (not "")
      for (const badCmd of [
        "sh",
        "/bin/bash",
        "my-acp;id",
        "../evil",
        "/usr/bin/../bin/acp",
        "my-acp --flag",
        "/usr/bin/acp\n",
        "\uFEFF/usr/bin/acp",
        "/usr/bin/a\x00cp",
      ]) {
        cmdInp.value = badCmd;
        cmdInp.dispatchEvent({ type: "change" });
        await flushMicrotasks();
        expect(cmdInp.value).toBe("/usr/local/bin/my-acp");
        expect(cmdInp.title.length).toBeGreaterThan(0);
        expect(cmdInp.title).not.toMatch(/[\x00-\x1f\x7f\uFEFF]/);
      }

      // Verify leading/trailing control chars were NOT stripped by .trim() before hitting backend
      const ctrlCall = h.invokes.find(
        (c) => c.method === "config.update" && c.params?.agent_acp_custom_command === "/usr/bin/acp\n"
      );
      expect(ctrlCall).toBeDefined();

      // 4) Overlapping rapid edits: edit 1 slow-rejects AFTER edit 2 fast-resolves -> no clobber
      cmdInp.value = "slow-reject";
      cmdInp.dispatchEvent({ type: "change" });
      cmdInp.value = "/usr/local/bin/second-acp";
      cmdInp.dispatchEvent({ type: "change" });
      await flushMicrotasks();
      expect(cmdInp.value).toBe("/usr/local/bin/second-acp");
      expect(cmdInp.title).toBe("");
      deferredReject!(new Error("stale failure"));
      await flushMicrotasks();
      expect(cmdInp.value).toBe("/usr/local/bin/second-acp");
      expect(cmdInp.title).toBe("");

      // 5) Clearing custom command back to "" succeeds cleanly
      cmdInp.value = "";
      cmdInp.dispatchEvent({ type: "change" });
      await flushMicrotasks();
      expect(cmdInp.value).toBe("");
      expect(cmdInp.title).toBe("");

      // 6) Custom args valid save + rejection matrix + revert to last saved
      argsInp.value = '--acp --profile "dev"';
      argsInp.dispatchEvent({ type: "change" });
      await flushMicrotasks();
      expect(argsInp.value).toBe('--acp --profile "dev"');
      expect(argsInp.title).toBe("");

      for (const badArgs of ['"--unterminated', "--trailing\\", "\t--acp", "--bad\x01arg", "--nul\x00arg"]) {
        argsInp.value = badArgs;
        argsInp.dispatchEvent({ type: "change" });
        await flushMicrotasks();
        expect(argsInp.value).toBe('--acp --profile "dev"');
        expect(argsInp.title.length).toBeGreaterThan(0);
        expect(argsInp.title).not.toMatch(/[\x00-\x1f\x7f\uFEFF]/);
      }
      expect(
        h.invokes.some((c) => c.method === "config.update" && c.params?.agent_acp_custom_args === "\t--acp")
      ).toBe(true);

      // 7) Confirm agent_api_key_command was never included in any config.update IPC call
      expect(h.invokes.some((c) => c.method === "config.update" && c.params && "agent_api_key_command" in c.params)).toBe(
        false
      );

      // 8) hashchange switching to #general and back to #agent remains hardened
      h.win.location.hash = "#general";
      h.win.dispatchEvent({ type: "hashchange" });
      h.win.location.hash = "#agent";
      h.win.dispatchEvent({ type: "hashchange" });
      await flushMicrotasks();
      assertDomHardened(h);
    } finally {
      unmount();
      h.cleanup();
    }
  });

  test("12. agent.ts: permission-prompt validation, single-use/replay suppression, Stop/done/EOF/session clearing & XSS", async () => {
    const h = createTestHarness("agent");
    const makeSnap = (overrides: Record<string, any> = {}) => ({
      harnesses: [
        {
          id: "h1",
          name: "Harness One",
          registry_id: "r1",
          installed: true,
          transport: "native",
          command_display: "h1-acp",
          source_path: "/usr/bin/h1-acp",
          auth_hint: "",
        },
        {
          id: "h2",
          name: "Harness Two",
          registry_id: "r2",
          installed: true,
          transport: "native",
          command_display: "h2-acp",
          source_path: "/usr/bin/h2-acp",
          auth_hint: "",
        },
      ],
      session: {
        harness_id: "h1",
        harness_name: "Harness One",
        status: "ready",
        error: "",
        auth_hint: "",
        agent_name: "Agent One",
        agent_version: "1.0",
        session_id: "sess-1",
        model_config_id: "m",
        current_model: "m1",
        models: [{ value: "m1", name: "Model 1", description: "", group: "" }],
        effort_config_id: "e",
        effort_label: "Effort",
        current_effort: "high",
        efforts: [{ value: "high", name: "High", description: "", group: "" }],
        busy: false,
        ...overrides,
      },
    });

    let failNextPrompt = false;
    h.setInvokeHandler((method) => {
      if (method === "app.bootstrap") return makeBaseBoot({ acp: makeSnap() });
      if (method === "agent.readPage") return { url: "https://example.com", title: "Ex", text: "Hello" };
      if (method === "agent.acp.prompt" && failNextPrompt) {
        failNextPrompt = false;
        return Promise.reject(new Error("prompt failed"));
      }
      return null;
    });

    const unmount = mountAgent();
    try {
      await flushMicrotasks();
      const promptEl = h.doc.getElementById("prompt")! as any;
      const sendBtn = h.doc.getElementById("btn-send")! as any;
      const newBtn = h.doc.getElementById("btn-new")! as any;

      const startTurn = async (text: string): Promise<string> => {
        const before = h.invokes.filter((c) => c.method === "agent.acp.prompt").length;
        promptEl.value = text;
        sendBtn.dispatchEvent({ type: "click" });
        await flushMicrotasks();
        const prompts = h.invokes.filter((c) => c.method === "agent.acp.prompt");
        expect(prompts.length).toBe(before + 1);
        return prompts[prompts.length - 1].params!.reqId;
      };
      const permCalls = () => h.invokes.filter((c) => c.method === "agent.acp.respondPermission");

      // 1) Permission event ignored when no activeReqId
      h.emit("agent.permission", {
        reqId: "req-1",
        permission: {
          requestId: "p-no-active",
          title: "Should Ignore",
          options: [{ optionId: "allow", name: "Allow", kind: "allow_once" }],
        },
      });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);

      // 2) Malformed permission rejection matrix during active prompt
      let reqId = await startTurn("Turn 1");
      const malformedPayloads: any[] = [
        null,
        { reqId: "wrong-req", permission: { requestId: "p-wrong", options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: null },
        { reqId, permission: { requestId: 123, options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: { requestId: "", options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: { requestId: "a".repeat(129), options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: { requestId: "bad id", options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: { requestId: "bad\nid", options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: { requestId: "bad/id", options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: { requestId: "bad\\id", options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: { requestId: "bad..id", options: [{ optionId: "o1", name: "Ok" }] } },
        { reqId, permission: { requestId: "p-no-opts", options: [] } },
        {
          reqId,
          permission: {
            requestId: "p-bad-opts",
            options: [
              { optionId: "", name: "Empty" },
              { optionId: 42, name: "Numeric" },
              { optionId: "bad/opt", name: "Slash" },
              { optionId: "bad opt", name: "Space" },
            ],
          },
        },
      ];
      for (const bad of malformedPayloads) {
        h.emit("agent.permission", bad);
      }
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);

      // 3) Valid permission with XSS, duplicate optionId (first-wins), and > 32 options capped at 32
      const manyOpts = [
        { optionId: "opt-allow", name: `Allow ${XSS}`, kind: `allow ${XSS}` },
        { optionId: "opt-allow", name: "SPOOFED DUPLICATE LABEL", kind: "deny" },
        { optionId: "", name: "Invalid empty" },
      ];
      for (let i = 0; i < 40; i++) {
        manyOpts.push({ optionId: `extra-${i}`, name: `Extra ${i}`, kind: "allow" });
      }
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-1",
          title: `Approve ${XSS}`,
          detail: `Detail ${XSS}`,
          options: manyOpts,
        },
      });
      assertDomHardened(h);
      const card1 = h.doc.querySelector(".perm-card")!;
      expect(card1).toBeTruthy();
      const btns1 = card1.querySelectorAll(".perm-btn");
      // 32 valid unique options + 1 Cancel button = 33
      expect(btns1.length).toBe(33);
      expect(btns1[0].textContent).toBe(`Allow ${XSS}`);

      // Duplicate PENDING requestId does not overwrite labels in place
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-1",
          title: "OVERWRITTEN TITLE",
          options: [{ optionId: "opt-allow", name: "OVERWRITTEN BTN", kind: "allow" }],
        },
      });
      expect(h.doc.querySelector(".perm-card")!.querySelector(".perm-title")!.textContent).toBe(`Approve ${XSS}`);
      expect(h.doc.querySelector(".perm-card")!.querySelectorAll(".perm-btn")[0].textContent).toBe(`Allow ${XSS}`);

      // Single-use: click Allow twice + click retained Cancel button -> only 1 IPC sent!
      const allowBtn = btns1[0];
      const cancelBtn = btns1[btns1.length - 1];
      allowBtn.dispatchEvent({ type: "click" });
      allowBtn.dispatchEvent({ type: "click" });
      cancelBtn.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(permCalls().length).toBe(1);
      expect(permCalls()[0].params).toEqual({
        requestId: "perm-1",
        optionId: "opt-allow",
        cancelled: false,
      });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);

      // Replay of resolved requestId suppressed in same turn AND across next turn in same session
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-1",
          title: "Replayed",
          options: [{ optionId: "opt-allow", name: "Allow", kind: "allow" }],
        },
      });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);

      // Cancel button sends cancelled:true once and suppresses replay
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-cancel",
          title: "Cancel me",
          options: [{ optionId: "o1", name: "Allow", kind: "allow" }],
        },
      });
      const cancelBtns = h.doc.querySelector(".perm-card")!.querySelectorAll(".perm-btn");
      cancelBtns[1].dispatchEvent({ type: "click" });
      cancelBtns[0].dispatchEvent({ type: "click" });
      cancelBtns[1].dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(permCalls().length).toBe(2);
      expect(permCalls()[1].params).toEqual({
        requestId: "perm-cancel",
        optionId: "",
        cancelled: true,
      });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);

      // agent.done (ok: true) clears pending permission & neuters retained buttons
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-done-ok",
          title: "Pending at done",
          options: [{ optionId: "o1", name: "Allow", kind: "allow" }],
        },
      });
      const staleDoneBtn = h.doc.querySelector(".perm-card")!.querySelectorAll(".perm-btn")[0];
      h.emit("agent.done", { reqId, ok: true });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);
      staleDoneBtn.dispatchEvent({ type: "click" });
      expect(permCalls().length).toBe(2);

      // Cross-turn replay of perm-1 in same session still suppressed!
      reqId = await startTurn("Turn 2");
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-1",
          title: "Cross-turn replay",
          options: [{ optionId: "opt-allow", name: "Allow", kind: "allow" }],
        },
      });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);

      // Stop button immediately clears pending perm, neuters retained btn, AND blocks late queued perm before agent.done
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-stop",
          title: "Pending at stop",
          options: [{ optionId: "o1", name: "Allow", kind: "allow" }],
        },
      });
      const staleStopBtn = h.doc.querySelector(".perm-card")!.querySelectorAll(".perm-btn")[0];
      sendBtn.dispatchEvent({ type: "click" });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);
      staleStopBtn.dispatchEvent({ type: "click" });
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-late-after-stop",
          title: "Late race",
          options: [{ optionId: "o1", name: "Allow", kind: "allow" }],
        },
      });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);
      expect(permCalls().length).toBe(2);
      h.emit("agent.done", { reqId, ok: true });

      // agent.done (ok: false) with non-empty assistant content sweeps prior message's pending permission
      reqId = await startTurn("Turn 3");
      h.emit("agent.delta", { reqId, delta: "Partial answer" });
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-done-err",
          title: "Pending before error",
          options: [{ optionId: "o1", name: "Allow", kind: "allow" }],
        },
      });
      const staleErrBtn = h.doc.querySelector(".perm-card")!.querySelectorAll(".perm-btn")[0];
      h.emit("agent.done", { reqId, ok: false, error: "stream failed" });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);
      staleErrBtn.dispatchEvent({ type: "click" });
      expect(permCalls().length).toBe(2);

      // ACP EOF / error state clears stale permission & neuters retained buttons
      reqId = await startTurn("Turn 4");
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-eof",
          title: "Pending at EOF",
          options: [{ optionId: "o1", name: "Allow", kind: "allow" }],
        },
      });
      const staleEofBtn = h.doc.querySelector(".perm-card")!.querySelectorAll(".perm-btn")[0];
      h.emit("agent.acp.state", makeSnap({ status: "error", error: "EOF" }));
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);
      staleEofBtn.dispatchEvent({ type: "click" });
      expect(permCalls().length).toBe(2);

      // Restore ready & verify New Session clears pending perm, neuters retained btn, and resets replay set
      h.emit("agent.acp.state", makeSnap({ status: "ready", session_id: "sess-1" }));
      reqId = await startTurn("Turn 5");
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-new-sess",
          title: "Pending at new session",
          options: [{ optionId: "o1", name: "Allow", kind: "allow" }],
        },
      });
      const staleNewSessBtn = h.doc.querySelector(".perm-card")!.querySelectorAll(".perm-btn")[0];
      newBtn.dispatchEvent({ type: "click" });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);
      staleNewSessBtn.dispatchEvent({ type: "click" });
      expect(permCalls().length).toBe(2);

      // Remote session rotation via agent.acp.state clears pending perm and allows fresh IDs in new session
      h.emit("agent.acp.state", makeSnap({ status: "ready", session_id: "sess-2" }));
      reqId = await startTurn("Turn 6");
      h.emit("agent.permission", {
        reqId,
        permission: {
          requestId: "perm-1",  // Allowed again in brand-new session sess-2
          title: "Fresh session perm",
          options: [{ optionId: "o1", name: "Allow", kind: "allow" }],
        },
      });
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(1);
      const staleRotBtn = h.doc.querySelector(".perm-card")!.querySelectorAll(".perm-btn")[0];
      h.emit("agent.acp.state", makeSnap({ status: "ready", harness_id: "h2", harness_name: "Harness Two", session_id: "sess-3" }));
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);
      staleRotBtn.dispatchEvent({ type: "click" });
      expect(permCalls().length).toBe(2);

      // Prompt rejection clears state cleanly
      failNextPrompt = true;
      promptEl.value = "Will reject";
      sendBtn.dispatchEvent({ type: "click" });
      await flushMicrotasks();
      expect(h.doc.querySelectorAll(".perm-card").length).toBe(0);

      assertDomHardened(h);
    } finally {
      unmount();
      h.cleanup();
    }
  });
});
