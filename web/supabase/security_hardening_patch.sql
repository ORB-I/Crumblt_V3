-- Crumblt security hardening: profile column privacy, guarded profile writes,
-- verified-email signup and username login without anonymous contact_email.
--
-- Run LAST, after every other patch in web/supabase/, in Supabase Dashboard ->
-- SQL Editor. Idempotent: safe to re-run.
--
-- Companion dashboard setting (NOT changeable from SQL): Authentication ->
-- Providers -> Email -> turn ON "Confirm email" (mailer_autoconfirm = false)
-- and configure SMTP so confirmation links are delivered.

-- ---------------------------------------------------------------------------
-- 1. Public reads: safe columns only; terminated profiles stay delisted.
-- ---------------------------------------------------------------------------
-- The table keeps public rows (for profile pages and friend lookup), but anon
-- and authenticated only get SELECT on the public columns below. Sensitive
-- columns are served to the row owner and staff through the RPCs in section 3.
-- Policy expressions run with the caller's column privileges, so the policy
-- must not name terminated_at directly (it is not granted); the SECURITY
-- DEFINER helper checks it on the caller's behalf.
create or replace function public.profile_is_public(p_id uuid)
returns boolean
language sql
stable
security definer
set search_path = public, pg_temp
as $$
  select exists (
    select 1 from public.profiles p
     where p.id = p_id and p.terminated_at is null
  );
$$;
revoke all on function public.profile_is_public(uuid) from public, anon, authenticated;
grant execute on function public.profile_is_public(uuid) to anon, authenticated;

drop policy if exists profiles_select_all on public.profiles;
drop policy if exists profiles_select_mod on public.profiles;
drop policy if exists profiles_select_public on public.profiles;
create policy profiles_select_public on public.profiles
  for select using (
    auth.uid() = id
    or public.is_moderator_or_admin()
    or public.profile_is_public(id)
  );

revoke all on table public.profiles from public, anon, authenticated;
grant select (id, username, display_name, avatar_url, bio, created_at, updated_at)
  on table public.profiles to anon, authenticated;
-- The signed-in owner may edit only presentation/profile fields directly.
-- Wallet, email verification/contact, role and termination columns are not
-- updatable through PostgREST; only SECURITY DEFINER RPCs (and SQL Editor /
-- service_role) may change them. DELETE/INSERT are intentionally not granted.
grant update (display_name, bio, avatar_url, username, age_range)
  on table public.profiles to authenticated;

-- ---------------------------------------------------------------------------
-- 2. Defence in depth: reject direct API changes to privileged columns.
-- ---------------------------------------------------------------------------
-- Column grants already reject these writes. This trigger keeps the guard in
-- place if a future migration accidentally re-grants table-level UPDATE.
create or replace function public.guard_profile_privileged()
returns trigger
language plpgsql
set search_path = public, pg_temp
as $$
begin
  if (new.role is distinct from old.role
      or new.email_verified is distinct from old.email_verified
      or new.contact_email is distinct from old.contact_email
      or new.crumb_balance is distinct from old.crumb_balance
      or new.crumb_streak is distinct from old.crumb_streak
      or new.crumb_lifetime_earned is distinct from old.crumb_lifetime_earned
      or new.last_daily_claim is distinct from old.last_daily_claim
      or new.terminated_at is distinct from old.terminated_at
      or new.terminated_by is distinct from old.terminated_by)
     and session_user not in ('postgres', 'service_role')
     and current_user not in ('postgres', 'service_role', 'supabase_admin')
  then
    raise exception 'this profile field can only be changed by the server';
  end if;
  return new;
end;
$$;
revoke all on function public.guard_profile_privileged() from public, anon, authenticated;

drop trigger if exists profiles_guard_privileged on public.profiles;
create trigger profiles_guard_privileged
  before update of role, email_verified, contact_email,
                   crumb_balance, crumb_streak, crumb_lifetime_earned,
                   last_daily_claim, terminated_at, terminated_by
  on public.profiles
  for each row execute function public.guard_profile_privileged();

-- ---------------------------------------------------------------------------
-- 3. RPCs for the data that is no longer directly selectable.
-- ---------------------------------------------------------------------------

-- The caller's OWN complete profile row (including sensitive fields) as JSON.
create or replace function public.get_my_profile()
returns jsonb
language sql
stable
security definer
set search_path = public, pg_temp
as $$
  select to_jsonb(p)
    from public.profiles p
   where p.id = auth.uid();
$$;
revoke all on function public.get_my_profile() from public, anon, authenticated;
grant execute on function public.get_my_profile() to authenticated;

-- Staff user list for the Admin page (moderator rank and above). Deliberately
-- does not include contact_email; role/email_verified/terminated_at are needed
-- for moderation and account-status UI.
create or replace function public.admin_list_profiles()
returns table (
  id uuid,
  username text,
  display_name text,
  avatar_url text,
  bio text,
  role text,
  email_verified boolean,
  created_at timestamptz,
  terminated_at timestamptz
)
language plpgsql
stable
security definer
set search_path = public, pg_temp
as $$
begin
  if public.my_role_rank() < 50 then
    raise exception 'moderator/admin/owner only';
  end if;
  return query
    select p.id, p.username, p.display_name, p.avatar_url, p.bio,
           p.role, p.email_verified, p.created_at, p.terminated_at
      from public.profiles p
     order by p.created_at asc
     limit 500;
end;
$$;
revoke all on function public.admin_list_profiles() from public, anon, authenticated;
grant execute on function public.admin_list_profiles() to authenticated;

-- ---------------------------------------------------------------------------
-- 4. Email verification is derived from Auth confirmation, not signup.
-- ---------------------------------------------------------------------------
-- Same username/contact/age capture as age_gate_patch.sql, except new rows
-- always start with email_verified = false. sync_profile_email_verified()
-- (username_email_patch.sql) flips it when Auth confirms the real address.
create or replace function public.handle_new_user()
returns trigger
language plpgsql
security definer
set search_path = public
as $$
declare
  base text;
  candidate text;
  suffix int := 0;
  wanted text;
  contact text;
  age text;
begin
  wanted := lower(regexp_replace(coalesce(nullif(new.raw_user_meta_data ->> 'username', ''), ''), '[^a-z0-9_]', '_', 'g'));
  if char_length(wanted) between 3 and 24 then
    base := wanted;
  else
    base := coalesce(nullif(split_part(new.email, '@', 1), ''), 'user');
    base := lower(regexp_replace(base, '[^a-z0-9_]', '_', 'g'));
    if char_length(base) < 3 then base := base || '___'; end if;
    base := left(base, 20);
  end if;
  candidate := base;
  while exists (select 1 from public.profiles where username = candidate) loop
    suffix := suffix + 1;
    candidate := left(base, 24 - char_length(suffix::text)) || suffix::text;
  end loop;
  contact := nullif(lower(new.raw_user_meta_data ->> 'contact_email'), '');
  if contact is not null and right(contact, 18) = '@users.crumblt.com' then
    contact := null;
  end if;
  if contact is null and new.email is not null and right(new.email, 18) <> '@users.crumblt.com' then
    contact := lower(new.email);
  end if;
  age := nullif(new.raw_user_meta_data ->> 'age_range', '');
  if age is not null and age not in ('13-17', '18-24', '25-34', '35-44', '45+') then
    age := null;
  end if;
  insert into public.profiles (id, username, contact_email, email_verified, age_range)
  values (new.id, candidate, contact, false, age)
  on conflict (id) do nothing;
  return new;
end;
$$;

-- Username-only accounts use reserved synthetic Auth addresses that cannot
-- receive mail. With "Confirm email" enabled they must still be usable, so
-- mark only those synthetic Auth addresses confirmed at insert. Benefits stay
-- locked because profiles.email_verified remains false for them.
create or replace function public.confirm_synthetic_auth_email()
returns trigger
language plpgsql
security definer
set search_path = public, pg_temp
as $$
begin
  if new.email is not null
     and right(lower(new.email), 18) = '@users.crumblt.com'
     and new.email_confirmed_at is null then
    new.email_confirmed_at := now();
  end if;
  return new;
end;
$$;
revoke all on function public.confirm_synthetic_auth_email() from public, anon, authenticated;
drop trigger if exists on_auth_user_confirm_synthetic on auth.users;
create trigger on_auth_user_confirm_synthetic
  before insert on auth.users
  for each row execute function public.confirm_synthetic_auth_email();

-- ---------------------------------------------------------------------------
-- 5. Username login without exposing contact_email.
-- ---------------------------------------------------------------------------
-- Real-email accounts use their real email as the Supabase Auth identity, so a
-- bare username needs that address before signInWithPassword. Returning
-- contact_email to an anonymous caller would re-create the leak, so this RPC
-- returns the login email ONLY when the supplied password matches the account
-- (bcrypt via pgcrypto). Attempts are throttled per username.
create schema if not exists crumblt_private;
revoke all on schema crumblt_private from public, anon, authenticated;

create table if not exists crumblt_private.login_lookup_attempts (
  username text primary key,
  failures integer not null default 0,
  window_started timestamptz not null default now(),
  locked_until timestamptz
);
alter table crumblt_private.login_lookup_attempts enable row level security;
revoke all on table crumblt_private.login_lookup_attempts from public, anon, authenticated;

create or replace function public.resolve_login_email(p_username text, p_password text)
returns text
language plpgsql
security definer
set search_path = public, extensions, pg_temp
as $$
declare
  v_username text := lower(btrim(coalesce(p_username, '')));
  v_email text;
  v_hash text;
  v_failures integer;
  v_window timestamptz;
  v_locked timestamptz;
  v_ok boolean := false;
begin
  if v_username !~ '^[a-z0-9_][a-z0-9_.-]{2,23}$' then
    return null;
  end if;
  if p_password is null or length(p_password) = 0 then
    return null;
  end if;

  select a.failures, a.window_started, a.locked_until
    into v_failures, v_window, v_locked
    from crumblt_private.login_lookup_attempts a
   where a.username = v_username;
  if v_locked is not null and v_locked > now() then
    return null;
  end if;

  select lower(u.email), u.encrypted_password
    into v_email, v_hash
    from public.profiles p
    join auth.users u on u.id = p.id
   where p.username = v_username;
  if v_email is null or v_hash is null then
    return null;
  end if;

  begin
    v_ok := (crypt(p_password, v_hash) = v_hash);
  exception when others then
    v_ok := false;
  end;

  if v_ok then
    delete from crumblt_private.login_lookup_attempts where username = v_username;
    return v_email;
  end if;

  if v_window is null or v_window < now() - interval '15 minutes' then
    v_failures := 1;
    v_window := now();
  else
    v_failures := coalesce(v_failures, 0) + 1;
  end if;

  insert into crumblt_private.login_lookup_attempts (username, failures, window_started, locked_until)
  values (
    v_username,
    v_failures,
    v_window,
    case when v_failures >= 10 then now() + interval '15 minutes' else null end
  )
  on conflict (username) do update
    set failures = excluded.failures,
        window_started = excluded.window_started,
        locked_until = excluded.locked_until;
  return null;
end;
$$;
revoke all on function public.resolve_login_email(text, text) from public, anon, authenticated;
grant execute on function public.resolve_login_email(text, text) to anon, authenticated;

-- Make PostgREST pick up the new RPCs and column grants immediately.
notify pgrst, 'reload schema';

-- ---------------------------------------------------------------------------
-- 6. Audit query (read-only; run manually if you want to inspect anomalies):
--    select id, username, crumb_balance, crumb_lifetime_earned, crumb_streak,
--           last_daily_claim
--      from public.profiles
--     where crumb_balance < 0
--        or crumb_lifetime_earned < 0
--        or crumb_streak < 0
--        or crumb_balance <> crumb_lifetime_earned
--        or last_daily_claim > current_date;
--    Resetting a balance is a manual decision after reviewing the rows. The
--    probe account from the findings (username ptprobe_a47bdc) can be removed
--    manually.
-- ---------------------------------------------------------------------------
