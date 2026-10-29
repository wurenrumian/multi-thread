#!/usr/bin/env node
/**
 * 轻量链接检查：扫描 docs 下的 Markdown，确认站内链接有对应文件。
 * 用法：node scripts/check-links.mjs
 */
import { readdir, readFile } from "node:fs/promises";
import { existsSync } from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), "..");
const docs = path.join(root, "docs");

async function walk(dir) {
  const entries = await readdir(dir, { withFileTypes: true });
  const files = [];
  for (const entry of entries) {
    if (entry.name === ".vitepress" || entry.name === "node_modules") continue;
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) files.push(...(await walk(full)));
    else if (entry.name.endsWith(".md")) files.push(full);
  }
  return files;
}

function resolveTarget(fromFile, link) {
  const clean = link.split("#")[0].split("?")[0];
  if (!clean) return null;
  if (/^(https?:|mailto:|tel:|javascript:)/.test(clean)) return null;
  if (clean.startsWith("/")) {
    const p = path.join(docs, clean);
    return [p, `${p}.md`, path.join(p, "index.md"), `${p}.html`];
  }
  const base = path.dirname(fromFile);
  const p = path.resolve(base, clean);
  return [p, `${p}.md`, path.join(p, "index.md"), `${p}.html`];
}

const mdFiles = await walk(docs);
const missing = [];
const linkPattern = /\]\(([^)\s]+)\)/g;

for (const file of mdFiles) {
  const text = await readFile(file, "utf8");
  for (const match of text.matchAll(linkPattern)) {
    const link = match[1];
    if (link.startsWith("#")) continue;
    const candidates = resolveTarget(file, link);
    if (!candidates) continue;
    if (!candidates.some((c) => existsSync(c))) {
      missing.push({
        file: path.relative(root, file),
        link,
      });
    }
  }
}

if (missing.length === 0) {
  console.log(`OK: ${mdFiles.length} markdown files, no broken internal links.`);
  process.exit(0);
}

console.error(`Found ${missing.length} broken link(s):`);
for (const m of missing) {
  console.error(`  ${m.file} -> ${m.link}`);
}
process.exit(1);
