/**
 * Bump project version across package, CMake and README files (and src-tauri while it exists).
 * Inputs: argv version (`0.2.12`) or `patch`|`minor`|`major`.
 * Outputs: rewritten version fields; prints old -> new.
 */
import fs from "node:fs";
import path from "node:path";
import { fileURLToPath } from "node:url";

const root = path.dirname(path.dirname(fileURLToPath(import.meta.url)));
const arg = process.argv[2];
if (!arg) {
  console.error("usage: npm run version:bump -- <version|patch|minor|major>");
  process.exit(1);
}

const current = JSON.parse(fs.readFileSync(path.join(root, "package.json"), "utf8")).version;
const next = resolveVersion(current, arg);
if (!/^\d+\.\d+\.\d+$/.test(next)) {
  console.error(`invalid version: ${next}`);
  process.exit(1);
}

/**
 * Inputs: current semver, bump kind or explicit version.
 * Outputs: next semver string.
 */
function resolveVersion(cur, kind) {
  if (/^\d+\.\d+\.\d+$/.test(kind)) return kind;
  const [maj, min, pat] = cur.split(".").map(Number);
  if (kind === "patch") return `${maj}.${min}.${pat + 1}`;
  if (kind === "minor") return `${maj}.${min + 1}.0`;
  if (kind === "major") return `${maj + 1}.0.0`;
  throw new Error(`unknown bump: ${kind}`);
}

/**
 * Inputs: relative path, mutator(obj)->void for JSON files.
 * Outputs: file rewritten with trailing newline.
 */
function editJson(rel, mutate) {
  const p = path.join(root, rel);
  const data = JSON.parse(fs.readFileSync(p, "utf8"));
  mutate(data);
  fs.writeFileSync(p, `${JSON.stringify(data, null, 2)}\n`);
}

editJson("package.json", (j) => {
  j.version = next;
});
editJson("package-lock.json", (j) => {
  j.version = next;
  if (j.packages?.[""]) j.packages[""].version = next;
});
editJson("packages/cli/package.json", (j) => {
  j.version = next;
});

/** Inputs: relative path, pattern, replacement. Outputs: file rewritten in place; skipped if absent. */
function replaceIn(rel, pattern, replacement) {
  const p = path.join(root, rel);
  if (!fs.existsSync(p)) return;
  fs.writeFileSync(p, fs.readFileSync(p, "utf8").replace(pattern, replacement));
}

replaceIn("CMakeLists.txt", /(project\(sumeru VERSION )[\d.]+/, `$1${next}`);
replaceIn("README.md", /\(currently `v[^`]+`\)/, `(currently \`v${next}\`)`);
replaceIn("src-tauri/tauri.conf.json", /("version"\s*:\s*")[^"]+(")/, `$1${next}$2`);
replaceIn("src-tauri/Cargo.toml", /^version = "[^"]+"/m, `version = "${next}"`);
replaceIn("src-tauri/Cargo.lock", /(\[\[package\]\]\nname = "sumeru"\nversion = ")[^"]+(")/, `$1${next}$2`);

console.log(`${current} -> ${next}`);
