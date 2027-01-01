#!/usr/bin/env node
// Validates the web release manifest, mirror copies and launcher download
// (W4-20 / T5-20 / T5-30). Run in CI and before deploying the website:
//   node scripts/check_web_assets.mjs
//   node scripts/check_web_assets.mjs --require-launcher  (release pipeline)
// The launcher zip is a generated, untracked asset: a clean checkout may omit
// it, but the release pipeline copies it from public-releases and requires it.
// Exit code 0 = all checks passed, 1 = mismatch.
import fs from 'node:fs';
import path from 'node:path';
import crypto from 'node:crypto';
import { fileURLToPath } from 'node:url';

const root = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..');
const webManifestPath = path.join(root, 'web', 'public', 'latest.json');
const mirrorManifestPath = path.join(root, 'public-releases', 'latest.json');
const webLauncher = path.join(root, 'web', 'public', 'downloads', 'crumblt-launcher-setup.zip');
const mirrorLauncher = path.join(root, 'public-releases', 'crumblt-launcher-setup.zip');
const mirrorDir = path.join(root, 'public-releases');

let failed = 0;
function ok(msg) { console.log('ok   ' + msg); }
function fail(msg) { failed++; console.error('FAIL ' + msg); }
function sha256(file) {
  return crypto.createHash('sha256').update(fs.readFileSync(file)).digest('hex');
}
function exists(p) { try { return fs.statSync(p).isFile(); } catch (_) { return false; } }

if (!exists(webManifestPath)) {
  fail('web/public/latest.json is missing');
  process.exit(1);
}
const webRaw = fs.readFileSync(webManifestPath);
let manifest;
try {
  manifest = JSON.parse(webRaw.toString('utf8').replace(/^\uFEFF/, ''));
} catch (e) {
  fail('web/public/latest.json is not valid JSON: ' + e.message);
  process.exit(1);
}

if (typeof manifest.version !== 'string' || !/^\d+\.\d+\.\d+(?:[-+][0-9A-Za-z.-]+)?$/.test(manifest.version)) {
  fail('manifest.version is not semver: ' + JSON.stringify(manifest.version));
} else {
  ok('manifest version ' + manifest.version);
}

for (const kind of ['client', 'studio']) {
  const entry = manifest[kind];
  if (!entry || typeof entry !== 'object') { fail('manifest.' + kind + ' missing'); continue; }
  if (typeof entry.sha256 !== 'string' || !/^[0-9a-f]{64}$/.test(entry.sha256)) {
    fail('manifest.' + kind + '.sha256 must be 64 lowercase hex');
  } else ok('manifest.' + kind + '.sha256 format');
  if (typeof entry.url !== 'string' || !/^https:\/\//.test(entry.url)) {
    fail('manifest.' + kind + '.url must be https');
  } else if (!entry.url.includes('/v' + manifest.version + '/')) {
    fail('manifest.' + kind + '.url does not reference v' + manifest.version);
  } else ok('manifest.' + kind + '.url matches version');
  const localZip = path.join(mirrorDir, 'crumblt-' + kind + '-v' + manifest.version + '-win64.zip');
  if (exists(localZip)) {
    const h = sha256(localZip);
    if (h === entry.sha256) ok('mirror zip hash matches manifest for ' + kind);
    else fail('mirror zip hash mismatch for ' + kind + ' (manifest ' + entry.sha256 + ', file ' + h + ')');
  }
}

if (exists(mirrorManifestPath)) {
  const mirrorRaw = fs.readFileSync(mirrorManifestPath);
  if (Buffer.compare(webRaw, mirrorRaw) === 0) ok('public-releases/latest.json is byte-identical to web manifest');
  else fail('public-releases/latest.json differs from web/public/latest.json');
} else {
  fail('public-releases/latest.json is missing');
}

const requireLauncher = process.argv.includes('--require-launcher');
if (exists(webLauncher) && exists(mirrorLauncher)) {
  const wh = sha256(webLauncher);
  const mh = sha256(mirrorLauncher);
  if (wh === mh) ok('web launcher zip matches public-releases launcher zip');
  else fail('web launcher zip hash ' + wh + ' differs from public-releases ' + mh);
} else if (exists(webLauncher)) {
  fail('public-releases/crumblt-launcher-setup.zip is missing (needed to verify web launcher)');
} else if (requireLauncher) {
  fail('web/public/downloads/crumblt-launcher-setup.zip is missing');
} else {
  ok('launcher zip not present in clean checkout (publish_release.ps1 supplies it; --require-launcher enforces it)');
}

// Every public HTML page must load /version.js and must not hardcode a
// version string in its footer.
const publicDir = path.join(root, 'web', 'public');
function walk(dir) {
  const out = [];
  for (const ent of fs.readdirSync(dir, { withFileTypes: true })) {
    const p = path.join(dir, ent.name);
    if (ent.isDirectory()) out.push(...walk(p));
    else if (ent.name.endsWith('.html')) out.push(p);
  }
  return out;
}
for (const page of walk(publicDir)) {
  const rel = path.relative(root, page).replace(/\\/g, '/');
  const html = fs.readFileSync(page, 'utf8');
  if (!html.includes('src="/version.js"')) fail(rel + ' does not include /version.js');
  if (/\bv\d+\.\d+\.\d+\b/.test(html.replace(/<!--[\s\S]*?-->/g, ''))) {
    fail(rel + ' hardcodes a version label (use the version.js stamp)');
  }
}
if (!failed) console.log('all web asset checks passed');
process.exit(failed ? 1 : 0);
