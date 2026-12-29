# Phase 3 - Supabase setup

Crumblt accounts live in **Supabase Auth**; identity/game data lives in
Postgres tables. The static site (GitHub Pages) talks to Supabase with
the public **anon** key only - Row Level Security does the protecting.

## One-time setup (your steps, ~5 minutes)

1. Create a project at https://supabase.com
2. Dashboard -> **SQL Editor** -> paste all of `phase3_schema.sql` -> Run.
   Then run `username_email_patch.sql` the same way (username + optional
   email sign-up; adds `profiles.contact_email` / `email_verified` -
   benefits such as Crumbl Coins require `email_verified = true`).
3. Dashboard -> **Authentication -> Providers** -> enable **Email**.
4. Dashboard -> **Authentication -> URL Configuration** -> add your site
   URL to Site URL / Redirect URLs, e.g. `https://crumblt.com/**`
   (and `http://127.0.0.1:3000/**` for local dev).
5. Dashboard -> **Project Settings -> API** -> copy the **Project URL**
   and the **anon public** key.
6. Put them in `web/public/config.js` (copy from `config.example.js`)
   and mirror the same values into `web/.env` for local tooling.
   **Never** put the `service_role` key in the website or this repo.

## Tables

| Table | Purpose |
|---|---|
| `profiles` | 1:1 with `auth.users`; username/display name. Auto-created on sign-up. |
| `games` | Room listings: owner, title, status (draft/published/archived), visibility (private/unlisted/public). |
| `friendships` | pending/accepted/blocked between two profiles. |
| `room_memberships` | **Bridge:** Supabase account <-> supervisor `user_id` (+ sha256 hash of the device token, never the raw token). Owner-only rows. |
| `room_instances` | One supervisor room behind a game listing. |

## How the bridge works

Supervisor rooms are owned by string compare:
`token.user_id == room.uploaded_by` (`can_inspect_room` /
`can_take_down_room` in `src/core/src/tokens.cpp`).

So: when a signed-in user publishes/uploads from Studio or Client,
upload with `uploaded_by = <their room_memberships.supervisor_user_id>`.
The website account then owns the room across both layers.

The supervisor also verifies Supabase JWTs directly: the client presents
its Supabase access token to `POST /api/v1/auth/account`, the supervisor
re-verifies it with Supabase Auth (never trusting a body-claimed user/tier),
derives the same `sb-…` id, and elevates to owner tier only for ids on the
host-local `--owner-allowlist`. Configure with `--supabase-url` /
`--supabase-anon-key` / `--owner-allowlist sb-…` on the supervisor.

## Local dev

    cd web
    npm start

Fill `web/public/config.js` from `config.example.js` first. Without
keys, pages run in demo mode (login explains the setup instead of
erroring).