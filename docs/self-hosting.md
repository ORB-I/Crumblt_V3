Crumblt Self-Hosted Server (v2.0.0, Windows 10/11 64-bit)
=========================================================

This bundle contains everything needed to run your own Crumblt supervisor
and room servers:

  crumblt-supervisor.exe   HTTP API + room tunnel proxy; starts/stops room servers
  crumblt-server.exe       Room server (spawned automatically by the supervisor)
  wasmtime.dll             WASM script runtime used by the room server
  libgcc_s_seh-1.dll, libstdc++-6.dll, libwinpthread-1.dll   MinGW runtime
  LICENSE                  PolyForm Noncommercial 1.0.0
  THIRD_PARTY_NOTICES.txt  Third-party components and licenses

Keep all files together in one folder. The supervisor finds
crumblt-server.exe next to itself automatically.

LICENSE
-------
Crumblt is licensed under the PolyForm Noncommercial License 1.0.0: free for
personal, hobby, educational, research and charitable use; commercial use
requires separate written permission. See LICENSE. Source:
https://github.com/ORB-I/Crumblt_V3

QUICK START (local)
-------------------
1. Open PowerShell in this folder.
2. Run:
       .\crumblt-supervisor.exe --rooms-dir .\rooms
   On first start it listens on http://127.0.0.1:8080, creates the rooms
   folder, and writes a one-time "Stage-1 admin token" to
   rooms\admin_token.txt (owner-only; shown on a terminal only once, and
   only a hash is stored). Keep that token safe.
3. Start the Crumblt client from the v2.0.0 release and point it at your
   supervisor:
       crumblt-client.exe --supervisor http://127.0.0.1:8080 --admin-token <token>
   The Qt client also lets you type the supervisor host into the login/rooms
   screen; use --supervisor for any non-default host.

Rooms you create or upload through the supervisor are stored under
--rooms-dir. The supervisor launches one crumblt-server.exe process per
active room and proxies joins through /room/<id>.

If you lose the admin token, stop the supervisor, delete
rooms\tokens.json, and start it again to issue a new one. That also revokes
all existing tokens (players just reconnect/get new guest tokens).

PUBLIC HOSTING (HTTPS)
----------------------
The client refuses plain http/ws to non-loopback hosts. To host for other
players, put the supervisor behind an HTTPS reverse proxy (Caddy, nginx,
Cloudflare Tunnel, ...). Keep the supervisor itself bound to localhost and
only expose the proxy. Binding to localhost is not an authentication boundary:
every admin route still requires the admin token or admin API secret, so do
not rely on loopback alone if the proxy can reach it.

Example Caddyfile:

    play.example.com {
        reverse_proxy 127.0.0.1:8080
    }

Then run the supervisor (defaults to 127.0.0.1:8080) and start Caddy.
Players connect with:

    crumblt-client.exe --supervisor https://play.example.com

The host still needs the admin token for uploading/administrating rooms;
players joining or browsing rooms do not.

Useful options (see .\crumblt-supervisor.exe --help for all):
  --port <port>            HTTP listen port (default 8080)
  --bind <address>         Bind address (default 127.0.0.1; keep localhost behind a proxy)
  --rooms-dir <path>       Room storage directory (default .\rooms)
  --server-bin <path>      Explicit path to crumblt-server.exe
  --max-rooms <n>          Maximum stored rooms (default 32)
  --max-upload-mb <n>      Upload cap per room (default 100)
  --disk-quota-mb <n>      Rooms directory quota (default 1024)
  --idle-timeout <dur>     Empty-room timeout, e.g. 30m (default 30m)
  --max-tunnels <n>        Max concurrent room tunnel connections (default 64)
  --no-auth                Disable bearer auth (LOCAL DEVELOPMENT ONLY - never expose)

ACCOUNTS (optional)
-------------------
By default the supervisor uses host-local bearer tokens (the admin token
above plus guest/device tokens) and needs no external service.

Bearer tokens are accepted only in the `Authorization: Bearer <token>` header (never in query strings). Guest/device tokens minted via `POST /api/v1/auth/device` are anonymous and are not bound to a website account: account bans and suspensions apply to verified `sb-` account tokens, so a suspended user can still request a fresh guest token. Use Supabase Auth and account login for moderation that must follow the person.

To enable Crumblt account login through your own Supabase project, pass:

    --supabase-url https://your-project.supabase.co --supabase-anon-key <publishable-key>

Configure the owner allowlist and admin API secret host-locally instead of in
argv (values can leak through process lists and shell history):

    set CRUMBLT_ADMIN_API_SECRET=<long-random-secret>

or pass `--owner-allowlist-file <path>` / `--admin-secret-file <path>`.
The owner allowlist must be configured host-locally (env or file); it is no
longer accepted in argv.

If you run the website publish bridge (publish_bridge_patch.sql), also set a
shared 64-lowercase-hex HMAC secret host-locally:

    set CRUMBLT_PUBLISH_RECEIPT_SECRET=<64-lowercase-hex>

or pass `--publish-receipt-secret-file <path>`. The same value must be stored
in `crumblt_private.publish_receipt_secret` in your Supabase project. Without
it, publishing/claiming rooms fails closed; never commit the real value.

Only the public anon/publishable key is used; never give the supervisor a
service_role key. The matching database schema lives in web/supabase/ in the
source repository. Without these flags, account login returns HTTP 501
("verified account login is not configured on this supervisor") while guest
and admin flows keep working.

SECURITY NOTES
--------------
- Keep tokens.json (inside the rooms folder) and the admin token private.
- Use --no-auth only for local testing, never on an exposed host.
- Back up the rooms folder to back up rooms and tokens.
- Run the supervisor as a normal user, not Administrator.
- If Windows SmartScreen warns about the unsigned executables, choose
  "More info" -> "Run anyway" (or build from source).

TROUBLESHOOTING
---------------
- "wasmtime.dll was not found" / missing DLL errors: extract the whole zip
  into one folder and run from there; do not move the exe alone.
- Port already in use: pass --port <other> and update your proxy.
- Rooms not saving: make sure --rooms-dir points at a writable folder.

Source: https://github.com/ORB-I/Crumblt_V3
Release: https://github.com/ORB-I/Crumblt_V3/releases/tag/v2.0.0
