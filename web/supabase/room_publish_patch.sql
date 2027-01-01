-- Games without a supervisor room are drafts only.
--
-- The website dashboard's "Create draft" inserts a games row with
-- supervisor_room_id = null. Studio uploads the room to the supervisor and
-- then links supervisor_room_id. Previously the dashboard let owners mark an
-- unlinked row published/public, so it was listed as a playable game with no
-- room behind it (and never synced to the supervisor). Repair those rows and
-- enforce the invariant in the database.

update public.games
set status = 'draft', visibility = 'private'
where supervisor_room_id is null
  and (status = 'published' or visibility <> 'private');

alter table public.games drop constraint if exists games_requires_supervisor_room;
alter table public.games
  add constraint games_requires_supervisor_room
  check (supervisor_room_id is not null or (status <> 'published' and visibility = 'private'));
