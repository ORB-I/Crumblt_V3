-- Crumblt Phase 3 hardening - server-authoritative room publishing, friendship
-- transitions and account bridge (W4-1/W4-2/W4-3, also closes W4-4 room_instances
-- spoofing, W4-5 punished-user writes, W4-8 terminated-owner listings,
-- W4-9 unlisted enumeration, W4-13 remove-listing and W4-17 play records).
--
-- Run AFTER security_hardening_patch.sql. Idempotent; run the whole file as a
-- new query in Supabase Dashboard -> SQL Editor.
--
-- Before publishing from Studio/Client, configure the same 64-lowercase-hex
-- HMAC secret in BOTH places (never commit the real value):
--   1. Host-local supervisor.local.json: "publish_receipt_secret": "<64 hex>"
--      (or env CRUMBLT_PUBLISH_RECEIPT_SECRET / --publish-receipt-secret-file).
--   2. SQL Editor (replace <64 hex>):
--        insert into crumblt_private.publish_receipt_secret (id, secret)
--        values (true, '<64 hex>')
--        on conflict (id) do update set secret = excluded.secret;
-- The supervisor signs (room_id, uploader) with HMAC-SHA256; the database
-- verifies that receipt before linking/publishing a room. Without the secret,
-- publish claims fail closed (invalid_publish_receipt).

create schema if not exists crumblt_private;
revoke all on schema crumblt_private from public, anon, authenticated;

create table if not exists crumblt_private.publish_receipt_secret (
  id boolean primary key default true constraint publish_receipt_secret_single check (id),
  secret text not null constraint publish_receipt_secret_format check (secret ~ '^[0-9a-f]{64}$')
);
alter table crumblt_private.publish_receipt_secret enable row level security;
revoke all on table crumblt_private.publish_receipt_secret from public, anon, authenticated;

-- Trusted room listings carry a verification timestamp set only by the RPC
-- below. Existing legacy rows start unverified and must be re-claimed with a
-- valid supervisor receipt before they can be published/made public.
alter table public.games add column if not exists room_verified_at timestamptz;

-- Canonical unordered friendship pair + per-side block flags.
alter table public.friendships add column if not exists requester_blocked boolean not null default false;
alter table public.friendships add column if not exists addressee_blocked boolean not null default false;

-- Repair legacy duplicate directional rows before adding the unordered-pair
-- unique index. blocked > accepted > pending wins; blocks from either side are
-- merged onto the surviving row.
do $$
declare
  r record;
  v_winner uuid;
  v_winner_requester uuid;
  v_blocked boolean;
begin
  for r in
    select least(requester_id, addressee_id) as lo,
           greatest(requester_id, addressee_id) as hi
      from public.friendships
     group by 1, 2
    having count(*) > 1
  loop
    select f.id, f.requester_id
      into v_winner, v_winner_requester
      from public.friendships f
     where least(f.requester_id, f.addressee_id) = r.lo
       and greatest(f.requester_id, f.addressee_id) = r.hi
     order by case f.status when 'blocked' then 0 when 'accepted' then 1 else 2 end,
              f.updated_at desc nulls last, f.created_at desc nulls last, f.id
     limit 1;

    select exists (
      select 1 from public.friendships f
       where least(f.requester_id, f.addressee_id) = r.lo
         and greatest(f.requester_id, f.addressee_id) = r.hi
         and f.status = 'blocked'
    ) into v_blocked;

    if v_blocked then
      update public.friendships
         set status = 'blocked',
             requester_blocked = (requester_blocked or exists (
               select 1 from public.friendships f
                where least(f.requester_id, f.addressee_id) = r.lo
                  and greatest(f.requester_id, f.addressee_id) = r.hi
                  and f.status = 'blocked' and f.requester_id = v_winner_requester)),
             addressee_blocked = (addressee_blocked or exists (
               select 1 from public.friendships f
                where least(f.requester_id, f.addressee_id) = r.lo
                  and greatest(f.requester_id, f.addressee_id) = r.hi
                  and f.status = 'blocked' and f.addressee_id = v_winner_requester))
       where id = v_winner;
    end if;

    delete from public.friendships f
     where least(f.requester_id, f.addressee_id) = r.lo
       and greatest(f.requester_id, f.addressee_id) = r.hi
       and f.id <> v_winner;
  end loop;
end;
$$;

create unique index if not exists friendships_unordered_pair_uidx
  on public.friendships ((least(requester_id, addressee_id)), (greatest(requester_id, addressee_id)));

-- Legacy blocked rows predate the per-side flags: treat the requester as the
-- blocker unless a side flag was already recorded.
update public.friendships
   set requester_blocked = true
 where status = 'blocked' and not requester_blocked and not addressee_blocked;

-- ---------------------------------------------------------------------------
-- 1. Remove direct write paths for protected tables.
-- ---------------------------------------------------------------------------
-- Only receipt-verified room listings may be visible to anyone other than
-- their owner. Legacy rows created before this patch stay hidden until the
-- owner re-claims them through claim_supervisor_room() with a valid receipt.
-- Public listings also require a non-terminated owner (W4-8). "Unlisted"
-- games are NOT enumerable by every signed-in account (W4-9): only the
-- owner and staff can read them.
drop policy if exists games_select_public on public.games;
create policy games_select_public on public.games for select using (
  (room_verified_at is not null and status = 'published' and visibility = 'public'
   and public.profile_is_public(owner_id))
  or (room_verified_at is not null and status = 'published' and visibility = 'unlisted'
      and public.is_moderator_or_admin())
  or auth.uid() = owner_id
);

drop policy if exists room_instances_select_own_or_public on public.room_instances;
create policy room_instances_select_own_or_public on public.room_instances for select using (
  auth.uid() = owner_id
  or exists (
    select 1 from public.games g
     where g.id = room_instances.game_id
       and g.room_verified_at is not null
       and g.status = 'published'
       and g.visibility = 'public'
       and public.profile_is_public(g.owner_id)
  )
);

drop policy if exists games_insert_own on public.games;
drop policy if exists games_update_own on public.games;
drop policy if exists games_delete_own on public.games;
drop policy if exists friendships_insert_requester on public.friendships;
drop policy if exists friendships_update_pair on public.friendships;
drop policy if exists friendships_delete_pair on public.friendships;
drop policy if exists room_memberships_insert_own on public.room_memberships;
drop policy if exists room_memberships_update_own on public.room_memberships;
drop policy if exists room_memberships_delete_own on public.room_memberships;
drop policy if exists room_instances_insert_own on public.room_instances;
drop policy if exists room_instances_update_own on public.room_instances;
drop policy if exists room_instances_delete_own on public.room_instances;

revoke all on table public.games from public, anon, authenticated;
grant select on table public.games to anon, authenticated;

revoke all on table public.friendships from public, anon, authenticated;
grant select on table public.friendships to authenticated;

revoke all on table public.room_memberships from public, anon, authenticated;
grant select on table public.room_memberships to authenticated;

revoke all on table public.room_instances from public, anon, authenticated;
grant select on table public.room_instances to anon, authenticated;

-- ---------------------------------------------------------------------------
-- 2. Publish receipt verifier + trusted room listing RPCs.
-- ---------------------------------------------------------------------------
create or replace function public.verify_supervisor_publish_receipt(
  p_room_id text, p_uploader text, p_receipt text)
returns boolean
language plpgsql
stable
security definer
set search_path = public, extensions, pg_temp
as $$
declare
  v_secret text;
  v_expected text;
begin
  if p_room_id is null or p_room_id !~ '^[A-Za-z0-9_-]{1,64}$' then return false; end if;
  if p_uploader is null or p_uploader !~ '^sb-[0-9a-f]{16}$' then return false; end if;
  if p_receipt is null or p_receipt !~ '^[0-9a-f]{64}$' then return false; end if;
  select s.secret into v_secret
    from crumblt_private.publish_receipt_secret s
   where s.id = true;
  if v_secret is null then return false; end if;
  v_expected := encode(
    hmac(
      convert_to('crumblt-publish-v1' || E'\n' || p_room_id || E'\n' || p_uploader, 'UTF8'),
      convert_to(v_secret, 'UTF8'),
      'sha256'),
    'hex');
  return v_expected = p_receipt;
end;
$$;
revoke all on function public.verify_supervisor_publish_receipt(text, text, text) from public, anon, authenticated;

-- Account bridge: supervisor_user_id is ALWAYS derived server-side from
-- auth.uid(); request bodies can no longer choose/overwrite it.
create or replace function public.ensure_room_membership(p_device_token_hash text default null)
returns jsonb
language plpgsql
security definer
set search_path = public, extensions, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_hash text := nullif(lower(btrim(coalesce(p_device_token_hash, ''))), '');
  v_sup text;
  v_conflict uuid;
  v_existing uuid;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if v_hash is not null and v_hash !~ '^[0-9a-f]{64}$' then
    raise exception 'invalid_device_token_hash' using errcode = '22023';
  end if;
  if not exists (
    select 1 from public.profiles p
     where p.id = v_uid and p.terminated_at is null
  ) or public.caller_is_punished() then
    raise exception 'account_unavailable' using errcode = '42501';
  end if;

  v_sup := 'sb-' || substr(encode(digest(v_uid::text, 'sha256'), 'hex'), 1, 16);

  select m.profile_id into v_conflict
    from public.room_memberships m
   where m.supervisor_user_id = v_sup and m.profile_id <> v_uid
   limit 1;
  if v_conflict is not null then
    raise exception 'supervisor_identity_conflict' using errcode = '23505';
  end if;

  select m.profile_id into v_existing
    from public.room_memberships m
   where m.profile_id = v_uid
   for update;
  if v_existing is not null then
    update public.room_memberships
       set supervisor_user_id = v_sup,
           device_token_hash = coalesce(v_hash, device_token_hash)
     where profile_id = v_uid;
  else
    insert into public.room_memberships (profile_id, supervisor_user_id, device_token_hash)
    values (v_uid, v_sup, v_hash);
  end if;

  return jsonb_build_object('supervisor_user_id', v_sup);
end;
$$;
revoke all on function public.ensure_room_membership(text) from public, anon, authenticated;
grant execute on function public.ensure_room_membership(text) to authenticated;

-- Claim/link a supervisor room only with a valid receipt for this caller's
-- supervisor identity. Updates only the title and instance status on later
-- syncs; status/visibility changes go through set_game_state().
create or replace function public.claim_supervisor_room(
  p_supervisor_room_id text,
  p_room_name text,
  p_publish_receipt text,
  p_instance_status text default 'uploaded')
returns jsonb
language plpgsql
security definer
set search_path = public, extensions, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_sup text;
  v_title text;
  v_status text := lower(coalesce(nullif(btrim(coalesce(p_instance_status, '')), ''), 'uploaded'));
  v_game_id uuid;
  v_owner uuid;
  v_instance_status text;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if public.caller_is_punished() then
    raise exception 'account_punished' using errcode = '42501';
  end if;
  if p_supervisor_room_id is null or p_supervisor_room_id !~ '^[A-Za-z0-9_-]{1,64}$' then
    raise exception 'invalid_room_id' using errcode = '22023';
  end if;
  if v_status not in ('uploaded', 'faulted', 'deleted') then
    raise exception 'invalid_instance_status' using errcode = '22023';
  end if;
  v_title := left(coalesce(nullif(btrim(coalesce(p_room_name, '')), ''), 'Untitled room'), 80);
  if char_length(v_title) < 1 then
    raise exception 'invalid_room_name' using errcode = '22023';
  end if;

  v_sup := 'sb-' || substr(encode(digest(v_uid::text, 'sha256'), 'hex'), 1, 16);
  if not public.verify_supervisor_publish_receipt(p_supervisor_room_id, v_sup, p_publish_receipt) then
    raise exception 'invalid_publish_receipt' using errcode = '42501';
  end if;

  select g.id, g.owner_id into v_game_id, v_owner
    from public.games g
   where g.supervisor_room_id = p_supervisor_room_id
   for update;
  if found then
    if v_owner <> v_uid then
      raise exception 'room_already_claimed' using errcode = '42501';
    end if;
    update public.games
       set title = v_title,
           room_verified_at = now()
     where id = v_game_id;
  else
    insert into public.games (owner_id, title, supervisor_room_id, status, visibility, room_verified_at)
    values (v_uid, v_title, p_supervisor_room_id, 'published', 'private', now())
    returning id into v_game_id;
  end if;

  select ri.owner_id, ri.status into v_owner, v_instance_status
    from public.room_instances ri
   where ri.supervisor_room_id = p_supervisor_room_id
   for update;
  if found then
    if v_owner <> v_uid then
      raise exception 'room_already_claimed' using errcode = '42501';
    end if;
    update public.room_instances
       set game_id = v_game_id,
           status = case when status = 'deleted' then 'deleted' else v_status end
     where supervisor_room_id = p_supervisor_room_id;
  else
    insert into public.room_instances (game_id, owner_id, supervisor_room_id, status)
    values (v_game_id, v_uid, p_supervisor_room_id, v_status);
  end if;

  return jsonb_build_object('game_id', v_game_id, 'supervisor_room_id', p_supervisor_room_id);
end;
$$;
revoke all on function public.claim_supervisor_room(text, text, text, text) from public, anon, authenticated;
grant execute on function public.claim_supervisor_room(text, text, text, text) to authenticated;

create or replace function public.mark_room_instance_deleted(p_supervisor_room_id text)
returns jsonb
language plpgsql
security definer
set search_path = public, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_updated integer := 0;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if public.caller_is_punished() then
    raise exception 'account_punished' using errcode = '42501';
  end if;
  if not exists (
    select 1 from public.games g
     where g.owner_id = v_uid
       and g.supervisor_room_id = p_supervisor_room_id
  ) then
    raise exception 'game_not_found' using errcode = '42501';
  end if;
  update public.room_instances
     set status = 'deleted'
   where owner_id = v_uid and supervisor_room_id = p_supervisor_room_id;
  get diagnostics v_updated = row_count;
  return jsonb_build_object('updated', v_updated);
end;
$$;
revoke all on function public.mark_room_instance_deleted(text) from public, anon, authenticated;
grant execute on function public.mark_room_instance_deleted(text) to authenticated;

create or replace function public.create_game_draft(
  p_title text, p_description text default null)
returns jsonb
language plpgsql
security definer
set search_path = public, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_title text := btrim(coalesce(p_title, ''));
  v_description text := nullif(btrim(coalesce(p_description, '')), '');
  v_id uuid;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if public.caller_is_punished() then
    raise exception 'account_punished' using errcode = '42501';
  end if;
  if char_length(v_title) < 1 or char_length(v_title) > 80 then
    raise exception 'invalid_title' using errcode = '22023';
  end if;
  if v_description is not null and char_length(v_description) > 2000 then
    raise exception 'description_too_long' using errcode = '22023';
  end if;
  insert into public.games (owner_id, title, description, status, visibility)
  values (v_uid, v_title, v_description, 'draft', 'private')
  returning id into v_id;
  return jsonb_build_object('id', v_id);
end;
$$;
revoke all on function public.create_game_draft(text, text) from public, anon, authenticated;
grant execute on function public.create_game_draft(text, text) to authenticated;

create or replace function public.set_game_state(
  p_game_id uuid,
  p_status text default null,
  p_visibility text default null)
returns jsonb
language plpgsql
security definer
set search_path = public, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_owner uuid;
  v_room_id text;
  v_verified timestamptz;
  v_status text;
  v_visibility text;
  v_new_status text;
  v_new_visibility text;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if public.caller_is_punished() then
    raise exception 'account_punished' using errcode = '42501';
  end if;
  select g.owner_id, g.supervisor_room_id, g.room_verified_at, g.status, g.visibility
    into v_owner, v_room_id, v_verified, v_status, v_visibility
    from public.games g
   where g.id = p_game_id
   for update;
  if not found or v_owner <> v_uid then
    raise exception 'game_not_found' using errcode = '42501';
  end if;

  v_new_status := coalesce(nullif(lower(btrim(coalesce(p_status, ''))), ''), v_status);
  v_new_visibility := coalesce(nullif(lower(btrim(coalesce(p_visibility, ''))), ''), v_visibility);
  if v_new_status not in ('draft', 'published', 'archived') then
    raise exception 'invalid_game_status' using errcode = '22023';
  end if;
  if v_new_visibility not in ('private', 'unlisted', 'public') then
    raise exception 'invalid_game_visibility' using errcode = '22023';
  end if;

  if v_new_status <> 'published' then
    v_new_visibility := 'private';
  end if;
  if v_new_status = 'published' or v_new_visibility in ('unlisted', 'public') then
    if v_room_id is null or v_verified is null then
      raise exception 'room_not_verified' using errcode = '42501';
    end if;
  end if;
  if v_new_visibility in ('unlisted', 'public') and v_new_status <> 'published' then
    raise exception 'game_not_published' using errcode = '22023';
  end if;

  update public.games
     set status = v_new_status,
         visibility = v_new_visibility
   where id = p_game_id;
  return jsonb_build_object('id', p_game_id, 'status', v_new_status, 'visibility', v_new_visibility);
end;
$$;
revoke all on function public.set_game_state(uuid, text, text) from public, anon, authenticated;
grant execute on function public.set_game_state(uuid, text, text) to authenticated;

create or replace function public.remove_game_listing(p_game_id uuid)
returns jsonb
language plpgsql
security definer
set search_path = public, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_room_id text;
  v_owner uuid;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if public.caller_is_punished() then
    raise exception 'account_punished' using errcode = '42501';
  end if;
  select g.owner_id, g.supervisor_room_id into v_owner, v_room_id
    from public.games g where g.id = p_game_id for update;
  if not found or v_owner <> v_uid then
    raise exception 'game_not_found' using errcode = '42501';
  end if;
  update public.games
     set status = 'draft', visibility = 'private'
   where id = p_game_id;
  if v_room_id is not null then
    delete from public.room_instances
     where owner_id = v_uid and supervisor_room_id = v_room_id;
  end if;
  return jsonb_build_object('id', p_game_id);
end;
$$;
revoke all on function public.remove_game_listing(uuid) from public, anon, authenticated;
grant execute on function public.remove_game_listing(uuid) to authenticated;

-- ---------------------------------------------------------------------------
-- 3. Friendship RPCs (RPC-only transitions, unordered pair, block checks).
-- ---------------------------------------------------------------------------
create or replace function public.send_friend_request(p_target_id uuid)
returns jsonb
language plpgsql
security definer
set search_path = public, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_row public.friendships%rowtype;
  v_id uuid;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if public.caller_is_punished() then
    raise exception 'account_punished' using errcode = '42501';
  end if;
  if p_target_id is null or p_target_id = v_uid then
    raise exception 'invalid_friend_target' using errcode = '22023';
  end if;
  if not exists (
    select 1 from public.profiles p
     where p.id = p_target_id and p.terminated_at is null
  ) then
    raise exception 'profile_not_found' using errcode = 'P0002';
  end if;

  select f.* into v_row
    from public.friendships f
   where least(f.requester_id, f.addressee_id) = least(v_uid, p_target_id)
     and greatest(f.requester_id, f.addressee_id) = greatest(v_uid, p_target_id)
   for update;
  if found then
    if v_row.status = 'blocked' or v_row.requester_blocked or v_row.addressee_blocked then
      raise exception 'friend_request_blocked' using errcode = '42501';
    end if;
    if v_row.status = 'accepted' then
      raise exception 'already_friends' using errcode = '23505';
    end if;
    return jsonb_build_object(
      'id', v_row.id,
      'status', v_row.status,
      'direction', case when v_row.requester_id = v_uid then 'outgoing' else 'incoming' end);
  end if;

  insert into public.friendships (requester_id, addressee_id, status)
  values (v_uid, p_target_id, 'pending')
  returning id into v_id;
  return jsonb_build_object('id', v_id, 'status', 'pending', 'direction', 'outgoing');
end;
$$;
revoke all on function public.send_friend_request(uuid) from public, anon, authenticated;
grant execute on function public.send_friend_request(uuid) to authenticated;

create or replace function public.respond_friend_request(p_friendship_id uuid, p_action text)
returns jsonb
language plpgsql
security definer
set search_path = public, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_action text := lower(btrim(coalesce(p_action, '')));
  v_row public.friendships%rowtype;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if public.caller_is_punished() then
    raise exception 'account_punished' using errcode = '42501';
  end if;
  select f.* into v_row from public.friendships f where f.id = p_friendship_id for update;
  if not found then
    raise exception 'friend_request_not_found' using errcode = 'P0002';
  end if;
  if v_action = 'accept' then
    if v_uid <> v_row.addressee_id or v_row.status <> 'pending' then
      raise exception 'friend_action_not_allowed' using errcode = '42501';
    end if;
    if v_row.requester_blocked or v_row.addressee_blocked then
      raise exception 'friend_request_blocked' using errcode = '42501';
    end if;
    update public.friendships set status = 'accepted' where id = v_row.id;
    return jsonb_build_object('id', v_row.id, 'status', 'accepted');
  elsif v_action = 'reject' then
    if v_uid <> v_row.addressee_id or v_row.status <> 'pending' then
      raise exception 'friend_action_not_allowed' using errcode = '42501';
    end if;
    delete from public.friendships where id = v_row.id;
    return jsonb_build_object('id', v_row.id, 'status', 'rejected');
  elsif v_action = 'cancel' then
    if v_uid <> v_row.requester_id or v_row.status <> 'pending' then
      raise exception 'friend_action_not_allowed' using errcode = '42501';
    end if;
    delete from public.friendships where id = v_row.id;
    return jsonb_build_object('id', v_row.id, 'status', 'cancelled');
  elsif v_action = 'block' then
    if v_uid = v_row.requester_id then
      update public.friendships
         set status = 'blocked', requester_blocked = true
       where id = v_row.id;
    elsif v_uid = v_row.addressee_id then
      update public.friendships
         set status = 'blocked', addressee_blocked = true
       where id = v_row.id;
    else
      raise exception 'friend_action_not_allowed' using errcode = '42501';
    end if;
    return jsonb_build_object('id', v_row.id, 'status', 'blocked');
  end if;
  raise exception 'invalid_friend_action' using errcode = '22023';
end;
$$;
revoke all on function public.respond_friend_request(uuid, text) from public, anon, authenticated;
grant execute on function public.respond_friend_request(uuid, text) to authenticated;

create or replace function public.block_user(p_target_id uuid)
returns jsonb
language plpgsql
security definer
set search_path = public, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_row public.friendships%rowtype;
  v_id uuid;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  if public.caller_is_punished() then
    raise exception 'account_punished' using errcode = '42501';
  end if;
  if p_target_id is null or p_target_id = v_uid then
    raise exception 'invalid_block_target' using errcode = '22023';
  end if;
  if not exists (select 1 from public.profiles p where p.id = p_target_id and p.terminated_at is null) then
    raise exception 'profile_not_found' using errcode = 'P0002';
  end if;
  select f.* into v_row
    from public.friendships f
   where least(f.requester_id, f.addressee_id) = least(v_uid, p_target_id)
     and greatest(f.requester_id, f.addressee_id) = greatest(v_uid, p_target_id)
   for update;
  if found then
    update public.friendships
       set status = 'blocked',
           requester_blocked = requester_blocked or (v_uid = requester_id),
           addressee_blocked = addressee_blocked or (v_uid = addressee_id)
     where id = v_row.id;
    return jsonb_build_object('id', v_row.id, 'status', 'blocked');
  end if;
  insert into public.friendships (requester_id, addressee_id, status, requester_blocked)
  values (v_uid, p_target_id, 'blocked', true)
  returning id into v_id;
  return jsonb_build_object('id', v_id, 'status', 'blocked');
end;
$$;
revoke all on function public.block_user(uuid) from public, anon, authenticated;
grant execute on function public.block_user(uuid) to authenticated;

create or replace function public.unblock_user(p_target_id uuid)
returns jsonb
language plpgsql
security definer
set search_path = public, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_row public.friendships%rowtype;
  v_req_blocked boolean;
  v_addr_blocked boolean;
begin
  if v_uid is null then
    raise exception 'not_authenticated' using errcode = '28000';
  end if;
  select f.* into v_row
    from public.friendships f
   where least(f.requester_id, f.addressee_id) = least(v_uid, p_target_id)
     and greatest(f.requester_id, f.addressee_id) = greatest(v_uid, p_target_id)
   for update;
  if not found then
    raise exception 'friend_request_not_found' using errcode = 'P0002';
  end if;
  if v_uid = v_row.requester_id then
    v_req_blocked := false;
    v_addr_blocked := v_row.addressee_blocked;
  elsif v_uid = v_row.addressee_id then
    v_req_blocked := v_row.requester_blocked;
    v_addr_blocked := false;
  else
    raise exception 'friend_action_not_allowed' using errcode = '42501';
  end if;
  if not v_req_blocked and not v_addr_blocked then
    delete from public.friendships where id = v_row.id;
    return jsonb_build_object('status', 'unblocked');
  end if;
  update public.friendships
     set requester_blocked = v_req_blocked,
         addressee_blocked = v_addr_blocked,
         status = 'blocked'
   where id = v_row.id;
  return jsonb_build_object('status', 'blocked');
end;
$$;
revoke all on function public.unblock_user(uuid) from public, anon, authenticated;
grant execute on function public.unblock_user(uuid) to authenticated;

-- ---------------------------------------------------------------------------
-- 4. Play history: only supervisor-signed receipts for live tunnels (W4-17,
--    pentest #9600). The supervisor mints a short-lived HMAC receipt only
--    when the caller's supervisor identity (sb-...) has an active tunnel to
--    the room. Every failure raises the same 'play not allowed' error
--    (42501) so room IDs cannot be enumerated through error messages.
-- ---------------------------------------------------------------------------
drop function if exists public.record_play(text);
create or replace function public.record_play(
  p_supervisor_room_id text, p_issued_at bigint, p_play_receipt text)
returns void
language plpgsql
security definer
set search_path = public, extensions, pg_temp
as $$
declare
  v_uid uuid := auth.uid();
  v_sb text;
  v_secret text;
  v_expected text;
begin
  if v_uid is null then
    raise exception 'play not allowed' using errcode = '42501';
  end if;
  if public.caller_is_punished() then
    raise exception 'play not allowed' using errcode = '42501';
  end if;
  if p_supervisor_room_id is null
     or p_supervisor_room_id !~ '^[A-Za-z0-9_-]{1,64}$' then
    raise exception 'play not allowed' using errcode = '42501';
  end if;
  if p_issued_at is null
     or p_issued_at < extract(epoch from now())::bigint - 600
     or p_issued_at > extract(epoch from now())::bigint + 120 then
    raise exception 'play not allowed' using errcode = '42501';
  end if;
  if p_play_receipt is null or p_play_receipt !~ '^[0-9a-f]{64}$' then
    raise exception 'play not allowed' using errcode = '42501';
  end if;
  v_sb := 'sb-' || substr(encode(digest(v_uid::text, 'sha256'), 'hex'), 1, 16);
  select s.secret into v_secret
    from crumblt_private.publish_receipt_secret s
   where s.id = true;
  if v_secret is null then
    raise exception 'play not allowed' using errcode = '42501';
  end if;
  v_expected := encode(
    hmac(
      convert_to('crumblt-play-v1' || E'\n' || p_supervisor_room_id || E'\n' ||
                 v_sb || E'\n' || p_issued_at::text, 'UTF8'),
      convert_to(v_secret, 'UTF8'),
      'sha256'),
    'hex');
  if v_expected <> p_play_receipt then
    raise exception 'play not allowed' using errcode = '42501';
  end if;
  if not exists (
    select 1 from public.games g
     where g.supervisor_room_id = p_supervisor_room_id
       and g.status = 'published'
       and g.room_verified_at is not null
  ) then
    raise exception 'play not allowed' using errcode = '42501';
  end if;
  insert into public.play_history (profile_id, supervisor_room_id, played_at)
  values (v_uid, p_supervisor_room_id, now())
  on conflict (profile_id, supervisor_room_id)
  do update set played_at = now();
end;
$$;
revoke all on function public.record_play(text, bigint, text) from public, anon, authenticated;
grant execute on function public.record_play(text, bigint, text) to authenticated;

-- Make PostgREST pick up the new RPCs and column grants immediately.
notify pgrst, 'reload schema';
