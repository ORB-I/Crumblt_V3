# Crumblt web

Node.js site for crumblt.com. No dependencies - plain Node http server,
so it runs anywhere Node 18+ runs.

## Run

    cd web
    npm start
    # -> http://localhost:3000

## Layout

- `server.js` - tiny static server (routes, downloads, security headers)
- `public/styles/global.css` - global stylesheet: the V1 theme
  (dark background, red accents, Crumblt wordmark styling, cards,
  buttons, nav, footer). Every page links this one file.
- `public/index.html` - landing ("Build. Play. Crumble.")
- `public/download.html` - v1.4.3 Studio / Client downloads
- `public/docs.html` - scripting docs (WASM + Luau) links

## Downloads

/download/studio and /download/client stream the release zips from
`../public-releases/` (falling back to `web/downloads/` if you copy
them there). Keep the filenames `crumblt-studio-v1.4.3-win64.zip` /
`crumblt-client-v1.4.3-win64.zip` in sync with the CURRENT version
in `server.js`.
