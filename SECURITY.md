# Security policy

## Supported versions

Security fixes are applied to the current 2.x line. Version 2.0.x is the
supported release for the server, supervisor, Studio, client and website.

## Reporting a vulnerability

Please do not open a public issue for an exploitable problem. Use GitHub's
private vulnerability reporting on the repository (Security → Advisories →
Report a vulnerability) with:

- the affected component (Studio, server, supervisor, client, website or
  Supabase SQL) and version/commit;
- reproduction steps or a proof of concept;
- the impact you believe it has and any suggested fix.

We will acknowledge the report and coordinate a fix and disclosure. Avoid
including real credentials, user data or private room state in reports; redact
secrets and use test accounts where possible.

## Secrets and deployment hygiene

- Never commit Supabase service-role keys, the admin API secret, the publish
  receipt secret, owner allowlists or host-local `supervisor.local.json`.
  The website ships only the public anon key and RLS protects rows.
- `POST /api/v1/admin/token` requires an owner bearer token or the
  `X-Admin-Secret` header; loopback peer addresses are never treated as
  authentication. When exposing the supervisor through a reverse proxy, always
  configure `CRUMBLT_ADMIN_API_SECRET` (or `--admin-secret-file`).
- Configure a 64-lowercase-hex publish receipt secret on the supervisor
  (`CRUMBLT_PUBLISH_RECEIPT_SECRET` or `--publish-receipt-secret-file`) and
  the identical value in `crumblt_private.publish_receipt_secret` in Supabase.
  Rooms published without a valid receipt stay unpublished/hidden.
- Keep SQL patches in `web/supabase/` applied in the documented order (see
  `web/supabase/README.md`), ending with the security hardening and publish
  bridge patches.
- Plaintext `http`/`ws` to non-loopback hosts is refused by default; do not
  enable `CRUMBLT_ALLOW_PLAINTEXT_REMOTE` outside local development.
- Treat Studio plugins as untrusted code: only install plugins you trust, and
  review the capabilities they request during consent.
- Client/Studio bundles include third-party components and avatar assets with
  the provenance caveats recorded in `THIRD_PARTY_NOTICES.txt` and the
  `assets/models/avatar/*.NOTICE.txt` files.

## Known operational notes

- Live deployments must set `CRUMBLT_SUPERVISOR_URL` for the admin page;
  an empty value is rejected.
- Existing live rooms without a verified publish receipt remain hidden until
  re-claimed with a valid receipt after the SQL patches and secret are in place.
