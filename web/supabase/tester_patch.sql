-- Crumblt Phase 4: Tester rank.
-- Roles: user < tester < moderator < admin < owner.
-- Testers are staff-in-training: they can see internal room state and
-- manually stop room servers from the website, but they cannot delete
-- rooms and get no moderation tools (punishments, badges, user list and
-- termination requests all still require rank >= 50).
-- Run after moderator_patch.sql (this replaces profile_role_rank and
-- set_role to know about 'tester').

alter table public.profiles drop constraint if exists profiles_role_check;
alter table public.profiles add constraint profiles_role_check check (role in ('user','tester','moderator','admin','owner'));

create or replace function public.profile_role_rank(p_role text) returns integer language sql immutable as $$ select case p_role when 'owner' then 100 when 'admin' then 80 when 'moderator' then 50 when 'tester' then 30 else 0 end; $$;
revoke all on function public.profile_role_rank(text) from public;
grant execute on function public.profile_role_rank(text) to anon, authenticated;

create or replace function public.set_role(p_profile_id uuid, p_role text) returns void language plpgsql security definer set search_path = public as $$
declare v_role text;
begin
  if not public.is_admin_or_owner() then raise exception 'admin/owner only'; end if;
  if p_profile_id = auth.uid() then raise exception 'you cannot change your own role'; end if;
  if p_role is null or p_role not in ('user','tester','moderator','admin') then raise exception 'invalid role'; end if;
  select role into v_role from public.profiles where id = p_profile_id;
  if v_role is null then raise exception 'user not found'; end if;
  if v_role = 'owner' then raise exception 'cannot change an owner account'; end if;
  update public.profiles set role = p_role where id = p_profile_id;
end; $$;
revoke all on function public.set_role(uuid,text) from public;
grant execute on function public.set_role(uuid,text) to anon, authenticated;

-- Fix: guard_profile_role() (from admin_patch.sql) only allowed
-- session_user postgres/service_role, which blocked the SECURITY DEFINER
-- set_role RPC too (PostgREST's session_user stays 'authenticator'; the
-- definer switch changes current_user to the function owner instead).
-- Allow the definer context (current_user) while still blocking direct
-- table updates from the API (current_user = authenticated there).
create or replace function public.guard_profile_role()
returns trigger
language plpgsql
as $$
begin
  if new.role is distinct from old.role
     and session_user not in ('postgres', 'service_role')
     and current_user not in ('postgres', 'service_role', 'supabase_admin') then
    raise exception 'profile role can only be changed by an administrator';
  end if;
  return new;
end;
$$;

-- Role lookup for the supervisor's verified account bridge: the caller
-- presents their own Supabase access token and only gets their own role
-- back. The supervisor maps tester/moderator/admin to the tester tier
-- (inspect any room + stop servers, never delete). Owner-tier elevation
-- still requires the supervisor's host-local owner allowlist
-- (CRUMBLT_OWNER_ALLOWLIST env var or --owner-allowlist-file).
create or replace function public.my_site_role() returns text language plpgsql stable security definer set search_path = public as $$
declare v text;
begin
  if auth.uid() is null then return 'user'; end if;
  select role into v from public.profiles where id = auth.uid();
  return coalesce(v, 'user');
end; $$;
revoke all on function public.my_site_role() from public;
grant execute on function public.my_site_role() to anon, authenticated;
