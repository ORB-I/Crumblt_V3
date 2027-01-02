# Phase 3 - Supabase setup

Crumblt accounts live in **Supabase Auth**; identity/game data lives in
Postgres tables. The static site (GitHub Pages) talks to Supabase with
the public **anon** key only - Row Level Security does the protecting.

## One-time setup (your steps, ~5 minutes)

1. Create a project at https://supabase.com
2. Dashboard -> **SQL Editor** -> run the patches in this order (each
   file is idempotent, run the whole file as a new query):

   1. `phase3_schema.sql` - tables, base RLS, profile trigger.
   2. `username_email_patch.sql` - username + optional email sign-up,
      `profiles.contact_email` / `email_verified`, the
      `sync_profile_email_verified` trigger.
   3. `admin_patch.sql` - `role` column and role guard.
   4. `moderator_patch.sql` - moderator rank, punishments, `set_role`,
      `is_moderator_or_admin()`.
   5. `tester_patch.sql` - tester rank, `my_site_role()`.
   6. `age_gate_patch.sql` - `age_range` + 13+ validation.
   7. `dashboard_patch.sql` - dashboard RPCs.
   8. `coins_patch.sql` - daily Crumbl Coins RPCs.
   9. `punishments_patch.sql` - rank-aware punishment RPCs
      (moderators suspend <=7 days on lower ranks; admins/owners ban or
      suspend anyone below them), `auth.users.banned_until` sync,
      `caller_is_punished()` and the HMAC-gated supervisor lookup.
   10. `termination_patch.sql` - permanent termination RPCs; also
       delists the terminated account's games and room instances.
   11. `play_history_patch.sql` - play history + count RPCs
       (RPC-only writes; the receipt-gated `record_play` is defined in
       `publish_bridge_patch.sql`).
   12. `badges_patch.sql` - badges tables and RPCs.
   13. `avatar_patch.sql` - avatars storage bucket and policies.
   14. `room_publish_patch.sql` - unpublished/unlinked games without a
       supervisor room stay private drafts (run before hardening).
   15. `security_hardening_patch.sql` - column-level profile grants,
       guarded privileged columns and presentation fields
       (`guard_profile_fields`: canonical username, bounded
       display_name/bio, avatar path in the caller's own folder),
       `get_my_profile()`, `admin_list_profiles()`,
       `resolve_login_email()` (password-verified lookup with atomic
       per-IP/global/username throttling), verified-email profile
       creation, the synthetic-address confirm trigger, the
       punished-user write block, and the repair that resets
       unverified/synthetic `email_verified` rows.
       (It replaces `handle_new_user()`, so it must run after
       `username_email_patch.sql` and `age_gate_patch.sql`.)
   16. `publish_bridge_patch.sql` - **must be last**. Supervisor-signed
       publish receipts, server-authoritative game/instance/friendship
       RPCs, direct writes revoked, verified-only public listings, the
       server-derived account bridge, the receipt-gated `record_play`,
       and the punished/terminated-owner RLS + RPC checks. Requires the
       publish receipt secret configured on the supervisor (see below).

   **Re-running older patch files can undo hardening.** The files are
   idempotent in order, but some redefine the same functions/policies
   (for example older copies of `username_email_patch.sql` /
   `age_gate_patch.sql` set `email_verified = true` in
   `handle_new_user`, and older copies of `punishments_patch.sql`
   recreate the unverified supervisor lookup). After pulling an update,
   re-run the full list above in order, ending with
   `security_hardening_patch.sql` and `publish_bridge_patch.sql`,
   then run the post-deploy assertions below. Never paste an old copy of
   a patch after a newer one.

   Post-deploy checks (should return 0 rows each):

       -- Unverified/synthetic addresses must never be marked verified
       select p.id, p.username, u.email, p.email_verified
         from public.profiles p join auth.users u on u.id = p.id
        where p.email_verified
          and (u.email is null
               or right(lower(u.email), 18) = '@users.crumblt.com'
               or (u.email_confirmed_at is null and u.confirmed_at is null));

       -- No direct write grants remain on RPC-only tables
       select table_name, privilege_type
         from information_schema.role_table_grants
        where grantee in ('anon', 'authenticated')
          and table_schema = 'public'
          and table_name in ('games', 'room_instances', 'room_memberships',
                             'friendships', 'play_history')
          and privilege_type <> 'SELECT';

3. Dashboard -> **Authentication -> Providers** -> enable **Email**.
4. Dashboard -> **Authentication -> Providers -> Email** (or
   **Authentication -> Sign In / Providers** depending on dashboard
   version) -> turn ON **Confirm email** so
   `mailer_autoconfirm` is **false**. Configure **SMTP** (Authentication
   -> SMTP Settings or Project Settings -> Auth) so confirmation links
   are actually delivered. This is a dashboard-only setting; SQL cannot
   change it. Do this in the **same maintenance window** as running
   `security_hardening_patch.sql`: after the SQL runs, new real-email
   accounts start with `profiles.email_verified = false` and only
   unlock benefits after the Auth email confirmation flips it. If
   autoconfirm is still on, those accounts are still locked unverified;
   if autoconfirm is turned off before the SQL, username-only accounts
   cannot log in until the synthetic-confirm trigger is installed.
5. Dashboard -> **Authentication -> URL Configuration** -> add your site
   URL to Site URL / Redirect URLs, e.g. `https://crumblt.com/**`
   (and `http://127.0.0.1:3000/**` for local dev).
6. Dashboard -> **Project Settings -> API** -> copy the **Project URL**
   and the **anon public** key.
7. Put them in `web/public/config.js` (copy from `config.example.js`)
   and mirror the same values into `web/.env` for local tooling.
   **Never** put the `service_role` key in the website or this repo.

## Publish bridge and receipts (after `publish_bridge_patch.sql`)

Before publishing from Studio/Client, configure the **same** 64-lowercase-hex
HMAC secret in two places (never commit the real value or paste it into chat):

1. Host-local `supervisor.local.json`: `"publish_receipt_secret": "<64 hex>"`
   (or env `CRUMBLT_PUBLISH_RECEIPT_SECRET` / `--publish-receipt-secret-file`).
   Generate one with PowerShell:
   `$b = New-Object byte[] 32; [Security.Cryptography.RandomNumberGenerator]::Create().GetBytes($b); -join ($b | ForEach-Object { $_.ToString("x2") })`
2. Supabase SQL Editor (replace `<64 hex>` with the same value):

        insert into crumblt_private.publish_receipt_secret (id, secret)
        values (true, '<64 hex>')
        on conflict (id) do update set secret = excluded.secret;

The supervisor signs `(room_id, uploader)` with HMAC-SHA256 and returns the
receipt on upload and to that exact uploader's room list. The database verifies
it inside `claim_supervisor_room` before linking a room. Without a configured
secret, claims fail closed with `invalid_publish_receipt`.

- **RPC-only writes:** direct INSERT/UPDATE/DELETE on `games`,
  `room_instances`, `room_memberships` and `friendships` is revoked from
  `anon`/`authenticated`. Website and clients use
  `create_game_draft`, `set_game_state`, `remove_game_listing`,
  `claim_supervisor_room`, `mark_room_instance_deleted`,
  `ensure_room_membership`, `send_friend_request`,
  `respond_friend_request`, `block_user` and `unblock_user`.
- **Verified listings only:** `games.room_verified_at` is set only by a
  successful receipt-verified claim. Public/unlisted RLS requires it, and
  `set_game_state` refuses to publish or expose an unverified room. Existing
  legacy listings with a `supervisor_room_id` are hidden until the owner signs
  in/re-publishes from Studio/Client so they are re-claimed with a valid
  receipt. Unverified rows remain visible to their owner only.
- **Account bridge:** `ensure_room_membership` derives the supervisor id
  server-side from `auth.uid()` (`sb-<first16 sha256>`); clients fail closed if
  the returned id or the supervisor token identity does not match.
- **Friendships:** one row per unordered pair (`requester_id`/`addressee_id`
  canonicalized by the RPCs), per-side block flags, and RPC-only state
  transitions. Blocking prevents requests in either direction until unblocked.
- **Removing a listing:** `remove_game_listing` sets the game back to
  draft/private and deletes the caller's own `room_instances` row; the
  supervisor room itself is untouched.

## Security hardening notes

- **Public profile reads**: `anon` / `authenticated` can SELECT only
  `id, username, display_name, avatar_url, bio, created_at, updated_at`.
  Terminated profiles are hidden from everyone except the owner and
  moderators/admins (checked through the SECURITY DEFINER helper
  `profile_is_public`, so the private column is not granted).
- **Own profile**: signed-in pages call `get_my_profile()` to get the
  caller's full row (role, email_verified, contact_email, age_range,
  wallet columns, terminated_at). Do not re-add direct selects of those
  columns to public pages.
- **Staff list**: the Admin user list calls `admin_list_profiles()`
  (moderator rank and above). It returns moderation columns but never
  `contact_email`.
- **Profile writes**: authenticated users may directly UPDATE only
  `display_name, bio, avatar_url, username, age_range`. Role, email
  verification/contact, wallet, streak and termination columns can only
  be changed by SECURITY DEFINER RPCs or SQL Editor / service_role; a
  trigger (`guard_profile_privileged`) also rejects direct changes.
  Presentation fields are validated by `guard_profile_fields`:
  canonical username `^[a-z0-9_]{3,24}$`, display_name <= 40 chars,
  bio <= 160 chars (no control characters), and avatar_url must be a
  path inside the caller's own `<uid>/` folder. Punished or terminated
  accounts cannot edit their profile.
- **Punishments**: `apply_punishment`/`lift_punishment` are rank-aware
  (moderators rank 50: suspend only for <= 168 hours on lower ranks;
  admins/owners rank 80+: ban or suspend anyone below their rank; nobody
  can punish an owner). Applying sets `auth.users.banned_until` so Auth
  refuses refresh tokens/sign-ins while active; lifting clears it once no
  active punishment remains. `caller_is_punished()` is checked in RLS
  and RPCs so suspended/banned accounts cannot write games, listings,
  friendships, plays or profiles. The supervisor's mid-session lookup
  `punishment_for_supervisor_user(sb_id, proof)` requires
  `proof = HMAC-SHA256(publish_receipt_secret, "crumblt-punish-v1\n<sb-id>")`;
  the supervisor computes it from the same secret configured below, so
  anonymous callers cannot probe ban status.
- **Email verification at signup**: new profiles always start with
  `email_verified = false`; only `sync_profile_email_verified()`
  flips it after Supabase Auth confirms the address. Username-only
  accounts use `@users.crumblt.com` synthetic addresses; the
  `confirm_synthetic_auth_email` trigger confirms only those Auth
  addresses at insert so they still work with **Confirm email** on,
  while their `profiles.email_verified` stays false (benefits stay
  locked).
- **Username login**: the website and native client call
  `resolve_login_email(username, password)`, which returns the login
  email only after the password matches the Auth bcrypt hash. Attempts
  are throttled atomically: 30 per 15 minutes per source IP
  (`cf-connecting-ip` / first `x-forwarded-for` hop, hashed),
  1000 per 15 minutes globally, and a high per-username soft cap
  (100 per 15 minutes) that cannot cheaply lock a victim out; stale
  rows are pruned after a day. Anon no longer needs to read
  `profiles.contact_email`. Older frontends/clients keep a legacy
  `contact_email` fallback until the RPC exists.
- **Existing accounts**: `security_hardening_patch.sql` now resets
  `profiles.email_verified = false` for legacy rows whose address is
  synthetic, missing, or not confirmed by Auth, and includes a
  post-deploy assertion query in its comments. Review/remove test or
  probe accounts manually in the dashboard/SQL Editor.
- **Play history**: direct writes on `play_history` are revoked;
  `record_play(room_id, issued_at, play_receipt)` is the only write path.
  It requires an unpunished caller, a published receipt-verified room,
  and a supervisor-signed play receipt (HMAC over room id, the caller's
  `sb-` supervisor id and the issue time) that the supervisor only mints
  while that identity has a live tunnel to the room. Every failure raises
  the same `play not allowed` error (42501) so room ids cannot be
  enumerated.
- **Listings**: unlisted and draft games are visible only to the owner
  and staff (moderators/admins/owner). Public listings require a
  receipt-verified room and a non-terminated owner.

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
The website account then owns the room across both layers. With
`publish_bridge_patch.sql` applied, the supervisor also returns a signed
publish receipt and the website links the listing through
`claim_supervisor_room`, which verifies both ownership and that receipt.

The supervisor also verifies Supabase JWTs directly: the client presents
its Supabase access token to `POST /api/v1/auth/account`, the supervisor
re-verifies it with Supabase Auth (never trusting a body-claimed user/tier),
derives the same `sb-…` id, and elevates to owner tier only for ids on the
host-local owner allowlist. Configure with `--supabase-url` /
`--supabase-anon-key` plus `CRUMBLT_OWNER_ALLOWLIST` (comma-separated) or a
`--owner-allowlist-file` file on the supervisor. Keep the allowlist out of
argv and repo files.

## Staff roles (Tester rank)

Roles are ordered `user < tester < moderator < admin < owner`.
Staff roles are granted from the website Admin -> User List
(`set_role`); only admins and the owner can change roles.

Run `moderator_patch.sql` first if you have not already, then run
`tester_patch.sql` in the SQL Editor. It adds the `tester` role,
ranks it at 30 (below the `rank >= 50` moderation gate, so testers get
no punishments, badges, user list or termination tools), extends
`set_role`, and adds the `my_site_role()` RPC.

The supervisor's verified account bridge calls `my_site_role()` with
the caller's own Supabase access token. Website roles `tester`,
`moderator` and `admin` receive the supervisor **tester** tier:
inspect any room's internal state and stop any room server, but never
delete rooms they do not own. Owner tier still requires the host-local
owner allowlist (`CRUMBLT_OWNER_ALLOWLIST` or `--owner-allowlist-file`); a
website role never grants delete.

The website Admin -> Servers pane calls the supervisor cross-origin,
so the supervisor allows the origins in `CRUMBLT_SUPERVISOR_URL`
(default CORS allowlist: `https://crumblt.com`, `https://www.crumblt.com`,
`http://localhost:3000`, `http://127.0.0.1:3000`; add more with
`--cors-origin <origin,...>`, or clear with `--cors-origin none`).
In `web/public/config.js`, leave `window.CRUMBLT_SUPERVISOR_URL` empty
for local/dev builds and set it to YOUR production HTTPS supervisor
origin when deploying - never point a production site at a shared
development host. The Admin pane refuses to call an empty URL.

## Local dev

    cd web
    npm start

Fill `web/public/config.js` from `config.example.js` first. Without
keys, pages run in demo mode (login explains the setup instead of
erroring).