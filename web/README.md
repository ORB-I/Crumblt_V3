# Crumblt web

Node.js site for crumblt.com. No dependencies - plain Node http server,
so it runs anywhere Node 18+ runs.

## Run

    cd web
    npm start
    # -> http://localhost:3000

## Layout

- `server.js` - tiny static server (routes, downloads, security headers).
  Version and download URLs are read from `public/latest.json`; there is
  no version constant to bump here.
- `public/latest.json` - the release manifest (same file the launcher
  reads). Must stay byte-identical to `public-releases/latest.json`;
  `scripts/check_web_assets.mjs` verifies both plus the launcher SHA-256.
- `public/config.js` - public Supabase URL/anon key and
  `window.CRUMBLT_SUPERVISOR_URL`. Leave the supervisor URL empty for
  local builds; set it to YOUR production HTTPS supervisor origin when
  deploying (never a shared dev host). The Admin pane refuses to call an
  empty URL.
- `public/version.js` - stamps the version from `/latest.json` into
  `[data-version]` / `#ver-footer` / `#ver-badge`. Every HTML page
  includes it; do not hardcode a version in page footers.
- `public/styles/global.css` - global stylesheet: the V1 theme
  (dark background, red accents, Crumblt wordmark styling, cards,
  buttons, nav, footer). Every page links this one file.
- `public/index.html` - landing ("Build. Play. Crumble.")
- `public/download.html` - downloads (populated from `/latest.json`)
- `public/docs.html` - scripting docs (Luau client/server + WASM server)

## Downloads

`/download/studio` and `/download/client` answer `302` to the matching
`studio.url` / `client.url` from `public/latest.json` (the GitHub
release asset). If the manifest has no URL, the server falls back to a
local zip named `crumblt-<kind>-v<version>-win64.zip` under
`../public-releases/`, then `web/downloads/`. Obsolete 1.4.x zips are no
longer tracked in the repo - releases are hosted on GitHub and mirrored
in `public-releases/` (ignored by git).

## Security headers

Every response carries `Content-Security-Policy` (with
`frame-ancestors 'none'`), `Strict-Transport-Security`,
`X-Content-Type-Options: nosniff`, `Referrer-Policy` and
`Permissions-Policy`. Error responses are generic and never include
filesystem paths. The only external script allowed is the pinned
Supabase JS bundle on jsDelivr (with SRI in `auth.js`).
