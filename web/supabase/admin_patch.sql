-- Phase 3 admin: profiles.role + owner seed.
-- Run once in the Supabase SQL Editor (Dashboard -> SQL Editor -> New query).
-- Idempotent: safe to re-run.
--
-- roles: 'user' (default), 'admin' (moderation/badge tools later),
--        'owner' (full access; the crumblt account).
-- The guard trigger below stops a signed-in user from changing their
-- own role through the API (profiles_update_own would otherwise allow
-- it) - only postgres/service_role (SQL Editor, service key) may.
-- Future admin actions MUST additionally be enforced server-side
-- (RLS policies / SECURITY DEFINER RPCs checking is_admin_or_owner()),
-- never by hiding UI alone. This patch only adds the role data.

alter table public.profiles
  add column if not exists role text not null default 'user'
  constraint profiles_role_check check (role in ('user', 'admin', 'owner'));

create or replace function public.guard_profile_role()
returns trigger
language plpgsql
as $$
begin
  if new.role is distinct from old.role
     and session_user not in ('postgres', 'service_role') then
    raise exception 'profile role can only be changed by an administrator';
  end if;
  return new;
end;
$$;

drop trigger if exists profiles_guard_role on public.profiles;
create trigger profiles_guard_role
  before update of role on public.profiles
  for each row execute function public.guard_profile_role();

-- Helper for future RLS policies / RPCs.
create or replace function public.is_admin_or_owner()
returns boolean
language sql
security definer
stable
set search_path = public
as $$
  select exists (
    select 1 from public.profiles
    where id = auth.uid() and role in ('admin', 'owner')
  );
$$;

revoke all on function public.is_admin_or_owner() from public;
grant execute on function public.is_admin_or_owner() to anon, authenticated;

-- Seed: the official Crumblt account is the owner.
update public.profiles set role = 'owner' where username = 'crumblt';
