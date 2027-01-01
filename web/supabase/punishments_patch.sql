-- Crumblt admin: punishments (ban / suspend).
-- Run once in the Supabase SQL Editor, or via MCP. Idempotent.
--
-- punishments: one row per action. A punishment is ACTIVE while
-- lifted_at is null and (expires_at is null or expires_at > now()).
-- Applying a new punishment lifts any previous active one for that
-- profile (supersede), so at most one active punishment per user.
-- Writes happen ONLY through apply_punishment/lift_punishment
-- (SECURITY DEFINER + rank guards). Moderators (rank 50) may suspend
-- for up to 7 days and lift punishments on lower ranks only; admins
-- and owners (rank 80+) may ban/suspend anyone below their rank.
-- Owners can never be punished. RLS has no insert/update/delete
-- policies for anon/authenticated, exactly like badges. Reads: your
-- own rows, or moderator/admin/owner (active_punishments()).
-- Applying/lifting a punishment also updates auth.users.banned_until so
-- Supabase Auth refuses session refresh while the punishment is active.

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

-- The punishment predicate below also checks termination. Ensure the
-- column exists even when this file runs before termination_patch.sql
-- (README order lists punishments before termination); the statement is
-- idempotent and termination_patch.sql re-declares it safely.
alter table public.profiles
  add column if not exists terminated_at timestamptz;

-- Shared "is the caller currently punished or terminated?" predicate used
-- by RLS policies and RPCs (security_hardening, publish_bridge,
-- play_history) so enforcement is server-side, not only client JS.
create or replace function public.caller_is_punished()
returns boolean
language sql
stable
security definer
set search_path = public, pg_temp
as $$
  select exists (
    select 1 from public.profiles p
     where p.id = auth.uid()
       and (p.terminated_at is not null
            or exists (
              select 1 from public.punishments pu
               where pu.profile_id = p.id
                 and pu.lifted_at is null
                 and (pu.expires_at is null or pu.expires_at > now())
            ))
  );
$$;
revoke all on function public.caller_is_punished() from public, anon, authenticated;
grant execute on function public.caller_is_punished() to anon, authenticated;

create or replace function public.apply_punishment(p_profile_id uuid, p_kind text, p_reason text, p_hours integer)
returns uuid
language plpgsql
security definer
set search_path = public
as $$
declare
  v_id uuid;
  v_actor integer;
  v_target integer;
  v_expires timestamptz;
begin
  v_actor := public.my_role_rank();
  if v_actor < 50 then
    raise exception 'moderator/admin/owner only';
  end if;
  if p_kind is null or p_kind not in ('ban', 'suspend') then
    raise exception 'kind must be ban or suspend';
  end if;
  if auth.uid() = p_profile_id then
    raise exception 'you cannot punish yourself';
  end if;
  select public.profile_role_rank(role) into v_target from public.profiles where id = p_profile_id;
  if v_target is null then
    raise exception 'user not found';
  end if;
  if v_target >= 100 then
    raise exception 'cannot punish an owner account';
  end if;
  if v_actor <= v_target then
    raise exception 'you cannot punish someone at or above your rank';
  end if;
  if v_actor < 80 and p_kind = 'ban' then
    raise exception 'moderators cannot ban; suspend only';
  end if;
  if p_hours is not null and p_hours < 0 then
    raise exception 'duration cannot be negative';
  end if;
  if p_kind = 'suspend' and (p_hours is null or p_hours <= 0) then
    raise exception 'suspend needs a duration in hours';
  end if;
  if v_actor < 80 and coalesce(p_hours, 0) > 168 then
    raise exception 'moderator suspensions are capped at 7 days';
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
  -- Revoke Auth sessions / block new sign-ins and refresh tokens for the
  -- duration of the punishment (capped far-future date for permanent bans;
  -- Postgres 'infinity' cannot be scanned by GoTrue).
  update auth.users
     set banned_until = coalesce(v_expires, now() + interval '100 years')
   where id = p_profile_id;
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
declare
  v_target uuid;
  v_rank integer;
begin
  if public.my_role_rank() < 50 then
    raise exception 'moderator/admin/owner only';
  end if;
  select profile_id into v_target from public.punishments where id = p_punishment_id;
  if v_target is null then
    raise exception 'punishment not found';
  end if;
  select public.profile_role_rank(role) into v_rank from public.profiles where id = v_target;
  if public.my_role_rank() <= coalesce(v_rank, 0) then
    raise exception 'you cannot lift a punishment on someone at or above your rank';
  end if;
  update public.punishments
     set lifted_at = now(), lifted_by = auth.uid()
   where id = p_punishment_id and lifted_at is null;
  -- Only clear the Auth ban once no other active punishment remains.
  update auth.users u
     set banned_until = null
   where u.id = v_target
     and not exists (
       select 1 from public.punishments p2
        where p2.profile_id = v_target
          and p2.lifted_at is null
          and (p2.expires_at is null or p2.expires_at > now())
     );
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
  if not public.is_moderator_or_admin() then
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
--
-- Because the sb- id is derivable from a public profile UUID, the lookup
-- requires p_proof = HMAC-SHA256(publish_receipt_secret, "crumblt-punish-v1\n<sb-id>")
-- (hex). Only the supervisor holds the secret, so anonymous callers can no
-- longer probe ban status. Wrong/missing proof returns no rows.
drop function if exists public.punishment_for_supervisor_user(text);
create or replace function public.punishment_for_supervisor_user(p_supervisor_user_id text, p_proof text default null)
returns table (kind text, expires_at timestamptz)
language plpgsql
security definer
stable
set search_path = public, extensions, pg_temp
as $$
declare
  v_secret text;
  v_expected text;
begin
  if p_supervisor_user_id is null or p_supervisor_user_id !~ '^sb-[0-9a-f]{16}$' then
    return;
  end if;
  select s.secret into v_secret
    from crumblt_private.publish_receipt_secret s
   where s.id = true;
  if v_secret is null or p_proof is null or p_proof !~ '^[0-9a-f]{64}$' then
    return;
  end if;
  v_expected := encode(
    hmac(
      convert_to('crumblt-punish-v1' || E'\n' || p_supervisor_user_id, 'UTF8'),
      convert_to(v_secret, 'UTF8'),
      'sha256'),
    'hex');
  if p_proof <> v_expected then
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

revoke all on function public.punishment_for_supervisor_user(text, text) from public;
grant execute on function public.punishment_for_supervisor_user(text, text) to anon, authenticated;
