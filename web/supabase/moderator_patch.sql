-- Crumblt Phase 4: moderator rank.
-- Roles: user < moderator < admin < owner.
-- Moderators: suspend-only (max 7 days), cannot punish anyone at
-- or above their rank, can lift punishments on lower ranks.
-- Admins/owners keep full ban+suspend. Writes go ONLY through
-- SECURITY DEFINER RPCs; rank rules live in the database.

-- Include 'tester' (added by tester_patch.sql, which runs next) so re-running
-- this file on a database that already has tester rows does not fail the
-- constraint check. tester_patch.sql still installs the final rank mapping.
alter table public.profiles drop constraint if exists profiles_role_check;
alter table public.profiles add constraint profiles_role_check check (role in ('user','tester','moderator','admin','owner'));

create or replace function public.profile_role_rank(p_role text) returns integer language sql immutable as $$ select case p_role when 'owner' then 100 when 'admin' then 80 when 'moderator' then 50 else 0 end; $$;
revoke all on function public.profile_role_rank(text) from public;
grant execute on function public.profile_role_rank(text) to anon, authenticated;

create or replace function public.my_role_rank() returns integer language plpgsql stable security definer set search_path = public as $$ declare v text; begin if auth.uid() is null then return 0; end if; select role into v from public.profiles where id = auth.uid(); return public.profile_role_rank(coalesce(v,'user')); end; $$;
revoke all on function public.my_role_rank() from public;
grant execute on function public.my_role_rank() to anon, authenticated;

create or replace function public.is_moderator_or_admin() returns boolean language plpgsql stable security definer set search_path = public as $$ begin if auth.uid() is null then return false; end if; return public.my_role_rank() >= 50; end; $$;
revoke all on function public.is_moderator_or_admin() from public;
grant execute on function public.is_moderator_or_admin() to anon, authenticated;

create or replace function public.apply_punishment(p_profile_id uuid, p_kind text, p_reason text, p_hours integer) returns uuid language plpgsql security definer set search_path = public as $$
declare v_id uuid; v_actor integer; v_target integer; v_expires timestamptz;
begin
  v_actor := public.my_role_rank();
  if v_actor < 50 then raise exception 'moderator/admin/owner only'; end if;
  if p_kind is null or p_kind not in ('ban','suspend') then raise exception 'kind must be ban or suspend'; end if;
  if auth.uid() = p_profile_id then raise exception 'you cannot punish yourself'; end if;
  select public.profile_role_rank(role) into v_target from public.profiles where id = p_profile_id;
  if v_target is null then raise exception 'user not found'; end if;
  if v_target >= 100 then raise exception 'cannot punish an owner account'; end if;
  if v_actor <= v_target then raise exception 'you cannot punish someone at or above your rank'; end if;
  if v_actor < 80 and p_kind = 'ban' then raise exception 'moderators cannot ban; suspend only'; end if;
  if p_hours is not null and p_hours < 0 then raise exception 'duration cannot be negative'; end if;
  if p_kind = 'suspend' and (p_hours is null or p_hours <= 0) then raise exception 'suspend needs a duration in hours'; end if;
  if v_actor < 80 and coalesce(p_hours,0) > 168 then raise exception 'moderator suspensions are capped at 7 days'; end if;
  if coalesce(p_hours,0) > 0 then v_expires := now() + make_interval(hours => p_hours); else v_expires := null; end if;
  update public.punishments set lifted_at = now(), lifted_by = auth.uid() where profile_id = p_profile_id and lifted_at is null and (expires_at is null or expires_at > now());
  insert into public.punishments (profile_id, kind, reason, created_by, expires_at) values (p_profile_id, p_kind, left(btrim(coalesce(p_reason,'')),300), auth.uid(), v_expires) returning id into v_id;
  update auth.users set banned_until = coalesce(v_expires, now() + interval '100 years') where id = p_profile_id;
  return v_id;
end; $$;
revoke all on function public.apply_punishment(uuid,text,text,integer) from public;
grant execute on function public.apply_punishment(uuid,text,text,integer) to anon, authenticated;

create or replace function public.lift_punishment(p_punishment_id uuid) returns void language plpgsql security definer set search_path = public as $$
declare v_target uuid; v_rank integer;
begin
  if public.my_role_rank() < 50 then raise exception 'moderator/admin/owner only'; end if;
  select profile_id into v_target from public.punishments where id = p_punishment_id;
  if v_target is null then raise exception 'punishment not found'; end if;
  select public.profile_role_rank(role) into v_rank from public.profiles where id = v_target;
  if public.my_role_rank() <= coalesce(v_rank,0) then raise exception 'you cannot lift a punishment on someone at or above your rank'; end if;
  update public.punishments set lifted_at = now(), lifted_by = auth.uid() where id = p_punishment_id and lifted_at is null;
  update auth.users u set banned_until = null where u.id = v_target and not exists (select 1 from public.punishments p2 where p2.profile_id = v_target and p2.lifted_at is null and (p2.expires_at is null or p2.expires_at > now()));
end; $$;
revoke all on function public.lift_punishment(uuid) from public;
grant execute on function public.lift_punishment(uuid) to anon, authenticated;

create or replace function public.active_punishments() returns table (id uuid, profile_id uuid, username text, display_name text, kind text, reason text, created_at timestamptz, expires_at timestamptz, created_by uuid) language plpgsql security definer stable set search_path = public as $$
begin
  if not public.is_moderator_or_admin() then return; end if;
  return query select p.id, p.profile_id, pr.username, pr.display_name, p.kind, p.reason, p.created_at, p.expires_at, p.created_by from public.punishments p join public.profiles pr on pr.id = p.profile_id where p.lifted_at is null and (p.expires_at is null or p.expires_at > now()) order by p.created_at desc;
end; $$;
revoke all on function public.active_punishments() from public;
grant execute on function public.active_punishments() to anon, authenticated;

create or replace function public.set_role(p_profile_id uuid, p_role text) returns void language plpgsql security definer set search_path = public as $$
declare v_role text;
begin
  if not public.is_admin_or_owner() then raise exception 'admin/owner only'; end if;
  if p_profile_id = auth.uid() then raise exception 'you cannot change your own role'; end if;
  if p_role is null or p_role not in ('user','moderator','admin') then raise exception 'invalid role'; end if;
  select role into v_role from public.profiles where id = p_profile_id;
  if v_role is null then raise exception 'user not found'; end if;
  if v_role = 'owner' then raise exception 'cannot change an owner account'; end if;
  update public.profiles set role = p_role where id = p_profile_id;
end; $$;
revoke all on function public.set_role(uuid,text) from public;
grant execute on function public.set_role(uuid,text) to anon, authenticated;

drop policy if exists profiles_select_mod on public.profiles;
create policy profiles_select_mod on public.profiles for select using (public.is_moderator_or_admin());
