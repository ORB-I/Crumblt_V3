-- Crumblt Phase 4: Crumbl Coins (renamed from Crumbs).
-- Balance columns keep their internal names (crumb_*); only the
-- public RPC name changes. claim_daily_coins() is the wallet claim;
-- claim_daily_crumbs() delegates to it for backward compatibility.
-- Still virtual-only: no purchases, no cash-out, no payments.

create or replace function public.claim_daily_coins()
returns jsonb language plpgsql security definer set search_path = public as $$
declare
  p public.profiles%rowtype;
  today date := current_date;
  reward int; new_streak int;
begin
  select * into p from public.profiles where id = auth.uid() for update;
  if not found then return jsonb_build_object('ok', false, 'error', 'no_profile'); end if;
  if not p.email_verified then
    return jsonb_build_object('ok', false, 'error', 'email_not_verified', 'balance', p.crumb_balance, 'streak', p.crumb_streak);
  end if;
  if p.last_daily_claim = today then
    return jsonb_build_object('ok', false, 'error', 'already_claimed', 'balance', p.crumb_balance, 'streak', p.crumb_streak,
      'next_reward', case when p.crumb_streak % 7 = 0 and p.crumb_streak > 0 then 50 when p.crumb_streak >= 14 then 100 else 10 end);
  end if;
  if p.last_daily_claim = today - 1 then new_streak := p.crumb_streak + 1; else new_streak := 1; end if;
  reward := case when new_streak % 14 = 0 then 100 when new_streak % 7 = 0 then 50 else 10 end;
  update public.profiles
  set crumb_balance = crumb_balance + reward, crumb_lifetime_earned = crumb_lifetime_earned + reward,
      crumb_streak = new_streak, last_daily_claim = today
  where id = p.id returning crumb_balance, crumb_streak into p.crumb_balance, p.crumb_streak;
  return jsonb_build_object('ok', true, 'claimed', reward, 'balance', p.crumb_balance, 'streak', p.crumb_streak,
    'next_reward', case when (new_streak + 1) % 14 = 0 then 100 when (new_streak + 1) % 7 = 0 then 50 else 10 end);
end; $$;

revoke all on function public.claim_daily_coins() from public;
grant execute on function public.claim_daily_coins() to authenticated;

-- Backward-compatible alias (existing clients/bookmarks).
create or replace function public.claim_daily_crumbs()
returns jsonb language plpgsql security definer set search_path = public as $$
begin return public.claim_daily_coins(); end; $$;

revoke all on function public.claim_daily_crumbs() from public;
grant execute on function public.claim_daily_crumbs() to authenticated;
