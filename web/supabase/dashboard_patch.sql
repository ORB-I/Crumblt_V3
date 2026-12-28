-- Crumblt Phase 3 patch - dashboard (Crumbs wallet + daily claim)
-- Run once in Supabase Dashboard -> SQL Editor (idempotent; safe to re-run).
-- Daily Crumbs: verified-email accounts claim once per day.
--   Day streak 1-6: +10 | Day 7: +50 | Day 8-13: +10 | Day 14+: +100
-- All state lives on profiles; claim_daily_crumbs() is the only writer,
-- callable by the signed-in user over PostgREST RPC (RLS still applies).

alter table public.profiles add column if not exists crumb_balance integer not null default 0;
alter table public.profiles add column if not exists crumb_streak integer not null default 0;
alter table public.profiles add column if not exists last_daily_claim date;
alter table public.profiles add column if not exists crumb_lifetime_earned integer not null default 0;

create or replace function public.claim_daily_crumbs()
returns jsonb
language plpgsql
security definer
set search_path = public
as $$
declare
  p public.profiles%rowtype;
  today date := current_date;
  reward int;
  new_streak int;
begin
  select * into p from public.profiles where id = auth.uid() for update;
  if not found then
    return jsonb_build_object('ok', false, 'error', 'no_profile');
  end if;
  if not p.email_verified then
    return jsonb_build_object('ok', false, 'error', 'email_not_verified',
      'balance', p.crumb_balance, 'streak', p.crumb_streak);
  end if;
  if p.last_daily_claim = today then
    return jsonb_build_object('ok', false, 'error', 'already_claimed',
      'balance', p.crumb_balance, 'streak', p.crumb_streak,
      'next_reward', case when p.crumb_streak % 7 = 0 and p.crumb_streak > 0 then 50
                           when p.crumb_streak >= 14 then 100 else 10 end);
  end if;
  if p.last_daily_claim = today - 1 then
    new_streak := p.crumb_streak + 1;
  else
    new_streak := 1;
  end if;
  reward := case
    when new_streak % 14 = 0 then 100
    when new_streak % 7 = 0 then 50
    else 10
  end;
  update public.profiles
  set crumb_balance = crumb_balance + reward,
      crumb_lifetime_earned = crumb_lifetime_earned + reward,
      crumb_streak = new_streak,
      last_daily_claim = today
  where id = p.id
  returning crumb_balance, crumb_streak into p.crumb_balance, p.crumb_streak;
  return jsonb_build_object('ok', true, 'claimed', reward,
    'balance', p.crumb_balance, 'streak', p.crumb_streak,
    'next_reward', case when (new_streak + 1) % 14 = 0 then 100
                          when (new_streak + 1) % 7 = 0 then 50 else 10 end);
end;
$$;

-- Only signed-in users may call it (execute is granted to authenticated).
revoke all on function public.claim_daily_crumbs() from public;
grant execute on function public.claim_daily_crumbs() to authenticated;