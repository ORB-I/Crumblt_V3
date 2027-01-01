-- Crumblt Phase 4: owner account termination + termination requests.
-- Owner terminate_account(): permanent ban + delisted from public
-- profile lists (profiles are public-read, so 'delisted' = the
-- profile row is flagged terminated and every public surface
-- filters it out; the auth user is NOT deleted, so the ban is
-- enforceable by the supervisor sweep + web sign-out like any ban).
-- Anyone below owner (moderator/admin) can submit a request via
-- submit_termination_request(); only the owner sees the queue
-- (termination_requests()) and resolves it (resolve_termination
-- or terminate straight from the request).

alter table public.profiles
  add column if not exists terminated_at timestamptz;
alter table public.profiles
  add column if not exists terminated_by uuid references public.profiles (id) on delete set null;

create table if not exists public.termination_requests (
  id uuid primary key default gen_random_uuid(),
  target_id uuid not null references public.profiles (id) on delete cascade,
  requested_by uuid not null references public.profiles (id) on delete cascade,
  reason text not null default '' constraint termination_reason_len check (char_length(reason) <= 300),
  created_at timestamptz not null default now(),
  status text not null default 'pending' constraint termination_status check (status in ('pending','approved','rejected','terminated'))
);
create index if not exists termination_requests_status_idx on public.termination_requests (status, created_at desc);
alter table public.termination_requests enable row level security;
-- No direct policies: everything goes through SECURITY DEFINER RPCs below.

create or replace function public.is_owner()
returns boolean language plpgsql stable security definer set search_path = public as $$
begin
  if auth.uid() is null then return false; end if;
  return public.my_role_rank() >= 100;
end; $$;
revoke all on function public.is_owner() from public;
grant execute on function public.is_owner() to anon, authenticated;

-- Owner-only: permanently ban + delist an account. Irreversible by
-- design: there is no unterminate RPC. Supervisors/guard trigger
-- keep roles sane; profile row stays for audit trail.
create or replace function public.terminate_account(p_profile_id uuid, p_reason text)
returns void language plpgsql security definer set search_path = public as $$
declare v_role text;
begin
  if not public.is_owner() then raise exception 'owner only'; end if;
  if auth.uid() = p_profile_id then raise exception 'you cannot terminate your own account'; end if;
  select role into v_role from public.profiles where id = p_profile_id;
  if v_role is null then raise exception 'user not found'; end if;
  if v_role = 'owner' then raise exception 'cannot terminate an owner account'; end if;
  -- permanent ban (supersedes any active punishment)
  perform public.apply_punishment(p_profile_id, 'ban', left(btrim(coalesce(p_reason, 'Account terminated by owner')), 300), null);
  update public.profiles set terminated_at = now(), terminated_by = auth.uid()
   where id = p_profile_id;
  -- Delist every public surface owned by the terminated account: games
  -- become private drafts and room instances are marked deleted. RLS also
  -- hides terminated owners' rows via profile_is_public(owner_id).
  update public.games set status = 'draft', visibility = 'private'
   where owner_id = p_profile_id;
  update public.room_instances set status = 'deleted'
   where owner_id = p_profile_id and status <> 'deleted';
  update public.termination_requests set status = 'terminated'
   where target_id = p_profile_id and status = 'pending';
end; $$;
revoke all on function public.terminate_account(uuid, text) from public;
grant execute on function public.terminate_account(uuid, text) to anon, authenticated;

-- Moderator/admin (anyone below owner with moderation rights)
-- submits a termination request for a lower-ranked account.
create or replace function public.submit_termination_request(p_profile_id uuid, p_reason text)
returns uuid language plpgsql security definer set search_path = public as $$
declare v_id uuid; v_actor integer; v_target integer;
begin
  v_actor := public.my_role_rank();
  if v_actor < 50 then raise exception 'moderator/admin/owner only'; end if;
  if v_actor >= 100 then raise exception 'owners terminate directly; use terminate_account'; end if;
  if auth.uid() = p_profile_id then raise exception 'you cannot request termination of yourself'; end if;
  select public.profile_role_rank(role) into v_target from public.profiles where id = p_profile_id;
  if v_target is null then raise exception 'user not found'; end if;
  if v_actor <= v_target then raise exception 'you can only request termination of someone below your rank'; end if;
  insert into public.termination_requests (target_id, requested_by, reason)
  values (p_profile_id, auth.uid(), left(btrim(coalesce(p_reason, '')), 300))
  returning id into v_id;
  return v_id;
end; $$;
revoke all on function public.submit_termination_request(uuid, text) from public;
grant execute on function public.submit_termination_request(uuid, text) to anon, authenticated;

-- Owner queue: pending termination requests with handles.
create or replace function public.termination_requests()
returns table (id uuid, target_id uuid, target_username text, target_display_name text, requested_by uuid, requester_username text, reason text, created_at timestamptz)
language plpgsql security definer stable set search_path = public as $$
begin
  if not public.is_owner() then return; end if;
  return query
    select r.id, r.target_id, tp.username, tp.display_name, r.requested_by, rp.username,
           r.reason, r.created_at
      from public.termination_requests r
      join public.profiles tp on tp.id = r.target_id
      join public.profiles rp on rp.id = r.requested_by
     where r.status = 'pending'
     order by r.created_at asc;
end; $$;
revoke all on function public.termination_requests() from public;
grant execute on function public.termination_requests() to anon, authenticated;

-- Owner resolves a request: approve = terminate the account,
-- reject = dismiss. (Terminating directly also auto-marks requests.)
create or replace function public.resolve_termination_request(p_request_id uuid, p_approve boolean)
returns void language plpgsql security definer set search_path = public as $$
declare v_target uuid;
begin
  if not public.is_owner() then raise exception 'owner only'; end if;
  select target_id into v_target from public.termination_requests where id = p_request_id and status = 'pending';
  if v_target is null then raise exception 'request not found or already resolved'; end if;
  if p_approve then
    perform public.terminate_account(v_target, 'Terminated (termination request approved)');
  else
    update public.termination_requests set status = 'rejected' where id = p_request_id;
  end if;
end; $$;
revoke all on function public.resolve_termination_request(uuid, boolean) from public;
grant execute on function public.resolve_termination_request(uuid, boolean) to anon, authenticated;
