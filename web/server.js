'use strict';
/*
 * Crumblt web - tiny Node.js static server (zero dependencies).
 *
 * Routes:
 *   /                     -> public/index.html
 *   /download/studio      -> crumblt-studio-v1.4.1-win64.zip (attachment)
 *   /download/client      -> crumblt-client-v1.4.1-win64.zip (attachment)
 *   /styles/global.css    -> the V1 global stylesheet
 *   /images/*             -> public/images/*
 *   anything else         -> static file under public/ (with traversal guard)
 *
 * Downloads resolve from ../public-releases/ first, then ./downloads/.
 * Bump CURRENT_VERSION here (and the page copy) when shipping a new release.
 */
const http = require('http');
const fs = require('fs');
const path = require('path');

const CURRENT_VERSION = '1.4.1';
const PORT = process.env.PORT || 3000;
const HOST = process.env.HOST || '127.0.0.1';

const PUBLIC_DIR = path.join(__dirname, 'public');
const RELEASE_DIRS = [
  path.join(__dirname, '..', 'public-releases'),
  path.join(__dirname, 'downloads'),
];

const MIME = {
  '.html': 'text/html; charset=utf-8',
  '.css': 'text/css; charset=utf-8',
  '.js': 'text/javascript; charset=utf-8',
  '.png': 'image/png',
  '.jpg': 'image/jpeg',
  '.jpeg': 'image/jpeg',
  '.svg': 'image/svg+xml',
  '.ico': 'image/x-icon',
  '.json': 'application/json',
};

const ZIP_BY_ROUTE = {
  '/download/studio': 'crumblt-studio-v' + CURRENT_VERSION + '-win64.zip',
  '/download/client': 'crumblt-client-v' + CURRENT_VERSION + '-win64.zip',
};

function sendStatus(res, code, text) {
  res.writeHead(code, { 'Content-Type': 'text/plain; charset=utf-8' });
  res.end(text);
}

function serveFile(req, res, filePath) {
  fs.stat(filePath, (err, stat) => {
    if (err || !stat.isFile()) return sendStatus(res, 404, 'Not found');
    const ext = path.extname(filePath).toLowerCase();
    res.writeHead(200, {
      'Content-Type': MIME[ext] || 'application/octet-stream',
      'Content-Length': stat.size,
      'X-Content-Type-Options': 'nosniff',
      'Referrer-Policy': 'strict-origin-when-cross-origin',
    });
    fs.createReadStream(filePath).pipe(res);
  });
}

function serveDownload(res, zipName) {
  for (const dir of RELEASE_DIRS) {
    const candidate = path.join(dir, zipName);
    if (fs.existsSync(candidate)) {
      const stat = fs.statSync(candidate);
      res.writeHead(200, {
        'Content-Type': 'application/zip',
        'Content-Length': stat.size,
        'Content-Disposition': 'attachment; filename="' + zipName + '"',
        'X-Content-Type-Options': 'nosniff',
      });
      fs.createReadStream(candidate).pipe(res);
      return;
    }
  }
  sendStatus(res, 404, 'Release zip not found: ' + zipName + ' (looked in ' + RELEASE_DIRS.join(', ') + ')');
}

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

  if (ZIP_BY_ROUTE[urlPath]) {
    if (req.method === 'HEAD') {
      const name = ZIP_BY_ROUTE[urlPath];
      for (const dir of RELEASE_DIRS) {
        const c = path.join(dir, name);
        if (fs.existsSync(c)) {
          res.writeHead(200, { 'Content-Type': 'application/zip', 'Content-Length': fs.statSync(c).size });
          return res.end();
        }
      }
      return sendStatus(res, 404, 'Not found');
    }
    return serveDownload(res, ZIP_BY_ROUTE[urlPath]);
  }

  const rel = urlPath === '/' ? 'index.html' : urlPath.replace(/^\//, '');
  const filePath = path.normalize(path.join(PUBLIC_DIR, rel));
  if (!filePath.startsWith(PUBLIC_DIR + path.sep) && filePath !== PUBLIC_DIR) {
    return sendStatus(res, 403, 'Forbidden');
  }
  serveFile(req, res, filePath);
});

server.listen(PORT, HOST, () => {
  console.log('Crumblt web (v' + CURRENT_VERSION + ') listening on http://' + HOST + ':' + PORT + '/');
});
