import { describe, expect, test } from "bun:test";
import { mkdtempSync, readdirSync, readFileSync, rmSync, statSync } from "node:fs";
import { tmpdir } from "node:os";
import { dirname, join } from "node:path";

const UI_DIR = dirname(dirname(import.meta.path));
const BUILD_MJS = join(UI_DIR, "build.mjs");

const PAGES = [
  "sidebar",
  "palette",
  "peek",
  "find",
  "agent",
  "newtab",
  "library",
  "settings",
  "profiles",
  "permission",
] as const;

const PAGES_WITH_CSS = [
  "sidebar",
  "palette",
  "peek",
  "agent",
  "newtab",
  "library",
  "settings",
  "profiles",
  "permission",
] as const;

const EXPECTED_DIST_FILES = [
  "tokens.css",
  ...PAGES.map((p) => `${p}.html`),
  ...PAGES_WITH_CSS.map((p) => `${p}.css`),
  ...PAGES.map((p) => `${p}.js`),
].sort();

const INLINE_EVENT_ATTR_RE =
  /\bon(?:error|load|click|dblclick|mousedown|mouseup|mouseover|mouseout|focus|blur|input|change|submit|keydown|keyup)\s*=\s*["']/i;
const DANGEROUS_EXEC_SINK_RE = /\b(?:eval|document\.write|insertAdjacentHTML)\s*\(|\bnew\s+Function\s*\(|\.\s*outerHTML\s*=/;
const PAGE_INNER_HTML_WRITE_RE = /\.\s*innerHTML\s*[+]?=/;

describe("WebUI bundle build & static sink regression guard", () => {
  test("build.mjs compiles all 10 pages into exact 30 isolated artifacts with zero test leakage or sink regressions", () => {
    const tmpBase = process.env.TMPDIR || tmpdir();
    const scratch = mkdtempSync(join(tmpBase, "qi-ui-bundle-test-"));
    const outDir = join(scratch, "dist");
    const bunHome = join(scratch, "bun-home");
    const bunCache = join(scratch, "bun-cache");

    try {
      const proc = Bun.spawnSync({
        cmd: [process.execPath, "run", BUILD_MJS, "--outdir", outDir],
        env: {
          PATH: process.env.PATH || "/usr/bin:/bin",
          HOME: bunHome,
          XDG_CONFIG_HOME: join(bunHome, ".config"),
          XDG_CACHE_HOME: bunCache,
          XDG_DATA_HOME: join(bunHome, ".local", "share"),
          XDG_STATE_HOME: join(bunHome, ".local", "state"),
          TMPDIR: scratch,
          BUN_DO_NOT_TRACK: "1",
        },
        stdout: "pipe",
        stderr: "pipe",
      });

      if (proc.exitCode !== 0) {
        throw new Error(
          `build.mjs failed (exit ${proc.exitCode}):\n${proc.stderr.toString()}\n${proc.stdout.toString()}`
        );
      }

      const actualFiles = readdirSync(outDir).sort();
      expect(actualFiles).toEqual(EXPECTED_DIST_FILES);
      expect(actualFiles.length).toBe(30);

      // Verify zero test files leaked into dist
      for (const f of actualFiles) {
        expect(f.toLowerCase()).not.toContain("test");
        expect(f.toLowerCase()).not.toContain("dom_stub");
        const st = statSync(join(outDir, f));
        expect(st.isFile()).toBe(true);
        expect(st.size).toBeGreaterThan(0);
      }

      const transpiler = new Bun.Transpiler({ loader: "js" });

      // Validate all 10 compiled JS bundles
      for (const page of PAGES) {
        const jsPath = join(outDir, `${page}.js`);
        const code = readFileSync(jsPath, "utf8");
        const scan = transpiler.scan(code);
        expect(scan.imports.length).toBe(0);
        expect(INLINE_EVENT_ATTR_RE.test(code)).toBe(false);
        expect(DANGEROUS_EXEC_SINK_RE.test(code)).toBe(false);
        expect(PAGE_INNER_HTML_WRITE_RE.test(code)).toBe(false);
        expect(code).not.toContain("Ctrl+");
      }

      // Validate all 10 compiled HTML files have strict CSP and zero inline scripts/handlers
      for (const page of PAGES) {
        const html = readFileSync(join(outDir, `${page}.html`), "utf8");
        expect(html).not.toContain("Ctrl+");
        const cspMatch = /<meta\s+http-equiv="Content-Security-Policy"\s+content="([^"]+)"\s*\/?>/i.exec(html);
        expect(cspMatch).not.toBeNull();
        const csp = cspMatch![1];
        expect(csp).toContain("default-src 'none'");
        expect(csp).toContain("script-src 'self'");
        expect(csp).not.toMatch(/script-src[^;]*(?:unsafe-inline|unsafe-eval)/i);
        expect(csp).toContain("qi://favicon");
        expect(csp).toContain("qi://ext-icon");
        expect(csp).toContain("qi://avatar");
        expect(csp).toContain("connect-src 'none'");
        expect(csp).toContain("object-src 'none'");
        expect(INLINE_EVENT_ATTR_RE.test(html)).toBe(false);
        expect(/\bon[a-z]+\s*=/i.test(html)).toBe(false);
        expect(/\b(?:javascript|vbscript):/i.test(html)).toBe(false);
        // Only external module script tag allowed (no inline <script> body)
        const scriptTags = html.match(/<script\b[^>]*>[\s\S]*?<\/script>/gi) || [];
        expect(scriptTags.length).toBe(1);
        expect(scriptTags[0]).toBe(`<script type="module" src="${page}.js"></script>`);
      }

      // Static source scan across all 9 page .ts files + shared/*.ts (excluding omarchy/ui/tests/)
      const sourceFiles = [
        ...PAGES.map((p) => join(UI_DIR, p, `${p}.ts`)),
        join(UI_DIR, "shared", "bridge.ts"),
        join(UI_DIR, "shared", "dom.ts"),
        join(UI_DIR, "shared", "icons.ts"),
        join(UI_DIR, "shared", "sanitize.ts"),
      ];
      for (const srcFile of sourceFiles) {
        const src = readFileSync(srcFile, "utf8");
        expect(INLINE_EVENT_ATTR_RE.test(src)).toBe(false);
        expect(DANGEROUS_EXEC_SINK_RE.test(src)).toBe(false);
        expect(PAGE_INNER_HTML_WRITE_RE.test(src)).toBe(false);
      }
    } finally {
      rmSync(scratch, { recursive: true, force: true });
    }
  });
});
