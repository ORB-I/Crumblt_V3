-- Crumblt admin: punishments (ban / suspend).
-- Run once in the Supabase SQL Editor, or via MCP. Idempotent.
--
-- punishments: one row per action. A punishment is ACTIVE while
-- lifted_at is null and (expires_at is null or expires_at > now()).
-- Applying a new punishment lifts any previous active one for that
-- profile (supersede), so at most one active punishment per user.
-- Writes happen ONLY through apply_punishment/lift_punishment
-- (SECURITY DEFINER + is_admin_or_owner() guard). RLS has no
-- insert/update/delete policies for anon/authenticated, exactly
-- like badges. Reads: your own rows, or admins/owners.
-- Owner accounts can never be punished.

create table if not exists public.punishments (
  id uuid primary key default gen_random_uuid(),
  profile_id uuid not null references public.profiles (id) on delete cascade,
  kind text not null constraint punishments_kind check (kind in ('ban', 'suspend')),
  reason text not null default '' constraint punishments_reason_len check (char_length(reason) <= 300),
  created_by uuid references public.profiles (id) on delete set null,
  created_at timestamptz not null default now(),
  expires_at timestamptz,
  lifted_at timestamptz,
  lifted_by uuid references public.profiles (id) on delete set null
);

create index if not exists punishments_profile_idx
  on public.punishments (profile_id, created_at desc);
create index if not exists punishments_active_idx
  on public.punishments (profile_id) where lifted_at is null;

alter table public.punishments enable row level security;

drop policy if exists punishments_select_own_or_admin on public.punishments;
create policy punishments_select_own_or_admin on public.punishments
  for select using (profile_id = auth.uid() or public.is_admin_or_owner());

-- No insert/update/delete policies: writes go through the RPCs below.

create or replace function public.apply_punishment(p_profile_id uuid, p_kind text, p_reason text, p_hours integer)
returns uuid
language plpgsql
security definer
set search_path = public
as $$
declare
  v_id uuid;
  v_role text;
  v_expires timestamptz;
begin
  if not public.is_admin_or_owner() then
    raise exception 'admin/owner only';
  end if;
  if p_kind is null or p_kind not in ('ban', 'suspend') then
    raise exception 'kind must be ban or suspend';
  end if;
  if auth.uid() = p_profile_id then
    raise exception 'you cannot punish yourself';
  end if;
  select role into v_role from public.profiles where id = p_profile_id;
  if v_role is null then
    raise exception 'user not found';
  end if;
  if v_role = 'owner' then
    raise exception 'cannot punish an owner account';
  end if;
  if p_hours is not null and p_hours < 0 then
    raise exception 'duration cannot be negative';
  end if;
  if p_kind = 'suspend' and (p_hours is null or p_hours <= 0) then
    raise exception 'suspend needs a duration in hours';
  end if;
  if coalesce(p_hours, 0) > 0 then
    v_expires := now() + make_interval(hours => p_hours);
  else
    v_expires := null; -- permanent until lifted
  end if;
  -- supersede any previous active punishment
  update public.punishments
     set lifted_at = now(), lifted_by = auth.uid()
   where profile_id = p_profile_id
     and lifted_at is null
     and (expires_at is null or expires_at > now());
  insert into public.punishments (profile_id, kind, reason, created_by, expires_at)
  values (p_profile_id, p_kind, left(btrim(coalesce(p_reason, '')), 300), auth.uid(), v_expires)
  returning id into v_id;
  return v_id;
end;
$$;

revoke all on function public.apply_punishment(uuid, text, text, integer) from public;
grant execute on function public.apply_punishment(uuid, text, text, integer) to anon, authenticated;

create or replace function public.lift_punishment(p_punishment_id uuid)
returns void
language plpgsql
security definer
set search_path = public
as $$
begin
  if not public.is_admin_or_owner() then
    raise exception 'admin/owner only';
  end if;
  update public.punishments
     set lifted_at = now(), lifted_by = auth.uid()
   where id = p_punishment_id and lifted_at is null;
end;
$$;

revoke all on function public.lift_punishment(uuid) from public;
grant execute on function public.lift_punishment(uuid) to anon, authenticated;

-- The caller's own active punishment, for web enforcement
-- (auth.js signs banned/suspended users out and shows why).
-- Returns one row: kind/reason/expires_at/created_at, or none.
create or replace function public.my_active_punishment()
returns table (kind text, reason text, expires_at timestamptz, created_at timestamptz)
language plpgsql
security definer
stable
set search_path = public
as $$
begin
  if auth.uid() is null then
    return;
  end if;
  return query
    select p.kind, p.reason, p.expires_at, p.created_at
      from public.punishments p
     where p.profile_id = auth.uid()
       and p.lifted_at is null
       and (p.expires_at is null or p.expires_at > now())
     order by p.created_at desc
     limit 1;
end;
$$;

revoke all on function public.my_active_punishment() from public;
grant execute on function public.my_active_punishment() to anon, authenticated;

-- Admin list read: all currently active punishments with the
-- target's handle, for the Active Punishments pane. Admin-gated
-- inside the function (returns nothing for everyone else).
create or replace function public.active_punishments()
returns table (id uuid, profile_id uuid, username text, display_name text, kind text, reason text, created_at timestamptz, expires_at timestamptz, created_by uuid)
language plpgsql
security definer
stable
set search_path = public
as $$
begin
  if not public.is_admin_or_owner() then
    return;
  end if;
  return query
    select p.id, p.profile_id, pr.username, pr.display_name, p.kind, p.reason,
           p.created_at, p.expires_at, p.created_by
      from public.punishments p
      join public.profiles pr on pr.id = p.profile_id
     where p.lifted_at is null
       and (p.expires_at is null or p.expires_at > now())
     order by p.created_at desc;
end;
$$;

revoke all on function public.active_punishments() from public;
grant execute on function public.active_punishments() to anon, authenticated;

-- Supervisor mid-session sweep lookup: is this sb- id currently
-- punished? Keyed by the derived supervisor id so the supervisor
-- (which holds bearers, not Supabase JWTs) can re-check connected
-- users. Returns kind/expires only - no reason, no identity beyond
-- what the caller already presented.
create or replace function public.punishment_for_supervisor_user(p_supervisor_user_id text)
returns table (kind text, expires_at timestamptz)
language plpgsql
security definer
stable
set search_path = public
as $$
begin
  if p_supervisor_user_id is null or char_length(p_supervisor_user_id) < 4 then
    return;
  end if;
  return query
    select p.kind, p.expires_at
      from public.punishments p
      join public.profiles pr on pr.id = p.profile_id
     where p.lifted_at is null
       and (p.expires_at is null or p.expires_at > now())
       and ('sb-' || substr(encode(sha256(convert_to(pr.id::text, 'UTF8')), 'hex'), 1, 16)) = p_supervisor_user_id
     order by p.created_at desc
     limit 1;
end;
$$;

revoke all on function public.punishment_for_supervisor_user(text) from public;
grant execute on function public.punishment_for_supervisor_user(text) to anon, authenticated;
