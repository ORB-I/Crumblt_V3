-- Phase 3 admin: badges (definitions + awards).
-- Run once in the Supabase SQL Editor, or via MCP.
-- Idempotent: safe to re-run.
--
-- badges: admin-created definitions (name, description, icon emoji, color).
-- profile_badges: awards. Award/revoke happen ONLY through the
-- award_badge/revoke_badge RPCs, which check is_admin_or_owner()
-- server-side; direct table writes are denied to anon/authenticated
-- by RLS (no insert/update/delete policies) even for admins.
-- Everyone can read badge definitions and awards (public display).

create table if not exists public.badges (
  id uuid primary key default gen_random_uuid(),
  name text not null constraint badges_name_len check (char_length(name) between 1 and 40),
  description text constraint badges_desc_len check (description is null or char_length(description) <= 200),
  icon text not null default '' constraint badges_icon_len check (char_length(icon) <= 8),
  color text not null default '#e63946' constraint badges_color_len check (char_length(color) between 1 and 32),
  created_by uuid references public.profiles (id) on delete set null,
  created_at timestamptz not null default now()
);

create table if not exists public.profile_badges (
  profile_id uuid not null references public.profiles (id) on delete cascade,
  badge_id uuid not null references public.badges (id) on delete cascade,
  awarded_by uuid references public.profiles (id) on delete set null,
  awarded_at timestamptz not null default now(),
  primary key (profile_id, badge_id)
);

create index if not exists profile_badges_badge_idx
  on public.profile_badges (badge_id);

alter table public.badges enable row level security;
alter table public.profile_badges enable row level security;

-- Public read of definitions and awards.
drop policy if exists badges_select_public on public.badges;
create policy badges_select_public on public.badges
  for select using (true);

drop policy if exists profile_badges_select_public on public.profile_badges;
create policy profile_badges_select_public on public.profile_badges
  for select using (true);

-- No insert/update/delete policies exist for anon/authenticated:
-- all writes go through the RPCs below (SECURITY DEFINER +
-- is_admin_or_owner() guard), or the SQL Editor/service_role.

create or replace function public.create_badge(p_name text, p_description text, p_icon text, p_color text)
returns uuid
language plpgsql
security definer
set search_path = public
as $$
declare
  v_id uuid;
begin
  if not public.is_admin_or_owner() then
    raise exception 'admin/owner only';
  end if;
  if p_name is null or char_length(btrim(p_name)) = 0 or char_length(btrim(p_name)) > 40 then
    raise exception 'badge name must be 1-40 characters';
  end if;
  insert into public.badges (name, description, icon, color, created_by)
  values (btrim(p_name), nullif(btrim(coalesce(p_description, '')), ''),
          coalesce(p_icon, ''), coalesce(nullif(btrim(coalesce(p_color, '')), ''), '#e63946'),
          auth.uid())
  returning id into v_id;
  return v_id;
end;
$$;

revoke all on function public.create_badge(text, text, text, text) from public;
grant execute on function public.create_badge(text, text, text, text) to anon, authenticated;

create or replace function public.award_badge(p_profile_id uuid, p_badge_id uuid)
returns void
language plpgsql
security definer
set search_path = public
as $$
begin
  if not public.is_admin_or_owner() then
    raise exception 'admin/owner only';
  end if;
  insert into public.profile_badges (profile_id, badge_id, awarded_by)
  values (p_profile_id, p_badge_id, auth.uid())
  on conflict (profile_id, badge_id) do nothing;
end;
$$;

revoke all on function public.award_badge(uuid, uuid) from public;
grant execute on function public.award_badge(uuid, uuid) to anon, authenticated;

create or replace function public.revoke_badge(p_profile_id uuid, p_badge_id uuid)
returns void
language plpgsql
security definer
set search_path = public
as $$
begin
  if not public.is_admin_or_owner() then
    raise exception 'admin/owner only';
  end if;
  delete from public.profile_badges
   where profile_id = p_profile_id and badge_id = p_badge_id;
end;
$$;

revoke all on function public.revoke_badge(uuid, uuid) from public;
grant execute on function public.revoke_badge(uuid, uuid) to anon, authenticated;
