# Join URL scheme rule

The client derives its WebSocket join URL from the supervisor address in one
place: `crumblt::http::resolve_supervisor_endpoint` /
`crumblt::http::derive_ws_url` (`src/core/src/http_client.cpp`).

| Supervisor input | API base | Join URL |
| --- | --- | --- |
| `https://host` | `https://host` | `wss://host/room/<id>` |
| `http://host:8080` | `http://host:8080` | `ws://host:8080/room/<id>` |
| `wss://host` | `https://host` | `wss://host/room/<id>` |
| `ws://host` | `http://host` | `ws://host/room/<id>` |
| bare `host[:port]` | `http://host[:port]` | `ws://host[:port]/room/<id>` |

Rules:

1. `https://` / `wss://` supervisor addresses **always** produce `https://`
   API calls and `wss://` join URLs.
2. `http://` / `ws://` supervisor addresses produce `http://` API calls and
   `ws://` join URLs.
3. An `https://` or `wss://` address is **never** silently downgraded to
   plaintext `http://` or `ws://`. TLS handshake or certificate errors are
   reported as errors.
4. Default ports are `443` for TLS and `80` for plaintext; they are omitted
   from derived URLs.
5. The Join menu displays the derived join URL (for example
   `Join URL: wss://host/room/room_...`) rather than the informational raw
   room-server port. The client never connects directly to the room port when
   joining through a supervisor.

Transport details: the Windows client uses SChannel TLS
(`src/core/src/tls.cpp`) with automatic certificate/hostname validation for
`https://` API calls and `wss://` WebSocket joins. A public TLS tunnel edge
(Cloudflare/tuzy/ngrok) can terminate TLS in front of the supervisor's single
HTTP port; the supervisor itself serves plain HTTP/WebSocket on localhost and
the `/room/<id>` tunnel forwards bytes to the room process.

Public-edge status: the WebSocket/TLS behavior was verified end-to-end through
a Cloudflare quick tunnel (`wss://...trycloudflare.com/room/<id>`), including
binary frames and a 72 s long-lived connection. The exact
`wss://crumblt-dev.tuzy.dev/room/<id>` endpoint was returning HTTP 502
(`TUZY-502-LOCAL-UNREACHABLE`) at test time because no local tuzy tunnel
backend was running; verify it again once that backend is up before telling
testers it works.
