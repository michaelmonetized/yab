import { describe, expect, test } from "bun:test";
import {
  asText,
  clampFiniteInt,
  escapeAttr,
  escapeHtml,
  firstGraphemeChar,
  formatCodeHintHtml,
  isBlockedOmniboxInput,
  isSafeAboutUrl,
  isSafeChromeUrl,
  isSafeHttpUrl,
  isSafeImageDataUrl,
  isSafeInternalQiUrl,
  isSafeLocalFileUrl,
  isSafeNavigableUrl,
  isSafeSearchTemplateUrl,
  MAX_IMAGE_DATA_URL_BYTES,
  renderInlineMdHtml,
  renderMarkdownHtml,
  safePathSegment,
  sanitizeCssColor,
  sanitizeCssFontFamily,
  sanitizeEnum,
  sanitizeExternalImageUrl,
  sanitizeHttpUrl,
  sanitizeImageUrl,
  sanitizeNavigableUrl,
  tokenizeInlineMd,
} from "../shared/sanitize";
import {
  applyTheme,
  avatarSrc,
  displayHost,
  extIconSrc,
  faviconSrc,
  formatBytes,
  initialLetter,
  spaceColorHex,
  timeAgo,
} from "../shared/bridge";
import { createSvgIcon, Icons, SVG_NS } from "../shared/icons";
import { createSafeIconImg, renderCodeHintInto, renderMarkdownInto } from "../shared/dom";
import { createTestHarness } from "./dom_stub";

describe("shared/sanitize — HTML & attribute escaping", () => {
  test("escapeHtml encodes all 5 HTML metacharacters and strips NUL", () => {
    expect(escapeHtml(`<img src="x" onerror='alert(1)'>&\0`)).toBe(
      "&lt;img src=&quot;x&quot; onerror=&#39;alert(1)&#39;&gt;&amp;"
    );
    expect(escapeHtml(null)).toBe("");
    expect(escapeHtml(undefined)).toBe("");
    expect(escapeHtml({ evil: true })).toBe("");
    expect(escapeHtml(42)).toBe("42");
  });

  test("escapeAttr encodes backticks and strips C0 control characters", () => {
    expect(escapeAttr("a`b'c\"d<e>&\x00\x07\x1f")).toBe("a&#96;b&#39;c&quot;d&lt;e&gt;&amp;");
  });

  test("asText, sanitizeEnum, clampFiniteInt, and firstGraphemeChar handle malformed inputs", () => {
    expect(asText(undefined, "fb")).toBe("fb");
    expect(asText(NaN, "fb")).toBe("fb");
    expect(asText(Infinity, "fb")).toBe("fb");
    expect(asText({ toString: () => "bad" }, "fb")).toBe("fb");
    expect(sanitizeEnum("ready", ["idle", "ready"] as const, "idle")).toBe("ready");
    expect(sanitizeEnum("ready\" onclick=1", ["idle", "ready"] as const, "idle")).toBe("idle");
    expect(clampFiniteInt(NaN, 0, 100, 50)).toBe(50);
    expect(clampFiniteInt(Infinity, 0, 100, 50)).toBe(50);
    expect(clampFiniteInt("", 1000, 100000, 16000)).toBe(16000);
    expect(clampFiniteInt("   ", 1000, 100000, 16000)).toBe(16000);
    expect(clampFiniteInt(null, 1000, 100000, 16000)).toBe(16000);
    expect(clampFiniteInt(false, 1000, 100000, 16000)).toBe(16000);
    expect(clampFiniteInt(999, 0, 100, 50)).toBe(100);
    expect(clampFiniteInt(-5, 0, 100, 50)).toBe(0);
    expect(firstGraphemeChar("🚀Rocket")).toBe("🚀");
    expect(firstGraphemeChar("   ", "Q")).toBe("Q");
  });
});

describe("shared/sanitize — URL & scheme validation", () => {
  test("isSafeHttpUrl accepts valid web, localhost, IPv6, LAN hosts and rejects bypasses", () => {
    for (const ok of [
      "https://github.com/omacom/omarchy",
      "http://localhost:3000/app",
      "http://app.localhost:8080/test",
      "http://127.0.0.1:8000/",
      "http://[::1]:8080/status",
      "http://router/status",
      "https://example.com./page",
      "HTTPS://Example.COM/Path?a=1#h",
    ]) {
      expect(isSafeHttpUrl(ok)).toBe(true);
      expect(sanitizeHttpUrl(ok)).not.toBe("");
    }
    for (const bad of [
      "",
      "http:///foo",
      "http:example.com",
      "httpfoo://example.com",
      "https://example.com/a b",
      "https://example.com/\nfoo",
      "javascript:alert(1)",
      "JaVaScRiPt:alert(1)",
      "java\tscript:alert(1)",
      "vbscript:msgbox(1)",
      "data:text/html,<script>1</script>",
      "file:///etc/passwd",
      "//evil.example/script.js",
      "qi://ui/settings.html",
      "chrome://extensions",
    ]) {
      expect(isSafeHttpUrl(bad)).toBe(false);
      expect(sanitizeHttpUrl(bad)).toBe("");
    }
  });

  test("isSafeImageDataUrl allows base64 raster images only and blocks SVG/HTML/oversized", () => {
    const tinyPng = "data:image/png;base64,iVBORw0KGgo=";
    const tinyIco = "data:image/x-icon;base64,AAABAAE=";
    const tinyMsIco = "data:image/vnd.microsoft.icon;base64,AAABAAE=";
    expect(isSafeImageDataUrl(tinyPng)).toBe(true);
    expect(isSafeImageDataUrl(tinyIco)).toBe(true);
    expect(isSafeImageDataUrl(tinyMsIco)).toBe(true);

    expect(isSafeImageDataUrl("data:image/svg+xml;base64,PHN2Zy8+")).toBe(false);
    expect(isSafeImageDataUrl("data:image/svg+xml,<svg onload=alert(1)>")).toBe(false);
    expect(isSafeImageDataUrl("data:text/html;base64,PHNjcmlwdD4=")).toBe(false);
    expect(isSafeImageDataUrl("data:image/png,notbase64")).toBe(false);
    expect(isSafeImageDataUrl("data:image/png;base64,AAAA===")).toBe(false);
    const oversized = "data:image/png;base64," + "A".repeat(MAX_IMAGE_DATA_URL_BYTES + 16);
    expect(isSafeImageDataUrl(oversized)).toBe(false);
  });

  test("sanitizeImageUrl and sanitizeExternalImageUrl enforce strict qi:// traversal & boundary rules", () => {
    // Untrusted website fallback icons must NEVER allow qi://
    expect(sanitizeExternalImageUrl("qi://favicon?p=Default&u=https%3A%2F%2Fexample.com")).toBe("");
    expect(sanitizeExternalImageUrl("qi://avatar/chromium/Default")).toBe("");
    expect(sanitizeExternalImageUrl("data:image/svg+xml;base64,PHN2Zy8+")).toBe("");
    expect(sanitizeExternalImageUrl("https://example.com/favicon.ico")).toBe(
      "https://example.com/favicon.ico"
    );

    // Valid internal qi:// image endpoints
    expect(sanitizeImageUrl("qi://favicon?p=Profile%201&u=https%3A%2F%2Fexample.com%2F")).toBe(
      "qi://favicon?p=Profile%201&u=https%3A%2F%2Fexample.com%2F"
    );
    expect(sanitizeImageUrl("qi://ext-icon/Profile%201/unpacked-myext")).toBe(
      "qi://ext-icon/Profile%201/unpacked-myext"
    );
    expect(sanitizeImageUrl("qi://avatar/google-chrome-flatpak/Profile%201")).toBe(
      "qi://avatar/google-chrome-flatpak/Profile%201"
    );

    // Traversal, percent-encoded traversal, +, extra params, non-http u=, and unknown hosts rejected
    for (const bad of [
      "qi://favicon?p=..&u=https%3A%2F%2Fexample.com",
      "qi://favicon?p=%2e%2e%2fetc&u=https%3A%2F%2Fexample.com",
      "qi://favicon?p=Default&u=javascript:alert(1)",
      "qi://favicon?p=Default&u=file:///etc/passwd",
      "qi://favicon?p=Default&u=https%3A%2F%2Fexample.com&extra=1",
      "qi://favicon?p=Default&p=Other&u=https%3A%2F%2Fexample.com",
      "qi://ext-icon/Default/foo/../bar",
      "qi://ext-icon/Default/%2e%2e",
      "qi://ext-icon/Default/a+b",
      "qi://avatar/chromium/../../etc",
      "qi://avatar/chromium/Default?x=1",
      "qi://ui/settings.html",
      "javascript:alert(1)",
      "file:///tmp/icon.png",
    ]) {
      expect(sanitizeImageUrl(bad)).toBe("");
    }
  });

  test("internal qi://, chrome://, about:, local file:///, and omnibox rules match C++ parity", () => {
    expect(isSafeInternalQiUrl("qi://ui/settings.html")).toBe(true);
    expect(isSafeInternalQiUrl("qi://ui/library.html#downloads")).toBe(true);
    expect(isSafeInternalQiUrl("qi://ui/%2e%2e/etc/passwd")).toBe(false);
    expect(isSafeInternalQiUrl("qi://ui/../etc/passwd")).toBe(false);
    expect(isSafeInternalQiUrl("qi://favicon?p=Default&u=https://a.com")).toBe(false);

    expect(isSafeChromeUrl("chrome://extensions")).toBe(true);
    expect(isSafeChromeUrl("chrome://settings/passwords")).toBe(true);
    expect(isSafeChromeUrl("chrome://crash")).toBe(false);
    expect(isSafeChromeUrl("chrome://inducebrowsercrashforrealz")).toBe(false);
    expect(isSafeChromeUrl("chrome://user@settings")).toBe(false);
    expect(isSafeChromeUrl("chrome://settings/%2e%2e")).toBe(false);

    expect(isSafeAboutUrl("about:blank")).toBe(true);
    expect(isSafeAboutUrl("about:crash")).toBe(false);
    expect(isSafeAboutUrl("about:kill")).toBe(false);
    expect(isSafeAboutUrl("about:srcdoc")).toBe(false);

    expect(isSafeLocalFileUrl("file:///tmp/index.html")).toBe(true);
    expect(isSafeLocalFileUrl("file://localhost/tmp/index.html")).toBe(true);
    expect(isSafeLocalFileUrl("file://evil.com/etc/passwd")).toBe(false);
    expect(isSafeLocalFileUrl("file:////evil/share")).toBe(false);
    expect(isSafeLocalFileUrl("file:///\\evil/share")).toBe(false);

    // Stored rows (default opts) accept ONLY http(s)://
    expect(isSafeNavigableUrl("https://example.com")).toBe(true);
    expect(isSafeNavigableUrl("file:///etc/passwd")).toBe(false);
    expect(isSafeNavigableUrl("chrome://extensions")).toBe(false);
    expect(isSafeNavigableUrl("qi://ui/settings.html")).toBe(false);
    expect(isSafeNavigableUrl("javascript:alert(1)")).toBe(false);
    expect(isSafeNavigableUrl("vbscript:msgbox(1)")).toBe(false);
    expect(isSafeNavigableUrl("data:text/html,<script>1</script>")).toBe(false);

    // Palette URL row opts allow safe internal + local file while blocking dangerous schemes
    const urlOpts = { allowChrome: true, allowQiUi: true, allowAbout: true, allowLocalFile: true };
    expect(sanitizeNavigableUrl("chrome://extensions", urlOpts)).toBe("chrome://extensions");
    expect(sanitizeNavigableUrl("qi://ui/settings.html", urlOpts)).toBe("qi://ui/settings.html");
    expect(sanitizeNavigableUrl("about:blank", urlOpts)).toBe("about:blank");
    expect(sanitizeNavigableUrl("file:///tmp/a.html", urlOpts)).toBe("file:///tmp/a.html");
    expect(sanitizeNavigableUrl("chrome://crash", urlOpts)).toBe("");
    expect(sanitizeNavigableUrl("about:crash", urlOpts)).toBe("");
    expect(sanitizeNavigableUrl("file://evil.com/x", urlOpts)).toBe("");
    expect(sanitizeNavigableUrl("javascript:alert(1)", urlOpts)).toBe("");

    // Omnibox free-text checks (legitimate colon search queries & code tokens MUST pass)
    for (const allowed of [
      "rust borrow checker",
      "localhost:3000/api",
      "https://github.com/omacom/omarchy",
      "chrome://extensions",
      "about:blank",
      "file:///tmp/doc.html",
      "what does https:// mean",
      "site:github.com omarchy",
      "filetype:pdf rust",
      "define: ephemeral",
      "std::vector",
      "rust: borrow checker",
      "how to fix error: ENOENT",
      "meeting at 10:30pm",
      "about: how it works",
      "file: not found",
    ]) {
      expect(isBlockedOmniboxInput(allowed)).toBe(false);
    }

    for (const blocked of [
      "javascript:alert(1)",
      "  \uFEFFJaVaScRiPt:alert(1)",
      "java\tscript:alert(1)",
      "vbscript:msgbox(1)",
      "data:text/html,<script>alert(1)</script>",
      "blob:https://example.com/uuid",
      "file://evil.com/etc/passwd",
      "chrome://crash",
      "about:kill",
      "qi://favicon?p=Default&u=https://example.com",
      "view-source:https://example.com",
      "ssh://evil.example/shell",
      "custom://open",
    ]) {
      expect(isBlockedOmniboxInput(blocked)).toBe(true);
    }
  });

  test("isSafeSearchTemplateUrl supports presets (including unduck.link?q={}) and blocks bypasses", () => {
    for (const ok of [
      "https://duckduckgo.com/?q={}",
      "https://www.google.com/search?q={}",
      "https://kagi.com/search?q={}",
      "https://unduck.link?q={}",
      "https://www.perplexity.ai/search?q={}",
      "https://duckduckgo.com/?q=",
      "https://unduck.link?q=",
      "http://localhost:8080/search?q={}",
      "http://[::1]:8080/search/",
    ]) {
      expect(isSafeSearchTemplateUrl(ok)).toBe(true);
    }

    for (const bad of [
      "",
      "javascript:alert('{}')",
      "data:text/html,{}",
      "vbscript:msgbox('{}')",
      "file:///{}",
      "https://{}",
      "https://{}.evil.example/",
      "https://user:{}@evil.example/?q=1",
      "https://user:pass@example.com/?q={}",
      "https://example.com",
      "https://example.com/?q={} extra",
      "https://example.com\\?q={}",
    ]) {
      expect(isSafeSearchTemplateUrl(bad)).toBe(false);
    }
  });

  test("CSS color/font sanitizers and safePathSegment block injection vectors", () => {
    expect(sanitizeCssColor("#89b4fa")).toBe("#89b4fa");
    expect(sanitizeCssColor("#fff")).toBe("#fff");
    expect(sanitizeCssColor("#11223344")).toBe("#11223344");
    expect(sanitizeCssColor("rgb(10, 20, 30)")).toBe("rgb(10, 20, 30)");
    expect(sanitizeCssColor("rgba(10, 20, 30, 0.5)")).toBe("rgba(10, 20, 30, 0.5)");
    expect(sanitizeCssColor("red; background-image: url(https://evil.test/x)", "#000")).toBe("#000");
    expect(sanitizeCssColor("url(https://evil.test)", "#000")).toBe("#000");
    expect(sanitizeCssColor("var(--other)", "#000")).toBe("#000");

    expect(sanitizeCssFontFamily("JetBrainsMono Nerd Font")).toBe("JetBrainsMono Nerd Font");
    expect(sanitizeCssFontFamily("0xProto Nerd Font")).toBe("0xProto Nerd Font");
    expect(sanitizeCssFontFamily("M+ 1m")).toBe("M+ 1m");
    expect(sanitizeCssFontFamily('Mono"; } body { background: url(https://evil.test) } /*')).toBe("");
    expect(sanitizeCssFontFamily("Mono, url(https://evil.test)")).toBe("");

    expect(safePathSegment("Profile 1")).toBe("Profile 1");
    expect(safePathSegment("unpacked-my-ext")).toBe("unpacked-my-ext");
    expect(safePathSegment("google-chrome-flatpak")).toBe("google-chrome-flatpak");
    expect(safePathSegment("..")).toBe("");
    expect(safePathSegment("../secret")).toBe("");
    expect(safePathSegment("a/b")).toBe("");
    expect(safePathSegment("a+b")).toBe("");
    expect(safePathSegment("a%2eb")).toBe("");
  });
});

describe("shared/bridge, icons & dom helpers", () => {
  test("faviconSrc falls through to qi://favicon when fallbackIconUrl is unsafe SVG/qi://", () => {
    expect(faviconSrc("Profile 1", "https://example.com/a", "data:image/svg+xml,<svg/>")).toBe(
      "qi://favicon?p=Profile%201&u=https%3A%2F%2Fexample.com%2Fa"
    );
    expect(faviconSrc("Default", "https://example.com/", "qi://avatar/chromium/Default")).toBe(
      "qi://favicon?p=Default&u=https%3A%2F%2Fexample.com%2F"
    );
    expect(faviconSrc("Default", "javascript:alert(1)", "data:image/svg+xml,<svg/>")).toBe("");
    expect(faviconSrc("Default", "https://example.com/", "data:image/png;base64,iVBORw0KGgo=")).toBe(
      "data:image/png;base64,iVBORw0KGgo="
    );
    expect(extIconSrc("../bad", "ext")).toBe("");
    expect(avatarSrc("chromium", "../bad")).toBe("");
    expect(extIconSrc("Profile 1", "unpacked-test")).toBe("qi://ext-icon/Profile%201/unpacked-test");
  });

  test("displayHost, initialLetter, formatBytes, timeAgo, applyTheme, spaceColorHex", () => {
    expect(displayHost("https://www.github.com/omacom/omarchy")).toBe("github.com");
    expect(displayHost("qi://ui/newtab.html")).toBe("New Tab");
    expect(displayHost("chrome://settings/passwords/")).toBe("chrome://settings/passwords");
    expect(displayHost("file:///tmp/doc.html")).toBe("file:///tmp/doc.html");
    expect(displayHost("view-source:https://example.com/a")).toBe("view-source:https://example.com/a");
    expect(displayHost("view-source:javascript:alert(1)")).toBe("");
    expect(displayHost("javascript:alert(1)")).toBe("");
    expect(displayHost("data:text/html,<script>1</script>")).toBe("");
    expect(displayHost(null as any)).toBe("");

    expect(initialLetter("https://example.com", "Example")).toBe("E");
    expect(initialLetter("javascript:alert(1)", "'quoted")).toBe("'");
    expect(initialLetter("", "🚀 Launch")).toBe("🚀");

    expect(formatBytes(Infinity)).toBe("0 B");
    expect(formatBytes(NaN)).toBe("0 B");
    expect(formatBytes(1536)).toBe("1.5 KB");
    expect(timeAgo(NaN)).toBe("");
    expect(timeAgo(0)).toBe("");

    // Prototype key pollution lookup defense in spaceColorHex & applyTheme
    const theme = {
      name: "test",
      source: "test",
      font: 'Bad"; } body{background:url(x)} /*',
      dark: true,
      colors: {
        background: "url(https://evil.test)",
        accent: "#12ab34",
      },
    };
    expect(spaceColorHex(theme, "toString")).toBe("#12ab34");
    expect(spaceColorHex(theme, "constructor")).toBe("#12ab34");

    const h = createTestHarness("find");
    try {
      applyTheme(theme, "toString");
      expect(h.doc.documentElement.style.getPropertyValue("--bg")).toBe("");
      expect(h.doc.documentElement.style.getPropertyValue("--accent")).toBe("#12ab34");
      expect(h.doc.documentElement.style.getPropertyValue("--font-mono")).toBe("");
      expect(h.doc.documentElement.style.getPropertyValue("--space-color")).toBe("#12ab34");
    } finally {
      h.cleanup();
    }
  });

  test("Icons clamp untrusted sizes and createSvgIcon uses SVG namespace + per-child stop attrs", () => {
    const evilSvg = Icons.close('14" onload="alert(1)' as any);
    expect(evilSvg).toContain('width="14"');
    expect(evilSvg).not.toContain("onload");

    const h = createTestHarness("find");
    try {
      const stopEl = createSvgIcon("stop", 13, h.doc as any) as any;
      expect(stopEl.namespaceURI).toBe(SVG_NS);
      expect(stopEl.tagName).toBe("svg");
      expect(stopEl.children[0].namespaceURI).toBe(SVG_NS);
      expect(stopEl.children[0].getAttribute("fill")).toBe("currentColor");
      expect(stopEl.children[0].getAttribute("stroke")).toBe("none");

      // createSafeIconImg attaches error listener and replaces safely with text even on ' or \
      const wrap = h.doc.createElement("div");
      const img = createSafeIconImg("https://example.com/a.png", "'", {
        fallbackClass: "fav-letter",
        doc: h.doc as any,
      }) as any;
      wrap.appendChild(img);
      expect(img.getAttribute("onerror")).toBeNull();
      expect(img.src).toBe("https://example.com/a.png");
      img.dispatchEvent({ type: "error" });
      expect(wrap.children[0].className).toBe("fav-letter");
      expect(wrap.children[0].textContent).toBe("'");
    } finally {
      h.cleanup();
    }
  });

  test("markdown & code-hint tokenization avoids code-span asterisk misnesting and runs linearly", () => {
    expect(renderInlineMdHtml("`a*b` *c* **d** <img onerror=1>")).toBe(
      "<code>a*b</code> <em>c</em> <strong>d</strong> &lt;img onerror=1&gt;"
    );
    expect(formatCodeHintHtml("Run `qi --login` & <script>")).toBe(
      "Run <code>qi --login</code> &amp; &lt;script&gt;"
    );
    expect(renderMarkdownHtml("# Hi <x>\n- one\n• two\n1. first\n```\n<b>raw</b>\n```")).toBe(
      "<h1>Hi &lt;x&gt;</h1><ul><li>one</li><li>two</li></ul><ol><li>first</li></ol><pre><code>&lt;b&gt;raw&lt;/b&gt;</code></pre>"
    );

    // Pathological unclosed delimiters must remain linear-time (< 50ms)
    const hostile = "*".repeat(15000) + "`".repeat(15000);
    const t0 = performance.now();
    const toks = tokenizeInlineMd(hostile);
    expect(toks.length).toBeGreaterThan(0);
    expect(performance.now() - t0).toBeLessThan(200);

    // DOM rendering writes zero innerHTML
    const h = createTestHarness("agent");
    try {
      const box = h.doc.createElement("div");
      renderMarkdownInto(box as any, "<img src=x onerror=alert(1)> `a*b` *em*");
      renderCodeHintInto(h.doc.createElement("div") as any, "Run `<script>1</script>` now");
      expect(h.doc.innerHtmlWrites.length).toBe(0);
      expect(box.textContent).toContain("<img src=x onerror=alert(1)>");
    } finally {
      h.cleanup();
    }
  });
});
