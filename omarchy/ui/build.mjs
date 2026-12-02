#!/usr/bin/env bun
import { mkdirSync, copyFileSync, existsSync, rmSync } from "node:fs";
import { join, dirname } from "node:path";

const uiDir = dirname(import.meta.path);
const distDir = join(uiDir, "dist");

rmSync(distDir, { recursive: true, force: true });
mkdirSync(distDir, { recursive: true });

const pages = [
  "sidebar",
  "edge",
  "palette",
  "peek",
  "find",
  "agent",
  "newtab",
  "library",
  "settings",
  "profiles",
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
