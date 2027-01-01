-- Crumblt Phase 3 patch - username + email-or-username accounts
-- Run once in Supabase Dashboard -> SQL Editor (idempotent; safe to re-run).
--
-- How the three signup kinds work (see web/public/auth.js):
--   both:      real email is the Auth identity; username stored in profiles.
--   email only: real email identity; username auto-derived (existing behaviour).
--   username only: Auth identity is the reserved synthetic address
--                  "<username>@users.crumblt.com" (never mailed to).
--                  The real contact email is added later via the account
--                  page and verified before benefits unlock.
-- Clean up synthetic values stored as contact_email by earlier patch versions.
update public.profiles
set contact_email = null
where contact_email is not null and right(contact_email, 18) = '@users.crumblt.com';

-- Benefits (e.g. Crumbl Coins) must check profiles.email_verified = true
-- (plus the rate-limited accrual itself). Username-only users can still
-- log in, play and publish rooms.

alter table public.profiles add column if not exists contact_email text;
alter table public.profiles add column if not exists email_verified boolean not null default false;

-- Backfill: existing real-email accounts with a confirmed address count
-- as verified; synthetic-address accounts stay unverified.
update public.profiles p
set contact_email = coalesce(p.contact_email, lower(u.email)),
    email_verified = true
from auth.users u
where u.id = p.id
  and u.email is not null
  and right(u.email, 18) <> '@users.crumblt.com'
  and (u.email_confirmed_at is not null or u.confirmed_at is not null)
  and not p.email_verified;

-- Prefer the username chosen at signup (user_metadata.username); fall back
-- to a cleaned email local-part for email-only signups; keep the existing
-- uniqueness uniquifier. contact_email records the real address supplied
-- at signup (both/email kinds); it is ONLY trusted for benefits once
-- email_verified becomes true below.
create or replace function public.handle_new_user()
returns trigger language plpgsql security definer set search_path = public as $$
declare
  base text;
  candidate text;
  suffix int := 0;
  wanted text;
  contact text;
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
    contact := null; -- never store the synthetic address as a real contact
  end if;
  if contact is null and new.email is not null and right(new.email, 18) <> '@users.crumblt.com' then
    contact := lower(new.email);
  end if;
  -- New accounts always start unverified; security_hardening_patch.sql's
  -- sync_profile_email_verified() trigger flips email_verified only after
  -- Supabase Auth confirms the real address. (Older versions of this file
  -- set true here; never re-run an old copy after security_hardening.)
  insert into public.profiles (id, username, contact_email, email_verified)
  values (
    new.id,
    candidate,
    contact,
    false
  )
  on conflict (id) do nothing;
  return new;
end;
$$;

-- Keep email_verified in sync when the real email gets confirmed:
-- Supabase sets email_confirmed_at (and, after an email change, updates
-- auth.users.email). A synthetic address never counts as verified.
create or replace function public.sync_profile_email_verified()
returns trigger language plpgsql security definer set search_path = public as $$
declare
  has_real boolean;
  confirmed boolean;
begin
  has_real := new.email is not null and right(new.email, 18) <> '@users.crumblt.com';
  confirmed := new.email_confirmed_at is not null or new.confirmed_at is not null;
  update public.profiles
  set contact_email = case when has_real then lower(new.email) else contact_email end,
      email_verified = has_real and confirmed -- synthetic never verified
  where id = new.id;
  return new;
end;
$$;

drop trigger if exists on_auth_user_email_verified on auth.users;
create trigger on_auth_user_email_verified after update of email, email_confirmed_at, confirmed_at on auth.users
  for each row execute function public.sync_profile_email_verified();