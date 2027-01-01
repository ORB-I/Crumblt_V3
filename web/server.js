'use strict';
/*
 * Crumblt web - tiny Node.js static server (zero dependencies).
 *
 * Routes:
 *   /                     -> public/index.html
 *   /download/studio      -> 302 to the Studio URL in public/latest.json,
 *                            else the matching local release zip
 *   /download/client      -> 302 to the Client URL in public/latest.json,
 *                            else the matching local release zip
 *   /styles/global.css    -> the V1 global stylesheet
 *   /images/*             -> public/images/*
 *   anything else         -> static file under public/ (with traversal guard)
 *
 * Version, download URLs and SHA-256 values come from public/latest.json
 * (the same manifest the launcher reads) - there is no version constant in
 * this file. Rebuild/update the manifest to ship a release.
 *
 * Security headers (CSP, HSTS, nosniff, Referrer-Policy, frame-ancestors)
 * are attached to every response. Error bodies are generic on purpose:
 * never disclose filesystem paths or release directories.
 */
const http = require('http');
const fs = require('fs');
const path = require('path');

const PORT = process.env.PORT || 3000;
const HOST = process.env.HOST || '127.0.0.1';

const PUBLIC_DIR = path.join(__dirname, 'public');
const MANIFEST_PATH = path.join(PUBLIC_DIR, 'latest.json');
const RELEASE_DIRS = [
  path.join(__dirname, '..', 'public-releases'),
  path.join(__dirname, 'downloads'),
];

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.json': 'application/json; charset=utf-8',
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.jpeg': 'image/jpeg',
  '.gif': 'image/gif',
  '.webp': 'image/webp',
  '.svg': 'image/svg+xml',
  '.ico': 'image/x-icon',
  '.txt': 'text/plain; charset=utf-8',
  '.wav': 'audio/wav',
  '.mp3': 'audio/mpeg',
  '.ogg': 'audio/ogg',
};

// Content-Security-Policy for the static site. Inline scripts/styles are
// used by the pages, so 'unsafe-inline' is required for script/style;
// scripts may come from this origin and the pinned Supabase JS CDN bundle.
// connect-src allows Supabase and any HTTPS supervisor origin configured in
// config.js (assets live on Supabase Storage and the Supervisor is a
// separate origin).
const CSP = [
  "default-src 'self'",
  "script-src 'self' 'unsafe-inline' https://cdn.jsdelivr.net",
  "style-src 'self' 'unsafe-inline'",
  "img-src 'self' data: blob: https://*.supabase.co",
  "media-src 'self' https://*.supabase.co",
  "font-src 'self' data:",
  "connect-src 'self' https://*.supabase.co https://*.supabase.in https://cdn.jsdelivr.net https:",
  "frame-ancestors 'none'",
  "base-uri 'self'",
  "form-action 'self'",
  "object-src 'none'",
].join('; ');

const SECURITY_HEADERS = {
  'Content-Security-Policy': CSP,
  'Strict-Transport-Security': 'max-age=31536000; includeSubDomains',
  'X-Content-Type-Options': 'nosniff',
  'X-Frame-Options': 'DENY',
  'Referrer-Policy': 'strict-origin-when-cross-origin',
  'Permissions-Policy': 'camera=(), microphone=(), geolocation=()',
};

function withSecurityHeaders(extra) {
  return Object.assign({}, SECURITY_HEADERS, extra || {});
}

function sendStatus(res, code, text, extraHeaders) {
  res.writeHead(code, withSecurityHeaders(Object.assign({
    'Content-Type': 'text/plain; charset=utf-8',
  }, extraHeaders || {})));
  res.end(text);
}

function readManifest() {
  try {
    // Manifest files may carry a UTF-8 BOM (PowerShell output); strip it.
    const raw = fs.readFileSync(MANIFEST_PATH, 'utf8').replace(/^\uFEFF/, '');
    const m = JSON.parse(raw);
    if (m && typeof m.version === 'string' && /^[0-9A-Za-z._-]+$/.test(m.version)) return m;
  } catch (_) { /* fall through */ }
  return null;
}

function isHttpUrl(u) {
  return typeof u === 'string' && /^https?:\/\/[^\s]+$/i.test(u);
}

function serveFile(req, res, filePath) {
  fs.stat(filePath, (err, stat) => {
    if (err || !stat.isFile()) return sendStatus(res, 404, 'Not found');
    const ext = path.extname(filePath).toLowerCase();
    const headers = {
      'Content-Type': MIME[ext] || 'application/octet-stream',
      'Content-Length': stat.size,
      'Cache-Control': ext === '.html' ? 'no-cache' : 'public, max-age=300',
    };
    res.writeHead(200, withSecurityHeaders(headers));
    if (req.method === 'HEAD') return res.end();
    const stream = fs.createReadStream(filePath);
    stream.on('error', () => { try { res.destroy(); } catch (_) {} });
    stream.pipe(res);
  });
}

function localZipFor(kind, version) {
  const name = 'crumblt-' + kind + '-v' + version + '-win64.zip';
  for (const dir of RELEASE_DIRS) {
    const candidate = path.join(dir, name);
    try {
      if (fs.statSync(candidate).isFile()) return { name, path: candidate };
    } catch (_) { /* not here */ }
  }
  return null;
}

function serveDownload(req, res, kind) {
  const manifest = readManifest();
  const entry = manifest && manifest[kind];
  if (entry && isHttpUrl(entry.url)) {
    // Prefer the release host recorded in the manifest (keeps the site
    // small and lets the launcher/site share one download URL).
    return sendStatus(res, 302, 'Found', { Location: entry.url });
  }
  const version = manifest && manifest.version;
  const zip = version ? localZipFor(kind, version) : null;
  if (!zip) return sendStatus(res, 404, 'Not found');
  let stat;
  try { stat = fs.statSync(zip.path); } catch (_) { return sendStatus(res, 404, 'Not found'); }
  res.writeHead(200, withSecurityHeaders({
    'Content-Type': 'application/zip',
    'Content-Length': stat.size,
    'Content-Disposition': 'attachment; filename="' + zip.name + '"',
  }));
  if (req.method === 'HEAD') return res.end();
  const stream = fs.createReadStream(zip.path);
  stream.on('error', () => { try { res.destroy(); } catch (_) {} });
  stream.pipe(res);
}

const DOWNLOAD_ROUTES = {
  '/download/studio': 'studio',
  '/download/client': 'client',
};

const server = http.createServer((req, res) => {
  let urlPath;
  try {
    urlPath = decodeURIComponent(new URL(req.url, 'http://localhost').pathname);
  } catch (_) {
    return sendStatus(res, 400, 'Bad request');
  }

  if (req.method !== 'GET' && req.method !== 'HEAD') {
    return sendStatus(res, 405, 'Method not allowed');
  }

  if (DOWNLOAD_ROUTES[urlPath]) {
    return serveDownload(req, res, DOWNLOAD_ROUTES[urlPath]);
  }

  const rel = urlPath === '/' ? 'index.html' : urlPath.replace(/^\//, '');
  const filePath = path.normalize(path.join(PUBLIC_DIR, rel));
  if (!filePath.startsWith(PUBLIC_DIR + path.sep) && filePath !== PUBLIC_DIR) {
    return sendStatus(res, 403, 'Forbidden');
  }
  serveFile(req, res, filePath);
});

server.on('clientError', (err, socket) => {
  try { socket.end('HTTP/1.1 400 Bad Request\r\nConnection: close\r\n\r\n'); } catch (_) {}
});

server.listen(PORT, HOST, () => {
  const manifest = readManifest();
  console.log('Crumblt web' + (manifest ? ' (v' + manifest.version + ')' : '') +
    ' listening on http://' + HOST + ':' + PORT + '/');
});
