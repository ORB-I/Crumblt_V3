-- Crumblt Phase 3 - Supabase schema (paste whole file into Supabase Dashboard -> SQL Editor -> New query -> Run)
-- Tables: profiles, games, friendships, room_memberships (bridge), room_instances
-- Bridge: supervisor ownership = token.user_id == room.uploaded_by, so a website account owns a room
-- when room_memberships links profiles.id -> supervisor_user_id and uploads use uploaded_by = that value.
-- device_token_hash stores sha256 hex ONLY, never the raw token.

create extension if not exists "pgcrypto";

create table if not exists public.profiles (
  id uuid primary key references auth.users (id) on delete cascade,
  username text not null unique constraint profiles_username_len check (char_length(username) between 3 and 24),
  display_name text,
  avatar_url text,
  bio text,
  created_at timestamptz not null default now(),
  updated_at timestamptz not null default now()
);

create or replace function public.touch_updated_at()
returns trigger language plpgsql as $$
begin
  new.updated_at = now();
  return new;
end;
$$;

drop trigger if exists profiles_touch on public.profiles;
create trigger profiles_touch before update on public.profiles
  for each row execute function public.touch_updated_at();

create or replace function public.handle_new_user()
returns trigger language plpgsql security definer set search_path = public as $$
declare
  base text;
  candidate text;
  suffix int := 0;
begin
  base := coalesce(nullif(split_part(new.email, '@', 1), ''), 'user');
  base := lower(regexp_replace(base, '[^a-z0-9_]', '_', 'g'));
  if char_length(base) < 3 then base := base || '___'; end if;
  base := left(base, 20);
  candidate := base;
  while exists (select 1 from public.profiles where username = candidate) loop
    suffix := suffix + 1;
    candidate := left(base, 24 - char_length(suffix::text)) || suffix::text;
  end loop;
  insert into public.profiles (id, username) values (new.id, candidate)
  on conflict (id) do nothing;
  return new;
end;
$$;

drop trigger if exists on_auth_user_created on auth.users;
create trigger on_auth_user_created after insert on auth.users
  for each row execute function public.handle_new_user();

create table if not exists public.games (
  id uuid primary key default gen_random_uuid(),
  owner_id uuid not null references public.profiles (id) on delete cascade,
  title text not null constraint games_title_len check (char_length(title) between 1 and 80),
  description text,
  supervisor_room_id text,
  status text not null default 'draft' constraint games_status check (status in ('draft', 'published', 'archived')),
  visibility text not null default 'private' constraint games_visibility check (visibility in ('private', 'unlisted', 'public')),
  thumbnail_url text,
  created_at timestamptz not null default now(),
  updated_at timestamptz not null default now()
);

drop trigger if exists games_touch on public.games;
create trigger games_touch before update on public.games
  for each row execute function public.touch_updated_at();

create unique index if not exists games_supervisor_room_uidx on public.games (supervisor_room_id) where supervisor_room_id is not null;
create index if not exists games_owner_idx on public.games (owner_id);
create index if not exists games_public_idx on public.games (created_at desc) where status = 'published' and visibility = 'public';

create table if not exists public.friendships (
  id uuid primary key default gen_random_uuid(),
  requester_id uuid not null references public.profiles (id) on delete cascade,
  addressee_id uuid not null references public.profiles (id) on delete cascade,
  status text not null default 'pending' constraint friendships_status check (status in ('pending', 'accepted', 'blocked')),
  created_at timestamptz not null default now(),
  updated_at timestamptz not null default now(),
  constraint friendships_no_self check (requester_id <> addressee_id),
  constraint friendships_pair_uidx unique (requester_id, addressee_id)
);

drop trigger if exists friendships_touch on public.friendships;
create trigger friendships_touch before update on public.friendships
  for each row execute function public.touch_updated_at();

create index if not exists friendships_addressee_idx on public.friendships (addressee_id, status);
create index if not exists friendships_requester_idx on public.friendships (requester_id, status);

create table if not exists public.room_memberships (
  profile_id uuid primary key references public.profiles (id) on delete cascade,
  supervisor_user_id text not null unique constraint room_memberships_sup_uid_len check (char_length(supervisor_user_id) between 1 and 64),
  device_token_hash text constraint room_memberships_hash_len check (device_token_hash is null or char_length(device_token_hash) = 64),
  created_at timestamptz not null default now(),
  updated_at timestamptz not null default now()
);

drop trigger if exists room_memberships_touch on public.room_memberships;
create trigger room_memberships_touch before update on public.room_memberships
  for each row execute function public.touch_updated_at();

create table if not exists public.room_instances (
  id uuid primary key default gen_random_uuid(),
  game_id uuid references public.games (id) on delete set null,
  owner_id uuid not null references public.profiles (id) on delete cascade,
  supervisor_room_id text not null,
  status text not null default 'uploaded' constraint room_instances_status check (status in ('uploaded', 'running', 'stopped', 'deleted', 'faulted')),
  last_seen_at timestamptz,
  created_at timestamptz not null default now(),
  updated_at timestamptz not null default now()
);

drop trigger if exists room_instances_touch on public.room_instances;
create trigger room_instances_touch before update on public.room_instances
  for each row execute function public.touch_updated_at();

create unique index if not exists room_instances_room_uidx on public.room_instances (supervisor_room_id);
create index if not exists room_instances_owner_idx on public.room_instances (owner_id);

alter table public.profiles enable row level security;
alter table public.games enable row level security;
alter table public.friendships enable row level security;
alter table public.room_memberships enable row level security;
alter table public.room_instances enable row level security;

drop policy if exists profiles_select_all on public.profiles;
create policy profiles_select_all on public.profiles for select using (true);
drop policy if exists profiles_update_own on public.profiles;
create policy profiles_update_own on public.profiles for update using (auth.uid() = id) with check (auth.uid() = id);
drop policy if exists profiles_delete_own on public.profiles;
create policy profiles_delete_own on public.profiles for delete using (auth.uid() = id);

drop policy if exists games_select_public on public.games;
create policy games_select_public on public.games for select using (
  (status = 'published' and visibility = 'public')
  or (status = 'published' and visibility = 'unlisted' and auth.uid() is not null)
  or auth.uid() = owner_id
);
drop policy if exists games_insert_own on public.games;
create policy games_insert_own on public.games for insert with check (auth.uid() = owner_id);
drop policy if exists games_update_own on public.games;
create policy games_update_own on public.games for update using (auth.uid() = owner_id) with check (auth.uid() = owner_id);
drop policy if exists games_delete_own on public.games;
create policy games_delete_own on public.games for delete using (auth.uid() = owner_id);

drop policy if exists friendships_select_pair on public.friendships;
create policy friendships_select_pair on public.friendships for select using (auth.uid() = requester_id or auth.uid() = addressee_id);
drop policy if exists friendships_insert_requester on public.friendships;
create policy friendships_insert_requester on public.friendships for insert with check (auth.uid() = requester_id);
drop policy if exists friendships_update_pair on public.friendships;
create policy friendships_update_pair on public.friendships for update using (auth.uid() = requester_id or auth.uid() = addressee_id) with check (auth.uid() = requester_id or auth.uid() = addressee_id);
drop policy if exists friendships_delete_pair on public.friendships;
create policy friendships_delete_pair on public.friendships for delete using (auth.uid() = requester_id or auth.uid() = addressee_id);

drop policy if exists room_memberships_select_own on public.room_memberships;
create policy room_memberships_select_own on public.room_memberships for select using (auth.uid() = profile_id);
drop policy if exists room_memberships_insert_own on public.room_memberships;
create policy room_memberships_insert_own on public.room_memberships for insert with check (auth.uid() = profile_id);
drop policy if exists room_memberships_update_own on public.room_memberships;
create policy room_memberships_update_own on public.room_memberships for update using (auth.uid() = profile_id) with check (auth.uid() = profile_id);
drop policy if exists room_memberships_delete_own on public.room_memberships;
create policy room_memberships_delete_own on public.room_memberships for delete using (auth.uid() = profile_id);

drop policy if exists room_instances_select_own_or_public on public.room_instances;
create policy room_instances_select_own_or_public on public.room_instances for select using (
  auth.uid() = owner_id
  or exists (select 1 from public.games g where g.id = room_instances.game_id and g.status = 'published' and g.visibility = 'public')
);
drop policy if exists room_instances_insert_own on public.room_instances;
create policy room_instances_insert_own on public.room_instances for insert with check (auth.uid() = owner_id);
drop policy if exists room_instances_update_own on public.room_instances;
create policy room_instances_update_own on public.room_instances for update using (auth.uid() = owner_id) with check (auth.uid() = owner_id);
drop policy if exists room_instances_delete_own on public.room_instances;
create policy room_instances_delete_own on public.room_instances for delete using (auth.uid() = owner_id);