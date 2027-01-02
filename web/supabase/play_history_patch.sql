-- Phase 3 play history + exact public friend counts.
-- Run once in the Supabase SQL Editor (Dashboard -> SQL Editor -> New query).
-- Idempotent: safe to re-run.
--
-- play_history powers the dashboard "Recently Played" panel and the
-- profile "Played" stat. The native client records a row after a
-- successful room join (via the receipt-gated record_play defined in
-- publish_bridge_patch.sql). Rows are private:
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
-- privileges. Clients can only record a play for themselves through the
-- receipt-gated record_play() defined in publish_bridge_patch.sql (which
-- must run after this file), so play counts cannot be inflated with
-- arbitrary room ids.
drop policy if exists play_history_insert_own on public.play_history;
drop policy if exists play_history_update_own on public.play_history;
drop policy if exists play_history_delete_own on public.play_history;

revoke all on table public.play_history from public, anon, authenticated;
grant select on table public.play_history to authenticated;

-- record_play() is defined in publish_bridge_patch.sql (must run last):
-- it requires a supervisor-signed play receipt (HMAC over the room id,
-- the caller's sb- supervisor id and the issue time) that the supervisor
-- only issues while the caller has a live tunnel to the room. Drop the
-- old unverified 1-arg overload here so re-running this file can never
-- restore it.
drop function if exists public.record_play(text);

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
