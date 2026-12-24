#!/usr/bin/env bun
import { mkdirSync, copyFileSync, existsSync, rmSync } from "node:fs";
import { join, dirname, resolve } from "node:path";

const uiDir = dirname(import.meta.path);

function parseOutDir(argv) {
  let outDir = join(uiDir, "dist");
  for (let i = 0; i < argv.length; i++) {
    const arg = argv[i];
    if (arg === "--outdir") {
      const next = argv[i + 1];
      if (!next || next.startsWith("-")) {
        console.error("qi-ui: --outdir requires a non-empty directory path");
        process.exit(2);
      }
      outDir = resolve(next);
      i++;
    } else if (arg.startsWith("--outdir=")) {
      const val = arg.slice("--outdir=".length);
      if (!val) {
        console.error("qi-ui: --outdir requires a non-empty directory path");
        process.exit(2);
      }
      outDir = resolve(val);
    } else {
      console.error(`qi-ui: unknown argument: ${arg}`);
      process.exit(2);
    }
  }
  const normalized = resolve(outDir);
  if (!normalized || normalized === "/" || normalized === resolve(uiDir)) {
    console.error(`qi-ui: refusing unsafe --outdir target: ${normalized}`);
    process.exit(2);
  }
  return normalized;
}

const distDir = parseOutDir(process.argv.slice(2));

rmSync(distDir, { recursive: true, force: true });
mkdirSync(distDir, { recursive: true });

const pages = [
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
];

// Copy shared tokens CSS
const sharedCss = join(uiDir, "shared", "tokens.css");
if (existsSync(sharedCss)) {
  copyFileSync(sharedCss, join(distDir, "tokens.css"));
}

const entrypoints = [];
for (const page of pages) {
  const dir = join(uiDir, page);
  const html = join(dir, `${page}.html`);
  const css = join(dir, `${page}.css`);
  const ts = join(dir, `${page}.ts`);
  if (existsSync(html)) copyFileSync(html, join(distDir, `${page}.html`));
  if (existsSync(css)) copyFileSync(css, join(distDir, `${page}.css`));
  if (existsSync(ts)) entrypoints.push(ts);
}

if (entrypoints.length > 0) {
  const res = await Bun.build({
    entrypoints,
    outdir: distDir,
    target: "browser",
    format: "esm",
    minify: false,
    naming: "[name].js",
  });
  if (!res.success) {
    for (const log of res.logs) console.error(log);
    process.exit(1);
  }
}

console.log(`qi-ui: bundled ${entrypoints.length} pages into ${distDir}`);
