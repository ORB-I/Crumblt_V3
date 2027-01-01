-- Phase 3 play history + exact public friend counts.
-- Run once in the Supabase SQL Editor (Dashboard -> SQL Editor -> New query).
-- Idempotent: safe to re-run.
--
-- play_history powers the dashboard "Recently Played" panel and the
-- profile "Played" stat. The native client records a row after a
-- successful room join (via record_play below). Rows are private:
-- you only ever read your own history.

create table if not exists public.play_history (
  id uuid primary key default gen_random_uuid(),
  profile_id uuid not null references public.profiles (id) on delete cascade,
  supervisor_room_id text not null,
  played_at timestamptz not null default now(),
  constraint play_history_room_len check (char_length(supervisor_room_id) between 1 and 64)
);

-- One row per (profile, room): replays refresh played_at instead of
-- spamming duplicates, so "Recently Played" stays tidy.
create unique index if not exists play_history_profile_room_uidx
  on public.play_history (profile_id, supervisor_room_id);
create index if not exists play_history_profile_idx
  on public.play_history (profile_id, played_at desc);

alter table public.play_history enable row level security;

drop policy if exists play_history_select_own on public.play_history;
create policy play_history_select_own on public.play_history
  for select using (auth.uid() = profile_id);

-- Writes are RPC-only: no direct insert/update/delete policies or table
-- privileges. Clients can only record a play for themselves through
-- record_play(), which validates that the room is a published game, so
-- play counts cannot be inflated with arbitrary room ids.
drop policy if exists play_history_insert_own on public.play_history;
drop policy if exists play_history_update_own on public.play_history;
drop policy if exists play_history_delete_own on public.play_history;

revoke all on table public.play_history from public, anon, authenticated;
grant select on table public.play_history to authenticated;

-- Record (or refresh) a play. SECURITY DEFINER so the native client
-- can upsert without juggling RLS edge cases; it only ever writes for
-- the authenticated caller (auth.uid()), guests have no uid and get an
-- error they can safely ignore. Executable by anon + authenticated
-- (anon calls fail the auth.uid() check, which is fine: the client
-- only calls this with a signed-in session).
create or replace function public.record_play(p_supervisor_room_id text)
returns void
language plpgsql
security definer
set search_path = public
as $$
declare
  v_uid uuid := auth.uid();
begin
  if v_uid is null then
    raise exception 'not signed in';
  end if;
  if p_supervisor_room_id is null or char_length(p_supervisor_room_id) = 0
     or char_length(p_supervisor_room_id) > 64 then
    raise exception 'invalid supervisor room id';
  end if;
  if public.caller_is_punished() then
    raise exception 'account is suspended or banned';
  end if;
  if not exists (
    select 1 from public.games g
     where g.supervisor_room_id = p_supervisor_room_id
       and g.status = 'published'
  ) then
    raise exception 'room not found or not published';
  end if;
  insert into public.play_history (profile_id, supervisor_room_id, played_at)
  values (v_uid, p_supervisor_room_id, now())
  on conflict (profile_id, supervisor_room_id)
  do update set played_at = now();
end;
$$;

revoke all on function public.record_play(text) from public;
grant execute on function public.record_play(text) to anon, authenticated;

-- Exact public friend count. friendships RLS lets you only see rows
-- involving yourself, so other people's profile stats would
-- undercount. This SECURITY DEFINER function returns the true
-- accepted-friend total for any profile (counts only, leaks nothing
-- else: no usernames, no pending/blocked).
create or replace function public.friend_count(p_profile_id uuid)
returns bigint
language sql
security definer
stable
set search_path = public
as $$
  select count(*)::bigint
  from public.friendships
  where status = 'accepted'
    and (requester_id = p_profile_id or addressee_id = p_profile_id);
$$;

revoke all on function public.friend_count(uuid) from public;
grant execute on function public.friend_count(uuid) to anon, authenticated;

-- Exact public played count (distinct rooms played), matching
-- friend_count: counts only, safe for anon profile views.
create or replace function public.played_count(p_profile_id uuid)
returns bigint
language sql
security definer
stable
set search_path = public
as $$
  select count(distinct supervisor_room_id)::bigint
  from public.play_history
  where profile_id = p_profile_id;
$$;

revoke all on function public.played_count(uuid) from public;
grant execute on function public.played_count(uuid) to anon, authenticated;
