-- Crumblt Phase 4: age gate (13+).
-- Sign-up collects an age RANGE (never exact age/DOB). Stored on
-- profiles; captured from auth user_metadata at profile creation.
-- Server rule: a NULL age_range means 'not yet collected' (existing
-- accounts) - a trigger blocks setting 'under_13' and blocks any
-- profile write that tries to store it. The website enforces the
-- selection in the form; the database is the backstop.

alter table public.profiles add column if not exists age_range text
  constraint profiles_age_range_check check (age_range in ('13-17','18-24','25-34','35-44','45+'));

-- Reject under-13 / invalid values arriving via any path.
create or replace function public.guard_profile_age()
returns trigger language plpgsql as $$
begin
  if new.age_range is not null and new.age_range not in ('13-17','18-24','25-34','35-44','45+') then
    raise exception 'Crumblt is for ages 13 and up';
  end if;
  return new;
end; $$;

drop trigger if exists profiles_guard_age on public.profiles;
create trigger profiles_guard_age before insert or update of age_range on public.profiles
  for each row execute function public.guard_profile_age();

-- Capture age_range from signup metadata in the profile-creation trigger.
create or replace function public.handle_new_user()
returns trigger language plpgsql security definer set search_path = public as $$
declare
  base text; candidate text; suffix int := 0; wanted text; contact text; age text;
begin
  wanted := lower(regexp_replace(coalesce(nullif(new.raw_user_meta_data ->> 'username', ''), ''), '[^a-z0-9_]', '_', 'g'));
  if char_length(wanted) between 3 and 24 then base := wanted;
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
  if contact is not null and right(contact, 18) = '@users.crumblt.com' then contact := null; end if;
  if contact is null and new.email is not null and right(new.email, 18) <> '@users.crumblt.com' then contact := lower(new.email); end if;
  age := nullif(new.raw_user_meta_data ->> 'age_range', '');
  if age is not null and age not in ('13-17','18-24','25-34','35-44','45+') then age := null; end if;
  -- email_verified stays false until Auth confirms the address (see
  -- security_hardening_patch.sql). Older copies of this file set it true;
  -- re-run security_hardening_patch.sql if this file replaced handle_new_user.
  insert into public.profiles (id, username, contact_email, email_verified, age_range)
  values (new.id, candidate, contact, false, age)
  on conflict (id) do nothing;
  return new;
end; $$;
