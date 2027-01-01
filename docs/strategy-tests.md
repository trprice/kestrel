# Strategy tests

The backtests and paper runs done so far (Oct to Dec 2026), and what each
found. These are research notes, not tuned results: most tests tried
several settings and report the best, so treat each edge as an upper bound.
[Upcoming tests](#upcoming-tests) come first, then [Pre-registered
tests](#pre-registered-tests): tests written down in full, with their
settings and what counts as passing, before they were run, and their
results. The [Summary](#summary) lists every verdict.

Unless a test says otherwise:
- **Crypto** is Binance.US, at its 2 bps taker and 0 maker fee, with 5 bps
  of slippage a side. That makes a round trip with market orders about
  14 bps. "The seven pairs" are BTC/USDT, SOL/USDT, ZEC/USDT, ETH/USD,
  ADA/USD, XRP/USD and HYPE/USD.
- **Stocks** use Schwab bars, with no commission, and 5 bps of slippage or
  each stock's estimated spread. Schwab keeps about 48 days of 1-minute
  bars and about 260 of 30-minute ones, so intraday stock tests cover
  weeks, not years.
  Daily strategies fill at the open, when spreads are 2–3 times
  mid-day's; see [Stock spreads at the open](#stock-spreads-at-the-open).
- **"Hold"** is buying the same amount at the start and keeping it.

## Upcoming tests

A new test is written here in full, with its data, settings and pass rules, and pushed before it runs; once it has run, its results are added and it moves to [Pre-registered tests](#pre-registered-tests).

### `noise_breakout` on NQ, a paper run on IBKR's data (planned Dec 19 2026)

The NQ backtest
([planned and run Dec 16 2026](#a-viewers-5-minute-trend-breakout-on-nasdaq-100-futures-20102019-planned-and-run-dec-16-2026))
passed (+0.111R a trade, t 2.71, 1,168 trades) and earned a paper run, not
money. This is that run. It cannot confirm the edge (the power check below),
so it is judged on whether Kestrel trades the rule as tested and at the
tested cost, with a line at which the run stops early.

- **Settings:** `config/ibkr-nq-noise-breakout.example.toml`, unchanged:
  the test's rule and parameters, one NQ contract, long and short, the
  regular session, 5-minute bars. The commission is the test's $2.50 a
  side (0.125 points at NQ near 28,000). There is no configured slippage:
  fills are at IBKR's bid or ask, so the cost measured below is real, not
  the setting's (a setting above zero rounds out to a whole tick a fill).
- **Data and fills:** IBKR's live CME data through IB Gateway (paper login).
  Orders fill in Kestrel's paper venue against IBKR's quotes: market entries
  at the signal bar's close, stops resting at the venue.
- **Known differences from the test:**
  - The test filled entries at the next 1-minute open. Kestrel fills at
    the quote when the signal bar closes.
  - The test rolled when the front contract by volume changed. Kestrel rolls
    by date, 8 days before expiry. Both skip the first day on the new
    contract and the day after. A run restarted on either of those days
    does not skip: it warms up on the new contract's bars alone, so its
    indicators mix nothing.
  - The test left early-close days out. Kestrel trades them, with its times
    moved with the close; those trades are reported apart.
- **Start and length:** from the first session with live data, on a build
  pinned at its commit. It runs until 120 trades or December 31 2027,
  whichever comes first. About 122 trades a year in the test.
- **Power check (Dec 19 2026), counts only:**
  - The test's trades spread about 1.40R each (0.111 / 2.71 × √1,168).
  - At 120 trades the standard error is 0.128R, so the smallest effect
    detectable at one-sided p ≤ 0.05 with 80% power is
    (1.645 + 0.84) × 0.128 = **0.32R**.
  - That is about three times the expected +0.111R. Detecting +0.111R
    would take about 980 trades, about 8 years.
  - So the run's R is **reported, not judged**. Whatever it shows stays a
    lead (no other test is pending, so a significance test would have
    been at p ≤ 0.05 alone).
- **Judged:**
  1. **The same trades.** A Kestrel backtest over the run's sessions, on
     the same 5-minute bars (IBKR's, fetched after each month), takes the
     same trades: the same session, side and signal bar. Passes if at
     least 90% of the run's trades match and every difference is
     explained (a fill, a quote, the roll, an early close).
  2. **The tested cost.** Average cost a round trip, against the signal
     bar's close for entries and the stop level or the 15:55 bar's open
     for exits, measured in points with fees included. Passes at 0.75
     points or less. Above it, the backtest's cost was optimistic: the
     test is rerun at the measured cost before any next step.
  3. **The rolls.** At each roll, the first two sessions on the new
     contract take no entry, unless the run was started after the roll
     (see above). This is checked in the log ("rolled from").

  Each trade's R and cost come from the run's own log, without the
  backtest: the signal line gives the signal bar's close and ATR (R = 2 ×
  ATR), the fill line the entry price and stop, and the database the
  fills and fees.
- **Stops early** if the run's cumulative net R falls to **−15R or below**.
  That is below the backtest's 5% band (mean 0.111R, spread 1.40R a trade)
  at every count up to 240 trades: −9R at 30 trades, −12R at 120. Reaching
  it says the rule is not trading as tested.
- **Reported:**
  - R a trade with its t, with longs and shorts apart;
  - early-close days apart;
  - the run's dollar result (points × $20).

  None of these can turn a fail into a pass.
- **Run record:**
  - **Run 86** (Dec 28 2026, 17:13-18:40 UTC, build `c7452ca`) could
    take no entry. With regular hours only, IBKR's NQ bars run 09:30 to
    17:00 New York, 90 five-minute bars a day. So the 1,248-bar warm-up
    held 13 sessions before the day, short of the 14 the noise area
    needs. It was stopped with no orders.
  - **Run 87** (Dec 28 2026, 18:40 UTC, to Dec 29, 22:31 UTC) placed no
    order. It was stopped after the Dec 29 close, to go on as run 88. Its
    build keeps only bars inside the 09:30-16:00 session. It was built
    from that day's fix before the fix was committed, as `8a11532`; the
    build's code matches that commit. Its first session is Dec 28, joined
    mid-session.
  - **Run 88** (from Dec 29 2026, 22:31 UTC) is the run judged here, with
    run 87's sessions counted: they took no trade. Its build was made just
    before its code was committed, unchanged, as `47c3c6e`. The
    settings are the same, but for a saved account (`[paper] account`), so
    that a restart goes on with the account and an open trade
    ([running.md](running.md#paper-runs-that-survive-a-restart)). Its first
    session was to be Dec 30. A later start on the same account is part of this
    run, though it gets a run number of its own.
  - **No data from Dec 29 2026, 23:45 UTC, to Dec 31, 17:10 UTC.** IB
    Gateway restarted itself and its automatic login was refused. The run
    missed all of the Dec 30 session and Dec 31's up to 12:10 New York, and
    could not enter for the rest of that day: a late bar from the end of
    Dec 30's session was taken for the end of Dec 31's (fixed too). Neither
    session is one the run traded: the comparison with the backtest leaves
    both out.
  - **One trade is not the rule's** (Dec 31, 17:10:52 UTC): short at
    27,989.25, covered at 27,990.50 within the second, −1.50 points with
    fees. When the data came back, Kestrel took the missed Dec 30 session's
    signal as if it were new and filled it at the last quote it had, from
    Dec 29; the market was near 27,364. It is a fault of Kestrel, not a
    difference in the rule. So it is reported here and left out of the
    trade count, the matching, the cost, the R and the dollar result (it
    lost $30). The account and the database keep it. This was decided on
    Dec 31 2026, when it was the run's only trade.
  - **The fix:** a signal whose next bar has closed is not traded and is
    logged as missed, `max_quote_age_ms` now covers this strategy too, and
    an exit waits for a new quote. A signal missed this way in a session
    the run does trade counts as a difference in the matching. The run's
    recorded P&L also counted the cover as a new long; its rows from Dec 31
    were corrected.
  - **Run 89** (Dec 31 2026, 20:01 UTC, to Jan 1 2027, 09:05 UTC) went on
    with run 88's account, which was flat, on a build with that fix, made
    before a second review of it. It was started after Dec 31's last entry
    time and stopped on a market holiday, so it covered no session and
    placed no order.
  - **Run 90** (from Jan 1 2027, 09:05 UTC) goes on with the same account,
    still flat, and the same settings, on a build with what that review
    added: it handles a first quote with one side only, does not take a
    missed bar's close for the current price, does not fill at the last
    trade when IBKR says a side is empty, and asks for quotes and bars
    again when the gateway's own link to IBKR comes back (error 1102). Its
    build was made just before its code was committed, unchanged. Its first
    session is Jan 4 2027.

## Pre-registered tests

Each test below was written down and pushed before it ran, and each has
run: its results follow its plan. Oldest first.

**Rules for tests planned from Dec 15 2026.** Earlier tests were judged
by the rules written for them; the [leveraged S&P
fund](#a-leveraged-sp-fund-held-over-spys-200-day-average-planned-dec-12-2026-run-dec-13),
for one, passed with p = 0.37 because its rule had no significance
condition.
- **A significance threshold in every pass rule.** One-sided p ≤ 0.05
  for a test run alone, divided by the number of tests in its family
  (Bonferroni): those pending at the same time and, for a follow-up of a
  lead, the tests of the batch that produced the lead and every earlier
  follow-up of it. A follow-up does not reset to a fresh 0.05. Sharpe, fall or period conditions may be added
  to it, never put in its place.
- **A power check before the run.** The plan states the effect it
  expects (the published one, or an earlier result's, the smaller if
  several) and estimates the smallest effect the test could detect:
  (z of the threshold + 0.84) × its standard error, for 80% power, the
  error taken from comparable data already used. If that is larger than
  the expected effect, the test is not run as a backtest: it gets more
  data, or becomes a forward (paper) test. A check that needs the new
  data uses only counts (signals, trades, days) and the symbols'
  unconditional price volatility and correlation, never the strategy's
  returns. The error is scaled for volatility as well as counts.
- **Periods judged pooled.** Each period is reported; a period fails the
  test only if it is clearly against it (its estimate below zero with
  t ≤ −1), not for being narrowly behind.
- **Reported-only results stay leads.** A side result is promoted only by
  a test of its own on data it has not touched.

### Crypto on Kraken, 2015–2021 (planned Nov 24 2026, run Nov 25)

Every crypto result below was found on Binance.US's 2022–2026 bars, most
after trying several settings on them. Kraken's archive goes back to
2013, years none of these multi-coin tests has seen. The test is written
down here in full before its data is imported, so it can be run once and
not tuned on: no setting here changes after the results are seen. A bug
found while running is fixed, rerun and noted, as with XRP's gap in
[Trend ensemble in Kestrel](#trend-ensemble-in-kestrel).

**Already seen:** `trend_ensemble` on BTC alone over 2015–2025 and the
20/10 and 55/20 Turtles on BTC over 2016–2026 (see
[Trend ensemble in Kestrel](#trend-ensemble-in-kestrel) and
[Turtle breakout screen](#turtle-breakout-screen)). The
multi-coin runs, the 10-day breakout and `momentum_rotation` have not been
run before 2022.

**Data:**
- Kraken's downloadable OHLCVT archive, daily bars of USD pairs, imported
  as they are. Not the REST API, which serves only the newest 720 bars.
- Eleven pairs, the same count as the paper runs, chosen as the large
  Kraken USD pairs of 2015–2018, faded ones included, not today's winners:
  BTC (XBT), ETH, LTC, XRP, XMR, ETC, ZEC, DASH, REP, XLM and EOS. A pair
  the archive does not have is dropped and noted, not replaced. Each
  joins when its bars start; until then its share sits in cash.
- The archive is a downloaded file: imported with the untrusted-file
  handling (its own directory, `python -I`).
- **What it holds** (imported Nov 24 2026): all eleven, daily, to Sep 30
  2026 (EOS to Jun 2025, REP to Jun 2026). Bars start Oct 2013 for BTC and
  LTC, Aug 2015 ETH, Jul 2016 ETC, Oct 2016 REP and ZEC, Jan 2017 XMR and
  XLM, Apr 2017 DASH, May 2017 XRP and Jul 2017 EOS. Every bar checked out
  (low under open and close, high over them), which missed two bad
  prints; see Found while running. EOS, REP and XLM have no
  bars from Aug 22 2017 to Feb 16 2018, the top of the 2017 bubble and its
  fall; LTC has gaps of up to 15 days in early 2015; the rest miss a day
  or six at most.

**Periods:** A, Jan 1 2015 – Dec 31 2017 (few coins, a bull market), and
B, Jan 1 2018 – Dec 31 2021 (the 2018 fall and the 2020–21 rise). Each
uses the bars before it as warm-up, as a live run would; a symbol with
less history runs with what it has, as on a new listing. 2013–2014 is
warm-up only. Period A is mostly BTC and LTC until mid-2016 (ETH from
Aug 2015), and has all eleven pairs only from mid-2017, so its results
are reported per pair too and say so, not as eleven coins' result.

**Account and costs:** 100,000 USD, so Kraken's minimum orders and lots
do not bind; the breakout runs with a 10,000,000 USD account, so its
fixed quantity is never refused as prices rise hundreds of times (ETH,
XRP). Bars come only from the database (`backtest --bars-from-database`),
as Kraken's API has no bars this old. A delisted pair without symbol
info (REP and EOS) gets 1e-8 lots and no minimum, with a warning. Market
orders filled at the next price after each daily close. Two cost levels,
each run in full:
- **10 bps a side:** 5 bps fee and 5 bps slippage, a modern low-fee venue.
- **35 bps a side:** about Kraken's retail taker fee (40 bps at this
  account's tier, 35 at the next; see running.md), spread included, for
  the wider spreads of those years.

**Strategies:**

| Run | Settings |
|---|---|
| `trend_ensemble`, default | `lookbacks = [5, 10, 20, 30, 60, 90, 150, 250, 360]`, `vol_bars = 90`, `target_vol = 0.25`, `days_per_year = 365`, `max_weight = 1`, `rebalance_threshold = 0.2`, `invest_fraction = 0.95` |
| `trend_ensemble`, `[20, 55]` | the same, `lookbacks = [20, 55]` |
| `breakout`, 10-day high, hold 1 day | one run a pair: `timeframe = "1d"`, `setup = "range"`, `range_bars = 10`, `confirm = "none"`, `entry = "stop"`, `arm_bars = 1`, `max_hold_bars = 1`, `target_multiple = 0`, `trend_sma = 0`, `stop_buffer_bps = 10`, and a fixed `quantity`, worth about 1,000 USD at the pair's first price in the period |
| `momentum_rotation` | `lookback_bars = 28`, `rebalance_bars = 7`, `top_n = 3`, `positive_only = true`, `invest_fraction = 0.95` |

The 10-day breakout's settings were not written down when it was found.
Before the Kraken runs, these are run on the 2022–2026 Binance.US bars of
the seven pairs with a build from before the hold fix (below); they should
give about +0.80% a trade over 697 trades. If they do not, the difference
is found and noted first, and the settings that reproduce it are the ones
run. They are then run again with the fix, and that result, not +0.80%,
is the one the Kraken runs are set against.

Done Nov 24 2026, with 1-hour fill bars (`--fill-timeframe 1h`), 2 bps
taker fee, 5 bps slippage, 2022-01-01 to 2026-11-01:
- Before the fix (the 5d1d906 build): 697 trades, +0.80% a trade, 51%
  won, every pair and year as below. These settings reproduce it.
- With the fix (8f3e7be): 697 trades, **+0.82% a trade**, 51% won,
  +0.79% without ZEC. 15 trades changed, all entered at 00:00 on an open
  through the stop, now held a day longer. With 1-hour fill bars only such
  opens fill at the day's open time, so the bug touched few trades.

**Benchmarks:**
- `trend_ensemble` and `momentum_rotation`: BTC and cash in the mix that
  matches the strategy's realized volatility in that period (not a fixed
  20%), and the coins listed at the time, held equally, rebalanced
  monthly and scaled to the same volatility. A fixed mix would count the
  cash of the coins not yet listed as caution.
- The 10-day breakout: holding the same pair over the same bars (its
  average daily return times the days held, "less drift" as in Daily stock
  setups), and random entries.

**Gaps:** a breakout trade open when a gap starts is held across it, as
its exit waits for the next bar (the ADA trade held for 19 months in
[Crypto, 2022 – Oct 2026](#crypto-2022--oct-2026)). A trade held across a
gap of more than 7 days, in the backtest or the random-entry script, is
listed separately and left out of the averages. The portfolio strategies
need no rule: `trend_ensemble` leaves a symbol with no bar as it is and
starts its models again after a gap of more than 7 days, and
`momentum_rotation` does not rank a symbol without bars for the period
and its lookback. Neither can trade a coin during its gap, so one held
when the gap starts stays held, at its last price, until bars return;
that is reported if it happens. Both rebalance once a day late when a
symbol's bars stop (they wait for every symbol's bar, then go on without
it), and on the first day of a run: a delay, not a missed rebalance.

**The 2017 gap and the end of period A:** EOS, REP and XLM have no bars
from Aug 22 2017 into period B, so a coin of the three held on Aug 21 is
still valued at that day's price on Dec 31 2017, and its late-2017 rise
is not seen, nor its volatility. The benchmarks keep such a coin the same
way: held at its last price, not rebalanced, until its bars return. Each
portfolio run and benchmark reports its share of equity in the three on
Aug 21 2017. If any had more than 5% there, period A is also run on the
other eight pairs, and that run is the one judged; both are reported.
With eight pairs `momentum_rotation` starts when four can be ranked, from
late Aug 2016 (ETC's bars start Jul 27).

**Random entries:** a script outside Kestrel, 1,000 runs per pair and
period. Each run enters on random days, at the day's open, as many times
each calendar year as the strategy did, without overlap, and exits as the
breakout does, at the next price after the next day's close, at the same
costs. A random entry is held from the open, the breakout's from its stop
during the day, so each is measured over drift for its own time held,
entry to exit. The random entries' two whole days with no stop spread
wider, which raises their 95th percentile: a harder bar, not an easier
one. Before it is trusted, the script runs the real rule too and must
match Kestrel's backtest trade by trade (count within 2%, average within
0.05% a trade), as the Turtle simulation was checked. That is the rule as
Kestrel runs it: a day's bar walked open, the extreme nearer the open, the
other extreme, close (see running.md); a trade filled on day t, at its
stop or at an open above it, sold at the next price after day t+1's
close. The same check runs on Connors RSI(2) with the 200-day filter on
the 35 Schwab symbols (2016–2026, already seen; a check of the entry, not
a holdout): random entries on days closing above the 200-day average,
with the same exit at a close above the 5-day average.

**What counts as passing** (each at 10 bps a side, unless it says 35):
- `trend_ensemble` (each setting): a higher Sharpe than its
  volatility-matched BTC and cash in both periods, and still ahead at
  35 bps. `[20, 55]` replaces the default only if it is ahead in both
  periods and its Sharpe difference has p < 0.05 (paired 20-day block
  bootstrap); otherwise the default stays.
- The 10-day breakout: a positive average a trade over drift in both
  periods, on at least two thirds of the pairs, above the 95th percentile
  of the random entries pooled over the pairs; and still positive over
  drift at 35 bps.
- `momentum_rotation`: ahead of its volatility-matched BTC and cash in
  both periods, and still ahead without the coin that made it the most
  (the ZEC lesson).

**Changes before any run (Nov 24 2026):** written when the data was
imported, before any of these tests was run.
- The breakout's size was "a fixed 1,000 USD a trade", which `breakout`
  cannot do: it buys a fixed `quantity`, or sizes by risk. Now a fixed
  quantity worth about that at the period's first price, in a larger
  account. Results are per trade, so the size does not change them.
- The rule for trades held across a gap, above.
- Period A reported per pair, above.
- `momentum_rotation` skips a rebalance when under half of its symbols
  can be ranked, so in period A it holds cash until 6 of the 11 can be
  (REP and ZEC join in Oct 2016, ranked 28 days later). Its period A is
  in effect Nov 2016 – Dec 2017, and is reported as that.
- A bug in the breakout's hold, from Gemini's review: the backtest counted
  the entry's own day as held when it filled the stop at the day's open
  time (a gap through it, or the stop crossed before the day's low), and
  sold those trades a day early. Paper and live fills, inside the day,
  never were. Fixed, so the 2022–2026 result is run again, above.
- The random entries exit as the breakout does, and both are measured
  over their own drift, above.
- The rule for the 2017 gap at the end of period A, above.

A strategy that passes goes on to paper trading (the breakout) or stays in
it (`trend_ensemble`). One that fails is written up here and not re-tuned
on these years. With four settings, two periods and two cost levels, a
single pass is weak evidence; a pass in both periods and at both costs is
what would change a plan.

**Found while running (Nov 25 2026):**
- **Bad prints.** The check above only tested that each bar's high and
  low enclose its open and close, which a bad print can pass. Kraken was
  down Jan 10–12 2018 (no Jan 12 bar). Its Jan 13 bars open at 0.01 for
  XMR (about 400 the day before) and 10 for ZEC (about 700). One random
  entry bought XMR at 0.01, and that single trade set period B's 95th
  percentile at +1,555% a trade. Such opens are treated as a data error:
  a random entry on or exiting at an open more than 50% from both the
  previous close and its own close is dropped. Only those two days are
  dropped, and both figures are reported below. Period A is the same
  either way. This rule was made after the results were seen.
  What else the bad prints touched:
  - The breakout's own XMR and ZEC trades that day filled on the way up,
    not at the bad open.
  - `trend_ensemble`'s period B run sold 0.23 ZEC at 9.99, about 130 USD
    on its 100,000. That is left in.
  - An LTC spike on Apr 29 2015 (high 8.5, close 4.5) gave a breakout
    trade bought at 4.12 and sold at 1.42 (−65.7%). That is left in, and
    it counts against the strategy.
- **The 5% rule always triggered.** No strategy held any XLM, REP or EOS
  on Aug 21 2017, but the equal-weight benchmark held 22.4% of its equity
  in them. A benchmark of the coins listed, held equally, always holds
  about 3/11 in them, so the rule could not have failed to trigger, and
  period A is judged on the eight pairs ("A8" below). The eleven-pair
  runs are reported too.
- **35 bps a side** was run as a 30 bps fee plus 5 bps of slippage, the
  same split as 10 = 5 + 5. The benchmarks carry no costs.
- **The gap rule** set aside one breakout trade: LTC from Mar 25 2015,
  held 16 days across a gap, −28.9%.
- **The replication script** matched Kestrel's breakout trade by trade
  (entry and exit time and price) on all 22 pair-periods at both costs.

**Results (run Nov 25 2026).** `trend_ensemble` (default) passes,
`[20, 55]` does not replace it, `momentum_rotation` fails, and the 10-day
breakout passes, with the bad opens left out of its random entries. Connors
RSI(2)'s entry beats random entries overall, though not in either half
once they keep its same-day clusters, and it beats holding by little.

Portfolio runs. Each cell gives the Sharpe, annualized from daily returns
(×√365, no risk-free rate), then the total return. Volatility and the
worst drawdown are at 10 bps. BTC and cash is mixed to the strategy's
volatility, so its Sharpe is BTC's own, and its return is at that mix.
`momentum_rotation`'s A8 is measured from its first trade on Sep 3 2016,
and its benchmarks over the same days, as the plan says; until then it
held cash.

| Run | A8 | B | A8 at 35 bps | B at 35 bps | Vol A8 / B | Max DD A8 / B |
|---|---|---|---|---|---|---|
| `trend_ensemble`, default | **3.01**, +74.2% | **1.05**, +40.2% | 2.94, +71.8% | 0.95, +35.7% | 6.2% / 8.4% | −4.2% / −7.5% |
| BTC and cash, same vol | 2.04, +45.4% | 0.79, +28.7% | | | | |
| `trend_ensemble`, `[20, 55]` | 3.02, +87.3% | 1.15, +55.8% | 2.97, +85.0% | 1.09, +51.9% | 7.0% / 10.1% | −4.6% / −7.3% |
| BTC and cash, same vol | 2.04, +52.5% | 0.79, +34.9% | | | | |
| `momentum_rotation` | **2.99**, +2,085% | **0.32**, −34.3% | 2.92, +1,927% | 0.25, −49.7% | 92% / 89% | −49.1% / −89.9% |
| BTC and cash, same vol | 3.32, +3,153% | 0.79, +231% | | | | |
| Coins listed, held equally | 2.00 (3.58 from Sep 3 2016) | 0.56 | | | | |

- **`trend_ensemble`, default: passes.** It is ahead of BTC and cash in
  both periods at both costs, and ahead of the coins held equally too.
  On the eleven pairs, A is 2.71 (+56.3%), still ahead of 2.04. By a
  paired 20-day circular block bootstrap against BTC and cash (checked
  Nov 28 2026), A8 at 10 bps has p = 0.04 (0.06 without wrapping; 0.05
  at 35 bps), B has p = 0.30 (0.38 at 35 bps), and A8 and B chained have
  p = 0.13 (0.19 at 35 bps). It stays in paper trading (run 49).
  - **Its gains are spread over the coins, not one** (the plan's per-pair
    report for period A). Shares of the profit, fees included:
    - A8, +74,183 USD: BTC 27%, ETH 23%, LTC 12%, ETC 10%, XMR 9%, ZEC
      7%, XRP 7%, DASH 6%.
    - B, +40,156 USD: ETH 22%, BTC 20%, ETC 14%, XRP 9%, XMR 8%, LTC 8%,
      XLM 6%, DASH 5%, ZEC 5%, EOS 2%, REP 2%. Every coin is positive.
- **`[20, 55]`: passes on its own, but does not replace the default.** Its
  Sharpe over the default's is +0.01 in A8 (p = 0.48) and +0.10 in B
  (p = 0.26); at 35 bps, +0.03 (p = 0.43) and +0.14 (p = 0.18). On the
  eleven pairs, A is +0.33 (p = 0.10). Run 51 goes on as the forward test.
- **`momentum_rotation`: fails.** It is behind BTC and cash in both
  periods: 2.99 against 3.32 in A8, and far behind in B, where it lost
  89.9% at its worst and ended down 34%. Without its top coin: A8 without
  XRP 2.91, B without ETC 0.38, still behind.
  - The first version of this table measured its A8 from Jan 2015,
    20 months of cash included: 2.05 against 2.04, at 61% volatility.
    Gemini's review caught it.
  - On the eleven pairs, from its first trade on Dec 2 2016, it is ahead:
    3.64 against 3.45. That run is not the one judged.
  - BTC and cash at its volatility needs more than all BTC: 1.11 times
    in A8, 1.14 in B (1.39 on the eleven pairs), rebalanced daily.
- **Rerun on the fixed build (Nov 27 2026).** These portfolio runs were
  made with the backtest's old bar walk, which walked each coin's day in
  full before the next (see [Trend ensemble: Kraken's bars, and its
  sensitivity](#trend-ensemble-krakens-bars-and-its-sensitivity-planned-and-run-nov-27-2026)).
  The table above is from the fixed build. The old build reproduces every
  figure first published here, so the differences are the fix alone.
  - `trend_ensemble` moved by at most 0.02 of Sharpe and about a point of
    return (A8 3.02 → 3.01, B 1.07 → 1.05), and `[20, 55]` by at most
    0.01.
  - `momentum_rotation` moved most, as it sells and buys whole positions
    on one day: A8 3.10 → 2.99 (+2,398% → +2,085%) and B 0.38 → 0.32
    (−17.1% → −34.3%; at 35 bps −36.8% → −49.7%). In the old walk, its
    buys were often filled later in their own coin's day than its sells.
  - No verdict changed. The p-values are the ones first published: the
    bootstrap script is gone, and a re-implementation gives 0.52, 0.22,
    0.45 and 0.16 on the fixed build (0.42 on the eleven pairs), none
    below 0.05 either. The shares of profit above are as first
    published (measured the same way on both builds, no coin's share
    moved by more than 0.4 points); the coins held equally do not depend
    on the walk.

The 10-day breakout. Each figure is the average over drift a trade, and
the trades are pooled over the eleven pairs, which is the bar to pass.

| | A | B | A at 35 bps | B at 35 bps |
|---|---|---|---|---|
| Breakout | **+1.99%** (457 trades) | **+0.67%** (1,277) | +1.48% | +0.16% |
| Pairs positive | 9 of 11 | 9 of 11 | 8 of 11 | 8 of 11 |
| Random entries, median | −0.09% | −0.11% | −0.60% | −0.61% |
| Random entries, 95th percentile | +0.80% | +0.25% | +0.29% | −0.26% |
| Share of random runs at or above it | 0.001 | 0.000 | 0.001 | 0.000 |
| 95th percentile with the bad opens in | +0.80% | +1,555% | +0.29% | +1,551% |

- **Passes**, with the bad opens left out. It is positive over drift in
  both periods, on 9 of 11 pairs (two thirds is 8), above the random
  entries' 95th percentile, and still positive at 35 bps, if only just
  in B. With the bad opens in, period B fails the random-entry check on
  that one XMR fill.
- **Per pair over drift, A:** BTC +1.40%, ETH +3.73%, LTC +0.43%, XRP
  +4.19%, XMR +3.70%, ETC +2.85%, ZEC +3.62%, DASH −0.71%, REP +1.78%,
  XLM +1.21%, EOS −12.40% (3 trades).
- **Per pair over drift, B:** BTC +0.32%, ETH +1.08%, LTC +0.99%, XRP
  +2.57%, XMR −0.54%, ETC +1.90%, ZEC +0.93%, DASH +0.93%, REP −2.71%,
  XLM +0.81%, EOS +1.23%.
- **Entries on the same days.** The breakout's entries cluster: 457
  trades on 300 days in A, and 1,277 on 564 days in B. The random entries
  above are drawn per pair, so they cluster less. As a check made after
  the results (Gemini's review), random entries were redrawn to keep the
  same clusters. Each day on which k pairs entered becomes a random day
  in the same year on which k random pairs enter, with the bad opens left
  out. The breakout is still above their 95th percentile:

  | | A | B | A at 35 bps | B at 35 bps |
  |---|---|---|---|---|
  | Clustered random entries, 95th percentile | +0.95% | +0.52% | +0.44% | +0.02% |
  | Share at or above the breakout | 0.001 | 0.018 | 0.001 | 0.018 |
  | t over drift, plain | 2.94 | 2.38 | 2.19 | 0.58 |
  | t over drift, clustered by entry day | 2.39 | 1.54 | 1.78 | 0.38 |

  Period B's edge is thinner than the plain figures suggest, and at
  35 bps it is not different from zero.
- **Against 2022–2026's +0.82%:** period A, three bull-market years with
  few coins, did more than twice as well. Period B, which includes the
  2018 fall, did slightly worse. At 35 bps, B's +0.16% leaves little for
  a retail fee.

Connors RSI(2) with the 200-day filter, on the 35 Schwab symbols over
Jan 2016 to Nov 5 2026. This checks the entry on data already seen; it is
not a holdout. It is Kestrel's backtest (100 shares, no commission, 5 bps
slippage, bars from the database) and 1,000 random-entry runs. A random
entry buys at the open after a random day that closed above its 200-day
average. It exits by the strategy's rule: at the next open after a close
at or above the 5-day average, or an RSI(2) of 90 or more. Each symbol
gets as many random entries a year as the strategy made, without overlap.
The script matched Kestrel's trades exactly: all 2,396, entry and exit
day and price.

| | Over drift a trade | Random entries, median | Random, 95th percentile | Share of random at or above |
|---|---|---|---|---|
| All 34 symbols with trades | **+0.136%** (2,396 trades, t = 1.8) | −0.038% | +0.046% | 0.000 |
| 2016–2021 | +0.169% (1,344) | −0.001% | +0.092% | 0.002 |
| 2022–2026 | +0.094% (1,052) | −0.085% | +0.066% | 0.024 |
| 14 ETFs | +0.014% (1,099) | −0.072% | −0.001% | 0.020 |
| 20 stocks | +0.239% (1,297) | −0.012% | +0.137% | 0.003 |

- **The entry adds something, but less than the table shows.** Bought on
  any day in an uptrend and sold by the same exit, a trade does slightly
  worse than drift: the exit sells the first up close, which is quick.
  Buying after an RSI(2) of 10 or under does about 0.17% a trade better.
  It is above the random entries' 95th percentile overall, in both
  halves, and on ETFs and stocks alike.
- **Its entries cluster: 2,396 trades on 1,053 days,** up to 23 symbols
  on one sell-off. As for the breakout, random entries redrawn to keep
  the same clusters (a check made after the results) leave it above
  their 95th percentile overall (+0.111%, share 0.016), but not in either
  half:
  - 2016–2021: +0.172%, share 0.058.
  - 2022–2026: +0.157%, share 0.172.
- **Against holding it is weak:** +0.14% a trade over drift, positive on
  22 of 34 symbols, and +0.01% on ETFs. Its t is 1.8, and 1.3 with errors
  clustered by entry day. That is the same
  as in [Daily stock setups against holding](#daily-stock-setups-against-holding)
  (2,384 trades there, +0.14%, t = 1.9). This run read its bars from the
  database, not from Schwab, and made 12 more trades; the cause was not
  looked into. On ETFs, the entry's gain over random entries does little
  more than make up for what the exit loses to drift.
- **At the open's measured spreads** (checked Nov 28 2026; see
  [Stock spreads at the open](#stock-spreads-at-the-open)): replacing
  the flat 5 bps a side on the 20 stocks (1,297 trades) with each
  stock's 09:30–09:31 half-spread (trade-weighted mean 6.6 bps) lowers
  their average over drift from +0.239% to +0.207% a trade (clustered
  t = 1.4; +0.164% in the first 15 seconds). Half the trades are in
  large stocks whose open half-spread is under 5 bps (NVDA, AAPL, GOOGL,
  AMZN, MSFT: 1.9–4.0 bps), which offsets MMM (34.6 bps, turned
  negative) and BA (13.9 bps).

Next: the two checks below, both run Nov 25 2026. The bad prints change
no verdict. As one account the breakout fails at 35 bps in 2018–2021 but
leads BTC and cash at low costs, so its paper run is on Binance.US only.

### Bad prints in the stored bars (planned and run Nov 25 2026)

Kraken's archive had two bad opens that the bar check missed (see Found
while running, above). Every other result here rests on bars that had
only the same check, or none. This scan looks for the same kind of error
in every stored bar before more rests on them. It is a data check, not a
strategy test, so it has no pass mark: it decides which results are
rerun.

**Scope:** every series in the database, one venue, symbol and timeframe
each: Binance.US 1m to 1d, Kraken 1d and Schwab 1m to 1d, about 4.7
million bars.

**Checks**, each bar against the previous bar's close (p) and the next
bar's open (n) in the same series:
- **Shape:** every price above zero, the low at or under the open and
  close, the high at or over them, volume not negative.
- **Outliers at a factor f.** A price is "beyond f" from a reference x
  when it is over f·x or under x/f.
  - An open beyond f from both p and its own close (Kraken's rule, at
    f = 2).
  - A close beyond f from both p and n: a close that springs back.
  - A high over f times the greatest of the open, close and p.
  - A low under the least of them, divided by f.
- **Two levels:**
  - **Bad**, at f = 2 for every timeframe, as for Kraken.
  - **Suspect**, at f = 1.25 for 1d, 1.15 for 4h, 1.10 for 1h and 30m,
    1.08 for 15m and 1.05 for 5m and 1m.
- **A second source for each flag:** the other venue's bar for the same
  day, for coins both Kraken and Binance.US have (daily, 2019–2026). A
  flagged price more than 2% outside the other venue's range that day is
  "venue-only", one inside it is "seen on both". Stocks and coins on one
  venue have no second source in the database, and are listed as such.
- **Timeframes against each other:** each Binance.US daily bar against
  its day's 1h bars, and each 1h bar against its 1m bars where both are
  stored (Oct 2025 – Oct 2026). An open, high, low or close more than
  0.1% apart is listed. This finds import and storage errors, not bad
  trades, since both come from the same venue.
- **Gaps:** missing bars inside a series. Crypto trades every day, so any
  missing bar is a gap. A stock's daily gap is a weekday SPY has but the
  stock does not, inside the stock's range. Counted per series, and those
  over 7 days (daily) or 24 hours (intraday) are listed.

**What follows:** the flags are checked against the results the next
steps rest on:
- The 10-day breakout on Binance.US, 2022–2026: its daily bars and its
  1h fill bars.
- `trend_ensemble` on the 11 Binance.US USDT pairs, 2022–2026, and the
  three paper runs, which read Binance.US daily bars.
- Connors RSI(2) on the 35 Schwab symbols.

A breakout or Connors trade touches a bar when it enters, exits or is
stopped on it. A `trend_ensemble` rebalance touches the bar whose close
it read. Any result with a trade on a bad, venue-only or unconfirmed
suspect bar is run again without that trade, and both figures are
reported. A bad bar is also dropped from any later run, by the same
rule as Kraken's.

**Results (run Nov 25 2026).** None of the results changes its verdict.
264 series and 4,744,006 bars were scanned.
- **Shape: 9 Schwab daily bars fail.** On Jun 5 2023, seven open above
  their high (BA, DBC, IWM, NKE, USO, XLE and XLF). XLE's low on Nov 15
  2018 is above its open, and F's close on Apr 17 2017 is under its
  low. Every crypto bar passes.
- **73 bad and 1,019 suspect flags.** One print shows on each timeframe
  that holds it, so there are fewer events than flags. Of the bad ones,
  32 are venue-only, 1 is seen on both venues and 40 have no second
  source. Of the suspects, 283 are venue-only, 120 seen on both and 616
  without a second source. Most are wicks on Binance.US's thin books, ZEC/USDT
  above all. The bad prints in or near the results used here:
  - **Binance.US:**
    - BTC/USDT, Jun 21 2023: a high of 138,070, where Kraken's high was
      30,795.
    - ZEC/USDT: Jan 13 2022 (a high of 500 and a low of 50, about 145
      on Kraken), a low of 16.2 on May 28 2023, and a high of 2,355 on
      Nov 7 2025 (750 on Kraken).
    - ADA/USD, Sep 18 2026: a high of 0.466 in one minute, against
      about 0.22.
    - LINK/USDT: lows of 1.35 on Jun 16 2022 and 0.07 on Feb 4 2023.
    - NEAR/USDT, Jan 13 2023: a high of 24.
    - Wicks on seven more USDT pairs in 2019–2021.
  - **Kraken:**
    - The two known opens on Jan 13 2018 (XMR and ZEC), and ETC's high
      of 147 that day.
    - Six LTC bars from Apr 14 to May 7 2015. They include the Apr 29
      close of 4.5, with LTC at about 1.4, which Found while running
      above left in.
    - ETH in Aug 2015, May 7 2017 and Feb 22 2021 (a low of 700).
    - BTC in Nov 2013 (warm-up only).
    - ZEC's first days in Oct 2016, whose launch prices were real.
  - **Schwab:** DKI, Oct 7 2026: a high of 182, about twice its
    close.
- **Timeframes agree.** A bar with no trades carries the last close.
  Leaving those bars out, all 22,567 Binance.US daily bars match their
  hours, and all 34,911 hours match their minutes, within 0.1%. With
  them in, 419 days and 11,910 hours differed, nearly all in the open.
- **Gaps:** only ones already known, or the venue's own:
  - ADA/USD and ETH/USD on Binance.US, Jul 14 2023 – Feb 19 2025.
  - XRP/USDT, Jan 2021 – Jul 2023, while Binance.US had delisted XRP.
  - Kraken's 2017 gap in EOS, REP and XLM, REP from Dec 2025 to Apr 2026,
    and LTC's gaps of up to 15 days in 2013–2015.
  - Two Binance.US outages, of 9 and 7 hours, missing from its 1h
    series.
  - Nine SPYM days in 2015.
- **The breakout on Binance.US, 2022–2026:**
  - 17 of its 697 trades touch a flagged bar.
  - **4 touch a bad bar:**
    - BTC Jun 19 2023, sold at the open of the bad day.
    - ZEC May 28 2023 and Nov 7 2025, both bought on the real move.
    - ADA Sep 18 2026, bought only because of the bad print (−2.1%).
  - Without those 4 it makes **+0.817% a trade** (693 trades), against
    +0.820%.
  - Without all 17 it makes +0.973% (680), +0.854% without ZEC. Most of
    the 17 are ZEC stops hit by wicks that only Binance.US printed. A
    live stop there would have been hit too, so this is not the better
    figure.
  - A bad high also sits in the 10-day window for ten days. That raised
    the trigger (BTC to 138,070, ZEC to 2,355, ADA to 0.466) and blocked
    entries on those pairs. Dropping trades does not undo that. It was
    not rerun.
- **The breakout on Kraken:**
  - 5 trades touch a bad bar: LTC on Apr 24 and Apr 29 2015, and ETC,
    XMR and ZEC on Jan 13 2018.
  - Without them, over drift: A +2.19% (455 trades) and B +0.68%
    (1,274), against +1.99% and +0.67%. At 35 bps, +1.69% and +0.18%.
  - Pairs positive: 9 of 11 in both periods, and 9 of 11 in A at 35 bps,
    up from 8.
  - It still passes.
- **Connors RSI(2):** no fill is on a flagged bar. One entry, TSLA on
  Mar 5 2021, comes the day after a suspect high (291, with a close of
  207). Its signal reads the close, which is right.
- **`trend_ensemble` and the paper runs:** there is no flagged daily
  close on the 11 USDT pairs in 2022–2026. The flagged opens are ZEC
  hours other than 00:00, when it fills. No bar since Nov 1 2026 is
  flagged.
- **Flagged in `backtest` (Nov 30 2026):** `bar_flags`
  (`scripts/bar_flags.sql`, scanned by `scripts/scan_bad_bars.sh`; see
  [database.md](database.md#bad-bars)) marks these series without editing
  stored `bars`, leaving verified real moves unflagged (ZEC's Oct 2016
  launch, DOGE's Oct 10 2025 crash, and DKI's Oct 7 2026 squeeze). By
  default `backtest` drops `bad` bars (broken shapes, weekend stock bars,
  bogus opens or closes) and clamps `wick`-only spikes (`high` and `low` cut
  to `[min(open, close), max(open, close)]`), keeping valid daily closes
  intact so close-only runs like `trend_ensemble` reproduce their figures
  here by default, while `--keep-flagged-bars` replays the raw stored bars.
- **Still open:** Kestrel does not yet check or flag bars at import
  (see [#25](https://github.com/trprice/kestrel/issues/25)).

### The 10-day breakout as one account (planned and run Nov 25 2026)

The breakout's results so far are per trade: an average over drift,
pooled over pairs. They do not show what one account trading every pair
would earn, how much it would swing, or its worst day when many pairs
break out together (up to 11 on one day in 2018–2021). This test measures
that before the paper run is sized. It is not a holdout: the trades are
the ones already reported, measured as one account.

**Trades:** Kestrel's backtest trades, already run:
- Kraken, periods A (2015–2017) and B (2018–2021), the eleven pairs, at
  10 and 35 bps a side.
- Binance.US, the seven pairs, Jan 1 2022 – Nov 1 2026, with the hold
  fix (8f3e7be), a 2 bps taker fee, 5 bps of slippage and 1h fill bars.

**The account:** one balance split into N equal slots, N being the
pairs in the run (11 or 7). Each entry spends 1/N of the account's value
at the previous day's close, so with every pair in at once the account
is fully invested, never more. Each trade's prices and fees are as
Kestrel filled them. The account is valued at each day's close, every
calendar day: a position at its pair's close, and from the entry price
on its entry day. A pair with no bar keeps its last close. A trade held
across a gap (LTC, Mar 2015) is kept, since an account cannot leave out
a trade it held. As a second view, each pair is also run on its own 1/N
balance, compounding by itself, as separate Kestrel processes would. That
view is reported, not judged.

**Measured:** the Sharpe of the daily returns (×√365, no risk-free rate),
the total return, the volatility, the worst drawdown, the worst day (and
the positions held that day), the worst 7 days, the share of days
invested and the most positions at once. For Kraken, also the
correlation of its daily returns with `trend_ensemble`'s default run on
the same eleven pairs.

**Benchmark:** BTC and cash mixed to the account's volatility, rebalanced
daily (BTC/USD on Kraken, BTC/USDT on Binance.US), as for
`trend_ensemble`. The Sharpe difference gets a p (paired 20-day block
bootstrap), reported, not required.

**What counts as passing:** a higher Sharpe than BTC and cash at its
volatility in Kraken A, Kraken B and Binance.US 2022–2026, at the base
costs (10 bps on Kraken, the paper costs on Binance.US), and in Kraken A
and B at 35 bps. The worst day and the worst 7 days have no pass mark;
they set the paper run's size.

**Results (run Nov 25 2026): fails, on one of the five conditions.** It
is ahead of BTC and cash at the base costs in all three periods. At
35 bps it is level in Kraken A and well behind in Kraken B. The trades
on bad bars are left out, as the scan above says (2 in A, 3 in B, 4 on
Binance.US).

| | Kraken A | Kraken B | Kraken A, 35 bps | Kraken B, 35 bps | Binance.US 2022–2026 |
|---|---|---|---|---|---|
| One account: Sharpe, total | **2.41**, +303% | **1.00**, +153% | 2.08, +227% | **0.46**, +42% | **1.13**, +112% |
| BTC and cash, same vol | 2.05, +224% | 0.78, +99% | 2.05, +221% | 0.78, +98% | 0.46, +32% |
| Sharpe difference, p | +0.36, 0.26 | +0.22, 0.31 | +0.03, 0.45 | −0.32, 0.69 | +0.67, 0.08 |
| Volatility | 20.1% | 26.5% | 19.9% | 26.3% | 14.7% |
| Worst drawdown | −11.8% | −22.6% | −12.9% | −31.4% | −17.1% |
| Worst day (positions open that day) | −5.4% (May 25 2017, 5) | −10.1% (Feb 24 2019, 8) | −5.4% | −10.2% | −6.0% (Mar 3 2025, 2) |
| Worst 7 days | −5.6% | −9.7% | −5.9% | −9.9% | −6.3% |
| Closes with a position | 45% | 55% | 45% | 55% | 41% |
| Most positions at one close | 10 of 11 | 11 of 11 | | | 7 of 7 |

- **It fails at Kraken's retail fee in 2018–2021.** At 35 bps a side the
  account made +42% while BTC and cash made +98% at the same risk. At
  10 bps it leads in every period. The breakout needs a low-fee venue:
  Binance.US's 2 bps taker fee plus slippage is within that, and Kraken's
  40 bps retail fee is not. That limits where it can run. It does not
  stop the paper run on Binance.US.
- **No difference is significant.** The best p is 0.08, on Binance.US.
  Per trade the edge was clear (above random entries' 95th percentile),
  but an account holding cash 45–59% of the time turns it into a Sharpe
  only modestly above BTC's.
- **Worst days come when many pairs break out together.** On Feb 24 2019
  eight positions were open and the account fell 10.1%. With each entry
  at 1/N of the account, a day like that costs about 10%, and a week
  about the same. On Binance.US with seven slots, the worst was −6.0% and
  −6.3%.
- **It moves with `trend_ensemble`:** the daily correlation is +0.59 in
  A and +0.68 in B. Both buy the same rising coins, so running both is
  less diversified than two strategies would suggest.
- **Bad bars in:** the Kraken A Sharpe falls from 2.41 to 2.23 (2.08 to
  1.90 at 35 bps, behind BTC and cash), mostly from the LTC trade of
  Apr 29 2015. B and Binance.US hardly move.
- **Separate balances**, each pair compounding its own 1/N as separate
  Kestrel processes would:
  - Sharpe 2.39, 1.08 and 1.00 at the base costs, against 2.41, 1.00
    and 1.13 in one account.
  - Worst days up to −12.0%, since a pair that has grown has a larger
    stake.
  - The paper run will be separate processes, so this is how it will
    behave.

### Trend ensemble on single stocks (planned and run Nov 27 2026)

`trend_ensemble` has been run on 13 ETFs (no edge over SPY and cash at the
same risk; see [On 13 ETFs](#on-13-etfs-schwab-daily-bars-20192026)) but
never on single stocks. This test is written down before it is run, and no
setting here changes after the results are seen. A bug found while running
is fixed, rerun and noted.

**Already seen:** the same Schwab daily bars of these stocks, 2016–2026,
in the daily setups (see
[Daily stock setups against holding](#daily-stock-setups-against-holding)),
and the ETF run's periods. No portfolio strategy has been run on the
single stocks.

**The list is chosen with hindsight.** These are the stocks Kestrel's
Schwab bars were stored for, mostly large names picked in 2026 because
they matter now: NVDA, TSLA, META and AMD rose many times over in these
years. Holding them beats SPY by a wide margin with no timing at all, so
a result against SPY would mostly measure the choice of stocks. The test
is therefore judged against the same stocks held equally, which shares
that head start: what is left is the strategy's timing and sizing. Even
so, a pass is an upper bound, since a stock that fell out of favour (and
would have hurt a trend follower on the way down) is less likely to be
on the list.

**Data:** Schwab daily bars in the database (`backtest
--bars-from-database`), split-adjusted and without dividends, as stored
(Apr 27 2015 to Nov 5 2026). Cash earns nothing. Both understate holding
more than the strategy, which holds cash much of the time.
- **The 18 (judged):** AAPL, AMD, AMZN, BA, DIS, F, GOOGL, INTC, KHC, META,
  MMM, MSFT, NKE, NVDA, PFE, T, TSLA and VZ: every single stock with bars
  from 2015 (KHC from Jul 6 2015). Among them are names that lagged or
  fell over the period (INTC, BA, MMM, PFE, F, T, VZ, KHC, NKE, DIS).
- **The 21 (reported, not judged):** the 18 plus PLTR (bars from Sep 30
  2020), COIN (Apr 14 2021) and DKI (Aug 8 2025), each joining when its
  bars start with the history it has, as on a new listing. DKI has the
  Oct 7 2026 bad high (see Bad prints) and a single +90% trade in the
  daily setups, so it is kept out of the judged run.
- **Bad bars:** the shape scan's failures among these stocks (BA and NKE
  on Jun 5 2023, F on Apr 17 2017) are left in. Any fill on one of those
  days, or on DKI's Oct 7 2026, is listed with its effect on the result.

**Periods:** the default's nine lookbacks need 1,081 bars of warm-up, so
the first period starts when that is done, as in the ETF run:
- **A:** Sep 2019 (the first bar after the warm-up) to Dec 30 2022.
- **B:** Jan 3 2023 to Nov 5 2026.

Both settings use the same start, so `[20, 55]` is not given more days.

**Account and costs:** 100,000 USD, whole shares, no commission. Market
orders filled at the next price after each daily close, that is the next
open, where spreads are 2–3 times mid-day's (see
[Stock spreads at the open](#stock-spreads-at-the-open)). Two cost levels,
each run in full:
- **5 bps of slippage a side**, as in the ETF run.
- **15 bps a side**, for the open's wider spreads on the less liquid names.

**Strategies:**

| Run | Settings |
|---|---|
| `trend_ensemble`, default | `lookbacks = [5, 10, 20, 30, 60, 90, 150, 250, 360]`, `vol_bars = 90`, `target_vol = 0.25`, `days_per_year = 252`, `max_weight = 1`, `rebalance_threshold = 0.2`, `invest_fraction = 0.95` |
| `trend_ensemble`, `[20, 55]` | the same, `lookbacks = [20, 55]` |

**Benchmarks**, each over the same days, computed by a script outside
Kestrel from the same bars, without costs:
- **Deciding: the same stocks held equally**, rebalanced to equal weights
  on the first trading day of each month, and mixed with cash to the
  strategy's realized volatility in that period. For the 21, a stock joins
  the benchmark when it joins the strategy.
- **Also reported: SPY and cash** at the strategy's volatility, the
  benchmark of the ETF run.
- **For context, not judged:** holding SPY, and the stocks held equally at
  full weight.

Sharpe is annualized from daily returns (×√252, no risk-free rate). A
difference in Sharpe gets a p from a paired 20-day block bootstrap, as in
the Kraken test.

**What counts as passing** (at 5 bps, unless it says 15), for the 18:
- **The default passes** if its Sharpe is higher than the volatility-matched
  equal-weight stocks' in both periods, is still higher at 15 bps, and is
  still higher in both periods with the stock that made it the most
  removed from both the strategy and the benchmark (the ZEC lesson).
- **`[20, 55]` replaces the default** only if it is ahead of it in both
  periods with p < 0.05; otherwise the default stays.
- Beating SPY and cash alone is not a pass.

**What is reported:** each run's return, volatility, Sharpe, worst fall
and share of time invested per period; each stock's share of the profit;
the number of fills and the money traded; and the 21-stock run beside the
18.

**What follows:** a pass makes a Schwab paper run of the default on the 18
the next step, sized so whole shares fit (about 100,000 USD of paper
money). A fail is written up here and not re-tuned on these years, and
`trend_ensemble` stays a crypto strategy. With two settings, two periods
and two cost levels, one pass is weak evidence: a pass in both periods and
at both costs is what would change a plan.

**Results (run Nov 27 2026).** The default fails: ahead of the same stocks
held equally in 2019–2022, behind them in 2023–2026. `[20, 55]` does not
replace it. `trend_ensemble` stays a crypto strategy.

Each cell gives the Sharpe (×√252), then the total return. The benchmarks
are mixed with cash to the strategy's volatility in that period, so their
Sharpe is the benchmark's own. p is the chance, over 10,000 paired 20-day
block resamples, that the strategy's Sharpe is not above the benchmark's.

| The 18, 5 bps a side | A: Aug 12 2019 – Dec 2022 | B: Jan 2023 – Nov 5 2026 |
|---|---|---|
| Default | **1.00**, +20.3% | **0.80**, +15.3% |
| Same stocks held equally, same vol | 0.59, +11.3% (p = 0.16) | 1.27, +25.9% (p = 0.97) |
| SPY and cash, same vol | 0.47, +8.7% (p = 0.11) | 1.21, +24.4% (p = 0.93) |
| `[20, 55]` | 0.97, +19.4% | 0.70, +13.8% |
| Default at 15 bps | 0.89, +17.6% | 0.66, +12.5% |
| Default without its best stock (TSLA in A, NVDA in B), against the same stocks held equally | 0.75 against 0.44 (p = 0.22) | 0.63 against 1.13 (p = 0.98) |
| Hold SPY | +32.8%, 34.1% fall | +92.5%, 19.0% fall |
| Hold the 18 equally, full weight | +51.6%, Sharpe 0.59, 38.6% fall | +129.4%, Sharpe 1.27, 21.0% fall |

- **The default fails on period B.** It is ahead of the equal-weight
  stocks in A at both costs (+0.41 and +0.30 in Sharpe, p = 0.16 and
  0.24, so not significant), and behind them in B at both costs (−0.47
  and −0.61). It is the ETF result again: in a steady rise, being half
  out of the market costs more than the trend timing saves.
- **`[20, 55]` does not replace it:** a little behind in A (0.97 against
  1.00) and behind in B (0.70 against 0.80), at a quarter of the fills
  (959 and 1,173 against 4,271 and 4,721).
- **It runs quietly:** 4.8–5.6% volatility, 29% invested on average, and
  a worst fall of 7.1% in A and 4.7% in B, against 9.0% and 5.9% for the
  equal-weight stocks at the same volatility. It traded about 2.6 and 3.0
  million USD on its 100,000, mostly small resizes.
- **Its profit came from the same names as holding's:**
  - A: TSLA 30%, NVDA 16%, AAPL 14%, AMD 14%, F 13%, GOOGL 8%, MSFT 7%;
    VZ, INTC, MMM and T lost 2–5% each.
  - B: NVDA 27%, AMD 24%, META 21%, GOOGL 20%, INTC 15%, AAPL 11%; PFE,
    NKE, KHC, VZ, BA and F lost 5–10% each.
- **The 21 (reported, not judged)** tell the same story. A: 0.94 against
  0.52 for the 21 held equally. B: 0.90 against 1.16 (p = 0.86). PLTR was
  19% of B's profit, and DKI about 0%.
- **Against SPY and cash** too it is ahead in A and behind in B.
- **Bad bars:** one fill, NKE bought on Jun 5 2023 at 107.94 (5 shares;
  the bar opens 0.3% above its own high), worth about 1.6 USD. No fill on
  DKI's Oct 7 2026, but in the 21 one share was bought at the next open
  (68.54) on that day's close and sold the day after at 30.98, as DKI
  fell 95% in a week: about −38 USD.
- **Cash yield and dividends** (checked Nov 28 2026; see [On 13
  ETFs](#on-13-etfs-schwab-daily-bars-20192026)): crediting 3-month
  T-bill rates to idle cash and each stock's dividends to what is held
  widens period B's gap (+32.9% against +45.9% for the 18 with cash,
  Sharpe 1.57 against 2.08; excess Sharpe 0.64 against 1.15) and leaves
  period A's lead insignificant (+25.1% against +15.5%, p = 0.15).

**Found while running (Nov 27 2026):**
- **Period A starts Aug 12 2019,** the first bar after the 1,081-bar
  warm-up from Apr 27 2015, as the plan defines it; "Sep 2019" was copied
  from the ETF run. Every run, setting and benchmark starts that day.
- **The benchmarks and Sharpe** are worked out by a script outside Kestrel
  from the backtests' daily equity and the stored closes, as planned. The
  benchmarks carry no costs.
- A Schwab backtest reads the Schwab token file even with
  `--bars-from-database`, so the runs were made one at a time.
- **Rerun Nov 27 2026 on the fixed build** (see [Trend ensemble: Kraken's
  bars, and its
  sensitivity](#trend-ensemble-krakens-bars-and-its-sensitivity-planned-and-run-nov-27-2026));
  the table and figures above are from it. The build before the fix
  reproduces what was first published here (Sharpe 1.09 and 0.87, 4,273
  and 4,733 fills), so the differences are the fix. They are larger than
  on crypto because the old walk filled about three quarters of these
  orders at the decision day's close, stamped at the next open, not at
  the next open as planned. The fixed build fills them at the open.
  Every Sharpe fell by 0.07–0.12 (the default 1.09 →
  1.00 and 0.87 → 0.80), and the verdict is the same: it fails on period
  B. Runs on SPY alone, BTC alone and the market maker are the same on
  both builds, so single-symbol tests and quote replays are not affected.
  The benchmark returns and p-values are
  from a rebuilt script (the first was not kept), which reproduces the
  first ones on the old build to within 0.3 points and 0.03; the
  benchmarks' own Sharpes and the shares of profit are as first
  published (the shares moved by at most a point).

### ETFs, 2003–2014 (planned and run Nov 27 2026)

The ETF run above found no edge over SPY and cash at the same risk in
2019–2026, years with one long rise and two short falls. Trend following's
case rests on long bear markets, and none of Kestrel's stock or ETF tests
has seen one: the stored Schwab bars start in Apr 2015. Schwab serves
older daily bars (checked Nov 27 2026: SPY, DIA and the five sector funds
from Jan 1999, the rest from their listing), so the same rules can be run
on 2003–2014, which holds the 2007–2009 fall. This test is written down
before the data is imported, and no setting changes after the results are
seen. A bug found while running is fixed, rerun and noted.

**Already seen:** none of these years, in any Kestrel test. The 13 ETFs
and the rules are the ETF run's.

**Data:**
- Schwab daily bars of the 13 (SPY, QQQ, IWM, DIA, EEM, EFA, GLD, TLT, XLE,
  XLF, XLK, XLU and XLV), from Jan 1999 or each one's listing, imported
  with `bars 1d <count> --store`, split-adjusted and without dividends, as
  stored now. Schwab refuses a request that starts before a symbol's
  listing (HTTP 400, "StartDate must be miliseconds from epoch") instead of
  starting at the listing, so each is fetched with a count that starts
  after it.
- **Listings,** to be confirmed by the import: QQQ Mar 1999, IWM May 2000,
  EFA Aug 2001, TLT Jul 2002, EEM Apr 2003 and GLD Nov 2004. EEM and GLD
  join when their bars start, with the history they have, as on a new
  listing.
- **The stored 2015–2026 bars are not to change:** `--store` upserts, so
  the 13's stored rows are copied first and compared after the import,
  and any change is listed. A spot check before the import found one
  close, EEM's on Aug 12 2019, already 0.7% from what Schwab serves now.
- Every bar is checked for shape (high and low enclosing open and close)
  and for the bad-print outliers of [Bad prints in the stored
  bars](#bad-prints-in-the-stored-bars-planned-and-run-nov-25-2026); flagged bars
  are left in, and any fill on one is listed.

**Periods**, each with the bars before it as warm-up (1,081 for the
default; the sector funds have about 1,010 by Jan 2003 and run with what
they have):
- **A:** Jan 2 2003 – Dec 31 2008: the rise of 2003–2007 and the fall of
  2007–2008.
- **B:** Jan 2 2009 – Dec 31 2014: the recovery from Mar 2009, the 2011
  fall, and the rise to the start of the stored bars.

**Account, costs and strategies:** as the ETF run and the single-stock
test: 100,000 USD in whole shares, no commission, filled at the next open,
at 5 and 15 bps a side; `trend_ensemble` default and `[20, 55]`, both
with `days_per_year = 252`.

**Benchmarks** (a script outside Kestrel, from the same bars, without
costs): SPY and cash mixed to the strategy's volatility in each period
(deciding, as in the ETF run); the 13 held equally, rebalanced monthly,
at the same volatility (also reported); and for context holding SPY and
the 13 at full weight. Sharpe ×√252, and a p from a paired 20-day block
bootstrap. The falls of 20% or more in SPY are reported as in
[Falls and the rest](#falls-the-rest-and-a-slice-beside-spy-nov-27-2026).

**What counts as passing** (at 5 bps, unless it says 15): the default's
Sharpe above SPY and cash's at its volatility in both periods, and still
above at 15 bps. `[20, 55]` replaces the default only if it is ahead in
both periods with p < 0.05.

**What follows:** the 2019–2026 run has already failed, so a pass here
does not start a paper run on its own. It would be written up as an edge
in these years only, the case for trend following in a long fall. A fail
in both, together with 2019–2026, closes `trend_ensemble` on ETFs. With
two settings, two periods and two cost levels, one pass is weak evidence.

**Results (run Nov 27 2026).** The default fails: ahead of SPY and cash
in 2003–2008, which holds the 2007–2009 fall, and behind it in 2009–2014.
`[20, 55]` does not replace it. With the 2019–2026 run, `trend_ensemble`
is closed on ETFs.

Each cell gives the Sharpe (×√252), then the total return; p as in the
single-stock test.

| The 13, 5 bps a side | A: Jan 2003 – Dec 2008 | B: Jan 2009 – Dec 2014 |
|---|---|---|
| Default | **0.44**, +14.2% | **0.48**, +16.1% |
| SPY and cash, same vol | 0.10, +2.2% (p = 0.15) | 0.82, +30.2% (p = 0.94) |
| The 13 held equally, same vol | 0.36, +11.7% (p = 0.43) | 0.78, +28.9% (p = 0.94) |
| `[20, 55]` | 0.60, +20.4% | 0.41, +14.6% |
| Default at 15 bps | 0.26, +7.9% | 0.30, +9.4% |
| Hold SPY | −0.9%, 51.8% fall | +121.1%, 27.1% fall |
| Hold the 13 equally, full weight | +34.8%, 46.5% fall | +95.4%, 23.6% fall |

- **The default fails on period B.** It is ahead of SPY and cash in A at
  both costs (+0.34 and +0.16 in Sharpe, not significant), and behind in B
  at both (−0.34 and −0.52).
- **2003–2008 is the case for trend following, and it shows:** in SPY's
  fall from Oct 9 2007 to Nov 20 2008 (−51.8% over 283 days) it lost 8.0%
  against 16.0% for SPY and cash at its volatility, and its worst fall
  over the period was 9.1% against 16.0%. It was also ahead because SPY
  went nowhere in those six years while emerging markets, gold and energy
  rose: EEM, GLD, XLE and EFA made 99% of its profit. Against the 13
  held equally, which owned those too, it was only level (0.44 against
  0.36, p = 0.43).
- **2009–2014 is the ETF result of 2019–2026 again:** a 42-day fall to
  Mar 2009, in which it lost 1.5% against 9.0%, then a long rise, in which
  being half in cash cost more than the fall saved.
- **`[20, 55]` does not replace it:** ahead in A (0.60 against 0.44) and
  behind in B (0.41 against 0.48), at a fifth of the fills.
- **Rerun Nov 27 2026 on the fixed build**, as for the single stocks
  (above); the figures here are from it. The build before the fix
  reproduces those first published (0.42 and 0.45; −8.7% against −15.9%
  in the 2007–2008 fall). It too filled about 70% of these orders at the
  decision day's close; at the next open, as planned, the ETFs' small
  overnight moves change little, and every Sharpe rose by 0.02–0.04. The
  verdict is the same.
- **Turnover:** about 6.5 million USD traded in each six-year period, so
  15 bps a side took about 6 points off each.
- **Cash yield and dividends** (checked Nov 28 2026; see [On 13
  ETFs](#on-13-etfs-schwab-daily-bars-20192026)): crediting 3-month
  T-bills and dividends on both sides leaves period B behind (+23.2%
  against +35.8% for SPY and cash, Sharpe 0.65 against 0.94) and shrinks
  period A's lead (+30.8% against +18.5%, Sharpe 0.86 against 0.55,
  p = 0.22; level with the 13 held equally at +29.6% and 0.83, p = 0.52).

**Found while running (Nov 27 2026):**
- **The import** stored 7,000 bars each for SPY, DIA, XLE, XLF, XLK, XLU
  and XLV from Jan 1999, and from their listings QQQ (Mar 11 1999), IWM
  (May 26 2000), EFA (Aug 29 2001), TLT (Aug 1 2002), EEM (Apr 16 2003)
  and GLD (Nov 18 2004), as the plan expected. Each count was found by
  stepping back until Schwab refused.
- **The stored 2015–2026 rows:** none went missing, 128 newer bars were
  added (to Nov 25 2026), and one series changed: EEM's 392 daily bars
  from May 25 2018 to Dec 13 2019, each moved by the same −0.266326.
  Schwab now applies that amount to every EEM bar before Dec 16 2019; the
  old rows were fetched at different times, so only those before May 25
  2018 had it, which left a 0.57% step on that day. The new series is kept
  as the consistent one. The 2019–2026 ETF run, rerun on it, gives the
  same result (+27.6%, Sharpe 0.68; +26.8% and 0.65 on the build with the
  walk fix, see [On 13 ETFs](#on-13-etfs-schwab-daily-bars-20192026)).
- **Data checks on 1999–2015:** 19 bars a few cents outside their own
  range (mostly Jan 2007 and mid-2008), and 2 bad lows on EFA (Sep 29
  2008 and Aug 3 2009), left in. One fill fell on a flagged day: EFA sold
  on Sep 29 2008 at that day's open (59.72), so the bad low did not price
  it. Eight of the ETFs (two bars on XLK) also have a bar dated Saturday Jan 6
  2007, left in.
- **XLE has no bars from May 1 to May 12 2008** (8 trading days) or Jan 2–3
  2008. A gap of more than 7 bars and a week restarts a symbol's models,
  so XLE's models started again on May 13 2008, during its rise to the
  July 2008 top. XLE made 31% of period A's profit, so the gap may have
  cost or saved some of it; it is left as it is, not filled.
- **The warm-ups** were short before Jan 2003: SPY, DIA and the sector
  funds had about 985 of 1,081 bars, QQQ 958, IWM 651, EFA 334 and TLT
  106; EEM and GLD started with none when they listed.

### Trend ensemble: Kraken's bars, and its sensitivity (planned and run Nov 27 2026)

`trend_ensemble` is the one strategy here that has passed, so before it is
written about, two checks: that the Binance.US result is not an artefact
of Binance.US's bars, and that it does not rest on its exact settings or
timing. Both are written down before they are run, and nothing here
changes after the results are seen. Neither is a new pass or fail for the
strategy: each says whether the result stands up, and is reported as such.

**1. The same run on Kraken's bars.** The Binance.US run (11 USDT pairs,
2022–2026) uses one venue's thin books, with the bad prints of [Bad prints
in the stored bars](#bad-prints-in-the-stored-bars-planned-and-run-nov-25-2026).
Kraken's archive has the same coins against USD, so the same rules can be
run on bars from another venue.
- **Data:** Kraken's OHLCVT archive (the file the Kraken test used, kept
  in `kraken_data/`), daily bars of ADA, BNB, BTC, DOGE (Kraken's XDG),
  ETH, LINK, LTC, NEAR, SOL, XRP and ZEC against USD. BTC, ETH, LTC, XRP
  and ZEC are already stored; ADA, BNB, DOGE, LINK, NEAR and SOL are
  imported from the archive as they are, with the untrusted-file handling,
  and the stored pairs are left as they are. In the archive (checked Nov
  27 2026): ADA from Sep 2018, LINK Sep 2019, DOGE Dec 2019, SOL Jun 2021,
  NEAR Jun 16 2022 and BNB Apr 22 2025, all to Sep 30 2026. NEAR and BNB
  join when their bars start.
- **Periods:** 2022–2024, and Jan 2025 – Sep 30 2026 (the archive's end).
  The Binance.US run is rerun to the same end date, so the two cover the
  same days. Kraken's longer history gives its models a full 1,081-bar
  warm-up where Binance.US has about 850; that difference is left in and
  noted.
- **Run:** `trend_ensemble` default, 1,000 USD, the Binance.US run's costs
  (2 bps taker fee and 5 bps slippage a side), so only the bars differ.
- **It stands up** if, on Kraken's bars, the Sharpe is above BTC and cash
  at its volatility (Kraken's BTC/USD) in both periods, as it is on
  Binance.US. Also reported: the daily correlation of the two runs, each
  run's return and worst fall, and each coin's share of the profit on
  both.

**2. Sensitivity to timing and settings.** The default is run with one
thing changed at a time, every other setting as before:
- **Timing,** on Binance.US 2022–2026 only (the one data set with stored
  1-hour bars for the fills): the rebalance's orders filled 1, 4 and 12
  hours after the daily close, with `--fill-delay` set to that delay and
  `--fill-timeframe 1h`, sized from the close as now. The 12-hour delay
  stands in for trading at midday instead of at the close. A run with
  1-hour fills and no delay is reported beside them, so the delay is the
  only difference.

  *Amended Nov 27 2026, before any timing run.* The plan as first written
  set `order_latency_ms` to the delay. Two problems turned up in that
  method before it was run, and it would not have measured these delays:
  - **The latency applies to every order, so some buys were delayed
    twice.** `trend_ensemble` places a rebalance's buys only once its
    sells have filled. Each buy then waited the latency again, so with
    12 hours a buy filled about 24 hours after the close. On Binance.US
    in Jan–Feb 2022 that happened to 5 of 55 buys, and it put off 4 of
    the next days' rebalances. (Gemini's review caught this.)
  - **The backtest walked each symbol's hour on its own,** so the clock
    was already at the end of the hour when the next symbol's open was
    replayed. An order due exactly on the hour therefore filled at the
    open an hour earlier: 1, 4 and 12 hours tested 0, 3 and 11. A buy
    placed when another symbol's sell filled could also meet its own
    symbol later in that symbol's bar.

  Both are fixed in the backtest. All symbols' bars that close together
  are now walked side by side. `--fill-delay` holds only the orders placed
  on the close, so a rebalance's sells and buys trade at the same time.
  The walk change also moves a few fills in daily runs without a delay
  (about 3% of them on Binance.US in Q1 2022, which had filled later in
  their own symbol's day). So check 1 and the settings runs are rerun on
  the fixed build, and both sets of numbers are reported.
- **Settings,** on the Kraken test's A8 (2015–2017, 8 pairs) and B
  (2018–2021, 11 pairs) at 10 bps, and on Binance.US 2022–2026:
  `target_vol` at 0.125 and 0.5 (default 0.25), `rebalance_threshold` at
  0.1 and 0.4 (0.2), and `vol_bars` at 45 and 180 (90).
- **It stands up** if every variant keeps the default's verdict: a Sharpe
  above BTC and cash at its own volatility, in each period the default was
  judged on (A8 and B; 2022–2024 and 2025–2026). Each variant's Sharpe,
  return, volatility, worst fall and number of fills is reported, whether
  it keeps the verdict or not; none is picked as better than the default.

**What follows:** if both stand up, a post can say the result held on a
second venue's bars and across these timings and settings. If either does
not, the post says where it broke, and the default is not changed to a
variant that did better: with nine variants and three data sets, one
doing better is expected by chance.

**Results (run Nov 27 2026, on the fixed build).** Both checks stand up.
On Kraken's bars, in both periods, and in every one of the 9 variants (6
settings, 3 delays) in every period it was judged on, the Sharpe is above
BTC and cash at the same volatility.

Each cell gives the Sharpe (×√365, daily), total return, volatility, worst
fall (the largest percentage fall of the daily equity curve; `backtest`
prints the largest dollar fall, and intraday when `--fill-timeframe` is
set), then the number of fills. BTC and cash is BTC mixed with cash to the
run's volatility and rebalanced daily, so its Sharpe is BTC's own.

**1. Kraken's bars.**

| Default | 2022–2024 | 2025 – Sep 30 2026 |
|---|---|---|
| Kraken's bars | **1.18**, +29.3%, 7.5%, −6.7%, 1,777 | **0.65**, +7.3%, 6.5%, −5.5%, 877 |
| Kraken's BTC and cash, same vol | 0.68, +15.7% | 0.06, +0.3% |
| Binance.US bars | **1.21**, +31.8%, 7.9%, −7.2%, 3,139 | **0.66**, +7.8%, 6.8%, −5.8%, 2,007 |
| Binance.US BTC and cash, same vol | 0.68, +16.4% | 0.05, +0.2% |

- **The two venues give nearly the same run:** a daily correlation of
  0.98 in both periods, and Sharpes within 0.03 of each other.
- **2022–2024's profit is spread out on both.** On Kraken: XRP 18%, SOL
  18%, BTC 16%, DOGE 15%, ADA 14%, NEAR 11%, ETH 7%, LINK 3%, ZEC and BNB
  0%, LTC −3%. On Binance.US: XRP 17%, BTC, SOL and ADA 14% each, DOGE
  12%, NEAR 11%, BNB 10%, ETH 6%, LINK 4%, ZEC 0%, LTC −3%. BNB has no
  Kraken bars before Apr 22 2025.
- **2025–2026's profit comes from ZEC on both:** 95% of it on Kraken and
  84% on Binance.US, with NEAR 36% and 26%. ADA, DOGE, BTC and SOL lost
  on both. This is the ZEC lesson again: the holdout's lead over BTC and
  cash is one coin's rally, on either venue's bars.
- **Bootstrap p-values against BTC and cash** (paired 20-day circular
  block bootstrap, 10,000 resamples, checked Nov 28 2026): on Kraken's
  bars, p = 0.21 in 2022–2024 and 0.20 in 2025 – Sep 2026 (0.38 without
  ZEC, Sharpe 0.29 against 0.06; Binance.US over the same days, p =
  0.20). None of the 2–4 year slices after 2015–2017 is significant on
  its own; chaining the non-overlapping runs from Jan 2015 to Nov 14
  2026 (Kraken A8 and B at 10 bps, then Binance.US, 4,332 days) gives a
  Sharpe of 1.38 (+232.9%, −13.8% fall) against 1.00 (+136.1%, −14.9%
  fall) for BTC and cash at 11.2% BTC, with p = 0.09 (0.12 at 35 bps on
  Kraken, 0.12 without ZEC on Binance.US, and 0.08 on Kraken's bars
  throughout to Sep 30 2026: 1.44 against 1.04).

**2a. Settings** (A8 and B at 10 bps a side, Kraken; Binance.US at its
own costs):

| Variant | A8 2015–2017 | B 2018–2021 | Binance.US 2022–2024 | Binance.US 2025 – Nov 14 2026 |
|---|---|---|---|---|
| Default | **3.01**, +74.2%, 6.2%, −4.2%, 1,176 | **1.05**, +40.2%, 8.4%, −7.5%, 4,328 | **1.21**, +31.8%, 7.9%, −7.2%, 3,139 | **0.30**, +3.4%, 6.8%, −5.8%, 2,139 |
| `target_vol` 0.125 | **2.99**, +31.9%, 3.1%, −2.1%, 1,170 | **1.05**, +18.9%, 4.2%, −3.8%, 4,309 | **1.19**, +14.9%, 3.9%, −3.6%, 2,746 | **0.33**, +2.0%, 3.4%, −2.9%, 1,832 |
| `target_vol` 0.5 | **2.94**, +183.1%, 12.1%, −8.3%, 1,171 | **1.04**, +90.1%, 16.8%, −14.6%, 4,331 | **1.17**, +64.8%, 15.2%, −13.5%, 3,200 | **0.29**, +5.5%, 12.8%, −10.1%, 2,177 |
| `rebalance_threshold` 0.1 | **3.00**, +72.7%, 6.1%, −4.3%, 1,303 | **1.04**, +39.3%, 8.3%, −7.4%, 4,582 | **1.20**, +31.4%, 7.8%, −7.3%, 3,230 | **0.29**, +3.3%, 6.8%, −5.8%, 2,185 |
| `rebalance_threshold` 0.4 | **3.01**, +77.5%, 6.4%, −4.3%, 1,129 | **1.02**, +39.7%, 8.5%, −7.5%, 4,251 | **1.23**, +33.0%, 8.0%, −7.1%, 3,109 | **0.33**, +3.9%, 6.9%, −5.5%, 2,118 |
| `vol_bars` 45 | **3.03**, +80.9%, 6.6%, −4.9%, 1,303 | **1.19**, +48.4%, 8.6%, −6.2%, 4,416 | **1.25**, +32.3%, 7.7%, −6.8%, 3,189 | **0.30**, +3.5%, 6.9%, −6.2%, 2,130 |
| `vol_bars` 180 | **2.89**, +64.6%, 5.8%, −3.4%, 998 | **1.05**, +39.6%, 8.2%, −6.5%, 4,239 | **1.23**, +32.9%, 8.0%, −7.2%, 3,051 | **0.22**, +2.3%, 6.6%, −5.6%, 2,134 |
| BTC and cash, at the default's vol | 2.04, +45.4% | 0.79, +28.7% | 0.68, +16.4% | −0.26, −3.7% |

- **No setting changes the verdict.** The narrowest margin among them is
  `vol_bars = 180` in the Binance.US holdout: 0.22 against −0.26.
- **`target_vol` scales the run and nothing else:** return, volatility
  and fall double or halve with it, and the Sharpe stays within 0.07 of
  the default's in each period.
- **`rebalance_threshold` changes the number of fills by up to 11%, and
  the Sharpe by at most 0.03.** `vol_bars = 45` is the best in three of
  the four periods (B by 0.14). Per the plan, that does not make it the
  default.

**2b. Timing** (Binance.US, 1-hour fill bars, `--fill-delay`):

| Fills, 1-hour bars | 2022–2024 | 2025 – Nov 14 2026 |
|---|---|---|
| No delay (the reference) | **1.21**, +31.9%, 7.9%, −7.2%, 3,140 | **0.29**, +3.4%, 6.8%, −5.8%, 2,137 |
| 1 hour after the close | **1.22**, +32.3%, 7.9%, −7.3%, 3,138 | **0.28**, +3.2%, 6.8%, −5.6%, 2,136 |
| 4 hours | **1.17**, +30.8%, 7.9%, −7.3%, 3,134 | **0.30**, +3.4%, 6.8%, −5.6%, 2,138 |
| 12 hours (midday) | **1.16**, +30.7%, 7.9%, −7.5%, 3,130 | **0.19**, +2.0%, 6.8%, −6.4%, 2,136 |
| BTC and cash, at the reference's vol | 0.70, +16.8% | −0.26, −3.7% |

- **No delay changes the verdict.** Trading at midday instead of at the
  close cost 0.05 of Sharpe in 2022–2024 and 0.10 in the holdout
  (+30.7% against +31.9%, +2.0% against +3.4%). The 12-hour holdout run,
  0.19 against −0.26, is the narrowest margin of the test. One and four
  hours moved the Sharpe by at most 0.04.
- **The reference run with 1-hour fills matches the daily-bar run**
  (1.21, +31.9% against 1.21, +31.8% in 2022–2024), so 1-hour fills alone
  change nothing. Its BTC-and-cash Sharpe is 0.70, not 0.68, because the
  marks come from the 1-hour bars.

**Found while running (Nov 27 2026):**
- **The backtest bugs in the plan's amendment** (above) are fixed, and
  tests cover them. One more effect of the fix showed up: in the old walk,
  a rebalance that came due before every symbol's bar had been seen could
  fill against the later symbols' bars of the same day. Those are prices
  from before the decision. It happened at the start of a run, where the
  warm-up completes two periods at once, and after a missing bar. Now the
  second rebalance waits for the first's orders, as the strategy intends.
- **Numbers on the fixed build differ slightly from the old one:**
  - The defaults' Sharpes: A8 3.01 (was 3.02), B 1.05 (1.07),
    Binance.US 2022–2024 1.21 (1.23), and the 2025 – Nov 14 2026 holdout
    (`--to 2026-11-15`, 683 daily bars) 0.30, +3.4% against 0.23, +2.5%
    on the old build. The earlier sections' holdout figures (0.26, +2.8%
    in [Trend ensemble in Kestrel](#trend-ensemble-in-kestrel), and 0.20,
    +2.1% in the [Turtle breakout screen](#turtle-breakout-screen)) are
    not explained by their end dates: the old build gives 0.23 (+2.51% and
    +2.48%) run to Nov 13 and to Nov 18 alike, so they come from builds or
    data before it.
  - Check 1's Kraken run: 1.18 (1.16) in 2022–2024 and 0.65 (0.65) after.
  - No verdict changed. The earlier crypto sections were rerun on the
    fixed build the same day and updated, each with a note, and so were
    the Schwab stock and ETF sections. The single stocks moved most: the
    old walk filled most of those orders at the decision day's close
    rather than the next open.
- **Data checks on the six imported Kraken series** (11,993 daily bars,
  by the rules of [Bad prints in the stored
  bars](#bad-prints-in-the-stored-bars-planned-and-run-nov-25-2026)): no shape
  failures and no missing days. Four bars fail at `f = 2`, all wicks:
  DOGE/USD on Oct 10 2025 in the holdout (a low of 0.091, venue-only
  against Binance.US's 0.174–0.254) and on its Dec 19 2019 listing day
  (a high of 0.037 against 0.0021–0.0025, venue-only, warm-up), and
  Kraken's Feb 22 2021 flash-crash lows on ADA/USD (0.156, venue-only,
  warm-up) and LINK/USD (13.1, no stored second source, warm-up).
  Twenty-eight bars in 2022–2026 are suspect at `f = 1.25` (26
  venue-only, including BNB/USD highs on May 6 2025 and Jan 19 2026 and
  NEAR/USD's second-day open on Jun 17 2022 before its 90-bar volatility
  warmed up). None of the flags is a close, and no fill fell on or read
  a bad bar, so Check 1 is unaffected.
- **The warm-ups in Jan 2022:**
  - Binance.US has about 830 of the 1,081 bars asked for (SOL 470, XRP
    479; LINK, NEAR and ZEC none).
  - Kraken has the full 1,081 for ADA, BTC, ETH, LTC, XRP and ZEC, with
    LINK at 829, DOGE 744, SOL 198, and NEAR and BNB none.
  - In Jan 2025 Kraken's NEAR has 930 and its BNB still none.
- **The by-coin shares** value each day's holdings at the daily close.
  What they leave out (fees, and fill prices against those closes) is
  +23 USD of Kraken's 2022–2024 equity change of +293 USD.

### The 10-day breakout on high volume (planned and run Dec 6 2026)

Day-trading guides ask for a breakout on high "relative volume": a day that
trades well above its recent average. `breakout` has this filter
(`volume_ratio`), but it has been tried only on the 1-hour range breakout
(see [Breakout on crypto, May–Oct
2026](#breakout-on-crypto-mayoct-2026)), where it made less than the plain
entry. It has not been run on the 10-day breakout, the strongest
single-symbol result here, on any data. This test is written down before
any run, and no setting changes after the results are seen.

**Why three runs, not two.** A buy-stop fills before its day's volume is
known, so the filter needs an entry at a close: buy at market after a close
above the 10-day high, if that day traded `volume_ratio` times its 20-day
average. That changes the entry as well as adding the filter, so each pair
is run three ways:

| Run | Settings, beside the 10-day breakout's own (see [Crypto on Kraken](#crypto-on-kraken-20152021-planned-nov-24-2026-run-nov-25)) |
|---|---|
| S, the stop entry as traded | `confirm = "none"`, `entry = "stop"` |
| C, entry after a close above | `confirm = "closes"`, `confirm_closes = 1` |
| V, the same on high volume | C with `volume_ratio = 1.5`, `volume_bars = 20` |
| V2, reported only | C with `volume_ratio = 2`, `volume_bars = 20` |

V's trades are the C trades whose breakout day traded on high volume, so
V against C, and V's trades against the C trades it skipped, measure what
volume adds; V against S measures whether it is worth trading.

**Data, periods and costs.** No new data. Each period is run as before:
- **D**, Binance.US, Jan 1 2022 – Nov 1 2026: BTC/USDT, SOL/USDT,
  ZEC/USDT, ETH/USD, ADA/USD, XRP/USD and HYPE/USD, filled on 1-hour bars
  (`--fill-timeframe 1h`), 2 bps taker fee and 5 bps slippage.
- **A8**, Kraken, Jan 1 2015 – Dec 31 2017: BTC, ETH, LTC, XRP, XMR, ETC,
  ZEC and DASH against USD.
- **B**, Kraken, Jan 1 2018 – Dec 31 2021: those eight and XLM, REP and
  EOS.
- Kraken's runs use daily bars only (filled at the next price after each
  close), at 10 bps a side (5 fee, 5 slippage) and 35 bps (30 and 5).
  Bars come from the database (`--bars-from-database`).

**Measures.** Each trade's return is from its fills, net of fees, and its
drift is the pair's average daily close-to-close return over the period
times the days held ("over drift", as in [Daily stock
setups](#daily-stock-setups-against-holding)). Results are pooled over the
pairs of a period. Trades held across a gap of more than 7 days are listed
and left out, as before. A trade whose entry or exit fill is at a bar that
`bar_flags` marks bad, or at the Jan 13 2018 XMR and ZEC opens (see Found
while running above), is left out and listed.

**Check first.** S on D should give about the earlier 697 trades and
+0.82% a trade. If the count is off by more than 2% or the average by more
than 0.05%, the difference is found and noted before anything else is
read.

**Pass.** Volume confirmation goes into the paper run's settings only if
all of these hold, at 10 bps for Kraken:
1. V beats C over drift in each of D, A8 and B.
2. V's trades beat the C trades it skipped, pooled over the three periods,
   with t ≥ 2 (Welch).
3. V beats S over drift in each of D, A8 and B, and is still positive over
   drift in B at 35 bps.

If 1 and 2 hold but not 3, volume carries information on this breakout but
the stop entry stays, and that is noted. V2 is reported beside V and not
judged: one threshold, chosen before the runs, is the test.

**Found while running.** The check was off: S on D gave 701 trades and
+0.76% a trade. With `--keep-flagged-bars` it gives exactly 697 and +0.82%,
so the difference is the bad-print handling added since Nov 24 (wicks cut,
bad bars dropped; see [Bad prints in the stored
bars](#bad-prints-in-the-stored-bars-planned-and-run-nov-25-2026)), not the runs.
The test keeps the default handling. One ZEC trade in each of S and C
filled on the bad 1-minute bars of Nov 7 2025 and is left out; LTC's
16-day trade of Mar 2015 is left out of A8's S under the gap rule. On
Kraken, S matches the earlier test where they overlap (B: 1,275 trades,
+0.68% over drift, against 1,277 and +0.67%).

**Results (run Dec 6 2026). Fails.** Volume helped on Binance.US and not
on Kraken's bars, where the trades it skipped did as well as those it took.
Each cell gives the trades and the average a trade over drift (t), pooled
over the pairs:

| Run | D (7 bps) | A8 (10 bps) | B (10 bps) | A8 (35 bps) | B (35 bps) |
|---|---|---|---|---|---|
| S | 701, +0.58% (2.12) | 419, +2.32% (3.64) | 1,275, +0.68% (2.43) | +1.80% | +0.18% |
| C | 409, +0.39% (1.04) | 265, +1.84% (1.86) | 730, +0.24% (0.75) | +1.33% | −0.26% |
| V | 231, +1.37% (2.44) | 167, +1.08% (0.82) | 460, +0.04% (0.09) | +0.57% | −0.46% |
| V2 | 157, +1.39% (1.85) | 119, +2.52% (1.32) | 321, +0.22% (0.34) | +2.00% | −0.28% |
| C's trades V took | 179, +1.59% | 124, +1.48% | 338, +0.22% | | |
| C's trades V skipped | 230, −0.55% | 141, +2.16% | 392, +0.26% | | |
| Welch t, took against skipped | 2.71 | −0.34 | −0.06 | | |

- **1 fails:** V beats C on D only; it is behind C in A8 and B.
- **2 fails:** pooled over the three periods, the trades V took made
  +0.85% over drift against +0.37% for those it skipped, t = 0.85.
- **3 fails:** V is behind S in A8 and B, and negative over drift in B at
  35 bps (−0.46%).
- **D's gain is mostly ZEC and XRP:** V made +3.10% a trade over drift on
  ZEC (50 trades) and +3.87% on XRP (11), against +1.22% and +1.32% for C.
- **The close entry itself costs:** C trails S in every period, by 0.2 to
  0.5 points a trade. Waiting for the close buys later, after much of the
  breakout day's move.
- V2 is reported only. It is ahead of V in A8 and B but behind S in both.
- `volume_ratio` stays off for the 10-day breakout, and the stop entry
  stays. Scripts and logs are in the session scratchpad (`volbo/`), not
  kept.

### The chandelier stop and the squeeze breakout (planned and run Dec 8 2026)

Two things built this week have not been run on any data: `breakout`'s
chandelier trailing stop (`trail_atr`,
[#40](https://github.com/trprice/kestrel/issues/40)) and the
`squeeze_breakout` strategy
([#33](https://github.com/trprice/kestrel/issues/33)). Both tests are
written down here before any run of either, and no setting changes after the
results are seen. One run was made first to see the output's layout: the
20/10 Turtle below on BTC/USD, whose result was known already.

**Data, periods and costs.** No new data; bars come from the database
(`--bars-from-database`).
- **K**, Kraken, BTC/USD daily, Jan 1 2016 – Sep 30 2026: the series of the
  [Turtle breakout screen](#turtle-breakout-screen).
- **A8**, **B** and **D** as in [The 10-day breakout on high
  volume](#the-10-day-breakout-on-high-volume-planned-and-run-dec-6-2026):
  Kraken's eight pairs over 2015–2017 and eleven over 2018–2021, on daily
  bars at 10 bps a side (5 fee, 5 slippage); Binance.US's seven pairs,
  Jan 1 2022 – Nov 1 2026, filled on 1-hour bars at 2 bps and 5 bps. K is
  at Kraken's 10 bps.
- **E**, Schwab's daily bars for every stock and ETF stored, Jan 1 2016 –
  Nov 1 2026 (later listings from their first bar), at 5 bps of slippage
  and no commission; **E1** is the trades entered in 2016–2020 and **E2**
  those entered in 2021–2026.

**Measures.** As on Dec 6: each trade's return is from its fills, net of
fees; its drift is the pair's average daily close-to-close return over the
period times the days held; results are pooled over the pairs of a period,
and trades held across a gap of more than 7 days or filled on a bar
`bar_flags` marks bad are left out and listed. On K, each run is also
turned into a daily series, all of the account in each trade: its return a
year, Sharpe ratio (daily returns, 365 days), worst fall, the share of days
held, and its average daily return over that share of BTC's ("over
exposure-matched holding", with t on the daily differences).

**The chandelier stop.** Two runs of `breakout`, alike but for the trail:

| Run | Settings |
|---|---|
| T, the 20/10 Turtle as screened | `setup = "range"`, `range_bars = 20`, `atr_stop = 2`, `atr_bars = 20`, `trail_bars = 10`, `target_multiple = 0` |
| X, the chandelier | T with `trail_bars = 22`, `trail_atr = 3` |

*Check first:* T on K should give the earlier 79 trades. *Pass:* `trail_atr`
gets a paper run beside run 61 only if both hold:
1. X's average trade over drift is at least T's on K, and pooled on each of
   A8, B and D.
2. On K, X's worst fall is no deeper than T's and its return over
   exposure-matched holding is at least T's.

**The squeeze breakout.** `squeeze_breakout` on daily bars:

| Run | Settings |
|---|---|
| Q, the defaults | `bb_period = 20`, `bb_width = 2`, `kc_ema_period = 20`, `kc_atr_period = 20`, `kc_multiplier = 1.5`, `squeeze_bars = 6`; sold at a close at or under the middle band; no stop, no time limit |
| Q200, reported beside it | Q with `trend_sma = 200` |

Q is also run with `--random-entries 1000 --seed 1` on each pair, which
ranks the real run's return among 1,000 runs entering at random at its own
rate, with its own exit. *Pass:* the strategy gets saved state and a paper
run only if all of these hold for Q:
1. Its average trade over drift is positive in each of A8, B, D, E1 and E2.
   A data set with fewer than 100 trades is not judged, and with fewer than
   100 trades in all the strategy is untested, not failed.
2. Pooled over all of them, t ≥ 2.
3. Over the pairs with at least 5 trades, the average share of its random
   runs that the real run beats is above a half by 1.645 standard errors
   (the share is uniform between 0 and 1 if the entry adds nothing, so the
   standard error is √(1 / 12n) for n pairs).

**Found while running.**
- The first runs bought one unit of every pair, which is under Kraken's
  and Binance.US's minimum order for XRP, XLM and ADA, so those pairs'
  orders were refused and they made no trades. Every run was made again
  with each pair's quantity a power of ten worth 1,000 or more at its
  median close; no order was refused then. The figures below are the
  reruns'. BTC's own runs did not change.
- T on K gave the earlier 79 trades.
- LTC's 16-day trade of Mar 2015 is left out of A8 under the gap rule, in T
  and X alike.
- E could not be run on Dec 8: Schwab's bars are read through the Schwab
  provider, whose refresh token expired on Dec 5. The squeeze breakout's
  stock runs were made on Dec 9, once it was authorized again (below).

**Results, the chandelier stop (run Dec 8 2026). Fails.** X is behind T on
every data set. Each cell gives the trades and the average a trade over
drift (t), pooled over the pairs:

| Run | K | A8 | B | D |
|---|---|---|---|---|
| T | 79, +4.21% (1.83) | 87, +35.97% (2.28) | 321, +3.72% (1.87) | 184, +5.39% (1.21) |
| X | 89, +0.39% (0.23) | 115, +9.24% (2.08) | 324, +1.77% (1.25) | 174, +0.42% (0.20) |

- **1 fails:** X makes less over drift than T on K and on each of A8, B
  and D.
- **2 fails:** on K, X's worst fall is −69.5% against T's −56.6%, and it
  makes +0.06 bps a day over exposure-matched holding (t = 0.02) against
  T's +6.43 (t = 2.26).
- On Kraken's bars the chandelier is the tighter stop, not the looser one:
  X makes more trades and holds them for fewer bars (89 of 18.6 bars
  against 79 of 20.8 on K; 115 of 15.2 against 87 of 23.1 on A8). On D it
  holds longer (18.7 bars against 16.0) and does worse there too.
- `trail_atr` stays off, and gets no paper run.

**Results, the squeeze breakout on crypto (run Dec 8 2026). Not passed
on crypto; with the stock runs of Dec 9 (below) it fails.**

| Run | K | A8 | B | D | A8, B and D pooled |
|---|---|---|---|---|---|
| Q | 13, +10.93% (1.60) | 27, +3.27% (0.44) | 67, +7.74% (1.37) | 31, +1.34% (0.29) | 125, +5.19% (1.44) |
| Q200 | 9, +12.10% (1.28) | 20, +6.76% (0.70) | 34, +11.24% (1.14) | 16, +4.11% (0.49) | 70, +8.33% (1.44) |

- **Few trades, as feared:** 125 over 26 pair-periods, about one a pair
  every 9 months, since the release and the close above the upper band
  must fall on the same bar. No one crypto data set reaches the 100 trades
  that criterion 1 asks for, so none is judged alone; each is positive
  over drift.
- **2 fails on crypto alone:** pooled over A8, B and D, t = 1.44.
- **3 holds on crypto:** over the 12 pairs with at least 5 trades, the
  real run beat 66.7% of its random runs on average, 2.00 standard errors
  above a half. The spread is wide: EOS, ETC, BTC and XMR in B beat 96% or
  more of theirs, and REP, DASH and ZEC in B under 15%.
- **The trades it takes are large and mostly lose:** 38% won, with an
  average of +10.4% a trade, so a few long runs carry it.
- Q200 is reported only: fewer trades, the same t.
- Saved state and a paper run waited on the stock runs, which were run on
  Dec 9 and fail (below).

**Results, the squeeze breakout on stocks (run Dec 9 2026). Fails, and
the test is judged whole.** E is the 43 stocks and ETFs with Schwab daily
bars stored, Jan 1 2016 – Nov 1 2026, filled at the next open with 5 bps of
slippage and no commission. Each cell is the trades and the average a
trade over drift (t):

| Run | E1 (entered 2016–2020) | E2 (2021–2026) | E | ETFs | Stocks |
|---|---|---|---|---|---|
| Q | 94, −0.50% (−1.15) | 85, −0.51% (−0.28) | 179, −0.50% (−0.57) | 61, −1.39% (−2.41) | 118, −0.04% (−0.03) |
| Q200 | 74, −0.58% (−1.15) | 66, +0.89% (0.41) | 140, +0.11% (0.11) | 48, −1.12% (−3.84) | 92, +0.76% (0.47) |

- **1 is not judged:** E1 and E2 each have under 100 trades. Both are
  below drift.
- **2 fails:** pooled over A8, B, D and E, 304 trades make +1.84% a trade
  over drift, t = 1.17. The crypto trades were not kept, so they enter
  through their count, average and t above.
- **3 fails:** the 15 stocks and ETFs with at least 5 trades beat 45.8% of
  their random runs on average, 0.56 standard errors under a half. With
  the 12 crypto pairs, 27 make 55.1%, 0.92 standard errors above a half,
  short of the 1.645 needed.
- **A few trades carry it:** without its 5 best (INTC Apr 2026 +112% over
  drift, COIN Nov 2023 +72%, AMD Oct 2021 +25%, NVDA Jun 2020 +16%, PLTR
  Feb 2024 +14%), Q makes −1.89% a trade over drift (t = −4.64). 36% of
  trades won, and 10 of the 41 symbols that traded were above drift.
- Each symbol bought a power of ten worth 1,000 or more at its median
  close, from an account large enough that no order was refused. No trade
  crossed a gap of more than 7 days or filled on a flagged bar. A trade
  holds for 15 bars on average, so drift is worth about +1% a trade.
- **Verdict:** `squeeze_breakout` at its defaults gets no saved state and
  no paper run, and is not re-tuned on these years.

**Where they rank on BTC.** Every single-symbol strategy here, on K (Kraken
BTC/USD daily, Jan 2016 – Sep 2026, 10 bps a side), each as a daily series
with all of the account in each trade (`trend_ensemble` sizes itself to a
25% volatility target, so its account is used as it is). Sharpe ratios take
cash as earning nothing. "Over holding" is the average daily return less
the share of days held times BTC's, with t from a 20-day block bootstrap:

| Strategy | Trades | A year | Sharpe | Worst fall | Days held | Over holding, bps a day (t) |
|---|---|---|---|---|---|---|
| `trend_ensemble`, the defaults | | +23.0% | 1.42 | −18.6% | 20% | +2.12 (2.04) |
| 20/10 Turtle (T; paper run 61) | 79 | +56.1% | 1.26 | −56.6% | 42% | +6.43 (2.22) |
| 55/20 Turtle | 42 | +52.9% | 1.22 | −49.1% | 36% | +7.08 (2.37) |
| `ma_crossover`, 10 and 30 days | 76 | +53.3% | 1.14 | −63.9% | 56% | +3.85 (1.36) |
| **Holding BTC** | | +63.2% | 1.07 | −83.6% | 100% | |
| 10-day breakout, sold after a day | 374 | +29.7% | 1.04 | −33.1% | 19% | +4.57 (2.22) |
| **`squeeze_breakout`** (Q) | 13 | +15.8% | 0.95 | −24.1% | 8% | +2.93 (1.70) |
| `squeeze_breakout`, `trend_sma = 200` | 9 | +11.1% | 0.79 | −22.2% | 5% | +2.15 (1.37) |
| **Turtle with the chandelier stop** (X) | 89 | +24.1% | 0.72 | −69.5% | 42% | +0.06 (0.02) |
| Connors RSI(2), 200-day filter | 97 | +8.8% | 0.46 | −33.4% | 9% | +1.48 (0.96) |

- **Nothing beats holding BTC on return:** +63% a year over these years.
  Four strategies beat it on Sharpe, by sitting out most of the 84% fall.
- **The squeeze breakout is sixth of the nine strategies**, and below
  holding on Sharpe. It is in the market 8% of the days and its 13 trades
  are too few to say more.
- **The chandelier stop is eighth of the nine**, and takes the 20/10
  Turtle from second to eighth: it gives back all of the Turtle's edge
  over holding.
- `momentum_rotation` and the multi-coin `trend_ensemble` hold several
  coins and have no single-coin run to set beside these; their own results
  are in the table below. This is one coin over one period, already seen
  by the Turtles and `trend_ensemble`, so it ranks the strategies and
  proves none of them.
- Scripts and logs are in the session scratchpad (`bt/`), not kept.


### Session VWAP: trend, noise area and band reversion (planned and run Dec 8 2026)

`SessionVwap` ([#41](https://github.com/trprice/kestrel/issues/41)) is in,
and with the Databento import there are now eight years of 1-minute bars
for SPY, QQQ and IWM. Three intraday rules that use the session VWAP are
screened here in a script over the stored bars before any of them is built
as a strategy. All of it is written down before the first run, and no
setting changes after the results are seen.

**Data.** Venue `databento` (XNAS.ITCH: Nasdaq's own trades, not the
consolidated tape), 1-minute bars, regular hours only, May 1 2018 –
Oct 30 2026: 2,138 sessions each for SPY, QQQ and IWM, half days included.
The 5-minute bars are the stored rollups. **H1** is May 2018 – Dec 2022
and **H2** is Jan 2023 – Oct 2026. Nothing is held overnight, so dividends
do not enter the strategies; holding the ETF is from these same bars and
so leaves dividends out (about 1.3% a year on SPY, 0.6% on QQQ).

**VWAP** is as `SessionVwap` has it: the running sum of typical price
((high + low + close) / 3) times volume over the running volume from
09:30, and its deviation the volume-weighted standard deviation of the
typical prices about it.

**Fills and costs.** A signal is read at a bar's close and filled at the
next bar's open. The end-of-day exit fills at the session's last close.
Each side then pays **1 bps**, which decides the verdict: half the recorded
mid-day spread is 0.2–0.4 bps on these three
([Stock spreads at the open](#stock-spreads-at-the-open)), and the rest is
for slippage. Results at 0, 0.5 and 2 bps are shown beside it, with the
cost a side at which the rule breaks even, and for the VWAP trend also the
paper's own fill (at the signal bar's close, no cost).

**Measures.** Each rule is run with all of the account in each position,
unlevered. Its daily return is the day's trades compounded. Reported for
each symbol and period: the average daily return in bps with its t, the
return a year and Sharpe ratio (252 days), the worst fall, trades a day,
the average trade before costs, and the share of the session held. Beside
it: holding the ETF from each open to its close, and holding it
throughout. A long-only run is also set against **exposure-matched
holding**: each day's open-to-close return times the share of that session
the run was long, with t on the daily differences.

**Passing.** Net of 1 bps a side, the average daily return is above zero
with t ≥ 2 over the whole period and above zero in both H1 and H2, on the
symbol of the rule's paper and on at least one of the other two (for the
band reversion, which has no paper, on at least two of the three). A
long-only run must also be ahead of its exposure-matched holding.
A rule that passes only before costs fails.

**1. VWAP trend** ([#65](https://github.com/trprice/kestrel/issues/65);
Zarattini and Aziz 2023, SSRN 4631351; the paper's symbol is QQQ). On
1-minute bars, from the first bar's close: long while the close is above
VWAP, short while it is below, unchanged when equal; flat at the close.

| Run | |
|---|---|
| LS | long and short, as published |
| LO | long above VWAP, flat below |
| LS-M, LO-M | the same with no position from 12:00 to 15:00 ET (the paper's midday-off variant) |

**2. Noise area** (Zarattini, Aziz and Barbon 2024, SSRN 4824172; the
paper's symbol is SPY). For each minute of the day, σ is the average over
the 14 sessions before of |that minute's close / the day's open − 1|. The
upper bound is max(open, yesterday's close) × (1 + σ) and the lower is
min(open, yesterday's close) × (1 − σ). At 10:00 and each half hour to
15:30, on the close of the minute ending then: when flat, go long above the
upper bound and short below the lower; a long is closed when the price is
below max(upper bound, VWAP), a short when above min(lower bound, VWAP);
flat at the close. Runs **LS** and **LO**. The paper sizes to 2% daily
volatility with up to 4 times leverage; here it is unlevered, so its
Sharpe ratio compares and its return does not. The first 14 sessions make
no trades.

**3. Band reversion** ([#37](https://github.com/trprice/kestrel/issues/37);
no paper, so the rule is fixed here). On 5-minute bars, VWAP and bands at
2 deviations from those bars. From 10:00 to 15:30 ET, while flat, a close
below the lower band buys at the next open. The position is sold at the
next open after a close at or above VWAP, at a stop 2 × ATR(14, on the
5-minute bars, Wilder's) under the entry (filled at the stop, or at the
bar's open when that is lower), or at the session's close. The short side
mirrors it.

| Run | |
|---|---|
| LO, LS | no filter |
| LO-A, LS-A | entries only while ADX(14) on the 5-minute bars is under 25 |

Its trades are also reported one by one: the average net return a trade
and its t.

**Not tested, and why.**
- **Opening range with a VWAP filter.** A close above the opening range's
  high is nearly always above VWAP already, so the filter may never bind.
  Counted first, on 5-minute bars with the first 15 and 30 minutes as the
  range: the share of each day's first close above the range's high that
  is at or under VWAP. Under 5%, there is nothing to test.
- **VWAP anchored to an event.** The anchor (which swing, which breakout)
  is a free choice and the published use is discretionary; there is no
  stated rule to test, so it is not tested.

**Results (Dec 8 2026).** One run of the script, with nothing changed
after. Average daily returns are in bps with t in brackets. Holding over
the same sessions: QQQ +18.6% a year (Sharpe 0.83, worst fall −35.6%),
SPY +13.1% (0.75, −34.2%), IWM +7.3% (0.41, −42.3%); from each open to its
close, +3.43 bps a day on QQQ (t = 1.36), +2.22 on SPY (1.16) and −1.56 on
IWM (−0.61).

**One measure was wrong as written.** Exposure-matched holding used each
day's own share of the session held. A rule that is long while the price
is above VWAP or above the noise area is long more of an up day, so that
share already knows the day's direction, and the measure charged every
long-only run 10–50 bps a day it could not have earned. Below, the long
share is the period's average instead (so QQQ's 14.6% of +3.43 bps). This
was changed after seeing the result. No verdict turns on it.

**1. VWAP trend: fails on all three.** The signal is real before costs
and the paper's QQQ result reproduces, but the average trade is under
1 bps, so any cost ends it.

| Long and short | Trades a day | Average trade, before costs | Breaks even at | No cost: all | H1 | H2 | 1 bps a side: all | A year |
|---|---|---|---|---|---|---|---|---|
| QQQ | 15.6 | +0.65 bps | 0.33 bps a side | +10.12 (4.43) | +14.72 (4.52) | +4.47 (1.42) | −20.94 (−8.11) | −42.1% |
| SPY | 17.4 | +0.25 | 0.12 | +4.25 (2.43) | +6.88 (2.72) | +1.03 (0.44) | −30.40 (−14.93) | −54.1% |
| IWM | 16.5 | +0.20 | 0.10 | +3.28 (1.32) | +6.44 (1.84) | −0.58 (−0.17) | −29.50 (−10.60) | −53.5% |

- **The paper's result is there.** With its own fill (the signal bar's
  close, no cost), QQQ made +41.5% a year in H1 at a Sharpe ratio of 2.05
  with a worst fall of −8.0%. The paper has 43%, 2.1 and −9.4% for Jan
  2018 – Sep 2023. Filling at the next open instead barely moves it
  (+42.6%, 2.09).
- **It has faded since.** In H2 the same no-cost run made +9.4% a year
  (Sharpe 0.66) on QQQ, +1.6% on SPY and −5.1% on IWM. Most of H2 is after
  the paper's sample.
- **Costs decide it.** 17% of trades win. At 0.5 bps a side QQQ already
  loses 5.43 bps a day (t = −2.23). Half the recorded mid-day spread on
  QQQ is about 0.3 bps, which is the whole edge.
- **Long only** halves the trades and changes nothing: QQQ +6.46 bps a
  day before costs (t = 3.92), against 1.92 for its 56% share of holding
  from open to close, and −9.20 at 1 bps; SPY −14.42 and IWM −15.89.
- **Midday off** made less before costs on QQQ and SPY (+8.51 and +3.05
  bps a day against +10.12 and +4.25) and still loses 15.76 to 24.02 at
  1 bps.

**2. Noise area: fails as written; QQQ alone passes.** On SPY, the
paper's symbol, it is positive but not significant after costs and flat
in H2. It loses on IWM. On QQQ it passes every condition on its own.

| 1 bps a side | Trades a day | Average trade, before costs | Breaks even at | All | H1 | H2 | A year | Sharpe | Worst fall |
|---|---|---|---|---|---|---|---|---|---|
| QQQ, long and short | 0.82 | +6.25 bps | 3.13 bps a side | +3.48 (2.83) | +3.42 (1.90) | +3.55 (2.20) | +8.7% | 0.97 | −10.6% |
| QQQ, long only | 0.43 | +7.00 | 3.50 | +2.15 (2.60) | +1.91 (1.70) | +2.43 (2.00) | +5.4% | 0.89 | −5.3% |
| SPY, long and short | 0.84 | +3.18 | 1.59 | +0.99 (1.06) | +1.95 (1.36) | −0.18 (−0.16) | +2.3% | 0.36 | −14.9% |
| SPY, long only | 0.44 | +3.49 | 1.75 | +0.66 (1.15) | +1.19 (1.41) | +0.01 (0.01) | +1.6% | 0.39 | −7.8% |
| IWM, long and short | 0.93 | −1.93 | none | −3.64 (−2.94) | −3.58 (−1.95) | −3.71 (−2.31) | −9.1% | −1.01 | −61.3% |
| IWM, long only | 0.45 | −2.26 | none | −1.92 (−2.31) | −1.80 (−1.52) | −2.08 (−1.81) | −4.9% | −0.79 | −37.9% |

- **Before costs** SPY made +2.67 bps a day (t = 2.87, Sharpe 0.99; 1.16
  in H1 and 0.73 in H2) against the paper's Sharpe of 1.33 over
  2007–2024, and QQQ +5.12 (t = 4.17, Sharpe 1.43).
- **QQQ, long and short, by year** at 1 bps: 2018 (from May) +19.3%,
  2019 −0.9%, 2020 +4.4%, 2021 +5.1%, 2022 +12.8%, 2023 +15.5%, 2024
  +8.0%, 2025 +6.4%, 2026 (to October) +4.7%. Eight of nine up. Its daily
  returns do not move with holding QQQ (correlation 0.01). Longs and
  shorts both earn: 921 longs at +7.00 bps and 834 shorts at +5.42 before
  costs.
- **QQQ long only** is ahead of its 14.6% share of holding from open to
  close by 1.64 bps a day (t = 2.16); SPY by 0.34 (0.64); IWM is behind
  by 1.71 (−2.12).
- **Why this is not a pass.** QQQ is the best of three symbols on a rule
  whose paper was written on SPY, and the test asked for the paper's
  symbol and one more. The same rule losing on IWM at t = −2.9 says the
  edge, if it is one, belongs to an index and not to the rule. It trades
  under once a day and breaks even at 3 bps a side, so unlike the VWAP
  trend it could be traded; what it lacks is a second market.

**3. Band reversion: fails on all three.** There is nothing before
costs.

| 1 bps a side | Trades a day | Average trade, before costs | No cost: all | 1 bps: all |
|---|---|---|---|---|
| QQQ, long only | 1.12 | −0.29 bps | −0.33 (−0.32) | −2.57 (−2.41) |
| QQQ, long and short | 2.22 | −0.11 | −0.23 (−0.16) | −4.66 (−3.17) |
| QQQ, long only, ADX under 25 | 0.49 | −0.71 | −0.34 (−0.50) | −1.32 (−1.88) |
| SPY, long only | 1.24 | −0.15 | −0.19 (−0.25) | −2.68 (−3.34) |
| SPY, long and short | 2.40 | −0.26 | −0.64 (−0.58) | −5.44 (−4.90) |
| SPY, long only, ADX under 25 | 0.56 | −0.75 | −0.42 (−0.83) | −1.53 (−3.01) |
| IWM, long only | 1.11 | +0.02 | 0.00 (0.00) | −2.22 (−2.04) |
| IWM, long and short | 2.10 | +0.18 | +0.35 (0.24) | −3.84 (−2.59) |
| IWM, long only, ADX under 25 | 0.49 | −2.77 | −1.36 (−1.86) | −2.34 (−3.18) |

Half the trades win, on every symbol and run. The ADX filter makes the
average trade worse on all three (the long-and-short runs with it lose
2.97 to 4.15 bps a day at 1 bps). A close 2 deviations from VWAP is as
likely to keep going as to come back, which agrees with the trend rule
earning a little before costs.

**Opening range with a VWAP filter: nothing to test.** Not one first
close above the opening range was at or under VWAP: 0 of 1,540 (15-minute
range) and 0 of 1,423 (30-minute) on QQQ, 0 of 1,627 and 1,523 on SPY, 0
of 1,417 and 1,289 on IWM. The filter never binds.

**Verdict.** None of the three is to be built. #65's question is
answered: the published VWAP trend is a result of charging no spread.
#37 has no edge to build on. The noise area on QQQ is the one result
worth a second test, on symbols it has not seen, written down first.

### Noise area on symbols it has not seen (planned Dec 8 2026, run Dec 9)

The noise area rule failed [its first test](#session-vwap-trend-noise-area-and-band-reversion-planned-and-run-dec-8-2026)
as written but passed on QQQ alone, the best of three symbols. This test
asks whether that was chance. The rule is run unchanged on five symbols
whose 1-minute history has not been imported, let alone looked at. All of
it is written down before the import. (Schwab's daily bars and a few
weeks of its intraday bars are stored for four of the five and have been
used in the daily tests above; none has been run through this rule.)

**Symbols.** Chosen for what they are, before any price is seen:
- **DIA**, **XLK** and **SMH**: US stock funds. XLK and SMH hold much of
  what QQQ holds, so a pass on those two alone is QQQ's result again.
- **GLD** and **TLT**: gold and long Treasury bonds, the markets least
  like QQQ that trade as heavily. A rule about how a day's move carries
  on should not need the day to be a stock index's.

**Data.** As before: venue `databento` (XNAS.ITCH), 1-minute bars, regular
hours, May 1 2018 – Oct 30 2026, H1 to Dec 2022 and H2 from Jan 2023.
Nasdaq's own trades are thinner on these than on SPY, so minutes with no
bar are expected. A half-hour check whose minute has no bar is skipped,
and σ averages those of the 14 sessions before that have the minute. The
share of each symbol's minutes that have a bar is reported.

**Splits.** The bars are unadjusted. On a day whose open is more than 20%
from the close before, that close is taken to be the day's open, in the
bounds and in the holding series. Such days are listed.

**The rule, fills, costs and measures** are those of the first test's
part 2, with nothing changed: σ from 14 sessions, checks each half hour
from 10:00 to 15:30 ET, the stop at the bound or VWAP, flat at the close,
fills at the next bar's open, 1 bps a side deciding and 0, 0.5 and 2 bps
beside it, long and short (**LS**) and long only (**LO**). The spreads
of DIA and SMH have not been recorded here, so the 2 bps column matters
more for those two. A long-only run is set against the period's average
long share of holding from open to close, the measure as corrected in
the first test. The script is the first test's with the symbol list and
the split rule added; it must give QQQ, SPY and IWM their earlier
numbers.

**The pool** is a fifth of the account in each symbol's LS run: each
day's average of the five net returns.

**Passing.** A symbol passes as before: net of 1 bps a side, its average
daily return is above zero with t ≥ 2 over the whole period and above
zero in both H1 and H2. The rule passes this test if **at least three of
the five symbols pass** on the LS run **and the pool passes** the same
conditions. Three of five cannot be met by XLK and SMH alone.

**Reported beside it:** each symbol's run by year; the correlation of
each run's daily returns with QQQ's run; the pool without XLK and SMH;
and the LO runs.

**What follows.** If it passes, the rule is built as a strategy and
paper-traded on the symbols that passed. If it fails, QQQ's result is
put down to one index over one period and nothing is built.

**Results (run Dec 9 2026). Fails: one symbol of five passes, and the
pool does not.** Average daily returns in bps, with t in brackets, net of
1 bps a side:

| Long and short | Trades a day | Average trade, before costs | Breaks even at | All | H1 | H2 | A year | Sharpe | Worst fall | Correlation with QQQ's run |
|---|---|---|---|---|---|---|---|---|---|---|
| DIA | 0.93 | +0.12 bps | 0.06 bps a side | −1.74 (−1.90) | −1.33 (−0.91) | −2.24 (−2.24) | −4.5% | −0.66 | −36.2% | 0.45 |
| XLK | 0.88 | +5.02 | 2.51 | +2.63 (2.01) | +2.54 (1.44) | +2.74 (1.40) | +6.4% | 0.69 | −13.1% | 0.80 |
| SMH | 0.88 | +5.00 | 2.50 | +2.63 (1.58) | +2.61 (1.21) | +2.65 (1.03) | +6.1% | 0.55 | −19.9% | 0.57 |
| GLD | 0.88 | +1.08 | 0.54 | −0.81 (−1.16) | −1.26 (−1.52) | −0.26 (−0.22) | −2.1% | −0.40 | −20.4% | 0.02 |
| TLT | 0.90 | +1.42 | 0.71 | −0.52 (−0.72) | −0.52 (−0.47) | −0.53 (−0.58) | −1.5% | −0.25 | −17.7% | −0.10 |
| Pool of the five | | | | +0.44 (0.67) | +0.41 (0.45) | +0.47 (0.50) | +1.0% | 0.23 | −10.0% | |
| Pool without XLK and SMH | | | | −1.02 (−2.28) | −1.04 (−1.64) | −1.01 (−1.58) | −2.6% | −0.78 | −21.1% | |

- **Only XLK passes**, at t = 2.01 with both halves up. It is the fund
  that holds most of what QQQ holds, and its daily returns move with
  QQQ's run (correlation 0.80), so it is QQQ's result again, as the plan
  said a pass on XLK alone would be.
- **SMH** makes as much a day as XLK but is noisier (t = 1.58), and
  fails.
- **Away from the Nasdaq-heavy funds there is nothing.** DIA, a stock
  index like SPY, has no edge before costs (+0.12 bps a trade). Gold and
  bonds earn 1 to 1.4 bps a trade before costs, under the 2 bps a round
  trip costs. The pool without XLK and SMH loses 1.02 bps a day
  (t = −2.28).
- **Long only** passes nowhere: XLK +1.74 (1.91), SMH +1.01 (0.92), and
  DIA, GLD and TLT below zero at 1 bps. XLK's long-only run is ahead of
  its 14.1% share of holding from open to close by 1.13 bps a day
  (t = 1.33); the others are not ahead with any confidence.
- **XLK, long and short, by year** at 1 bps: 2018 (from May) +15.9%,
  2019 −2.2%, 2020 −3.9%, 2021 +6.3%, 2022 +13.6%, 2023 +9.6%, 2024
  +17.5%, 2025 −1.8%, 2026 (to October) +1.2%.

**Found while running.**
- **The script is a rewrite.** The first test's script was not kept, so
  it was written again from the rules above. It reproduces the first
  test closely but not exactly. QQQ long and short at 1 bps gives +3.44
  bps a day (t = 2.80) against +3.48 (2.83), with the same Sharpe (0.97)
  and worst fall (−10.6%). SPY gives +0.94 (1.00) against +0.99 (1.06),
  and IWM −3.85 (−3.12) against −3.64 (−2.94). The verdicts are the same:
  QQQ passes, SPY and IWM fail. It makes 0.87 to 0.98 trades a day
  against 0.82 to 0.93. Part of the gap is the data: SPY, QQQ and IWM
  were imported again for this test, and the first test's bars from Feb
  2025 on were EQUS.MINI's (#74), while these are XNAS throughout. H1
  also differs a little (QQQ +3.25 against +3.42), so one detail of the
  rule must differ too. Two readings were tried on SPY, QQQ and IWM only,
  before any new symbol was scored: no reversal at the same check, and
  checking the bar that opens at each half hour. Neither came closer, so
  the script was kept as first written.
- **The data:** the eight symbols were imported on Dec 9 (XNAS.ITCH
  `ohlcv-1m`, 2,138 sessions each, $6.04 in all). The share of minutes
  with a bar: DIA 98.2%, XLK 99.7%, SMH 99.8%, GLD 98.0%, TLT 98.3%,
  and 100% on SPY, QQQ and IWM.
- **The split rule** was applied on SMH's 2-for-1 split (May 5 2023) and
  XLK's (Dec 5 2025). The rule was read as making the previous close equal
  to the day's open, so neither bound uses the unadjusted close from
  before the split.
- **Seen before scoring:** the script was first run on DIA's first 316
  sessions (May 2018 – Aug 2019), to check that it ran, before the
  import was complete. Nothing was changed after that run.

**Verdict.** The noise area is not built. QQQ's pass is put down to one
index over one period, as planned. XLK repeats it, and nothing outside
the Nasdaq-heavy funds does.

### Volatility-targeted sizing on the Turtle, and pairs on daily bars (planned and run Dec 10 2026)

Two tests, written down and pushed before any run of either; no setting
changes after the results are seen.

**1. `target_vol` on the 20/10 Turtle.** `breakout` can now size each
entry to an annualized volatility target
([#39](https://github.com/trprice/kestrel/issues/39)): `min(target_vol /
vol, 0.99)` of the cash, `vol` being the sample volatility of the last
`vol_bars` daily returns. The 20/10 Turtle (paper run 61) is the one
single-symbol entry here that has passed a screen, so the question is
whether this sizing would make a better account of it. A trade's return
over drift does not depend on its size, so the measures here are the
account's, not the trades'.

| Run | Settings |
|---|---|
| T, the Turtle all in | T of [the chandelier test](#the-chandelier-stop-and-the-squeeze-breakout-planned-and-run-dec-8-2026) (`setup = "range"`, `range_bars = 20`, `entry = "stop"`, `confirm = "none"`, `arm_bars = 1`, `atr_stop = 2`, `atr_bars = 20`, `trail_bars = 10`, `stop_buffer_bps = 2`, `target_multiple = 0`), no `quantity`, `target_vol = 100` (always 0.99 of the cash) and `vol_bars = 90`, so its warm-up is V's |
| V, volatility-targeted | T with `target_vol = 0.25` (the paper's and `trend_ensemble`'s target) |
| V50, reported only | T with `target_vol = 0.5` |

- **Data and costs:** K, A8, B and D of the chandelier test, as run there
  (Kraken daily bars at 10 bps a side; Binance.US on 1-hour fills at 2 bps
  and 5 bps), `--bars-from-database`, `days_per_year = 365`.
- **Accounts:** each pair is its own account of 100,000 in its quote asset,
  written out with `--equity-csv` at `1d`. A data set's series is the
  equal-weight average of its pairs' daily returns (a day before a pair's
  first bar counts as 0), so A8, B and D are each one account split evenly
  over their pairs.
- **Measures:** for each data set and run, the return a year, the Sharpe
  ratio (daily returns, 365 days), the worst fall and the share of days
  invested. And **V against T at V's volatility**: each day's `rV − c·rT`,
  with `c = sd(rV) / sd(rT)` over that data set, so that a gain cannot come
  only from holding less.
- **Pass:** V replaces run 61's fixed `risk_per_trade` in its next paper run
  only if all three hold:
  1. V's Sharpe is above T's on K and on each of A8, B and D;
  2. V's worst fall is no deeper than T's on K and on D;
  3. `rV − c·rT`, stacked over the four data sets' days, has a mean above
     0 with t ≥ 2.
- **Seen before:** #39's own checks ran `breakout` with `target_vol` on
  Kraken's daily bars, 2018–2021, to check each entry's size against a
  recomputation. They reported sizes, not returns, and none of their
  accounts were looked at for this test.

**2. Pairs on daily bars, long only
([#34](https://github.com/trprice/kestrel/issues/34)).** Pairs trading buys
the one of two related symbols that has fallen behind the other and sells
the leader, closing both when the gap closes. Kestrel's venues cannot sell
short, so the test is whether **buying the laggard alone** beats holding it.
It is screened in a script before anything is built, as the session VWAP
rules were.

- **Pairs**, chosen for a shared driver before any run:
  - ETFs (Schwab daily bars, split-adjusted, without dividends): SPY–DIA,
    SPY–QQQ, SPY–IWM, XLK–QQQ, EEM–EFA, GLD–SLV, TLT–IEF and XLE–USO, from
    the later of the pair's first bars to Nov 1 2026, at 5 bps a side.
  - Crypto (Kraken daily bars, against USD): BTC–ETH, BTC–LTC, ETH–ETC,
    XMR–ZEC and XRP–XLM, Jan 1 2016 – Nov 1 2026, at 10 bps a side.
- **The rule**, on each pair (A, B), each day:
  - the spread `s = ln A − β ln B`, with β from a least-squares fit of
    ln A on ln B over the last 252 bars (ETFs) or 365 bars (crypto),
    ending at that close; `z` is today's spread less the window's mean
    spread, over its standard deviation;
  - while flat, a close with `z ≤ −2` buys A at the next open, and one
    with `z ≥ 2` buys B;
  - the position is sold at the next open after the first close where `z`
    has come back through 0 (to `z ≥ 0` holding A, `z ≤ 0` holding B), or
    after 20 bars held (ETFs) or 30 (crypto), whichever is first;
  - one trade per pair at a time; a new one needs `|z| ≥ 2` at a later
    close.
- **Measures:** each trade's return net of costs, and over drift (the
  bought leg's average daily close-to-close return over the pair's period
  times the bars held), pooled with t. Reported beside it: the leader's
  return over the same days, and the spread of the two (what a
  long-short version would make before borrowing costs). Trades held over
  a gap of more than 7 days, or filled on a bar `bar_flags` marks bad, are
  left out and listed. **Halves:** ETFs' trades entered before Jan 1 2013
  and from then on; crypto's in 2016–2020 and 2021–2026.
- **Pass:** a long-only `pairs` strategy is built only if all hold:
  1. pooled over every pair, the bought leg's average trade over drift is
     above 0 with t ≥ 2;
  2. it is above 0 in each group (ETFs, crypto) and in each half of each;
  3. there are at least 100 trades in all; with fewer the rule is
     untested, not failed.
- **Seen before:** no run of this rule on any data.

**Results, `target_vol` on the Turtle (run Dec 10 2026). Fails.** V holds
the same trades as T at about half the size, so it falls about half as far,
and makes about half as much: no more per unit of risk. Each data set's
account:

| Run | K | A8 | B | D |
|---|---|---|---|---|
| T, a year / Sharpe / worst fall | +56.3% / 1.27 / −56.1% | +182.2% / 2.99 / −25.0% | +34.9% / 0.89 / −38.1% | +19.3% / 0.88 / −22.9% |
| V | +28.1% / 1.27 / −25.4% | +47.0% / 2.71 / −8.4% | +12.1% / 0.85 / −13.1% | +9.8% / 0.89 / −10.7% |
| V50, reported only | +48.5% / 1.33 / −41.6% | +87.4% / 2.86 / −12.8% | +22.9% / 0.90 / −23.7% | +15.6% / 0.94 / −17.0% |
| Volatility, T and V | 42.2%, 21.2% | 37.0%, 14.6% | 45.3%, 14.6% | 23.0%, 11.1% |
| `rV − c·rT`, bps a day (t) | +0.02 (0.03) | −1.13 (−1.36) | −0.14 (−0.24) | +0.03 (0.06) |

- **1 fails:** V's Sharpe is above T's on K (1.273 against 1.270) and D
  (0.892 against 0.882), and below it on A8 and B.
- **2 passes:** V's worst fall is −25.4% against −56.1% on K, and −10.7%
  against −22.9% on D.
- **3 fails:** stacked over the 8,245 days, `rV − c·rT` is −0.16 bps a day
  (t = −0.44). At V's volatility T does as well: a smaller fixed share of
  the cash would give V's shallower falls.
- **The same trades:** both runs are in the market on the same days (42.2%
  of them on K), and T on K gives the 79 trades of the chandelier test.
  The one difference: on Kraken's ETH in Jan 2016, at about 1 USD, T's
  entry sized at 0.99 of the cash needed 100,030 USD at the venue's tick,
  over the 100,000 held, so 18 arms were refused and T missed a trade V
  made (A8: 78 trades against 79).
- `target_vol` stays off for the Turtle; run 61's sizing does not change.

**Results, pairs on daily bars (run Dec 10 2026). Fails.** Over all 13
pairs the bought leg beats its drift, but only through crypto's 2016–2020
trades; on ETFs there is nothing, and the spread, what a long-short
version would make, is not significant anywhere. Average trade net of
costs, over drift (t):

| | Trades | Over drift | H1 | H2 | Spread (laggard − leader) |
|---|---|---|---|---|---|
| ETFs, 8 pairs | 602 | +0.01% (0.02) | −0.61% (−1.29) | +0.39% (1.00) | +0.05% (0.26) |
| Crypto, 5 pairs | 155 | +9.03% (2.26) | +20.82% (2.57) | +2.36% (0.57) | +4.30% (1.38) |
| All | 757 | +1.85% (2.15) | | | +0.92% (1.40) |

- **1 passes:** pooled, +1.85% a trade over drift, t = 2.15.
- **2 fails:** ETFs make +0.01% a trade over drift, and lose in H1
  (2000–2012); crypto's H2 (2021–2026) is +2.36%, t = 0.57.
- **3 passes:** 757 trades.
- **Not reversion:** most trades end at the time limit, not when the gap
  closes (532 of 602 on ETFs, 133 of 155 on crypto). Crypto's gain is a
  few laggards that rose with the market: the five best trades (LTC from
  Nov 2017, +366% over drift; XLM from Nov 2024, +318%; ETH twice and LTC
  in 2017) carry it, and without them the pool makes +0.53% (t = 1.00).
- **By pair**, over drift: on ETFs every pair is within t = ±1 (GLD–SLV
  +1.47% on 34 trades is the largest); on crypto BTC–ETH +10.85% (1.62),
  BTC–LTC +15.52% (1.41), XRP–XLM +10.93% (0.82), ETH–ETC +3.99% (0.82),
  XMR–ZEC +1.63% (0.26).
- **Left out:** no trade crossed a gap of more than 7 days or filled on a
  bar flagged bad. A pair starts trading once both legs have a full
  window: crypto's from Jan 2016 (BTC–LTC) to Nov 2018 (XRP–XLM); ETFs'
  from 2000 (SPY–DIA, SPY–QQQ, XLK–QQQ) to Sep 2019 (TLT–IEF).
- **Not built:** no `pairs` strategy
  ([#34](https://github.com/trprice/kestrel/issues/34)).

### The 10-day breakout and its volume filter on stocks (planned and run Dec 10 2026)

The 10-day breakout held for a day is the strongest single-symbol result
on crypto (+0.82% a trade on Binance.US 2022–2026, and it passed on
Kraken 2015–2021), and the high-volume filter is a stock day-trader's
rule, yet neither has been run on stocks. The Turtle runs on ETFs were a
different trade (a 20-day range, held to a trailing low). Run on stocks,
the two test whether the crypto edge is a breakout effect or crypto's
own momentum. Written down and pushed before any run; no setting changes
after the results are seen.

**Runs**, each on every symbol, the settings of [The 10-day breakout on
high volume](#the-10-day-breakout-on-high-volume-planned-and-run-dec-6-2026):

| Run | Settings |
|---|---|
| S, the stop entry | `timeframe = "1d"`, `setup = "range"`, `range_bars = 10`, `confirm = "none"`, `entry = "stop"`, `arm_bars = 1`, `max_hold_bars = 1`, `target_multiple = 0`, `trend_sma = 0`, `stop_buffer_bps = 10` |
| C, entry after a close above | S with `confirm = "closes"`, `confirm_closes = 1` |
| V, the same on high volume | C with `volume_ratio = 1.5`, `volume_bars = 20` |
| V2, reported only | C with `volume_ratio = 2`, `volume_bars = 20` |

**Data and costs.** Schwab's daily bars from the database
(`--bars-from-database`), split-adjusted and without dividends, filled on
the daily bars (Kestrel's walk within the bar), 5 bps of slippage and no
commission. A fixed `quantity` a symbol, the power of ten worth at least
1,000 USD at its median close (as in the squeeze test), on a 10,000,000
USD account so no entry is refused.
- **E**, every stock and ETF stored (the 43 of the squeeze test), Jan 1
  2016 – Nov 1 2026, later listings from their first bar; **E1** is the
  trades entered in 2016–2020 and **E2** those entered in 2021–2026.
- **E0**, Jan 1 2000 – Dec 31 2015, on the 13 ETFs with bars then: DIA,
  EEM, EFA, GLD, IWM, QQQ, SPY, TLT, XLE, XLF, XLK, XLU and XLV (later
  listings from their first bar). No stock or ETF here has been run with
  this breakout on any period.

**Measures**, as on crypto: each trade's return from its fills, and over
drift (the symbol's average daily close-to-close return over the period
times the days held), pooled with t. Trades held across a gap of more
than 7 days, or filled on a bar `bar_flags` marks bad, are left out and
listed. `breakout` has no random-entry mode, so over drift stands for the
random entry: for a one-day hold it is what a random day's entry makes on
average.

**Pass, the breakout on stocks.** S is worth a stock paper run only if all
hold:
1. S's average trade over drift is above 0 in each of E0, E1 and E2 (a
   period with fewer than 100 trades is not judged);
2. pooled over E0, E1 and E2, t ≥ 2;
3. within E, it is above 0 on the ETFs and on the single stocks.

**Pass, the volume filter on stocks**, as on crypto:
1. V beats C over drift in each of E0, E1 and E2;
2. V's trades beat the C trades it skipped, pooled over the three, with
   Welch t ≥ 2;
3. V beats S over drift in each of E0, E1 and E2.

If 1 and 2 hold but not 3, volume carries information on stocks but does
not make the trade, and that is noted. V2 is reported beside V and not
judged.

**Results (run Dec 10 2026). Both fail.** On stocks the breakout makes
less than holding in every period, most of all on ETFs before 2016, and
volume does not rescue it. Trades, and the average a trade over drift
(t):

| Run | E0 (13 ETFs, 2000–2015) | E1 (2016–2020) | E2 (2021–2026) | All | E, ETFs | E, stocks |
|---|---|---|---|---|---|---|
| S | 5,272, −0.23% (−10.48) | 5,128, −0.04% (−1.15) | 6,184, −0.09% (−2.25) | 16,584, −0.12% (−6.00) | 6,152, −0.10% (−3.60) | 5,160, −0.03% (−0.57) |
| C | 3,179, −0.27% (−9.75) | 3,109, −0.13% (−2.86) | 3,746, −0.13% (−2.88) | 10,034, −0.17% (−7.40) | 3,821, −0.14% (−5.19) | 3,034, −0.11% (−1.75) |
| V | 647, −0.35% (−5.50) | 800, −0.16% (−1.31) | 953, −0.11% (−0.85) | 2,400, −0.19% (−2.83) | 814, −0.24% (−2.33) | 939, −0.04% (−0.28) |
| V2 | 288, −0.35% (−3.45) | 357, −0.22% (−1.19) | 425, −0.04% (−0.18) | 1,070, −0.18% (−1.56) | 316, −0.21% (−0.83) | 466, −0.07% (−0.33) |
| C's trades V took | 417, −0.28% | 519, +0.04% | 676, +0.01% | 1,612, −0.06% | | |
| C's trades V skipped | 2,762, −0.27% | 2,590, −0.16% | 3,070, −0.16% | 8,422, −0.20% | | |
| Welch t, took against skipped | −0.07 | 1.07 | 1.13 | 1.58 | | |

- **The breakout fails all three:** below drift in E0, E1 and E2 (−0.23%,
  −0.04% and −0.09% a trade), pooled t = −6.00, and below drift on the ETFs
  (t = −3.60) as well as the stocks. 13 of the 43 symbols are above drift
  over E. Before costs (5 bps a side) the average trade is about +0.08%,
  against about +0.10% of drift over its two days.
- **Volume fails all three:** V is behind C in E0 and E1 and ahead only in
  E2 (−0.11% against −0.13%); the C trades it took beat those it skipped by
  t = 1.58 pooled, under 2; and V is behind S in every period. V2 is no
  better.
- **So the crypto edge is crypto's.** The same entry and one-day hold that
  makes +0.82% a trade over drift on Binance.US and passed on Kraken loses
  to holding on stocks, and loses most on the broad ETFs, where short-term
  moves tend to reverse (as the Connors RSI(2) runs found). Whether fading
  the breakout on ETFs pays was not part of this test and is not
  claimed.
- **Found while running:** with `max_hold_bars = 1` a trade is held about
  two bars (the entry day and the next), as on crypto, and drift is
  counted over the days held. The five best trades (DKI twice, PLTR, AMD,
  BA) carry nothing: without them S is −0.13% (t = −6.95). V's trades are
  not a subset of C's: 788 of V's 2,400 are entered on a day C was still
  holding an earlier trade it had taken, so the took-against-skipped rows
  compare C's own trades. Five trades filled on bars flagged bad (BA, IWM
  and SPY on Jun 5 2023, SPY in May 2008, XLV in Jan 2007) are left out.
- Nothing is built for stocks.

### Connors RSI(2) on ETFs before 2016 (planned and run Dec 10 2026)

Connors RSI(2) with the 200-day filter is the one stock rule that has come
close: +0.14% a trade over drift on 35 symbols in 2016–2026 (t = 1.9), its
entry above random entries overall though not in either half once they
keep its same-day clusters. Those years have been used to choose among
many rules, so its result is the best of many tries. This test runs it on
years it was not chosen on. Connors published the rule around 2008 (*Short
Term Trading Strategies That Work*), from data before then, so 2000–2007 is
his own data and is reported only; **2008–2015 is judged**, unseen here and
after the rule was public. A pass does not forecast the future: it decides
whether the rule earns a paper run. Written down and pushed before any run;
no setting changes after the results are seen.

**The rule:** `mean_reversion` at the settings of the 2016–2026 runs:
`timeframe = "1d"`, `rsi_period = 2`, `oversold = 10`, `overbought = 90`,
`exit_sma = 5`, `trend_sma = 200`, no `max_hold_bars` and no stop. It buys
at the next open after a close at an RSI(2) of 10 or under above the
200-day average, and sells at the next open after a close at or above the
5-day average or at an RSI(2) of 90 or more.

**Data and costs.** The 13 ETFs with Schwab daily bars before 2016: DIA,
EEM, EFA, GLD, IWM, QQQ, SPY, TLT, XLE, XLF, XLK, XLU and XLV (EEM, EFA,
GLD, IWM and TLT from their first bars, after 200 bars of warm-up), from
the database (`--bars-from-database`), split-adjusted and without
dividends. One Kestrel backtest per ETF, Jan 1 2000 – Jan 1 2016, 100
shares a trade on a 10,000,000 USD account, filled at the open at 5 bps of
slippage and no commission (the open's measured half-spread on these ETFs
is under that today; it was wider in the 2000s, so 5 bps flatters H0 most).
- **H0:** trades entered in 2000–2007, reported only.
- **H1:** trades entered in 2008–2015, judged.
- **H2:** the same rule on the same 13 ETFs, Jan 1 2016 – Nov 1 2026,
  already seen (+0.014% a trade over drift on 14 ETFs), run again only for
  the trend below.

**Measures.** Each trade's return from its fills, and over drift: the
ETF's average daily close-to-close return over the trade's period (H0, H1
or H2) times the days held, open to open. Pooled per period with the
plain t and the t clustered by entry day (its entries bunch on sell-offs).
Trades held across a gap of more than 7 days, filled on a bar `bar_flags`
marks bad, or still open at the period's end are left out and listed.
- **Random entries:** a script outside Kestrel, 1,000 runs per period.
  Before it is trusted, it runs the rule itself and must match Kestrel's
  trades (count within 2%, average within 0.05% a trade). **Clustered:**
  each real entry day, with its set of ETFs, is moved to a random trading
  day of the same calendar year on which each of them closed above its
  200-day average and none is already held; they are bought at the next
  open and sold by the rule's exit, at the same costs. **Plain,** reported
  only: each ETF gets as many random entries a year as the rule made,
  without overlap, on days that closed above its 200-day average.
- **Trend:** every trade's return over drift in H0, H1 and H2, regressed
  on its entry date in years, with t clustered by entry day, and the
  average by year.
- Reported only: each ETF's average over drift, and H1 at 10 bps a side.

**Pass.** RSI(2) on ETFs gets a pre-registered Schwab paper run only if
all hold, at 5 bps a side:
1. H1's average trade over drift is above 0 with clustered t ≥ 2;
2. it is above the 95th percentile of H1's clustered random entries;
3. the trend over 2000–2026 is not falling: the slope's t > −2.

With fewer than 100 trades in H1 the rule is untested, not failed. If 1
and 2 hold but 3 does not, the edge was real and has faded, and that is
noted. One that fails is written up here and not re-tuned on these years.

**Seen before:** no run of RSI(2) before 2016 on any symbol. These ETFs'
bars before 2016 were used today for the 10-day breakout (E0) and in the
bar checks, not with this rule. Running this needed one check of the
backtest's settings on SPY in 2024, inside H2's seen years.

**Results (run Dec 10 2026). Fails.** In 2008–2015 the rule beats drift
by +0.20% a trade and beats its random entries, but its entries come on so
few days that the edge is not clear of chance: t = 2.73 counting trades,
1.54 counting entry days. On these ETFs it is gone in 2016–2026. Trades,
average a trade, and over drift (t, then t clustered by entry day):

| | Trades | Entry days | A trade | Over drift (t, clustered) | Clustered random entries, 95th percentile (share at or above) |
|---|---|---|---|---|---|
| H0, 2000–2007 (reported) | 593 | 333 | +0.345% | +0.228% (2.95, 2.18) | +0.120% (0.000) |
| **H1, 2008–2015 (judged)** | 704 | 357 | +0.288% | **+0.203% (2.73, 1.54)** | +0.119% (0.001) |
| H1 at 10 bps a side | 704 | | +0.188% | +0.103% (1.39, 0.78) | |
| H2, 2016–2026 (seen) | 1,009 | 582 | +0.182% | −0.000% (−0.00, −0.00) | +0.028% (0.107) |

- **1 fails:** H1's clustered t is 1.54, under 2. Thirteen ETFs that move
  together sell off together, so 704 trades come on 357 days, and the
  days, not the trades, are the independent tries.
- **2 passes:** +0.203% is above the 95th percentile of the clustered
  random entries (+0.119%); 1 run in 1,000 reached it. The plain random
  entries' 95th percentile is +0.084%. Buying after an RSI(2) of 10 or
  under does better than buying a random up-trend day with the same exit.
- **3 passes:** over 2000–2026 the edge falls by 0.010% a trade a year,
  clustered t = −1.31: from about +0.2% a trade before 2016 to nothing
  since, but not a significant fall.
- **By year,** over drift: positive in 18 of 27 years; the worst were
  2008 (−0.95%, 28 trades), 2018 (−0.94%) and 2022 (−0.67%), years of
  deep sell-offs. Since 2016 only 2017, 2021, 2025 and 2026 are well above
  zero.
- **By ETF,** H1: 11 of 13 above drift, XLF the most (+0.80%, 55
  trades); XLU (−0.31%) and EEM (−0.02%) below. In H2, 8 of 13 are above.
- **At 10 bps a side** H1 is +0.10% a trade over drift (clustered
  t = 0.78): another 5 bps a side takes half the edge, so 2008–2015's
  wider spreads would have taken much of it.
- **Found while running:** the script matched Kestrel's trade counts in
  every ETF and period, and 1,291 of the 1,300 trades of 2000–2015 and
  1,006 of the 1,009 of 2016–2026 exactly; the rest exit a bar apart,
  where a close sits on its 5-day average or the RSI(2) on 90 (averages
  +0.316% and +0.352% a trade, within the plan's 0.05%). Left out: DIA
  from Jan 23 2007 and TLT from Nov 20 2012 (bad bars) and XLE from
  Apr 25 2008 (held across an 8-trading-day gap). No position was open at
  a period's end.
- No paper run. RSI(2) on ETFs is closed on these results, and is not
  re-tuned on these years.

### The trend ensemble and the 10-day breakout together, and the breakout on Kraken's hourly bars (planned and run Dec 11 2026)

From a review by Gemini of the stored data, checked and adjusted by
Claude.

The two crypto strategies that passed, `trend_ensemble` and the 10-day
breakout held a day, are paper-run side by side (runs 59 and 62–68). Two
questions before either trades real money:

**1. Does the breakout add anything beside the trend ensemble?** The
ensemble holds about 10% of its equity in coins on average; the breakout
is in the market about 41–55% of the time; their daily returns correlate
+0.59 to +0.68 ([The 10-day breakout as one
account](#the-10-day-breakout-as-one-account-planned-and-run-nov-25-2026)).
If a blend is no better than the ensemble alone at the same volatility,
running the ensemble alone is simpler.

- **Not as one `[[strategies]]` account:** slots may not share a coin, and
  both trade the same coins. Each strategy keeps its own share of the
  capital, as separate accounts or processes would, and the blend is the
  weighted sum of the two accounts' daily returns, rebalanced daily.
- **The ensemble:** `trend_ensemble` at the paper's defaults (as runs 59
  and 69), 100,000 in the quote asset, one backtest per period on its
  pairs, from `--bars-from-database`.
- **The breakout:** the settings of runs 62–68 (`range_bars = 10`, stop
  entry, `confirm = "none"`, `arm_bars = 1`, `max_hold_bars = 1`,
  `stop_buffer_bps = 10`, no target or trend filter), one backtest per
  pair on its own 100,000, each entry 0.99 of that pair's cash
  (`target_vol = 100`, `vol_bars = 90`, which only sizes); the breakout
  account is the equal-weight average of its pairs' daily returns: N equal
  slots, as in the one-account test.
- **Periods and costs:** **A8**, Kraken's eight pairs (BTC, ETH, LTC, XRP,
  XMR, ETC, ZEC, DASH against USD), 2015–2017, and **B**, those and XLM, REP
  and EOS, 2018–2021, on daily bars filled at the next price after the
  close, 5 bps fee and 5 slippage (B also at 30 and 5, reported); **D**,
  Binance.US Jan 1 2022 – Nov 1 2026, the ensemble on run 59's 11 USDT
  pairs and the breakout on runs 62–68's seven pairs, filled on 1-hour
  bars at 2 bps and 5 bps.
- **Blends:** 50/50 (judged) and 70/30 ensemble/breakout (reported).
- **Measures**, per period: the return a year, Sharpe (daily, 365 days),
  worst day, worst fall and volatility of the ensemble, the breakout, each
  blend, and BTC and cash at the blend's volatility. The ensemble scaled to
  the blend's volatility (`c·r`, `c` the ratio of the two volatilities)
  has the ensemble's Sharpe; it is reported with `c` and whether the
  ensemble's most invested day times `c` stays under 100%, that is,
  whether a higher `target_vol` could reach it at all.
- **Pass:** the breakout earns its place beside the ensemble only if the
  50/50 blend's Sharpe is above the ensemble's in each of A8, B and D, and
  its worst fall is no deeper than the ensemble's scaled to the blend's
  volatility in each. Reported: the daily `r_blend − c·r_ensemble`,
  stacked over the three periods, with t.

**2. Does the breakout's Kraken pass hold on hourly fills, and on Kraken
pairs it has not seen?** Its Kraken passes (2015–2021) filled each stop
entry by walking the daily bar (open, nearer extreme, other extreme,
close). Its Binance.US pass used 1-hour bars. Kraken's archive (the file
already used, kept outside the repository) also has 1-hour bars.

- **Import:** the archive's `_60.csv` files of the 15 pairs above and
  ADA, LINK, DOGE (`XDG`) and SOL against USD, as `kraken` `1h` bars, with
  the daily import's checks (seven fields a row, whole-hour timestamps,
  plain decimals; read with `python3 -I`). Then
  `scripts/scan_bad_bars.sh`, and flags for what it finds, by the rules of
  `scripts/bar_flags.sql`, before any run. An hour with no trade has no bar
  in the archive; the fill walk goes on to the next bar.
- **Runs:** S of [The 10-day breakout on high
  volume](#the-10-day-breakout-on-high-volume-planned-and-run-dec-6-2026)
  (the settings above, a fixed `quantity` worth about 1,000 USD at the
  pair's first price in the period, on a 10,000,000 USD account) on A8 and
  B with `--fill-timeframe 1h`, at 10 bps a side (5 and 5) and 35 bps (30
  and 5); and on **N4**, ADA, LINK, DOGE and SOL from their first bars to
  Dec 31 2021, which no breakout test has run, with 1-hour fills at
  10 bps.
- **Measures:** as in that test: each trade's return from its fills, over
  drift (the pair's average daily close-to-close return over the period
  times the days held), pooled with t; trades over a gap of more than 7
  days or filled on a flagged bar are left out and listed. Beside each, the
  daily-walk result of Dec 6 (A8 419 trades, +2.32% a trade over drift,
  t = 3.64; B 1,275, +0.68%, t = 2.43).
- **Pass:** the Kraken pass stands on hourly fills if S on 1-hour fills is
  above drift with t ≥ 2 in each of A8 and B at 10 bps. N4 is judged only
  for its sign (above drift), and only with 100 trades or more; with fewer
  it is reported, not judged. If the hourly results fall short, the paper
  runs' expectations (runs 62–68) are taken from the Binance.US figures
  alone, and that is noted.

**Seen before:** every series here except the 1-hour Kraken bars, through
the tests linked above. No blend of the two has been computed, and no
breakout has run on ADA, LINK, DOGE or SOL before 2022.

**Results, the blend (run Dec 11 2026). Fails.** The breakout adds
nothing the ensemble cannot get by holding more: in A8 the blend is
ahead on both counts, in B it is behind on both, and in D it has the
higher Sharpe but the deeper fall. Each account, a year / Sharpe / worst
fall / worst day:

| | A8 (10 bps) | B (10 bps) | D (7 bps) | B (35 bps, reported) |
|---|---|---|---|---|
| Ensemble | +20.3% / 3.01 / −4.2% / −2.4% | +8.9% / 1.05 / −7.5% / −2.9% | +6.9% / 0.93 / −8.0% / −3.4% | +8.0% / 0.96 / −7.9% |
| Breakout, N equal slots | +82.9% / 2.89 / −8.8% / −5.5% | +23.0% / 0.93 / −22.5% / −9.9% | +15.0% / 1.08 / −16.4% / −4.7% | +6.8% / 0.38 / −31.2% |
| **50/50 blend** | +48.9% / **3.10** / **−5.4%** / −3.6% | +16.3% / **1.02** / **−14.2%** / −5.7% | +11.1% / **1.20** / **−11.6%** / −2.8% | +8.0% / 0.56 / −17.2% |
| Ensemble at the blend's volatility | +47.3% / 3.01 / −8.8% / −5.0% (× 2.12) | +16.8% / 1.05 / −14.0% / −5.6% (× 1.91) | +8.4% / 0.93 / −9.7% / −4.1% (× 1.22) | +15.0% / 0.96 / −14.7% (× 1.90) |
| BTC and cash at the blend's volatility | +29.6% / 2.04 / −9.0% | +11.7% / 0.77 / −25.5% | +3.8% / 0.46 / −16.3% | +11.6% / 0.77 / −25.3% |
| 70/30 blend, reported | +36.9% / 3.20 / −4.3% | +13.4% / 1.07 / −10.8% | +9.5% / 1.18 / −9.8% | +8.1% / 0.69 / −12.5% |
| Daily correlation, ensemble and breakout | +0.68 | +0.69 | +0.43 | +0.68 |

- **Fails both conditions in B** (Sharpe 1.02 against 1.05; worst fall
  −14.2% against −14.0%) and the second in D (−11.6% against −9.7%),
  though D's blend has the better Sharpe (1.20 against 0.93).
- **Reported:** the daily `r_blend − c·r_ensemble`, stacked over A8, B and
  D, is +0.31 bps a day (t = 0.47). At Kraken's retail cost (35 bps, B)
  the blend is well behind (Sharpe 0.56 against 0.96).
- **The ensemble could hold more:** scaled to the blend's volatility its
  most invested day would be 42% (A8), 57% (B) and 48% (D) of the account,
  so a higher `target_vol` could reach it. That was not run; the scaled
  rows assume its returns scale with `c`, as the earlier sensitivity check
  found for `target_vol`.
- **Checks:** the ensemble's Sharpe here matches the Kraken test's (3.01 in
  A8, 1.05 in B). Five of the breakout's ETH trades in 2016 are missing
  from the blend's breakout (72 against 77 on fixed quantities): its
  entries at 0.99 of the cash, at about 1 USD, were refused for funds, as
  in [#89](https://github.com/trprice/kestrel/issues/89).
- **What follows:** runs 62–68 stay a separate test of the breakout; they
  are not a reason to run it beside the ensemble in one deployment. On
  this evidence one strategy, the ensemble, at a higher `target_vol`, is
  simpler and no worse.

**Results, the breakout on Kraken's hourly bars (run Dec 11 2026).
Passes.** With 1-hour fills the breakout makes what it made on the daily
walk, within 0.07 points a trade over drift, and the four pairs it had not
seen are above drift. Each cell gives the trades and the average a trade
over drift (t):

| | Daily walk, 10 bps | 1-hour fills, 10 bps | 1-hour fills, 35 bps |
|---|---|---|---|
| A8 | 419, +2.11% (3.30) | 419, **+2.04% (3.17)** | 419, +1.52% (2.38) |
| B | 1,275, +0.63% (2.27) | 1,276, **+0.62% (2.21)** | 1,276, +0.11% (0.41) |
| N4: ADA, LINK, DOGE, SOL to 2021 | | 239, **+3.26% (1.85)** | |

- **Passes:** above drift with t ≥ 2 in A8 and B at 10 bps on hourly
  fills. N4 is above drift on 239 trades, which is all the plan judges:
  DOGE +12.52% a trade (45 trades), ADA +1.74% (94), LINK +0.64% (81) and
  SOL 0.00% (19), so DOGE's 2021 carries most of it.
- **At 35 bps it still fails in B** (+0.11%, t = 0.41), as on the daily
  walk: the breakout needs a low-fee venue.
- **The import:** 1,127,032 hourly bars of the 15 pairs, from Oct 2013 (BTC)
  to Sep 30 2026. Some volumes were in scientific notation (`8.972e-05`);
  they were accepted and written out as plain decimals. The bad-bar scan
  found 28 bars (13 bad, 15 wick spikes), flagged in
  `scripts/bar_flags.sql` by its rules, before any run; two trades filled
  on them are left out (LTC Apr 29 2015, XMR Jan 13 2018), with LTC's
  16-day gap trade of Mar 2015 as before.
- **The check against Dec 6** reproduced the trade counts (419 and 1,275)
  but not quite the averages: this script gives +2.11% and +0.63% on the
  daily walk against Dec 6's +2.32% and +0.68%, on the same trades, so it
  counts drift slightly differently (not traced). The comparison judged
  here, daily walk against hourly fills, uses the same script for both.

### Market intraday momentum on eight ETFs (planned and run Dec 12 2026)

From a list of published ideas drawn up by Claude and reviewed by Gemini;
a script screen, run on the bars exported from the database.

Does a day's return so far predict its last half hour? The 181-day check in
[Intraday momentum](#intraday-momentum) was too short to say. Eight years
of 1-minute bars are now stored.

**References:** Gao, Han, Li and Zhou, "Market Intraday Momentum" (Journal
of Financial Economics, 2018): the first half hour's return (from the
previous close to 10:00) predicts the last half hour's (15:30–16:00) on
SPY. Baltussen, Da, Lammers and Martens, "Hedging Demand and Market Intraday
Momentum" (Journal of Financial Economics, 2021): the return from the
previous close to 30 minutes before the close predicts the last half hour,
across equity, bond and commodity futures.

**Data:** venue `databento` (XNAS.ITCH, Nasdaq's own trades), 1-minute
bars, regular hours, May 1 2018 – Oct 30 2026, for SPY, QQQ, IWM, DIA, XLK,
SMH, GLD and TLT (about 2,130 sessions each). Sessions whose last bar is
before 15:59 (half days) are left out, as is each symbol's first session.
**H1** is May 2018 – Dec 2022 and **H2** Jan 2023 – Oct 2026, as in the
Session VWAP test.

**Prices:** a time's price is the close of the last bar at or before the
minute before it (10:00 is the 09:59 bar's close), within 5 minutes;
without one, the day is skipped for that symbol and counted. The previous
close is the previous session's 15:59 bar.

**Signals:** **S1** (Gao et al.): previous close to 10:00. **S2**
(Baltussen et al.): previous close to 15:30.

**Trade:** at 15:30, buy if the signal is above zero; sell at **E1**,
15:55, when Kestrel's session-closing hook fires (judged), or at **E2**,
16:00 (reported). Long and short on the signal's sign is reported too;
live venues here do not short. Costs 1 bps a side (judged); 0 and 2 bps
reported. Median recorded Schwab spreads are 0.40 bps on SPY and 1.6–2.3
on sector ETFs, so 1 bps a side is about half the spread on most of these.

**Measures:** the account gives each ETF an eighth of its capital: its
daily return is the average of the eight (zero for one not traded), with t
over days. Also each ETF's average a trade, t and trade count, by half and
by group (SPY, QQQ, IWM, DIA; XLK, SMH; GLD, TLT); the gross average
15:30–15:55 return on days the signal is above zero, beside the same on
every day.

**Pass:** for S1 or S2, long only, E1, at 1 bps: the account's average
daily return above zero with t ≥ 2.24 (two signals, 5%, Bonferroni) over
the whole period, and above zero in each of H1 and H2. A pass would need a
time-of-day entry in Kestrel and goes to paper first.

**Seen before:** SPY, QQQ and IWM's bars over these years, in the Session
VWAP and noise-area tests, but not these signals. S1 on SPY and QQQ on 30m
bars, Feb–Nov 2026: inside H2, and it is reported with and without those
days.

**Results (Dec 12 2026).** One run of the scoring script, with nothing
changed after. 2,119 sessions: the 18 half days and each symbol's first
session left out, and one GLD day skipped (Sep 25 2018, no bar from 15:25
to 15:29). Ten sessions were checked by hand against the raw bars. S1
reproduces the 30m check: over Feb–Nov 2026, long and short to 16:00
before costs, QQQ +2.56 bps a day (t = 1.49) and SPY +0.70 (0.59),
against +2.69 and +0.91 on the 30m bars.

The account, long only, exit at 15:55 (E1), bps a day (t):

| Signal | 0 bps | 1 bps (judged) | 2 bps | H1 at 1 bps | H2 at 1 bps |
|---|---|---|---|---|---|
| S1, previous close to 10:00 | +0.02 (0.07) | −1.06 (−3.48) | −2.14 (−7.01) | −1.21 (−2.53) | −0.87 (−2.58) |
| S2, previous close to 15:30 | +0.29 (0.93) | −0.79 (−2.57) | −1.86 (−6.07) | −0.21 (−0.44) | −1.49 (−4.48) |

**Fails.** Neither signal is above zero after costs, and before costs
neither is significant:
- **Long and short before costs:** S1 +0.11 bps a day (t = 0.27). S2
  +0.64 (1.49) to 15:55 and +0.98 (1.82) to 16:00; to 16:00 that is +2.58
  (t = 2.94) in H1 and −0.98 (−1.85) in H2. The effect Baltussen et al.
  found was there in 2018–2022 and has reversed since 2023.
- **Every ETF loses** long only at 1 bps on both signals: −0.55 to −3.31
  bps a trade. Exiting at 16:00 (E2) changes little (S1 −1.13, S2 −0.54,
  t = −1.45).
- **The signal does sort the last half hour,** but by too little: on days
  S2 is above zero the gross 15:30–15:55 return beats every day's average
  on all eight (SPY +0.55 against −0.15 bps, QQQ +0.98 against −0.05, GLD
  +0.76 against +0.19, TLT +1.45 against +0.92), by at most 1.1 bps, under
  the 2 bps of a round trip.
- **Without Feb–Nov 2026** (seen on 30m bars): S1 −1.17 (t = −3.59).

Not built, so Kestrel needs no time-of-day entry for it.

### A leveraged S&P fund held over SPY's 200-day average (planned Dec 12 2026, run Dec 13)

From a list of published ideas drawn up by Claude and reviewed by Gemini;
a script screen.

**Reference:** Gayed and Bilello, "Leverage for the Long Run" (2016
Charles H. Dow Award): hold the S&P 500 at 2× or 3× daily leverage while it
closes above its 200-day moving average, and T-bills otherwise; leverage
hurts most in falling, choppy markets, which the rule mostly sits out.

**Data:** SPY's Schwab daily bars (Jan 1999 – Nov 2026; price only, split-
adjusted); SPY's dividends by ex-date, from State Street's distribution
history (if it cannot be fetched, the annual yield spread over the days,
as the Nov 28 check did, and noted); 3-month T-bill rates (FRED `DTB3`).
SSO (from Jun 2006) and UPRO (from Jun 2009) daily bars from Schwab, to
check the simulation.

**The simulated fund:** day t's return is `L·r − (L − 1)·(b + s) − e`,
with `r` SPY's return with dividends, `b` the T-bill rate for a day, `s`
a financing spread and `e` the expense ratio (0.90% a year), all per day
(252 a year). `s` is the one free number: picked from 0, 0.25, 0.50, 0.75
and 1.00% a year as the one whose simulated 2× best matches SSO's actual
return a year over Jul 2006 – Nov 2026, then fixed. The check: daily
returns correlated 0.99 or more with SSO, and the return a year within 1
point of SSO's and of UPRO's (3×, Jul 2009 – Nov 2026). Schwab's bars leave
out the funds' own small distributions; that is noted, not adjusted.

**The rule:** at each close, SPY (its price) above its 200-day simple
average means hold the fund from the next day's close; below means T-bills
from the next day's close. Switching costs 2 bps a side. Judged at 2×; 3×
and 1× (SPY itself) are reported.

**Periods:** **P1**, Jan 3 2000 – Dec 31 2015 (inside the paper's sample),
and **P2**, Jan 4 2016 – Nov 30 2026 (after it). 1999 is warm-up.

**Benchmark:** the same simulated 2× fund and T-bills in the fixed mix
that matches the rule's realized volatility in that period, rebalanced
daily: the fund held without timing, at the same risk. 2× timed runs
hotter than plain SPY, so SPY alone would be no fair match.

**Measures:** the return a year, Sharpe over T-bills (daily, 252 days),
worst fall, volatility, time in the fund, switches a year, and the paired
20-day block bootstrap p of the Sharpe difference over P1 and P2 together.

**Pass:** at 2×, a higher Sharpe than the benchmark in each of P1 and P2,
with a worst fall no deeper than the benchmark's in each. Every gain would
be short-term for tax in a taxable account; that is noted, not modelled. A
pass would need two changes in Kestrel (a signal from one symbol traded on
another, and T-bill interest on idle cash) and goes to paper first.

**Seen before:** SPY's daily bars, in many tests here; no rule on its
200-day average, and no leveraged fund.

**Found while running (Dec 13 2026):**
- **Dividends:** State Street's distribution file was not at its address
  (404), so SPY's ex-dates and amounts (112, Mar 1999 – Sep 2026) come
  from Yahoo's dividend history instead. The fallback, each year's
  dividends spread over its days, is reported beside it.
- **UPRO's bars before Jun 25 2009** are another fund that used the ticker
  (a 172× jump that day); only Jul 2009 on is used, as planned. Schwab's
  fetch flagged a few bars dated on weekends; they are left out.
- **Switching** is charged 2 bps once a switch: the fund is bought or
  sold, and T-bills are modelled as the rate, not a trade.
- **The bootstrap p** is the share of 2,000 resamples in which the rule's
  Sharpe is at or below the benchmark's.

**Results (Dec 13 2026).** One run, nothing changed after.

**The simulated fund:** `s` = 1.00% a year, the top of the five values
(simulated 2× +14.40% a year against SSO's +13.69%; at 0.75%, +1.00
point). The check passes: daily returns correlated 0.990 with SSO and
0.992 with UPRO; the return a year +0.71 points from SSO's and −0.54 from
UPRO's (+30.03% against +30.57%). SSO's own distributions, missing from
Schwab's bars, would narrow the SSO gap.

| 2× (judged) | Return a year | Sharpe over T-bills | Worst fall | Volatility |
|---|---|---|---|---|
| P1 (2000–2015): the rule, 65% of days in the fund, 7.9 switches a year | +4.29% | 0.224 | −41.4% | 22.1% |
| P1: benchmark, 0.546 of the fund and T-bills | +2.91% | 0.163 | −59.5% | 22.1% |
| P1: the fund held | +0.10% | 0.16 | −88.8% | 40.5% |
| P2 (2016–Nov 2026): the rule, 82% in the fund, 5.7 switches a year | +16.25% | 0.661 | −40.1% | 23.5% |
| P2: benchmark, 0.660 of the fund and T-bills | +16.14% | 0.657 | −42.7% | 23.5% |
| P2: the fund held | +21.27% | 0.66 | −58.8% | 35.6% |

**Passes as written, but only just in P2.** A higher Sharpe and a
shallower fall than the benchmark in both periods. But in P2 the Sharpe
lead is 0.005 and the fall 2.6 points, and over both periods the lead
(+0.037) is not significant (p = 0.37). With dividends spread evenly it
still passes (P2 0.660 against 0.655).
- **The edge is the timing, not the leverage.** At 1× (SPY or T-bills)
  the rule leads its benchmark by the same amount (P1 0.273 against
  0.210, P2 0.722 against 0.710; p = 0.37); at 3× too (0.225 against
  0.162, 0.662 against 0.656). Leverage only scales the risk.
- **Its value is in the falls:** −41% against −60% in P1 (2000–2002,
  2008) at the same volatility, a few points in P2. Since 2016, it gave
  back in whipsaws most of what it saved.
- **Against plain SPY:** the 2× rule made +16.25% a year in P2 against
  SPY's +14.29% (dividends in), at 23.5% volatility against 17.8% and a
  −40.1% worst fall against −33.7%.

The plan says a pass goes to paper first, after two changes in Kestrel (a
signal from one symbol traded on another, and T-bill interest on idle
cash). Since P2's lead is within noise and the same timing works at 1×,
neither is built yet: the evidence is that SPY's 200-day average cuts the
worst falls, not that leverage adds return over the same risk.

### Trend ensemble on a coin list chosen each quarter (planned Dec 12 2026, run Dec 13)

From a list of published ideas drawn up by Claude and reviewed by Gemini;
a script screen.

Every `trend_ensemble` result on crypto used a list of coins picked by
hand: the large Kraken USD pairs of 2015–2018 for 2015–2021, and today's
large Binance.US pairs (run 59's eleven) for 2022–2026. A list picked
knowing which coins survived can flatter the strategy, and ZEC alone
carried much of 2025–2026. Here the list is chosen by a rule, each quarter,
from what was liquid on Kraken at the time, as a live run could have.

**Reference:** Zarattini, Pagani and Barbon, the paper `trend_ensemble`
follows, which picks its coins by trailing liquidity; this checks Kestrel's
result, not a new idea.

**Data:** Kraken's OHLCVT archive (the file already used, kept outside the
repository), every daily file `<BASE>USD_1440.csv`: 760 of them, to Sep 30
2026. Each row is time, open, high, low, close, volume in the base asset,
trade count; imported with the daily import's checks.

**Excluded from the list,** by name: fiat (AUD, EUR, GBP); stablecoins and
fiat tokens (AUDX, AUSD, BRL1, DAI, EURC, EUROP, EURQ, EURR, EURT, MIM,
MXNB, OUSD, PYUSD, QCAD, RLUSD, TGBP, TUSD, USAT, USD1, USDC, USDD, USDE,
USDG, USDGO, USDPT, USDQ, USDR, USDS, USDSM, USDT, USDUC, UST); pairs quoted
in PYUSD (ETHPY, XBTPY); wrapped and staked copies (WBTC, TBTC, CMETH,
LSETH, LSSOL, METH, MSOL, JITOSOL); gold and commodity tokens (PAXG, XAUT,
XU3O8). And by rule, for any other name, within each ranking window: a pair
whose close is between 0.95 and 1.05 USD on 90% of its days (a stablecoin),
or whose daily returns correlate above 0.98 with XBT, ETH or SOL (a wrapped
or staked copy).

**The list:** on the first day of each quarter (Jan, Apr, Jul, Oct), the
eligible pairs ranked by their median daily dollar volume (close times
volume) over the 90 days before. A pair needs 60 bars in those 90 days and
90 bars in all (`vol_bars`). The top 11 are the list for the quarter,
the same count as the paper runs; 20 is reported beside it, not judged.
When fewer than 11 qualify (most of 2015–2016), the empty slots sit in
cash.

**The strategy:** `trend_ensemble` at the paper's defaults (`lookbacks =
[5, 10, 20, 30, 60, 90, 150, 250, 360]`, `vol_bars = 90`, `target_vol =
0.25`, `max_weight = 1`, `rebalance_threshold = 0.2`, `invest_fraction =
0.95`), each of 11 slots taking `0.95 / 11` of equity as in Kestrel. A
coin's models run on all its bars, as a run warmed up on history would; it
is held only while it is on the list. A coin that leaves the list is sold
at the next price after the ranking day's close. A held coin with no bar
for 7 days (a halt or a delisting) is sold at its last close on the eighth
day, and its models restart as Kestrel's do after a gap. Daily bars, filled
at the next price after each close.

**Run as a script,** since `trend_ensemble` cannot change its symbols
during a run. Before it is trusted, it runs the fixed lists and must match
Kestrel's backtests of them (`--bars-from-database`): daily returns
correlated 0.99 or more and the return a year within 1 point, in each
period. The fixed lists: the eleven of [Crypto on Kraken,
2015–2021](#crypto-on-kraken-20152021-planned-nov-24-2026-run-nov-25) for A
and B, and run 69's eleven (ADA, BNB, BTC, DOGE, ETH, LINK, LTC, NEAR, SOL,
XRP, ZEC against USD) for C.

**Bad bars:** every pair that enters the top 20 in any quarter is imported
into the database as `kraken` `1d` bars, scanned with
`scripts/scan_bad_bars.sh` and flagged by the rules of
`scripts/bar_flags.sql` before any run. Bars flagged bad are left out of
signals and fills.

**Periods and costs:** **A**, 2015–2017; **B**, 2018–2021; **C**, Jan 1
2022 – Sep 30 2026. Bars before each period are warm-up. 10 bps a side (5
fee, 5 slippage) and 35 bps (30 and 5).

**Benchmarks:** BTC and cash at the strategy's realized volatility in each
period (judged); the fixed list's ensemble (reported); the quarter's 11
coins held equally, at the strategy's volatility (reported).

**Measures:** the return a year, Sharpe (daily, 365 days), worst fall,
volatility, the share of each coin in the profit, the share of time in each
coin, and how many of the quarter's coins were on the fixed list.

**Pass:** the ensemble on the chosen list has a higher Sharpe than BTC and
cash at its volatility in each of A, B and C, at 10 bps and at 35 bps; and
still at 10 bps in each period with the coin that made it the most removed
from the list (the next-ranked takes its place). A pass keeps the case
for `trend_ensemble`, and a live list is then chosen by this rule. A fail
means its results depend on the coins picked, and the plan to fund it is
reconsidered.

**Seen before:** the fixed lists over all three periods. No run has used a
list chosen by a rule, or most of these coins.

**Found while running (Dec 13 2026):**
- **The archive** has numbers in `2E+2` form (FLY) as well as `8.972e-05`;
  both are read. 712 pairs remain after the named exclusions. The rules
  caught three more stablecoins (CASH, FIDD, FRNT) and ANT in Apr 2024,
  when it was redeemable for a fixed amount of ETH (correlation 0.992).
- **80 pairs** make a top 20 in some quarter. Their daily bars were
  imported (104,396 new; the 52,000 already stored matched the archive
  exactly) and scanned: 43 wicks, most of them Oct 10 2025's market-wide
  liquidation lows, and no bad bars. They are flagged in
  `scripts/bar_flags.sql`, and the rescan finds nothing unflagged.
- **The lists are thin in A:** 1 coin (BTC) in 2015, 4 at the start of
  2017 and 8 by its end, every one of them on the fixed list. A coin needs
  90 bars before it can be ranked, so ZEC and REP join a quarter later
  than on the fixed list. B starts with 9 and has 11 from Jul 2018.
- **C's fixed list** (run 69's eleven) has Kraken's BNB/USD only from Apr
  2025, so BNB joins late there; the list was run as it stands.
- **The replication passes:** on the fixed lists at 10 bps, the script's
  daily returns correlate 0.9999, 0.9990 and 1.0000 with Kestrel's
  backtests in A, B and C, and its return a year is within 0.00, +0.21 and
  +0.03 points (A +56.3% in both, as in [Crypto on Kraken,
  2015–2021](#crypto-on-kraken-20152021-planned-nov-24-2026-run-nov-25)).
  Buys wait for the sells and fill at the same open, as Kestrel's daily
  backtest does.

**Results (Dec 13 2026).** One run, nothing changed after. Sharpe (daily,
365 days), and in brackets the return a year and worst fall:

| Period | Chosen list, 10 bps | 35 bps | BTC and cash, same volatility | Without the top coin (10 bps) | Fixed list (10 bps) | The 11 held equally, same volatility | Top 20 (reported) |
|---|---|---|---|---|---|---|---|
| A, 2015–2017 | **2.92** (+13.8%, −2.7%) | 2.85 | 2.04 (+9.4%, −3.3%) | 2.49 without BTC | 2.71 (+16.0%, −4.9%) | 2.50 | 2.92 |
| B, 2018–2021 | **1.14** (+9.5%, −7.1%) | 1.05 | 0.79 (+6.4%, −13.8%) | 1.01 without ETH | 1.07 (+9.1%, −7.5%) | 0.63 | 1.13 |
| C, 2022 – Sep 2026 | **0.65** (+4.3%, −10.5%) | 0.487 | 0.486 (+3.2%, −12.3%) | **0.46** without SOL | 0.99 (+7.0%, −7.1%) | 0.09 | 0.58 |

**Fails,** on one condition: in C without SOL, its most profitable coin,
the ensemble's Sharpe is 0.46 against 0.49 for BTC and cash. Every other
condition passes, and at 35 bps C is level with BTC and cash (0.487
against 0.486).
- **The hand-picked list flattered 2022–2026:** Sharpe 0.99 and +7.0% a
  year on run 69's eleven, 0.65 and +4.3% on the list a live run could have
  chosen. ZEC, which carried 2025–2026, is on the chosen list only from
  Jan 2026, after its late-2025 rise. The lists share 6–8 of their 11 coins with run 69's.
- **2015–2021 holds up:** ahead of BTC and cash in A and B at both costs and
  without the top coin, and a little ahead of the fixed lists (B 1.14
  against 1.07), so those years were not flattered by the coins picked.
- **It still beats holding the same coins:** in C the quarter's eleven held
  equally at the same volatility made +0.4% a year (Sharpe 0.09), against
  the ensemble's +4.3%. The trend rule adds something; what is gone since
  2022 is most of its lead over BTC.
- **Spread wider:** no coin made more than a quarter of C's profit (SOL
  +5,234 USD, XRP +4,402, BTC +3,547, DOGE +3,391, ADA +3,380); LTC (−1,596),
  DOT and FARTCOIN lost most.

As the plan says, this reopens the plan to fund `trend_ensemble`: its
2022–2026 edge over BTC and cash on a list chosen without hindsight is
small (0.65 against 0.49), gone at Kraken's retail taker fee, and gone
without one coin. Paper runs 59, 60 and 69 go on, as forward tests.

### The 200-day average on 16 ETFs, and a volatility-managed SPY (planned and run Dec 13 2026)

A follow-up to [the leveraged S&P
test](#a-leveraged-sp-fund-held-over-spys-200-day-average-planned-dec-12-2026-run-dec-13),
which passed only just, with its gain in 2000–2002 and 2008. Two
questions: does the same rule help on other equity and asset ETFs, and
does sizing by recent volatility, the other published way to cut
exposure in falls, do better on SPY? A script screen, reusing that test's
script, T-bills and timing.

**References:** Zakamulin (SSRN 2677212; *J. Asset Management* 2014): out
of sample, moving-average timing beats holding mostly through severe bear
markets, and only marginally after costs. Han, Yang and Zhou (*JFQA*
2013): moving-average timing pays more on more volatile portfolios.
Moreira and Muir, "Volatility-Managed Portfolios" (*J. Finance* 2017):
market exposure scaled by the inverse of last month's realized variance
raised the market's Sharpe by about a quarter; Cederburg et al. (*JFE*
2020) found the gain in only about half of 103 portfolios.

**Data:** Schwab daily closes, weekdays only (the stored flags are on
highs and lows, not closes; closes are used as they are). Dividends by
ex-date from Yahoo's dividend history, as for SPY; any fund for which it
cannot be fetched is run on price alone and noted. 3-month T-bill rates
(FRED `DTB3`), the last rate published before each day, 252 days a year.
Data ends Nov 30 2026.

**Periods:** **P1**, Jan 3 2000 – Dec 31 2015, and **P2**, Jan 4 2016 –
Nov 30 2026, as before. A fund's P1 starts at its 202nd bar if that is
later (IWM, EFA, TLT, EEM, GLD; and XLB, XLI, XLP, XLY if their bars start
late).

**Part A: SPY's rule on 16 other ETFs.**
- **Funds:** QQQ, DIA, IWM; the nine original sector SPDRs (XLB, XLE,
  XLF, XLI, XLK, XLP, XLU, XLV, XLY; XLB, XLI, XLP and XLY fetched from
  Schwab for this test); EFA, EEM; TLT and GLD. SPY is left out (it was
  the last test).
- **The rule,** per fund, unchanged from SPY's: at each close, the fund
  above its own 200-day simple average means hold it from the next day's
  close, else T-bills from the next day's close; 2 bps a switch.
- **Benchmark,** per fund and period: the fund and T-bills in the fixed
  mix with the rule's realized volatility, rebalanced daily.
- **Pooled:** each day, the average return of the funds running that day,
  the rules against their benchmarks (both sides with the same funds).
- **Pass:** the rule's Sharpe (over T-bills) above its benchmark's for at
  least 9 of the 16 funds in P1 and in P2 separately; and pooled, a higher
  Sharpe in each period, a worst fall no deeper in each, and the paired
  20-day block bootstrap p ≤ 0.05 over P1 and P2 together (the share of
  2,000 resamples in which the rule's Sharpe is at or below the
  benchmark's).
- **Reported, not judged:** the 18 single stocks with bars from 2015
  (AAPL, AMD, AMZN, BA, DIS, F, GOOGL, INTC, KHC, META, MMM, MSFT, NKE,
  NVDA, PFE, T, TSLA, VZ), in P2 from their 202nd bar, the same way; and
  each fund's worst fall against its benchmark's.

**Part B: a volatility-managed SPY.**
- **The weight:** at the last close of each month, `w = min(1, (0.16 /
  σ)²)`, with `σ` SPY's realized volatility over that month's last 21
  daily returns (with dividends, the sample deviation × √252); 0.16 is
  roughly SPY's long-run volatility, fixed here, not fitted. `w` of the
  account goes into SPY from that close, the rest in T-bills; the two
  drift until the next month's end. Trades cost 2 bps of the amount
  traded.
- **Judged (B1):** that rule alone, against SPY and T-bills in the fixed
  mix with its realized volatility, per period.
- **Pass:** a higher Sharpe than the benchmark in both P1 and P2, a worst
  fall no deeper in each, and the bootstrap p ≤ 0.05 over both.
- **Reported:** B2, the same with the cap at 2 instead of 1, borrowing
  above 1 at T-bills plus 1.00% a year (the spread fitted to SSO in the
  last test); B3, B1's weight only while SPY is above its 200-day average
  (T-bills otherwise, the average checked each close as in Part A),
  against its own benchmark and against the 200-day rule alone; and B1
  with the weight `0.16 / σ` (volatility rather than variance).

**Seen before:** the 200-day rule on SPY (Dec 13). GTAA-5 used a 10-month
average on SPY, EFA, EEM, IEF and GLD, and lost to holding in 2023–2026.
The trend ensemble ran on 13 ETFs (2003–2026). Volatility-targeted sizing
was tested on the Turtle on 10 ETFs, not on SPY. The sector SPDRs other
than XLE, XLF, XLK, XLU and XLV have not been used here.

**If it passes:** Part A would back the rule as a way to cut falls on
equity funds, for a paper run beside the SPY rule; Part B would go to
Kestrel as a sizing option (monthly, from realized variance). T-bill
interest on idle cash is needed in Kestrel for either.

**Found while running (Dec 13 2026):**
- **XLF's close on Mar 16 2000** is a bad print: 22.84, +31% on the day
  and −18% the next, when SPY rose 4.7%. It is dropped by a rule written
  while running (a close more than 20% from both neighbours, the moves
  into and out of it over 15% and of opposite sign), which finds nothing
  else in the 35 series. It is added to `scripts/bar_flags.sql` as bad.
- **XLB, XLI, XLP and XLY** come from Schwab from Feb 1999; the fetch
  flagged their weekend bars and a few with impossible highs or lows,
  which are left out or not used (closes only).
- **Dividends:** Yahoo had all 34; GLD, AMD, AMZN and TSLA pay none.
  Yahoo's history goes back further than the stocks' Schwab bars; those
  dividends fall before any return is measured and are not used.
- **The pooled account** averages the rules and the benchmarks fund by
  fund, so its two sides are not matched in volatility: the rules'
  average is calmer (9.2% against 10.6% in P1). The Sharpe test is
  unaffected; its worst falls are reported, not compared like for like.
- **SPY run through the same code** gives the Dec 13 1× numbers (0.273
  against 0.210, 0.722 against 0.710).

**Results (Dec 13 2026).** One run, nothing changed after.

**Part A: fails.** The rule beat its benchmark (Sharpe over T-bills, the
fund and T-bills at the same volatility) on 9 of 16 funds in P1, the
least that passes, and on 3 of 16 in P2. Pooled, it is behind in both
periods (P1 0.328 against 0.347, P2 0.637 against 0.705; p = 0.63).

| Fund | P1 rule | P1 bench | P2 rule | P2 bench |
|---|---|---|---|---|
| QQQ | **0.299** | 0.152 | **0.783** | 0.765 |
| DIA | 0.018 | **0.258** | 0.505 | **0.634** |
| IWM | 0.251 | **0.374** | 0.316 | **0.427** |
| XLB | 0.022 | **0.275** | 0.166 | **0.474** |
| XLE | **0.459** | 0.340 | 0.186 | **0.449** |
| XLF | **0.221** | 0.169 | 0.535 | **0.541** |
| XLI | **0.298** | 0.280 | 0.456 | **0.600** |
| XLK | **0.103** | 0.058 | **0.851** | 0.820 |
| XLP | 0.316 | **0.436** | 0.128 | **0.463** |
| XLU | 0.226 | **0.337** | 0.207 | **0.477** |
| XLV | 0.057 | **0.364** | 0.183 | **0.562** |
| XLY | **0.344** | 0.343 | 0.411 | **0.524** |
| EFA | **0.491** | 0.313 | 0.191 | **0.407** |
| EEM | **0.320** | 0.319 | 0.290 | **0.367** |
| TLT | 0.217 | **0.401** | **−0.055** | −0.137 |
| GLD | **0.451** | 0.439 | 0.501 | **0.599** |
| Pooled | 0.328 | **0.347** | 0.637 | **0.705** |

- **It wins where the fund had a deep, long fall:** QQQ (−83% held,
  2000–2002), XLK, XLF (−83%, 2008), EFA, XLE in 2000–2015, and TLT in
  2022. In both periods its worst fall is shallower than its benchmark's
  on 13 of 16 funds in P1 and 9 in P2. Where falls were short or shallow
  (staples, health care, utilities, the Dow, materials) it whipsaws, 9–12
  switches a year, and gives up a quarter or more of the Sharpe.
- **Since 2016 it helps only the funds that trended up hard (QQQ, XLK)
  or fell for years (TLT).** SPY's narrow P2 lead (0.722 against 0.710)
  is the exception, not the rule.
- **Stocks (reported, P2 from Feb 2016):** ahead on 6 of 18 (NVDA, MSFT,
  META, MMM, BA, T), behind on 12; TSLA 0.378 against 0.849 and VZ
  −0.316 against 0.225. Pooled, the rules' average is calmer than the
  benchmarks' and ahead on Sharpe (1.124 against 1.031, p = 0.25): the
  cash it sits in when single stocks fall lowers the average's risk.

**Part B: fails, on significance.** The variance-scaled SPY (B1) beat
SPY and T-bills at its volatility in both periods, with shallower falls,
but not by enough (p = 0.16; the plan asks 0.05).

| SPY sized by recent volatility | P1 Sharpe | P1 fall | P2 Sharpe | P2 fall | p |
|---|---|---|---|---|---|
| B1: `min(1, (0.16/σ)²)`, monthly (judged) | **0.327** | −34.1% | **0.756** | −21.6% | 0.16 |
| its benchmark (0.65 and 0.72 of SPY) | 0.210 | −39.0% | 0.710 | −25.1% | |
| B2: capped at 2, borrowing | 0.340 | −39.6% | 0.701 | −29.1% | 0.23 |
| its benchmark (0.96 and 1.16 of SPY) | 0.210 | −53.3% | 0.702 | −38.3% | |
| B3: B1 above the 200-day average only | 0.357 | −14.8% | 0.732 | −16.3% | 0.26 |
| its benchmark (0.49 and 0.61 of SPY) | 0.210 | −30.3% | 0.710 | −21.4% | |
| the 200-day rule alone (1×) | 0.273 | −21.5% | 0.722 | −21.0% | 0.38 |
| B1 with `0.16/σ` | 0.297 | −39.5% | 0.726 | −26.4% | 0.15 |

- **Sizing by variance did better than the 200-day rule** on SPY: a
  higher Sharpe in both periods (0.327 against 0.273, 0.756 against
  0.722) with fewer trades (monthly). Both come from the same falls, and
  neither is significant alone.
- **Together (B3)** they give the shallowest falls of anything here
  (−14.8% and −16.3%, against −30% and −21% for SPY at the same
  volatility), but at about 0.5–0.6 of SPY's risk, and the Sharpe gain
  (p = 0.26) is no more certain than either alone.
- **Borrowing to lift it (B2)** adds nothing since 2016 (0.701 against
  0.702), as leverage added nothing in the last test.

No paper run and nothing to build: the 200-day rule does not generalise
beyond funds with deep, long falls, and volatility sizing on SPY is
consistently ahead but within noise. If either is ever revisited, B1 and
B3 are the ones to watch, and they need T-bill interest on idle cash in
Kestrel first.

### Writing options on the S&P 500: covered calls and cash-secured puts (planned and run Dec 13 2026)

Kestrel cannot trade options yet. Before it is built to, this asks
whether the option strategies it could run first, on SPY, beat the
S&P 500 held at the same risk, using Cboe's benchmark indices, which are
built from real S&P 500 option prices. A script screen.

**References:** Whaley, "Return and Risk of CBOE Buy Write Monthly Index"
(*J. Derivatives* 2002): the buy-write index matched the S&P 500's return
at about two-thirds of its volatility, 1988–2001. Israelov and Nielsen,
"Covered Calls Uncovered" (*Financial Analysts Journal* 2015): a covered
call is the index, a short volatility position and a short timing
position; only the volatility part pays, through the gap between implied
and realized volatility.

**Data:** Cboe's daily closes of its option strategy indices (from
`cdn.cboe.com`, downloaded Dec 13 2026, ended Nov 30 2026). Each is a
total return including the S&P 500's dividends:
- **BXMD:** the S&P 500 held, with a one-month 30-delta call sold each
  month at the monthly expiry;
- **PUT:** T-bills, with a one-month at-the-money put sold against them
  each month (cash-secured);
- **BXM:** the same as BXMD, at the money (file from Mar 2002);
- **CLL:** a collar, the S&P 500 with a 95% put bought and a 110% call
  sold quarterly (file from Aug 2008);
- **PPUT:** the S&P 500 with a 95% one-month put bought each month.

Also SPY's Schwab closes with Yahoo's dividends, and T-bills, as in the
200-day tests, and Cboe's VIX closes.

**Costs:** the indices trade at Cboe's settlement prices without costs.
Each index's return is cut by 0.25% a year, spread evenly over its days.
Each month's roll of one SPY contract (about $65,000 of SPY) is two
trades at $0.65 each plus half of a $0.05 spread, about 0.12% a year; 0.25%
leaves room for wider spreads and SPY's options being American. The
collar and the protective put are not cut (they are reported only).

**Periods:** **P1**, Jan 3 2000 – Dec 31 2015, and **P2**, Jan 4 2016 –
Nov 30 2026; BXM and CLL from their files' first days.

**Benchmark:** SPY with dividends and T-bills in the fixed mix that
matches each index's realized volatility in that period, rebalanced
daily; SPY's 0.09% fee makes it slightly harder for SPY to keep up.

**Judged:** BXMD (a covered call, which Kestrel's first step would
support) and PUT (a cash-secured put, which a later step would). For each:
a Sharpe over T-bills (daily, 252 days) above its benchmark's in both P1
and P2, a worst fall no deeper in each, and the paired 20-day block
bootstrap p ≤ 0.025 over P1 and P2 together (Bonferroni over the two).

**Reported:** BXM, CLL and PPUT the same way; PPUT and CLL beside the
200-day rule on SPY (Dec 13), as other ways to cut the worst falls; the
return a year, volatility and the years each was behind SPY held.

**A check on a model (reported, with its own bar):** BXMD rebuilt from
SPY and VIX: each month at the expiry close, sell a call at the strike
with a Black–Scholes delta of 0.30, priced with VIX as the volatility,
the T-bill rate and SPY's trailing dividend yield, marked each day the
same way and settled at its expiry value. If it is within 1 point a year
of BXMD (before costs) in each period with daily returns correlated 0.95
or more, a VIX-priced model is good enough for backtests in Kestrel
before real option history is bought; otherwise it is not, and the plan
says so.

**If BXMD passes:** a SPY covered call goes to paper once Kestrel has the
first step of options (its issue); if only PUT passes, the cash-secured
put waits for that step's own issue.

**Seen before:** none of these indices, and no option strategy, has been
tested here. SPY, its dividends and T-bills are the 200-day tests' data.

**Found while running (Dec 13 2026):**
- **Daily history is shorter than the files.** PUT's file has daily
  closes only from Jan 3 2007 (before that, seven scattered closes,
  1991–2004), and CLL's has gaps of more than 5 trading days until Jul
  2013. Each index is used from the end of its last such gap: PUT's P1 is
  Jan 2007 – Dec 2015, and CLL's runs from Jul 2013. A first run that
  carried the scattered closes forward gave PUT a meaningless P1; it is
  not reported. BXMD, BXM and PPUT are daily throughout; their three
  missing days (Dec 3 2018, Jul 5 2019, Oct 16 2020) carry the last close.
- **CLL's rules** (put and call tenors and strikes) could not be
  confirmed from Cboe's pages; the description above is from memory and
  may be wrong in its details. CLL is reported only.
- **The model check** had no VIX close for Dec 31 1999 and uses Dec
  30's, before P1. Two bugs in the script's expiry calendar (months
  outside the data wrapped to its last day) crashed it before it scored;
  both were fixed without changing the index results.

**Results (Dec 13 2026).** One run of the scoring, nothing changed after.

**Both judged strategies fail.** Each was ahead of SPY and T-bills at
its volatility before 2016 and well behind since.

| Less 0.25% a year | P1 Sharpe | P1 worst fall | P2 Sharpe | P2 worst fall | p | Years behind SPY held |
|---|---|---|---|---|---|---|
| **BXMD**, 30-delta covered call (judged) | **0.273** | −47.2% | 0.541 | −32.3% | 0.69 | 16 of 26 |
| its benchmark (0.85 of SPY) | 0.210 | −48.8% | **0.710** | −29.2% | | |
| **PUT**, cash-secured put (judged; P1 from 2007) | **0.392** | −37.2% | 0.472 | −28.9% | 0.85 | 13 of 19 |
| its benchmark (0.70 and 0.71 of SPY) | 0.360 | −41.5% | **0.710** | −24.7% | | |
| BXM, at-the-money covered call (from 2002) | 0.301 | −40.3% | 0.411 | −30.3% | 0.96 | 18 of 23 |
| its benchmark | **0.342** | −42.5% | **0.710** | −25.4% | | |
| CLL, collar, not cut (from Jul 2013) | 0.748 | −9.2% | 0.692 | −17.2% | 0.66 | 10 of 12 |
| its benchmark | **0.950** | −8.8% | **0.710** | −23.9% | | |
| PPUT, 95% protective put, not cut | 0.104 | −42.0% | **0.732** | −22.1% | 0.77 | 21 of 26 |
| its benchmark | **0.210** | −42.7% | 0.710 | −25.1% | | |
| The 200-day rule on SPY (Dec 13) | **0.273** | −21.5% | **0.722** | −21.0% | 0.38 | 17 of 26 |
| its benchmark | 0.210 | −33.2% | 0.710 | −23.2% | | |

- **Selling options paid until about 2015 and not since.** In
  2016–2026 the covered call made +9.8% a year against SPY's +14.3%, and
  at the same volatility it was still behind by 2.8 points a year, with a
  deeper worst fall. A steady, rising market with sharp short falls
  (2018, 2020, 2022, 2025) is the worst case for a short call: it caps
  the rallies and keeps most of the falls.
- **Buying protection did not pay either.** The protective put and the
  collar cut the worst falls against SPY held, but only about as much as
  holding less SPY (PPUT a little ahead since 2016, 0.732 against 0.710,
  behind before), and they gave up 2–4 points a year against SPY held.
  The 200-day rule beat both as a way to cut falls.

**The model check fails:** BXMD rebuilt from SPY and VIX made +11.7% a
year in P1 and +18.8% in P2, against BXMD's +5.3% and +10.1% before
costs, 6.4 and 8.7 points too high, though its daily returns correlated
0.97 and 0.99. VIX prices a one-month 30-delta call too richly: VIX
measures the whole option smile, which the expensive downside puts lift,
while out-of-the-money calls trade at lower implied volatility. A
VIX-priced model would make any option-selling strategy look far better
than it is, so it cannot stand in for real option prices in Kestrel's
backtests.

No covered call or cash-secured put goes to paper. Options in Kestrel
(#91–#94) have no strategy waiting for them; a backtest of any other
option strategy would need real option history (Databento's OPRA data),
not a model priced from VIX.

### Momentum and low volatility among large US stocks, from Ken French's portfolios (planned and run Dec 13 2026)

A first, free screen of picking stocks from a broad universe (rather
than timing one asset): do the two best-known price-only effects still
pay among the largest US stocks, long only, after they were published?
If neither does, no stock data is bought for a stock-level test. A
script screen.

**References:** Jegadeesh and Titman (*J. Finance* 1993): stocks with
the highest returns over the past year, skipping the last month, keep
outperforming for months. Ang, Hodrick, Xing and Zhang (*J. Finance*
2006) and Baker, Bradley and Wurgler (*Financial Analysts Journal* 2011):
low-volatility stocks earn as much as or more than high-volatility ones,
at less risk. McLean and Pontiff (*J. Finance* 2016): published effects
shrink after publication.

**Data:** Ken French's Data Library (downloaded Dec 13 2026; built from
CRSP to Oct 2026, so delisted stocks are in), monthly value-weighted
returns:
- **Momentum (M):** "BIG HiPRIOR" of the 25 portfolios on size and
  prior return: the largest fifth of stocks by NYSE breakpoints (about
  the 400–500 largest US stocks), and of them the fifth with the highest
  return from 12 months to 2 months back; re-formed monthly.
- **Low volatility (V):** "BIG LoVAR" of the 25 portfolios on size and
  variance: the largest fifth, and of them the fifth with the lowest
  variance of daily returns over the last 60 days; re-formed monthly.
- **The market and T-bills:** `Mkt-RF` plus `RF`, and `RF`, from the
  Fama–French factors file.

**Costs:** M is cut by 0.5% a year and V by 0.3% a year, spread over the
months. Large-cap momentum portfolios turn over very roughly 2–3 times a
year each way, low variance less; at 5–10 bps a trade for large US
stocks from Schwab (no commission, a few bps of spread), 0.5% and 0.3%
leave room. The portfolios hold hundreds of stocks; a Kestrel account
would hold 20–50 of them and track them only roughly.

**Periods:** **P1**, Jan 2000 – Dec 2015, and **P2**, Jan 2016 – Oct
2026, both after the effects were published (1993, 2006). 1963–1999 is
reported.

**Benchmark:** the market and T-bills in the fixed mix with the
portfolio's realized volatility in that period, rebalanced monthly.

**Measures:** the return a year, Sharpe over T-bills (monthly, × √12),
worst fall (month-end to month-end), volatility, and a paired bootstrap
of the Sharpe difference over P1 and P2 together (6-month blocks, 2,000
resamples, the share at or below zero).

**Pass,** for each of M and V: a higher Sharpe than its benchmark in
both P1 and P2, a worst fall no deeper in each, and the bootstrap p ≤
0.025 (Bonferroni over the two).

**Reported:** each before costs; 1963–1999; the two half-and-half
(rebalanced monthly) against its own benchmark; "BIG HiPRIOR" of the 6
portfolios (the larger half of stocks, top 30% by prior return) and the
lowest-variance fifth of all stocks ("Lo 20"); the equal-weighted
versions; and momentum's worst months (2009 is known for a crash).

**If M or V passes:** buy survivorship-free stock-level data (Norgate
for prices; Sharadar if fundamentals follow) and pre-register a test on
real stocks: the largest ~500 by dollar volume each month, 20–50 held,
monthly rebalancing and real costs; fix `momentum_rotation`'s limits
before Kestrel trades it. If neither passes, stop here.

**Seen before:** Ken French's data, and cross-sectional stock picking,
have not been used here. `momentum_rotation` ranked a few crypto pairs
(Nov 2026) and the trend tests used 18 hand-picked stocks, both unlike
this.

**Found while running (Dec 13 2026):** the files run Jul 1926 (market),
Jul 1927 (momentum) and Jul 1963 (variance) to Oct 2026, with no missing
values in the columns used. The script's line for the half-and-half
blend is labelled "before costs" but has both cuts in it.

**Results (Dec 13 2026).** One run, nothing changed after.

**Both fail.** Neither beat the market and T-bills at its volatility
since 2016.

| Less costs | P1 (2000–2015) Sharpe | P1 worst fall | P2 (2016–Oct 2026) Sharpe | P2 worst fall | p | 1963–1999 Sharpe |
|---|---|---|---|---|---|---|
| **M**, large-cap momentum (judged) | 0.246 | −50.6% | 0.707 | −26.2% | 0.63 | **0.592** |
| its benchmark (1.09 and 1.16 of the market) | 0.246 | −53.7% | **0.814** | −28.5% | | 0.456 |
| **V**, large-cap low volatility (judged) | **0.431** | −33.4% | 0.663 | −17.0% | 0.39 | 0.401 |
| its benchmark (0.69 and 0.83 of the market) | 0.246 | −37.3% | **0.814** | −20.8% | | **0.456** |
| M and V half and half | **0.357** | −42.4% | 0.796 | −16.8% | 0.23 | **0.555** |
| the market itself | 0.246 | −50.3% | 0.814 | −24.8% | | 0.456 |

- **Momentum's edge in large stocks is gone since publication.** It
  beat the market at the same risk by a lot in 1963–1999 (Sharpe 0.592
  against 0.456), was level in 2000–2015 after costs (0.2462 against
  0.2462, a hair behind; 0.275 before costs) and behind since 2016 (0.707 against
  0.814, and 0.734 before costs). It crashed as known: Mar–Dec 2009 +35.5%
  against the market's +55.7%; its worst month was Nov 2000 (−19.6%
  against −10.2%).
- **Low volatility worked in 2000–2015 and not since.** It held well in
  the 2000–2002 and 2008 falls (Sharpe 0.431 against 0.246, the same as
  the 200-day rule's pattern) but lagged the 2016–2026 rally led by
  volatile large technology stocks (0.663 against 0.814). Before 2000 it
  was behind too.
- **The wider versions (reported only):** the lowest-variance fifth of
  all stocks, not just the largest, was ahead in both periods (0.473
  against 0.246 and 0.924 against 0.814; p = 0.028), and the
  equal-weighted large-cap low-variance portfolio in P1 (0.698 against
  0.246, p = 0.058). Neither was judged, and choosing one now would be
  picking the winner after the fact; a test of it would have to be
  pre-registered on other data (e.g. the stock-level data this plan
  would have bought). Momentum is behind since 2016 in every version.

As planned, stock-level data is not bought for these two, and the
cross-sectional screen stops here. Large-cap momentum and low volatility,
the strongest price-only stock-picking effects in the research, have not
beaten simply holding the market at the same risk in the last ten years.

### Trend-following on futures, from AQR's time-series momentum factor (planned and run Dec 13 2026)

A first, free screen of futures before any futures data is bought or
Kestrel is changed: does long-and-short trend-following across stock
index, bond, currency and commodity futures still pay, on its own and as
a slice beside the stock market? A script screen.

**References:** Moskowitz, Ooi and Pedersen, "Time Series Momentum"
(*J. Financial Economics* 2012): each future's own past-year return
predicts its next month's, in 58 markets, long and short. Hurst, Ooi and
Pedersen, "A Century of Evidence on Trend-Following Investing" (2017):
the same back to 1880, with its best years in stock market crises.

**Data:**
- AQR's "Time Series Momentum: Factors, Monthly" (downloaded Dec 13
  2026; Jan 1985 – May 2026): the monthly excess return over T-bills of
  the long/short 12-month time-series momentum factor across all
  markets (`TSMOM`), and by asset class (`TSMOM^EQ`, `^FI`, `^FX`,
  `^CM`). It is a research portfolio: no trading costs, no fees, and AQR
  rebuilds its whole history at each update.
- The market and T-bills: `Mkt-RF` plus `RF`, and `RF`, from Ken
  French's factors file (as in the last test).
- Reported only: the managed-futures ETFs DBMF (from May 2019), KMLM (Dec
  2020) and CTA (Mar 2022), from Schwab's daily closes with Yahoo's
  distributions, after their fees.

**The strategies, monthly:**
- **T (alone):** T-bills plus the factor, less 1.5% a year spread over
  the months: trading and rolling costs and the slippage of holding a few
  contracts, or about a managed-futures ETF's fee and costs (DBMF's fee
  is 0.85%).
- **B (a slice):** 80% the market and 20% T, rebalanced monthly.

**Periods:** **P1**, Jan 2000 – Dec 2015, and **P2**, Jan 2016 – May
2026 (the file's end); 1985–1999 reported. P2 is after the paper.

**Benchmark,** for each: the market and T-bills in the fixed mix with
its realized volatility in that period.

**Measures:** the return a year, Sharpe over T-bills (monthly, × √12),
worst fall (month-end), volatility, correlation with the market, and the
paired bootstrap of the Sharpe difference over P1 and P2 together
(6-month blocks, 2,000 resamples).

**Pass,** for each of T and B: a higher Sharpe than its benchmark in both
P1 and P2, a worst fall no deeper in each, and the bootstrap p ≤ 0.025
(Bonferroni over the two).

**Reported:** T before costs and at 3% a year; the four asset classes
alone; T's and the market's returns in the market's five worst
quarters since 2000; B at 10% and 30%; the three ETFs against T over the
same months and against the market at their volatility.

**If T or B passes:** step 2, buying Databento's CME daily bars (2010
on, with expired contracts) and pre-registering `trend_ensemble`, long
and short, on 15–20 liquid futures with micro contracts, in whole
contracts at a realistic account size, with Schwab's commissions and
rolls; and checking whether Schwab's trading API takes futures orders.
If neither passes, stop here.

**Seen before:** none of this data. Trend rules here have run long-only
on crypto, 13 ETFs and 18 stocks; the ETF results were ahead in 2003–2008
and behind after. The 200-day and volatility tests used the same
benchmark.

**Found while running (Dec 13 2026):** AQR's file ends in May 2026, so
P2 is Jan 2016 – May 2026 (125 months). The ETFs' Schwab bars needed a
fetch (DBMF, KMLM and CTA, stored); CTA's −11.7% on Mar 13 2023 is real
(no distribution that day, no reversal; the bond rally after Silicon
Valley Bank's failure, against its bond shorts).

**Results (Dec 13 2026).** One run, nothing changed after.

| | P1 (2000–2015) Sharpe | P1 worst fall | P2 (2016–May 2026) Sharpe | P2 worst fall | p | 1985–1999 Sharpe |
|---|---|---|---|---|---|---|
| **T**, trend-following alone, less 1.5% a year (judged) | **0.908** | −17.5% | 0.019 | −30.3% | 0.42 | **1.490** |
| its benchmark (0.84 and 0.81 of the market) | 0.246 | −43.8% | **0.846** | −20.2% | | 0.839 |
| **B**, 80% market and 20% T (judged) | **0.445** | −38.9% | **0.883** | −15.1% | **0.002** | **1.050** |
| its benchmark (0.78 and 0.77 of the market) | 0.246 | −41.4% | 0.846 | −19.3% | | 0.839 |
| the market itself | 0.246 | −50.3% | 0.846 | −24.8% | | |

**T fails; B passes.**
- **Trend-following alone stopped paying after 2015.** It made +13.5% a
  year in 2000–2015 after costs (+24% in 1985–1999) and +1.6% a year in
  2016–May 2026, about the T-bill rate; before costs +3.1%, at 3% a year
  of costs +0.1%. Every asset class went the same way (P2 Sharpe: stock
  indices −0.08, bonds 0.21, currencies −0.11, commodities −0.07). This
  is the published "lost decade" of managed futures, and the paper's
  results (2012) did not hold after it.
- **It still did its other job:** in each of the market's five worst
  quarters since 2000 it gained: 2008 Q4 +24.6% (market −22.2%), 2020
  Q1 +12.3% (−20.2%), 2022 Q2 +4.9% (−17.2%), 2002 Q3 +15.7%, 2001 Q3
  +14.3%. Its correlation with the market was −0.22 in P1 and −0.28 in
  P2.
- **So a slice of it helped beside the market,** in both periods: B's
  Sharpe 0.445 against 0.246 and 0.883 against 0.846, with shallower
  worst falls (−38.9% against −41.4%, −15.1% against −19.3%), p = 0.002.
  At 10% and 30% the same (P2 0.866 and 0.887 against 0.846; p = 0.001
  and 0.004). But since 2016 the lead is small, 0.04 in Sharpe, and it
  comes from the negative correlation of a strategy earning about
  T-bills, not from its return: B made 12.9% a year against the
  market's 15.3%, at 12.2% volatility against 15.9%.
- **Real funds after fees (reported):** DBMF, which aims to copy the
  managed-futures industry's positions, beat the factor over its 84 months
  (Sharpe 0.598 against 0.171, correlation 0.60) but trailed the market
  at the same risk (0.848). KMLM (0.200 against 0.735) and CTA (0.453
  against 0.655) trailed too. Held alone, none of the three beat the
  market at the same volatility.

As planned, a B pass goes to step 2: buying Databento's CME daily bars
and pre-registering `trend_ensemble` long and short on 15–20 liquid
futures, in whole micro contracts at a realistic account size, judged as
a slice beside the market; and checking whether Schwab's trading API
takes futures orders. The case for it is diversification in stock
market crises, not return: on its own, trend-following earned about
T-bills for ten years.

### A managed-futures ETF beside SPY: 80% SPY and 20% DBMF (planned and run Dec 13 2026)

The futures trend slice passed on AQR's factor, but trading futures
needs a slice of tens of thousands of dollars (micro contracts of $6,000
to $52,000 each), against an account of about $800. A managed-futures
ETF holds the futures for you and trades in whole shares in a cash
account, which Kestrel can do now. Does the same 20% slice work with a
real fund, after its fees? A script screen.

**Data:** Schwab daily closes (weekdays) and Yahoo's distributions for
SPY and DBMF (iMGP DBi Managed Futures Strategy ETF, from May 8 2019; it
copies the managed-futures industry's positions from their returns);
T-bills (FRED `DTB3`), as in the earlier tests. KMLM (from Dec 2 2020)
and SPYM (an S&P 500 ETF at about a tenth of SPY's price) are reported
only.

**The strategy:** 80% SPY and 20% DBMF, bought at the close of Jun 3
2019 and rebalanced to 80/20 at each month's last close; between, the
two drift. Trades cost 2 bps of the amount traded (no commission at
Schwab).

**Periods:** **H1**, Jun 2019 – Dec 2022, and **H2**, Jan 2023 – Nov 30
2026; and the whole of it. About 7.5 years in all: a short test.

**Benchmark:** SPY and T-bills in the fixed mix with the portfolio's
realized volatility in each period, rebalanced daily (as in the 200-day
tests).

**Measures:** the return a year, Sharpe over T-bills (daily, 252 days),
worst fall, volatility; DBMF's correlation with SPY; the paired 20-day
block bootstrap of the Sharpe difference over the whole period (2,000
resamples).

**Pass:** a higher Sharpe than the benchmark in both H1 and H2, a worst
fall no deeper in each, and the bootstrap p ≤ 0.05 over the whole.

**Reported:** 90/10 and 70/30; KMLM in DBMF's place, from Jan 2021;
DBMF alone against SPY and T-bills at its volatility; the AQR factor
slice from the last test over the same months (to May 2026); and the
plan as an $800 account would hold it: whole shares of SPYM and DBMF,
cash left over earning nothing, rebalanced monthly only when a whole
share can move.

**If it passes:** a paper run of 80/20 SPYM and DBMF in Kestrel, which
needs monthly rebalancing between two ETFs (`momentum_rotation` holds
the top-ranked symbols, not fixed weights), so a small fixed-weight
strategy first. If it fails: no managed-futures slice at this account
size.

**Seen before:** the last test showed DBMF alone, monthly, Jun 2019 –
May 2026 (Sharpe 0.598, behind SPY and T-bills at its volatility at
0.848), and its correlation with the AQR factor (0.60). The 80/20 blend
with SPY has not been run.

**Found while running (Dec 13 2026):** no missing bars or suspect moves
in the four funds (SPY's and SPYM's daily moves over 8% are Mar 2020 and
Apr 9 2025). The reported $800 account crashed on a leftover name in the
script; fixed and rerun, with every judged and reported line before it
unchanged.

**Results (Dec 13 2026).** One run, nothing changed after.

| | H1 (Jun 2019 – 2022) Sharpe | H1 worst fall | H2 (2023 – Nov 2026) Sharpe | H2 worst fall | Whole Sharpe | p |
|---|---|---|---|---|---|---|
| **80% SPY, 20% DBMF** (judged) | **0.652** | −28.5% | 0.931 | −16.5% | **0.759** | 0.14 |
| its benchmark (0.81 and 0.85 of SPY) | 0.546 | −28.1% | **0.952** | −16.1% | 0.700 | |
| 70/30 | **0.717** | −25.9% | 0.904 | −15.3% | **0.787** | 0.15 |
| 90/10 | **0.595** | −31.1% | 0.945 | −17.6% | **0.729** | 0.12 |
| DBMF alone | **0.846** | −11.8% | 0.218 | −15.6% | 0.546 | 0.63 |
| SPY held | 0.546 | | 0.952 | | 0.700 (+15.7% a year) | |

**Fails:** ahead in 2019–2022 (on 2022, when DBMF made money as stocks
and bonds fell), behind in 2023–2026 (0.931 against 0.952), with worst
falls a few tenths of a point deeper than the benchmark's in both halves
and p = 0.14 over the whole. 70/30 and 90/10 are the same shape.
- **DBMF did its job in 2022 and little since:** Sharpe 0.846 alone in
  2019–2022, 0.218 in 2023–2026 (+6.5% a year against SPY's ~18%). Its
  daily correlation with SPY was +0.18, not negative: less of a hedge
  than AQR's factor (−0.28 monthly since 2016).
- **The fund tracked the idea well:** over the same months (Jul 2019 –
  May 2026, monthly), the 80/20 with DBMF had a Sharpe of 0.951 against
  0.873 with AQR's factor less 1.5%. The fund is not the problem; the
  last four years are.
- **KMLM in its place** (from Jan 2021, which includes 2022): 0.689
  against 0.643, and DBMF over the same days 0.720; the same 2022 story.
- **An $800 account in whole shares** of SPYM and DBMF would have done
  about as well as the ideal mix (Sharpe 0.750 against 0.759; cash about
  3% of the account), ending at about $2,180 from $800: whole shares are
  not the obstacle at this size.

No paper run. As with AQR's factor since 2016, a managed-futures slice
helped in the one bad year for stocks and bonds together (2022) and cost
a little in the rest; at seven and a half years, that is one crisis, too
few to judge it a hedge worth its cost. The AQR result (1985–2026, many
crises) remains the evidence for the idea; this short test neither
confirms nor rules it out for an account this size.

### Three crypto tests: a rebalanced mix, interest on cash, and weekly reversal (planned and run Dec 13 2026)

Three crypto tests, run in this order. Each is a script screen on the
data of [Trend ensemble on a coin list chosen each
quarter](#trend-ensemble-on-a-coin-list-chosen-each-quarter-planned-dec-12-2026-run-dec-13):
Kraken's daily bars of USD pairs (the OHLCVT archive, to Sep 30 2026),
with the bars flagged bad left out, and that test's quarterly lists.

**Common to all three:**
- **Fills** at the next day's open after a signal at the close; **costs**
  10 bps a side (5 fee, 5 slippage), and 35 bps (30 and 5) reported.
- **Periods:** **A**, 2016–2017 (Test 1; ETH trades on Kraken from Aug
  2015), **B**, 2018–2021, **C**, Jan 1 2022 – Sep 30 2026.
- **Sharpe** from daily returns × √365, with cash earning nothing unless
  a test says otherwise, as in the earlier crypto tests.
- **BTC and cash at the same volatility:** BTC/USD scaled to the
  strategy's realized volatility in the period, rebalanced daily.
- **Bootstrap:** paired, 20-day blocks, 2,000 resamples, seed 20261213,
  over the periods' daily returns stacked; p is the share of resamples in
  which the strategy's Sharpe is not above the benchmark's.

#### Test 1: a fixed BTC, ETH and cash mix, rebalanced when it drifts

Every crypto timing rule has been judged against BTC and cash. A plain
mix of BTC, ETH and cash with no timing has not been tested; if it does
as well, it is the simpler thing to hold, and the bar a timing rule has
to clear.

- **The mix:** 30% BTC/USD, 20% ETH/USD, 50% cash, bought at the first
  open of each period. At each close, if any of the three weights is
  more than 5 points from its target, all three are traded back to target
  at the next open.
- **Pass:** a higher Sharpe than BTC and cash at the same volatility in
  each of A, B and C at 10 bps; a worst fall no deeper in each; and p ≤
  0.05.
- **Reported:** 35 bps; rebalanced at each month's last close instead;
  never rebalanced; 50% BTC and 50% cash on the same 5-point rule; and
  `trend_ensemble` on the quarter's list (the earlier test's run), each
  beside BTC and cash at its own volatility.
- **Expected:** ETH's rise carries A; ETH has trailed BTC since 2022, so
  C may fail.

#### Test 2: `trend_ensemble` with its cash earning interest

`trend_ensemble` keeps most of the account in cash (it ran at 5–8%
volatility in the quarterly-list test), and that cash has earned
nothing. Exchanges have paid interest on USD stablecoins (Kraken's USDC
rewards, for one); whether Kraken pays it to US clients today is
checked before any live use, not here.

- **The rate:** the 3-month T-bill rate (FRED `DTB3`, the last value on
  or before each day) less 1 point, not below 0, paid daily on the
  account's cash at the rate ÷ 365.
- **The strategy:** the quarterly-list test's run as it was (the chosen
  top 11, 10 bps), with this interest on its cash.
- **Judged in C only,** when such interest was on offer to US clients;
  A and B reported.
- **Benchmark:** BTC and cash at the same volatility, with its cash
  earning the same rate.
- **Pass:** a higher Sharpe than that benchmark in C at 10 bps, at 35
  bps, and at 10 bps without SOL (the next-ranked coin in its place), the
  three conditions the ensemble faced before, which it failed without
  SOL (0.459 against 0.486).
- **Reported:** the return a year with and without the interest; the
  average share of the account in cash; Sharpe over the rate itself, for
  both.
- **Expected:** the interest adds a few points a year, but the benchmark
  holds even more cash at the same volatility, so it gains as much or
  more; the verdict is not expected to change.

#### Test 3: short-term reversal: buy last week's three worst coins

`momentum_rotation` bought the recent winners and failed. Studies of
crypto disagree on whether the week's losers bounce back. This buys
them.

- **The rule:** at each Sunday close (UTC), rank the quarter's 11 coins
  that have closes on that day and 7 days before by their 7-day return.
  Hold the 3 worst, a third each of 95% of equity, from the next open to
  the next Sunday's ranking; each week the holdings are traded back to
  equal thirds, trading only the differences.
- **Universe:** the quarterly lists of the earlier test, so no coin is
  chosen knowing its future. A is left out: the lists hold 1 to 8 coins
  before 2018.
- **Benchmarks (judged):** the quarter's 11 coins held in equal parts,
  traded back to equal weights at the same weekly times with the same
  costs, scaled to the strategy's volatility; and BTC and cash at the
  same volatility.
- **Pass:** a higher Sharpe than both benchmarks in each of B and C at
  10 bps; a worst fall no deeper than the equal-11's in each; and p ≤
  0.05 against the equal-11.
- **Reported:** 35 bps; the 3 best coins instead (weekly momentum); the
  share of weeks the worst 3 beat the 11; the profit by coin.
- **Expected:** weekly turnover is high, and reversal in crypto, where
  found, is mostly over a day or two; a fail is more likely than a pass.

**Found while running (Dec 13 2026):** the 50% BTC and 50% cash mix on
the 5-point rule lands on BTC and cash at the same volatility, as it
should (Sharpe 2.737, 0.801 and 0.483 against 2.701, 0.792 and 0.486), a
check on the mix's simulation. In Test 3 the three coins carry 83–100%
volatility, so the benchmarks are scaled up to match (1.1–1.2× the 11,
1.3–1.6× BTC, borrowed); Sharpe is unchanged by the scale.

**Results (Dec 13 2026).** One run of each, nothing changed after.
Sharpe, and in brackets the return a year and worst fall.

**Test 1 fails:** ahead of BTC and cash in A and B, but with deeper
falls in both, and behind in C.

| Period | 30/20/50, 5-point rule | BTC and cash, same volatility | Monthly | Never rebalanced | `trend_ensemble`, chosen list |
|---|---|---|---|---|---|
| A, 2016–2017 | **3.914** (+325%, −23.2%) | 2.701 (+165%, −19.4%) | 3.654 | 2.937 | 2.921 (2015–2017) |
| B, 2018–2021 | **0.923** (+34.5%, −58.5%) | 0.792 (+27.4%, −55.8%) | 0.898 | 0.762 | 1.140 |
| C, 2022 – Sep 2026 | 0.378 (+6.9%, −40.1%) | **0.486** (+10.1%, −43.2%) | 0.396 | 0.258 | 0.653 |

- p = 0.040 over the three, but the falls and C fail it. 35 bps changes
  the Sharpe by 0.013 or less: it trades rarely.
- **ETH is the whole story:** it carried A, added a little in B, and has
  trailed BTC since 2022, so the mix is behind BTC alone in C.
  Rebalancing helps against never rebalancing in B and C (0.923 against
  0.762, 0.378 against 0.258); the 5-point rule and monthly are about
  level.
- **`trend_ensemble` has the higher Sharpe in B and C** (1.140 and 0.653
  against 0.923 and 0.378), at a fifth to a quarter of the volatility. The mix is not
  a better thing to hold, and as a bar for timing rules, BTC and cash
  remains the harder one in C.

**Test 2 fails,** on the same condition as before: without SOL, the
ensemble with interest is behind BTC and cash whose cash earns the same
(0.870 against 0.880).

| C, 2022 – Sep 2026 | Ensemble with interest | Without interest | BTC and cash, cash earning the rate | Over the rate: ensemble, benchmark |
|---|---|---|---|---|
| 10 bps | **1.049** (+7.2%, −6.6%) | 0.653 (+4.3%) | 0.865 (+5.9%, −11.8%) | 0.611, 0.427 |
| 35 bps | **0.883** (+6.0%, −8.0%) | 0.487 (+3.2%) | 0.865 (+5.9%, −11.8%) | 0.444, 0.427 |
| 10 bps without SOL | 0.870 (+5.7%, −6.7%) | 0.459 (+2.9%) | **0.880** (+5.8%, −11.4%) | 0.417, 0.427 |

- **The interest is real money:** +2.9 points a year in C (+4.3% to
  +7.2%), with 92% of the account in cash on average (96% in A, 93% in
  B; +0.0 and +0.6 points there, when T-bills paid little).
- **It is not an edge:** BTC and cash at the same volatility holds about
  87% cash and gains +2.7 points. The ensemble's lead over the rate is
  what it was (0.611 against 0.427 at 10 bps), small at 35 bps and gone
  without SOL.
- If the ensemble is funded, its cash should earn interest. That is a
  question about the account, not the strategy, and needs checking that
  Kraken or Binance.US pays it to US clients.

**Test 3 fails:** the week's worst three are behind the 11 held equally
and BTC and cash in both periods, p = 0.92.

| Period | Worst 3 | The 11 equally, same volatility | BTC and cash, same volatility | Best 3 (reported) |
|---|---|---|---|---|
| B, 2018–2021 | 0.500 (−0.5%, −91.0%) | 0.623 (+11.5%, −91.4%) | **0.792** (+31.8%, −89.8%) | 0.425 |
| C, 2022 – Sep 2026 | −0.082 (−34.1%, −94.2%) | 0.137 (−20.9%, −84.3%) | **0.486** (+6.0%, −86.8%) | 0.364 |

- **No bounce:** the worst three beat the 11 the next week in 48% and
  46% of weeks. At 35 bps it is worse (0.318 and −0.307).
- **It buys collapses:** in C, LUNA (−19,029 USD on 100,000), LINK
  (−13,006) and AVAX (−12,231) lost most; PEPE (+5,572) made most.
- **Weekly momentum,** the best three, is behind the 11 in B (0.425
  against 0.623) and ahead in C (0.364 against 0.137), but behind BTC and
  cash in both, as `momentum_rotation` was. Neither end of the week's
  ranking is worth trading; BTC held at the same risk beat both.

### Funding rates as a filter on `trend_ensemble` (planned and run Dec 13 2026)

A perpetual future pays a funding rate between longs and shorts, set so
its price stays near spot; when buyers crowd in with leverage, funding
runs high, and crowded rallies are said to end in sharp falls. The
ensemble buys rallies. Does it do better if it steps aside from a coin
while that coin's funding is unusually high? A script screen, on spot;
no perpetual is traded.

**Data:**
- **Prices and lists:** as in [Three crypto
  tests](#three-crypto-tests-a-rebalanced-mix-interest-on-cash-and-weekly-reversal-planned-and-run-dec-13-2026):
  Kraken's daily bars to Sep 30 2026, the bars flagged bad left out, and
  the quarterly top-11 lists.
- **Funding:** Binance's public archive of its USDT-margined perpetuals
  (`data.binance.vision`, monthly files of every funding payment, mostly
  each 8 hours), for each of the 41 coins on the lists from Apr 2020
  (BTC as BTCUSDT, DOGE as DOGEUSDT; coins Binance lists in thousands,
  such as PEPE, under their `1000` names). A downloaded file: read with
  the untrusted-file handling. A coin with no Binance perpetual is never
  filtered, and the share of held coin-days with funding is reported.

**The signal:** at each daily close (00:00 UTC), a coin's average
funding rate over the 7 days before it (payments stamped before the
close). It is **high** when above the 90th percentile of the same
7-day average at the coin's daily closes over the 365 days before; a coin
needs 180 such values before it can be high.

**The strategy:** `trend_ensemble` on the quarter's list, as in the
quarterly-list test (the defaults, 11 slots, `0.95 / 11` each), with one
change: while a coin's funding is high, its target weight is 0, so a
holding is sold at the next open and no buy is made; when funding falls
back, the models' count sets the weight again, as usual.

**Periods:** **B'**, Apr 1 2020 – Dec 31 2021 (the archive's BTC history
begins Sep 2019; the first six months build the percentile), and **C**,
Jan 1 2022 – Sep 30 2026. Bars before each period are warm-up. 10 bps a
side, and 35 bps reported.

**Benchmark (judged):** the same ensemble without the filter, on the same
list and costs. BTC and cash at the filtered strategy's volatility is
reported.

**Pass:** a higher Sharpe than the unfiltered ensemble in each of B' and C
at 10 bps; a worst fall no deeper in each; and p ≤ 0.05 by the paired
bootstrap (20-day blocks, 2,000 resamples, seed 20261213) over B' and C
stacked. A pass would mean a funding feed is worth adding to Kestrel; the
live feed would come from Kraken Futures, and would first be checked
against Binance's.

**Reported:**
- **The idea itself:** over every coin-day with funding in B' and C, the
  coin's next 7-day return less the quarter's 11 held equally, for days
  when its funding is high against all other days; the t from the
  non-overlapping Sundays only.
- **A milder rule:** while funding is high, no buys, but holdings are
  kept.
- **An absolute line:** high when the 7-day average is above 0.03% per
  8 hours (about 33% a year) instead of the percentile.
- **How often** each coin is high, and the trades it changed.
- **Kraken against Binance:** for BTC, ETH and SOL, the correlation of
  the daily average funding (Kraken's hourly rates on its `PF_` linear
  perpetuals, scaled to 8 hours) over the year both cover (Dec 10 2025 –
  Sep 30 2026), and the share of days the 90th-percentile rule would
  agree, judged on Binance's history for both.

**Expected:** high funding mostly comes during strong rallies, which is
when the ensemble earns its money; stepping aside may cut more gains than
falls. A fail is more likely than a pass.

**Seen before:** the ensemble's results on these lists. No funding data
has been looked at, beyond two files fetched to check access (Binance's
BTCUSDT for Jan 2020, and Kraken's BTC history list).

**Found while running (Dec 13 2026):**
- **The archive's monthly files begin Jan 2020,** not Sep 2019, for
  BTCUSDT and ETHUSDT (most others later: SOL Sep 2020, LUNA Jan 2021).
  With 180 days needed for the percentile, the filter can act only from
  about Jul 2020; B' keeps its plan's start, and in it 82% of the coin-days
  the unfiltered ensemble held had a signal (99% in C).
- **Funding intervals:** most payments are each 8 hours, but some coins
  moved to 4, 2 or 1 hours; each payment is scaled to 8 hours before
  averaging, so a change of interval does not move the percentile. A 7-day
  average needs 10 payments.
- **Kraken's** `relativeFundingRate` on `PF_` perpetuals is hourly, and is
  multiplied by 8.

**Results (Dec 13 2026).** One run, nothing changed after. Sharpe, and in
brackets the return a year and worst fall:

| Period | Filtered, 10 bps | Unfiltered, 10 bps | Filtered, 35 bps | Unfiltered, 35 bps | No buys while high | Absolute 0.03% line | BTC and cash at the filtered volatility |
|---|---|---|---|---|---|---|---|
| B', Apr 2020 – 2021 | 1.527 (+12.3%, −6.0%) | **1.742** (+18.5%, −6.0%) | 1.395 | 1.657 | 1.721 | 1.718 | 1.891 |
| C, 2022 – Sep 2026 | **0.712** (+3.6%, −8.7%) | 0.653 (+4.3%, −10.5%) | 0.477 | 0.487 | 0.712 | 0.778 | 0.486 |

**Fails:** behind the unfiltered ensemble in B' (1.527 against 1.742),
ahead in C at 10 bps (0.712 against 0.653) but not at 35 bps, and p =
0.58. Falls are no deeper in either period.
- **The idea finds little:** a coin's next week, less the quarter's 11,
  was −0.99% after high funding and +0.08% otherwise in B', but on the
  non-overlapping Sundays the gap is not significant (t = −0.26, 100
  high); in C, −0.30% against −0.05%, t = 0.17.
- **It mostly trims the size:** coins were high on 10–13% of days, mostly
  while their models were long (757 coin-days blocked in B', 1,743 in C).
  The filter gave up gains in the 2020–2021 rally (XRP −1,799 USD, ADA
  −1,685, BTC −1,541 against the unfiltered run), and in C it lowered
  volatility (5.2% against 6.9%) more than return; its gain in C is the
  shallower fall (−8.7% against −10.5%), with SOL its largest cost
  (−2,929). Without SOL, C is 0.516 against 0.459.
- **The variants agree:** keeping holdings while high is near the
  unfiltered run in B' (1.721) and level with the filter in C (0.712); the
  absolute line, blocking more in 2020–2021 and less since, is
  ahead in C (0.778) and behind in B' (1.718).
- **Kraken against Binance** (Dec 2025 – Sep 2026): daily funding
  correlates 0.58–0.63 for BTC, ETH and SOL, and the rule agrees on 87–94%
  of days, but Kraken's rates read high more often (ETH 53 days against
  15). A live filter on Kraken's feed would not be the one tested.

No funding feed is added to Kestrel. Of the crypto ideas listed with
the [three crypto
tests](#three-crypto-tests-a-rebalanced-mix-interest-on-cash-and-weekly-reversal-planned-and-run-dec-13-2026),
only hour-of-day and day-of-week patterns are untested.

### Reproducing a posted BTC Donchian breakout (planned and run Dec 14 2026)

A post shared by the user (Dec 14 2026) reports a BTC Donchian breakout
in Python, Jan 2020 – Jun 15 2026, from $10,000:
- **100% equity:** $63,705 (+537.05%), CAGR 33.22%, worst fall −29.05%.
- **ATR 2% risk:** $62,277 (+522.77%), CAGR 32.76%, worst fall −25.88%.
- **BTC held:** about $92,952 (+829.52%). On Kraken's daily bars BTC
  went from 7,168.3 (Jan 1 2020 open) to 66,284.3 (Jun 15 close),
  +824.7%, so the data agree.

Its rules as posted: a 20-period Donchian entry and 10-period exit, a
200 EMA trend filter, Wilder ATR sizing, an 8% trailing stop and a 15%
equity circuit breaker. The post does not give the bar size, fills,
costs, the ATR period or stop multiple, or what the breaker does. Each
gap is filled below with the most common reading, and the readings most
likely to matter are reported beside it. A script screen.

**Data:** Kraken BTC/USD daily bars from the database (Oct 2013 – Dec
2026; no bars flagged bad in 2019–2026). Earlier bars warm up the EMA and
channels.

**The base rules (judged):**
- **Daily bars,** UTC. Long only; cash earns nothing.
- **Entry:** at the close, if the close is above the highest high of the
  20 bars before it and above the 200-day EMA of closes (seeded with the
  first close), buy at the next open.
- **Exit,** whichever comes first, checked at each close and sold at the
  next open: the close is below the lowest low of the 10 bars before it;
  or the close is more than 8% below the highest close since entry. The
  EMA is not an exit.
- **100% equity:** each entry spends all the cash.
- **ATR 2% risk:** units = 2% of equity ÷ (2 × ATR), ATR Wilder's of 14
  bars at the signal close; at most all the cash.
- **Circuit breaker:** if equity at a close is 15% or more below its
  highest close so far, any position is sold at the next open and no entry
  is taken for 20 bars; then the high mark resets to that day's equity.
- **Costs:** 10 bps a side (5 fee, 5 slippage).
- **Start:** $10,000 in cash at the Jan 1 2020 open; the first entry is
  the first signal at or after the Jan 1 close. Ends at the Jun 15 2026
  close, a holding valued at that close.

**Reproduces** if the base 100% version's CAGR is within 5 points of
33.22% and its worst fall within 5 points of −29.05%, and the same for
the ATR version (32.76%, −25.88%).

**Edge (judged):** Sharpe (daily returns × √365) against BTC and cash at
the same volatility, rebalanced daily, in **H1** Jan 2020 – Dec 2022 and
**H2** Jan 2023 – Jun 15 2026, for each version. **Passes** if it is
ahead in both halves with a worst fall no deeper in each, and p ≤ 0.05
over the whole (paired bootstrap, 20-day blocks, 2,000 resamples, seed
20261213). Two versions are judged, so each needs p ≤ 0.025.

**Reported, not judged:**
- 0 and 35 bps a side.
- Entry at the 20-day high during the bar (a stop order; filled at the
  open if it gaps above), and the trailing stop during the bar at 8%
  below the highest high (filled at the open if it gaps below).
- No circuit breaker; a 60-bar pause instead of 20.
- The EMA as an exit too.
- ATR sizing at 1 × ATR, and at the 8% stop (2% ÷ 8% = 25% of equity).
- The trade count, share won, average trade, and time in the market.
- Before the post's window, Jan 2016 – Dec 2019, and after it, Jun 16 –
  Dec 8 2026, against BTC and cash at the same volatility.

**Seen before:** the 20/10 Turtle with a 2 ATR stop on Kraken BTC
2016–2026 ([Turtle breakout screen](#turtle-breakout-screen); likely edge,
t = 2.33), paper-trading as run 61. This version's 200 EMA filter, 8%
stop and breaker have not been run.

**Found while running (Dec 14 2026):** H1 and H2 are cut from one run
over the whole window, so H2 starts with H1's position and equity. The
breaker never trips on the ATR version (its worst fall is under 15%).

**Results (Dec 14 2026).** One run, nothing changed after. From $10,000,
Jan 1 2020 – Jun 15 2026, 10 bps a side:

| | Final | CAGR | Worst fall | Sharpe | Trades, won | In the market |
|---|---|---|---|---|---|---|
| Post, 100% equity | $63,705 | 33.22% | −29.05% | | | |
| **Here, 100% equity** | $50,539 | 28.54% | −44.13% | 0.997 | 31, 42% | 28% of days |
| Post, ATR 2% risk | $62,277 | 32.76% | −25.88% | | | |
| **Here, ATR 2% risk** | $18,036 | 9.57% | −11.77% | 0.987 | 33, 42% | 32% |
| BTC and cash at the 100% version's volatility (0.48 BTC) | | | −47.4% | 0.875 | | |

**Does not reproduce:** the 100% version's CAGR is within 5 points
(28.54% against 33.22%) but its worst fall is 15 points deeper (−44.13%
against −29.05%). The ATR version makes a third of the post's return at
under half its fall: with 2% at risk over 2 ATR, it holds about a fifth
to a third of the account. No reported reading comes close to the post's
ATR result; it must have held nearly the whole account, as noted on
reading the post.

**No edge (fails):**

| Half | 100% equity | BTC and cash, same volatility | ATR 2% | BTC and cash, same volatility |
|---|---|---|---|---|
| H1, 2020–2022 | **1.019** (−38.6%) | 0.757 (−43.7%) | **1.253** (−8.4%) | 0.757 (−15.7%) |
| H2, 2023 – Jun 2026 | 0.983 (−24.8%) | **1.083** (−32.3%) | 0.740 (−10.3%) | **1.083** (−12.3%) |

Both are ahead in 2020–2022, when stepping aside from the 2022 fall paid,
and behind since; p = 0.37 and 0.38 over the whole. Falls are shallower
than the benchmark's in each half.

**Reported:**
- **Fills matter most:** entering at the 20-day high and stopping at 8%
  below the high during the bar (59 trades, 37% won) makes $23,708 and a
  Sharpe of 0.634, against 0.997 at the next open. A daily 8% stop is
  inside BTC's daily range, so stops during the bar cut many trades that
  the close would have kept.
- **Costs** move little (31 trades): 0.998 at 0 bps, 0.926 at 35.
- **The breaker** barely matters on the 100% version (0.961 without it);
  a 60-bar pause cuts the worst fall to −31.6% but also the return
  (CAGR 22.8%, Sharpe 0.881). The EMA as an exit too: 0.959. 1 ATR: CAGR
  14.5%, fall −25.5%, Sharpe 0.874; sized at the 8% stop (25%): 0.941.
- **Before the window,** 2016–2019: Sharpe 1.980 (100%) and 1.888 (ATR)
  against 1.302 for BTC and cash, falls of −26.4% and −8.3% against
  −54.1% and −21.7%. **After it,** Jun 16 – Dec 8 2026: −2.7% and −0.7%,
  2 trades, while BTC and cash at the same volatility fell (Sharpe
  −1.191).

The breakout itself behaves as the earlier [Turtle breakout
screen](#turtle-breakout-screen) found on BTC: strong before 2020, ahead
through the 2022 fall, behind BTC and cash since 2023. The post's
numbers depend on settings it does not give; its comparison with BTC
held at full size, rather than at the same risk, makes the drawdown
look like an edge.

### The posted BTC Donchian breakout on 4-hour bars (planned and run Dec 14 2026)

A follow-up post by the same author says the strategy ran on BTC/USD
4-hour bars with 0.1% slippage; the [daily
reproduction](#reproducing-a-posted-btc-donchian-breakout-planned-and-run-dec-14-2026)
assumed daily bars. It also calls V1's entries "multi-concept SMC" and
describes a V2 ("a simpler trend-following rule", worst fall about 45%,
about 60% with shorts) without its rules, so only the first post's rules
can be tested. This reruns them on 4-hour bars. A script screen.

**Data:** Kraken BTC/USD 1-hour bars from the database (Oct 2013 – Sep 30
2026; no bars flagged in 2015–2026), grouped into 4-hour bars starting at
00:00, 04:00, … 20:00 UTC: the first hour's open, the highest high, the
lowest low, the last hour's close. Kraken's archive has no bar for an
hour with no trades; a 4-hour bar is built from the hours it has, and a
4-hour span with none is skipped.

**The rules:** those of the daily reproduction, with every count in
4-hour bars: entry when the close is above the highest high of the 20
bars before it and above the 200-bar EMA of closes; exit when the close is
below the lowest low of the 10 bars before it or more than 8% below the
highest close since entry; Wilder ATR of 14 bars; the breaker's pause 20
bars. Fills at the next bar's open. 100% equity, and ATR 2% risk over 2
ATR, at most all the cash. 10 bps a side (the post's 0.1% slippage).
$10,000 at the Jan 1 2020 00:00 open, to the Jun 15 2026 20:00 close.

**Measures:** equity at each day's last 4-hour close (00:00 UTC), so
Sharpe (daily returns × √365), the worst fall at daily closes and the
benchmark are as in the daily test. The worst fall at 4-hour closes is
reported.

**Reproduces, and edge:** the same tests as the daily reproduction: the
CAGR within 5 points of 33.22% and 32.76% and the worst fall within 5
points of −29.05% and −25.88%; against BTC and cash at the same
volatility in H1 (2020–2022) and H2 (2023 – Jun 15 2026), ahead in both
with a worst fall no deeper in each, and p ≤ 0.025 for each version.

**Reported:** 0 and 35 bps; entry and stop during the bar; no breaker,
and a 120-bar (20-day) pause; the EMA as an exit; 1 ATR; trades, share
won, average trade and time in the market; 2016–2019, and Jun 16 – Sep
30 2026 (the hourly data's end).

**Expected:** a 4-hour ATR is about 1% of BTC's price, so 2% risk over
2 ATR asks for about all the cash: the ATR version should land near the
100% version, as the post's two did. The faster channel means more
trades, so costs and fills matter more than on daily bars.

**Found while running (Dec 14 2026):** 131 of the 4-hour bars since 2016
are built from fewer than 4 hours, and 9 spans have none (all before
2019); the daily closes of the 4-hour bars match the daily bars (Jun 15
2026: 66,284.3).

**Results (Dec 14 2026).** One run, nothing changed after. From $10,000,
Jan 1 2020 – Jun 15 2026, 10 bps a side:

| | Final | CAGR | Worst fall (daily; 4-hour) | Sharpe | Trades, won, average |
|---|---|---|---|---|---|
| Post, 100% equity | $63,705 | 33.22% | −29.05% | | |
| **Here, 100% equity** | $75,588 | 36.81% | −32.00%; −33.01% | 1.113 | 148, 41%, +1.68% |
| Post, ATR 2% risk | $62,277 | 32.76% | −25.88% | | |
| **Here, ATR 2% risk** | $51,428 | 28.89% | −23.36%; −23.54% | 1.219 | 147, 42%, +1.73% |
| BTC and cash at the 100% version's volatility (0.54 BTC) | | | −51.6% | 0.875 | |

**Reproduces:** both versions are within 5 points of the post's CAGR and
worst fall, so the post's rules were on 4-hour bars, read much as here.
As expected, the ATR version holds most of the account (a 4-hour ATR is
about 1% of the price).

**Edge: fails, on p alone.**

| Half | 100% equity | BTC and cash, same volatility | ATR 2% | BTC and cash, same volatility |
|---|---|---|---|---|
| H1, 2020–2022 | **1.150** (−31.1%) | 0.757 (−50.3%) | **1.150** (−14.2%) | 0.757 (−31.9%) |
| H2, 2023 – Jun 2026 | **1.104** (−32.0%) | 1.083 (−32.6%) | **1.276** (−23.4%) | 1.083 (−28.9%) |

Ahead in both halves with shallower falls in each, unlike the daily
version, but p = 0.253 and 0.164 over the whole against the 0.025
needed. In H2 the 100% version is only level (1.104 against 1.083).

**Reported:**
- **Costs decide it:** 148 trades in 6.5 years, about 23 a year. At 0
  bps the Sharpe is 1.302 (100%) and 1.363 (ATR); at 35 bps, Kraken's
  retail taker fee, 0.709 and 0.781, behind BTC and cash (0.875). At
  Binance.US's 2 bps fee and 5 of slippage it would sit near the 10 bps
  result.
- **Fills during the bar** cut it to 0.783 and 0.907 (182 trades), as on
  daily bars.
- **The breaker** barely matters (1.134 without it); a 120-bar pause
  does better here (1.248), the opposite of the daily test, so neither
  reading is a reason to keep it. EMA exit 1.081; 1 ATR 1.133; sized at
  the 8% stop (25%) 1.105 with a −8.9% fall.
- **Before the window,** 2016–2019: Sharpe 2.071 (100%) and 2.262 (ATR)
  against 1.302, falls −22.1% and −15.4% against −58.5% and −42.1%, 86
  trades. **After it,** Jun 16 – Sep 30 2026: +4.6% and +7.3% while BTC
  and cash at the same volatility did better (Sharpe 2.349); 9 trades.
- **Against the daily version** (Sharpe 0.997 and 0.987): the 4-hour
  version is ahead in both halves where the daily one fell behind in H2,
  at five times the trades.

The post's V1 numbers stand up on its own rules and are ahead of BTC and
cash at the same risk in each period from 2016 to Jun 2026, but not by
enough to rule out luck over 2020–2026, and only at low costs. It is the
closest any BTC breakout has come here; unlike the 10-day breakout and
the Turtle, it has not been tested on other coins.

### The posted Donchian breakout on 4-hour bars, on a coin list chosen each quarter (planned and run Dec 14 2026)

The [4-hour
reproduction](#the-posted-btc-donchian-breakout-on-4-hour-bars-planned-and-run-dec-14-2026)
was ahead of BTC and cash at the same volatility in both halves of
2020–2026, and in 2016–2019, but not significantly, and on BTC alone.
The rules were the post's, but 2016–2019 was seen only after they were
chosen. Do the same rules work on the other coins a live run would have
traded? The list is chosen by rule each quarter, so collapsed coins
count. A script screen.

**Data:**
- **Lists:** the quarterly top 11 of [Trend ensemble on a coin list
  chosen each
  quarter](#trend-ensemble-on-a-coin-list-chosen-each-quarter-planned-dec-12-2026-run-dec-13)
  (Kraken USD pairs by median daily dollar volume over the 90 days
  before each quarter, stablecoins and wrapped coins excluded): 43 coins,
  BTC included, from Jan 2016.
- **Bars:** Kraken's hourly bars, grouped into 4-hour bars as in the
  reproduction. 15 pairs are stored; the others' `_60.csv` files are
  imported from the archive in `kraken_data/` with the daily import's
  checks (seven fields, whole-hour timestamps, plain decimals; read with
  `python3 -I`), then `scripts/scan_bad_bars.sh`, with flags by the rules
  of `scripts/bar_flags.sql`, before any run. Bars flagged bad are left
  out.

**The strategy:** the post's rules on each coin's own 4-hour bars, as in
the reproduction (entry above the 20-bar high and the 200-bar EMA; exit
below the 10-bar low or 8% under the highest close since entry; fills at
the next 4-hour open), in 11 slots: an entry spends 1/11 of the account's
equity at the signal close, or the cash left if less. A coin is entered
only while on the quarter's list, and one that leaves it is sold at the
first open after the quarter starts. A coin needs 200 4-hour bars before
it can be entered. A held coin with no bar for 7 days is sold at its last
close. No circuit breaker (it changed BTC's Sharpe by 0.02) and no ATR
sizing (on 4-hour bars it held nearly all of each slot). Empty slots,
most of 2016–2017, sit in cash.

**Periods:** **A**, Jan 2016 – Dec 2019, and **B**, Jan 2020 – Sep 30
2026 (the hourly data's end). Earlier bars are warm-up. 10 bps a side,
and 35 bps reported. Equity at each day's last 4-hour close; Sharpe from
daily returns × √365.

**Benchmarks (judged):** BTC and cash at the strategy's volatility; and
the quarter's 11 held equally, rebalanced daily, at its volatility.

**Pass:** a higher Sharpe than both benchmarks in each of A and B at 10
bps; a worst fall no deeper than BTC and cash's in each; still ahead of
BTC and cash in each with the coin that made it the most removed from the
list (the next-ranked takes its place); and p ≤ 0.05 against BTC and
cash over A and B (paired bootstrap, 20-day blocks, 2,000 resamples,
seed 20261213).

**Reported:** 35 bps; the profit and trades by coin; each coin's slot
against holding that slot's coin; ETH alone at 100% of the account, as
BTC was run, against ETH and cash at the same volatility; the seven coins
paper-traded on Binance.US with BTC (BTC, ETH, SOL, XRP, ADA, ZEC, DOGE)
as a fixed list; the BTC-only result over the same periods; and the
`trend_ensemble` on the same lists (that test's result).

**Seen before:** the rules on BTC 2016–2026; the quarterly lists. Not run
on any other coin.

**Found while running (Dec 14 2026):**
- **Import:** 31 pairs were not stored as hourly bars (the top 12 of each
  quarter, so the next-ranked coin is there too): 1,163,701 bars, none
  stored before. The scan found 24 wicks, 15 of them Oct 10 2025's
  liquidation lows, and BCH's first bar (Aug 1 2017, open and high
  600,000 against a close of 175), flagged bad rather than as the wick
  the scan called it. All are in `scripts/bar_flags.sql`; the rescan finds
  nothing unflagged. Wicks are clamped to the open and close, as a
  backtest does.
- **The simulator** reproduces the BTC run: BTC alone, Jan 2020 – Jun 15
  2026, no breaker, ends at $79,890 with a Sharpe of 1.134 and 147
  trades, as in the reproduction's no-breaker variant.

**Results (Dec 14 2026).** One run, nothing changed after. Sharpe, and in
brackets the return a year and worst fall, at 10 bps:

| Period | Quarter's list, 11 slots | BTC and cash, same volatility | The 11 equally, same volatility | Without the top coin | 35 bps |
|---|---|---|---|---|---|
| A, 2016–2019 | **1.693** (+55.2%, −28.6%) | 1.302 (+38.8%, −44.1%) | 1.440 (+44.3%, −48.4%) | 1.616 without XRP | 1.424 |
| B, 2020 – Sep 2026 | **1.098** (+34.1%, −40.2%) | 0.910 (+26.4%, −49.9%) | 0.670 (+17.3%, −48.3%) | **0.894** without XRP (BTC and cash 0.910) | 0.720 |

**Fails,** on two conditions: in B without XRP, its most profitable coin,
it is just behind BTC and cash (0.894 against 0.910); and p = 0.212.
Every other condition passes: ahead of both benchmarks in A and B, with
shallower falls.
- **Costs decide it:** 661 trades in A and 1,740 in B (about 260 a year
  across the 11 slots). At 35 bps it is behind BTC and cash in B (0.720
  against 0.910) and level with the 11 in A.
- **Spread across coins:** in B, XRP (+110,987 USD on 100,000), DOGE
  (+107,594), ETH, BTC, SOL, ZEC and ADA each made over 55,000; FARTCOIN
  (−21,841), SPX and FET lost most. In A, XRP, ETH and BTC made most; EOS
  lost 39,484.
- **BTC alone** over the same periods: 2.018 and 1.117, against 1.302 and
  0.910; the list adds nothing over BTC's own breakout in either.
- **ETH alone:** 2.286 in A (ETH and cash 1.592) and 0.878 in B (ETH and
  cash 0.964, BTC and cash 0.910): behind both since 2020.
- **The seven Binance.US paper coins,** a list picked knowing they
  survived: 2.136 and 1.528, far ahead; the quarter's list, chosen without
  that knowledge, makes 1.693 and 1.098. Hindsight is worth about 0.4 of
  Sharpe here, as it was for `trend_ensemble` (0.99 against 0.65).

Against the [`trend_ensemble` on the same
lists](#trend-ensemble-on-a-coin-list-chosen-each-quarter-planned-dec-12-2026-run-dec-13)
(Sharpe 1.14 in 2018–2021 and 0.65 in 2022–2026 at 5–8% volatility), the
breakout runs at 28–31% volatility and makes a higher Sharpe, but with
far more trades and only at low costs. The breakout's edge on the
quarter's coins is not significant and depends on XRP in 2020–2026;
BTC alone does as well. No paper run.

### The 10-day breakout on a coin list chosen each quarter (planned and run Dec 14 2026)

From a review by Gemini of the tests, checked by Claude.

The 10-day breakout held a day (paper runs 62–68) passed on Kraken's
eleven large pairs of 2015–2021 and on seven Binance.US pairs picked in
2026 for 2022–2026. Both lists were picked knowing which coins survived.
On the quarterly lists, `trend_ensemble`'s 2022–2026 Sharpe fell from 0.99
to 0.65 and the 4-hour Donchian's from about 2.1 and 1.5 (the seven
paper coins) to 1.7 and 1.1. The breakout has not had that check. A
Kestrel backtest per coin, measured by a script.

**Lists:** the quarterly top 11 of [Trend ensemble on a coin list chosen
each
quarter](#trend-ensemble-on-a-coin-list-chosen-each-quarter-planned-dec-12-2026-run-dec-13),
and the 12th for the run without the top coin. 46 coins from Jan 2015.

**Runs:** Kestrel's `breakout` at runs 62–68's settings (`timeframe =
"1d"`, `setup = "range"`, `range_bars = 10`, `entry = "stop"`, `confirm =
"none"`, `arm_bars = 1`, `max_hold_bars = 1`, `target_multiple = 0`,
`trend_sma = 0`, `stop_buffer_bps = 10`), one backtest per coin and
period over the whole period, from `--bars-from-database` with
`--fill-timeframe 1h`, a fixed `quantity` worth about 1,000 USD at the
coin's first close in the period, on a 10,000,000 USD account, as in [the
breakout on Kraken's hourly
bars](#the-trend-ensemble-and-the-10-day-breakout-together-and-the-breakout-on-krakens-hourly-bars-planned-and-run-dec-11-2026).
A trade counts only if its entry is on a day its coin is on the
quarter's list. Bars flagged bad are left out, as a backtest does; trades
across a gap of more than 7 days or filled on a flagged bar are left out
and listed.

**Periods and costs:** **A**, 2015–2017 (lists of 1 to 8 coins); **B**,
2018–2021; **C**, Jan 1 2022 – Sep 30 2026 (the hourly bars' end). 10
bps a side (5 fee, 5 slippage); 35 bps (30 and 5) and, in C, Binance.US's
7 (2 and 5) reported.

**Measures:**
- **Per trade:** each trade's return from its fills, less drift (its
  coin's average daily close-to-close return over the days it is on the
  list in the period, times the days held), pooled; t from the average
  per entry day, so trades on the same day count once.
- **One account:** 11 slots; each entry spends 1/11 of the account's
  value at the previous day's close, or the cash left if less; positions
  valued at each day's close; Sharpe from daily returns × √365.

**Benchmark:** BTC and cash at the account's volatility, rebalanced
daily.

**Pass:** in each of A, B and C at 10 bps: above drift with t ≥ 2; the
account's Sharpe above BTC and cash's; and in C, the account still ahead
with the coin that made it the most removed from the lists (the
next-ranked takes its place). A fail means runs 62–68 rest on coins
picked with hindsight, and they are reconsidered.

**Reported:** 35 bps; C at 7 bps; the profit and trades by coin; the
account's worst fall and BTC and cash's; the earlier fixed-list results
beside them (Kraken A8 and B on 1-hour fills, Binance.US 2022–2026).

**Seen before:** the breakout on the fixed lists in all three periods,
and on ADA, LINK, DOGE and SOL before 2022. Not run on the other coins
of the quarterly lists.

**Found while running (Dec 14 2026):**
- **177 backtests** (46 coins over their periods, at 10 and 35 bps, and
  C at 7), all with every daily bar walked on 1-hour fills. 4 trades in B
  were filled on flagged bars and are left out.
- **The pipeline reproduces the Dec 11 result:** all of the fixed eleven's
  B trades, over drift for the whole period, give 1,275 trades, +0.61% a
  trade, t = 2.19 (Dec 11: 1,276, +0.62%, t = 2.21).
- **The pre-registered t changes the average, not only the t.** Averaging
  each entry day first weighs a day with one entry as much as a day with
  ten. On the same 1,275 trades it gives −0.57% (t = −1.68) against
  +0.61% a trade. The breakout earns on days when many coins break out
  together and loses on days when one does alone (below). The usual
  estimate, the average a trade with its t clustered by entry day, is
  reported beside the pre-registered one; the verdict is the same on
  both.

**Results (Dec 14 2026).** One run, nothing changed after. 10 bps unless
marked:

| Period | Trades (entry days) | Over drift, day-averaged (pre-registered) | Over drift a trade, clustered t (reported) | Account Sharpe | BTC and cash, same volatility | Account at 35 bps |
|---|---|---|---|---|---|---|
| A, 2015–2017 | 365 (261) | **+1.63% (t 2.39)** | +2.13% (t 2.58) | **2.577** (fall −6.8%) | 2.043 (−11.9%) | 2.255 |
| B, 2018–2021 | 1,281 (548) | +0.23% (t 0.66) | +0.87% (t 2.10) | **1.380** (−17.2%) | 0.792 (−38.9%) | 0.830 |
| C, 2022 – Sep 2026 | 1,469 (649) | −0.37% (t −1.55) | +0.42% (t 1.62) | **0.762** (−20.8%) | 0.486 (−29.6%) | −0.027 |
| C without SOL | | | +0.30% (t 1.17) | **0.532** | 0.486 | |
| C at 7 bps | | −0.31% (t −1.30) | +0.48% (t 1.85) | 0.856 | 0.486 | |

**Fails:** the timing edge is not there in B or C as pre-registered, and
not in C as usually measured. The account is ahead of BTC and cash in
every period at 10 bps, and in C without SOL, so those conditions pass.
- **What earns it is the market, not the breakout:** the account holds
  coins about half the time, in 11 slots, and the coins on the lists rose
  over the days they were listed (drift of +1.42%, +0.49% and +0.15% over
  each trade's days held, on average). Its lead over BTC and cash comes
  from holding listed coins at a lower volatility, not from when it buys
  them.
- **Days with many breakouts carry it:** entries on days with four or
  more made +5.35%, +1.67% and +1.57% a trade over drift in A, B and C;
  days with a single entry +1.43%, −0.21% and −1.12%. Since 2018 a coin
  breaking out alone has lost. This was seen in the results, not planned.
  **Later (Dec 15):** this is measured from the stop fill, while the
  count of entries is known only at the day's close. Tested on coins
  ranked 12–20 from the close, crowded and lone trades did the same; from
  the fill, the pattern reappeared. It is an artifact of the entry day
  ([breakout
  breadth](#volatility-managed-markets-outside-the-us-and-breakout-breadth-planned-and-run-dec-15-2026)).
- **Costs:** at 35 bps the account is level with BTC and cash in B (0.830
  against 0.792) and loses money in C (−2.0% a year). At Binance.US's 7
  bps, C is 0.856.
- **Spread:** in C, SOL, ADA, ZEC and XRP made most; ENA, FARTCOIN, DOT
  and XMR lost most. In B, XRP, DOGE and ADA; DASH and KSM lost.
- **Against the fixed lists:** Kraken A8 on 1-hour fills was +2.04% a
  trade (t 3.17) and B +0.62% (t 2.21); Binance.US 2022–2026 one account
  1.13 against 0.46. On the quarter's lists: +2.13%, +0.87% and +0.42%
  a trade, and 0.762 against 0.486 in C.

As the plan says, runs 62–68 rest on a timing edge that is not
significant on coins chosen without hindsight since 2018, and that
appears only on days when many coins break out at once. They go on as a
forward test; they are not a reason to fund the breakout.

### 80% SPY and 20% crypto `trend_ensemble` on the quarterly lists (planned and run Dec 14 2026)

From a review by Gemini of the tests, checked by Claude.

80% of the market and 20% futures trend passed as a portfolio (p =
0.002) though the trend alone did not, because it gained when the market
fell. The account here is too small for futures. Crypto `trend_ensemble`
runs on spot in a cash account, but beside SPY it has been checked only
on 2022–2026 with the hand-picked Binance.US list (80/20 Sharpe 0.67
against SPY's 0.59, p = 0.10; [Crypto `trend_ensemble` beside
SPY](#trend-ensemble-in-kestrel)). This checks it over 2015–2026 on the
lists chosen each quarter. A script screen.

**Data:**
- **The ensemble:** the daily equity of `trend_ensemble` at the paper's
  defaults on the quarterly top-11 Kraken lists, one run from Jan 1 2015
  to Sep 30 2026, as in [Trend ensemble on a coin list chosen each
  quarter](#trend-ensemble-on-a-coin-list-chosen-each-quarter-planned-dec-12-2026-run-dec-13)
  (10 bps a side, cash earning nothing, the script checked there against
  Kestrel). On an SPY day its value is its close that UTC day, three hours
  after SPY's.
- **SPY:** Schwab daily closes with Yahoo's dividends; T-bills (FRED
  `DTB3`), as in the earlier SPY tests.

**The portfolio:** 80% SPY and 20% the ensemble, bought at the close of
Jan 2 2015 and reset to 80/20 at each month's last SPY close; between,
the two drift. Trades cost 2 bps of the SPY traded and 10 bps of the
ensemble traded.

**Periods:** **H1**, Jan 2015 – Dec 2020, and **H2**, Jan 2021 – Sep 30
2026; and the whole.

**Benchmark:** SPY and T-bills at the portfolio's volatility, rebalanced
daily. Sharpe over T-bills from daily returns × √252.

**Pass:** a higher Sharpe than the benchmark in H1 and in H2, a worst
fall no deeper in each, and p ≤ 0.05 over the whole (paired bootstrap,
20-day blocks, 2,000 resamples, seed 20261213).

**Reported:**
- 90/10 and 70/30.
- The ensemble at `target_vol = 0.5` (twice the default), and with its
  cash earning T-bills less 1 point (from Jan 2022, when such interest
  was on offer; nothing before). Not judged: neither is the run being
  paper-traded.
- The ensemble's correlation with SPY, its return in SPY's five worst
  quarters, and its share of the portfolio's volatility.
- From Jun 2019, 70% SPY, 15% DBMF and 15% the ensemble, against SPY and
  T-bills at its volatility.

**Expected:** the ensemble runs at 5–8% volatility, so a 20% slice adds
about 1–2 points of crypto volatility and a little return; unlike futures
trend it was not short in falls, so it may not help in SPY's worst
quarters.

**Seen before:** the ensemble on these lists, and the 2022–2026 check on
the Binance.US run. The mix over 2015–2021 has not been computed.

**Results (Dec 14 2026).** One run, nothing changed after. Sharpe over
T-bills, and in brackets the return a year and worst fall:

| Period | 80% SPY, 20% ensemble | SPY and T-bills, same volatility (0.80–0.82 SPY) | SPY alone |
|---|---|---|---|
| H1, 2015–2020 | **0.739** (+11.3%, −28.4%) | 0.619 (+9.4%, **−27.7%**) | 0.619 (+11.2%, −33.7%) |
| H2, 2021 – Sep 2026 | **0.737** (+13.2%, −20.5%) | 0.714 (+12.9%, **−20.1%**) | 0.714 (+14.8%, −24.5%) |
| Whole | **0.737** (+12.2%, −28.4%), p = 0.021 | 0.663 (+11.1%, −27.9%) | 0.663 |

**Fails,** on the worst fall alone: −28.4% against −27.7% in H1 and
−20.5% against −20.1% in H2. The Sharpe is ahead in both halves and p =
0.021 over the whole, so those conditions pass.
- **Why the falls are a little deeper:** in a market fall the
  benchmark's 18–20% of T-bills earns interest and is rebalanced daily;
  the slice's ensemble is mostly cash earning nothing, reset monthly. It
  held up in SPY's worst quarters (2020 Q1 +4.1% while SPY fell 19.4%;
  2022 Q2 −2.4%, SPY −16.1%; 2018 Q4 −0.8%, SPY −14.0%), but at 7%
  volatility in a 20% slice that moves the portfolio by under a point.
- **The ensemble alone** on SPY days: Sharpe 1.507 in H1 and 0.394 in
  H2 (+10.8% and +6.2% a year, worst fall −10.6%). Daily correlation with
  SPY +0.13; it makes 2.2% of the 80/20's variance.
- **Reported mixes** (Sharpe in H1 and H2; worst fall against the
  benchmark's):

| Mix | H1 | H2 | Whole, p | Falls |
|---|---|---|---|---|
| 90/10 | 0.673 | 0.725 | 0.697, 0.018 | −31.0% / −22.5% against −30.7% / −22.3% |
| 70/30 | 0.820 | 0.747 | 0.785, 0.023 | −25.7% / −18.5% against −24.7% / −18.0% |
| 80/20, `target_vol = 0.5` | 0.859 | 0.794 | 0.828, 0.007 | −29.4% / −21.1% against −28.2% / −20.9% |
| 80/20, cash interest from 2022 | 0.739 | 0.769 | 0.753, 0.006 | −28.4% / −20.4% against −27.7% / −20.1% |
| 70% SPY, 15% DBMF, 15% ensemble (Jun 2019 –) | 0.686 | 1.088 (bench 1.099) | 0.836, 0.079 | slightly deeper |
| 80% SPY, 20% DBMF (same months) | 0.652 | 1.084 (bench 1.099) | 0.813, 0.124 | slightly deeper |

Every mix has the higher Sharpe in both halves (bar the DBMF mixes in
2023–2026) and a worst fall a few tenths deeper. A crypto slice of this
ensemble is a small, steady addition beside SPY: a Sharpe 0.02–0.12
higher, a little more return at the same volatility, falls no shallower.
It is not the crisis hedge that futures trend was. No paper run is
started for it; run 59 and 69 already forward-test the ensemble.

### Three structural variations: a 4-hour `trend_ensemble`, a BTC gate on altcoins, and limit entries for RSI(2) (planned and run Dec 15 2026)

From a review by Gemini of variations on the rules tested, checked by
Claude: changes to the clock, the conditions or the way an order is
filled, not to smoothing or lookbacks. They are judged as one batch on
data used many times before, so each needs **p ≤ 0.017** (0.05 over
three). A pass earns a paper run, not money. Script screens.

#### Test 1: `trend_ensemble` on 4-hour bars

On BTC the 4-hour Donchian breakout beat its daily version after 2022.
Does `trend_ensemble` gain the same way?
- **Data and lists:** the quarterly top-11 Kraken lists and the 4-hour
  bars of [the 4-hour Donchian on the quarterly
  lists](#the-posted-donchian-breakout-on-4-hour-bars-on-a-coin-list-chosen-each-quarter-planned-and-run-dec-14-2026)
  (Kraken hourly bars, bad bars out, wicks clamped).
- **The strategy:** the script of [the quarterly-list
  test](#trend-ensemble-on-a-coin-list-chosen-each-quarter-planned-dec-12-2026-run-dec-13),
  every count in 4-hour bars: lookbacks `[5, 10, 20, 30, 60, 90, 150,
  250, 360]` bars, volatility over 90 bars annualized by 6 × 365 bars,
  `target_vol = 0.25`, the 20% threshold, `0.95 / 11` a slot, fills at the
  next 4-hour open; the gap rule's 7 days and the halt rule's 8 are kept
  in days. Equity at each day's last 4-hour close.
- **Against:** the daily ensemble on the same lists (that test's run),
  and BTC and cash at the same volatility.
- **Pass:** a higher Sharpe than the daily ensemble in each of A
  (2015–2017), B (2018–2021) and C (2022 – Sep 30 2026) at 10 bps and at
  35 bps; a worst fall no deeper than the daily ensemble's scaled to the
  same volatility, in each; p ≤ 0.017 against the daily ensemble over A,
  B and C (paired bootstrap of daily returns, the daily ensemble scaled to
  the 4-hour one's volatility in each period, 20-day blocks, 2,000
  resamples, seed 20261213).
- **Reported:** trades a year; C without its top coin; against BTC and
  cash.

#### Test 2: a BTC trend gate on the altcoins

In 2022–2026 most of the list was altcoins, and the ensemble's lead over
BTC and cash leaned on them (SOL). The gate holds an altcoin only while
BTC's own ensemble is long.
- **The rule:** the daily ensemble on the quarterly lists, as in that
  test, with one change: on a day BTC/USD's nine models are all flat,
  every other coin's target weight is 0 (sold at the next open, no buys);
  BTC trades as before. The idle slots stay in cash.
- **Against:** the same ensemble without the gate.
- **Pass:** a higher Sharpe than the ungated ensemble in each of A, B and
  C at 10 bps; a worst fall no deeper in each; p ≤ 0.017 against it over
  A, B and C (as above, the ungated scaled to the gated one's volatility).
- **Reported:** 35 bps; C without its top coin; against BTC and cash; the
  share of days the gate is shut.

#### Test 3: RSI(2) entered by a resting limit below the close

Connors RSI(2) with the 200-day filter beat its random entries on ETFs
before 2016 but was not clear of chance, and paid the open's spread.
This keeps the signal and changes only the entry.
- **Data:** the 13 ETFs of [Connors RSI(2) on ETFs before
  2016](#connors-rsi2-on-etfs-before-2016-planned-and-run-dec-10-2026),
  Schwab daily bars from the database (bad bars out), split-adjusted and
  without dividends; **P1**, Jan 2000 – Dec 2015, and **P2**, Jan 2016 –
  Nov 30 2026.
- **The baseline:** that test's rule, as a script: RSI(2) (Wilder's) at
  10 or under at a close above the 200-day average; buy at the next open;
  sell at the next open after a close at or above the 5-day average or at
  an RSI(2) of 90 or more. 5 bps a side. Before it is trusted it must
  match that test's trade counts within 2% and its average a trade within
  0.05% in 2000–2007, 2008–2015 and 2016–2026.
- **The variant:** the same signal; a limit buy at the signal close less
  0.5 × ATR(14) (Wilder's), good for the next day only. It fills only if
  that day's low is below the limit, at the limit, or at the open if the
  open is below it. Unfilled, the signal lapses. The same exit; 0 on the
  entry (a resting order) and 5 bps on the exit.
- **Measures:** each trade over drift (the ETF's average daily
  close-to-close return in the period times the days held), pooled, with
  t clustered by entry day; and the profit per signal (an unfilled signal
  counts 0), against the baseline's per signal.
- **Pass:** in each of P1 and P2, the variant's average a trade over
  drift above 0 with clustered t ≥ 2.13 (one-sided p ≤ 0.017), and its
  profit over drift per signal at least the baseline's.
- **Reported:** the share of signals filled; limits at 0.25 and 1.0 ATR;
  each ETF.

**Seen before:** every data set here, and the baselines' results. Not
run: the ensemble on 4-hour bars, the gate, or limit entries.

**Found while running (Dec 15 2026):**
- **Checks:** the daily ensemble reproduces the quarterly-list test
  (Sharpe 2.921, 1.140, 0.653). Test 3's baseline matches the Dec 10
  test's trade counts (594, 704 and 1,009 against 593, 704 and 1,009)
  and its average a trade within 0.035 points; XLF's Mar 16 2000 bar,
  flagged since, is left out here.
- **Test 3's t** is the average a trade with its t clustered by entry
  day, the usual estimate (see [the 10-day breakout on the quarterly
  lists](#the-10-day-breakout-on-a-coin-list-chosen-each-quarter-planned-and-run-dec-14-2026)).
  A variant that misses more entries is flat more often, so it has more
  signals than the baseline: profit per signal is over each version's own
  signals.

**Results (Dec 15 2026).** One run of each, nothing changed after. All
three fail.

**Test 1, the 4-hour ensemble, fails.** Sharpe, and the return a year:

| Period | 4-hour, 10 bps | Daily, 10 bps | 4-hour, 35 bps | Daily, 35 bps | BTC and cash at the 4-hour's volatility |
|---|---|---|---|---|---|
| A, 2015–2017 | **3.374** (+15.3%) | 2.921 (+13.8%) | 2.902 | 2.849 | 2.043 |
| B, 2018–2021 | **1.272** (+12.7%) | 1.140 (+9.5%) | 0.654 | **1.045** | 0.792 |
| C, 2022 – Sep 2026 | 0.570 (+4.7%) | **0.653** (+4.3%) | −0.375 | **0.487** | 0.486 |

p = 0.32 against the daily ensemble. Ahead in 2015–2021 at 10 bps, behind
in C, and far behind at 35 bps: it makes about 6,700–6,900 fills a year
against 1,100–1,160 for the daily run. In C without DOGE, its top coin,
it is behind BTC and cash (0.395 against 0.486). The 4-hour clock that
helped the BTC breakout does not help the ensemble.

**Test 2, the BTC gate, fails.** Shut on 11%, 22% and 19% of days in A,
B and C, it changes almost nothing: Sharpe 2.922, 1.148 and 0.632 against
2.921, 1.140 and 0.653 ungated; behind in C, p = 0.59. So small a change
suggests the altcoins' own models are mostly flat already when BTC's
are (not checked coin by coin). Without SOL the gated C is 0.456 against
BTC and cash's 0.486.

**Test 3, limit entries for RSI(2), fails.** Over drift a trade
(clustered t), and over drift per signal:

| Period | Baseline (next open) | Limit 0.5 ATR | Filled | Limit 0.25 ATR | Limit 1.0 ATR |
|---|---|---|---|---|---|
| P1, 2000–2015 | +0.252% (2.92); per signal +0.252% | **+0.499% (4.04)**; per signal +0.202% | 41% | +0.489% (4.64); +0.300% | +0.665% (3.42); +0.120% |
| P2, 2016 – Nov 2026 | +0.003% (0.04); +0.003% | +0.128% (0.97); +0.052% | 41% | +0.085% (0.70); +0.048% | +0.254% (1.30); +0.045% |

- **P1:** the limit's trades are twice as good over drift, clearly so
  (t = 4.04), but it fills only 41% of signals, so it earns less per
  signal (+0.202% against +0.252%) and fails the second condition.
  Waiting for a deeper dip picks better trades and misses most of them.
  At 0.25 ATR it would have passed both in P1 (+0.300% a signal), but
  that is not the setting judged.
- **P2:** nothing is significant: +0.128% a trade (t = 0.97), and the
  baseline's edge is gone (+0.003%). The deeper dip helps a little; the
  RSI(2) edge on ETFs since 2016 is not there to rescue.

Changing the clock, adding a gate or entering on a limit does not
revive any of the three: each works where the rule already worked
(2015–2021 crypto, pre-2016 ETFs) and not since. No paper runs.

### Volatility-managed markets outside the US, and breakout breadth (planned and run Dec 15 2026)

Two leads from earlier results, each tested on data that did not produce
it. Judged with the two tests below it (C and D) as one family of four,
pending together, so each needs **p ≤ 0.0125** (one-sided; t ≥ 2.24).
Script screens; a pass earns a paper run, not money.

#### Test A: volatility-managed stock markets outside the US

A volatility-managed SPY (Moreira and Muir) was ahead of SPY and T-bills
at the same volatility in 2000–2015 and 2016–2026, with shallower falls,
but one market was too little to tell (p = 0.16; [The 200-day average on
16 ETFs, and a volatility-managed
SPY](#the-200-day-average-on-16-etfs-and-a-volatility-managed-spy-planned-and-run-dec-13-2026)).
This runs the same rule on three markets it has not seen.

- **Data:** Ken French's Data Library, the daily three-factor files of
  **Europe, Japan** and **Asia Pacific ex Japan**, Jul 1990 to their
  latest month: each market's return in US dollars is `Mkt-RF + RF`, and
  `RF` is the US one-month T-bill. These three do not overlap; Developed
  ex US is mostly the same stocks, so it is reported, not pooled.
  Downloaded at run time, read with the untrusted-file handling
  (`python3 -I`, scripts kept apart). A day a file has no return, or a
  missing-value code (−99.99 or −999), is left out of that market.
- **The rule (B1 as before, unchanged):** at each month's last close,
  `w = min(1, (0.16 / σ)²)`, `σ` the market's realized volatility over that
  month's last 21 daily returns (sample deviation × √252); `w` in the
  market, the rest in T-bills, drifting to the next month's end. 2 bps of
  the amount traded, and 0.10% a year off the market part for a fund's
  fees (SCHF, VEA, VGK, EWJ and VPL cost 0.03–0.50%).
- **Pooled:** each day, the equal-weighted average of the three
  markets' rule returns.
- **Benchmark:** the equal-weighted average of the three markets'
  returns and T-bills, mixed at the pooled rule's realized volatility in
  each period, rebalanced daily (matched on the pooled series, since an
  average of separately matched benchmarks need not have the pooled
  rule's volatility).
- **Periods:** **P0**, Jul 1990 – Dec 1999; **P1**, 2000–2015; **P2**,
  2016 to the files' end.
- **Pass:** the pooled rule's Sharpe over T-bills (daily × √252) above the
  pooled benchmark's in each of P0, P1 and P2; its worst fall no deeper in
  each; and p ≤ 0.0125 over the whole (paired bootstrap of the pooled daily
  excess returns, 20-day blocks so the three markets are resampled on the
  same dates, 2,000 resamples, seed 20261213).
- **Reported:** each market alone, against its own matched benchmark;
  Developed ex US alone; the weight `0.16 / σ` (volatility, not
  variance); the cap at 2 (borrowing at T-bills + 1%); the target set to
  each market's own average volatility to date instead of 0.16; SPY's B1
  (seen) beside them; EFA's Schwab closes with Yahoo's dividends against
  the Developed ex US file from 2001, as a check that a fund tracks it;
  and B1 run on EFA's own New York closes, since Tokyo and Europe close
  hours before a US investor can trade.

#### Test B: breakout breadth

In [the 10-day breakout on the quarterly
lists](#the-10-day-breakout-on-a-coin-list-chosen-each-quarter-planned-and-run-dec-14-2026),
trades entered on days with four or more entries beat drift by +1.6% to
+5.4% in every period, and lone entries lost since 2018. Seen in those
results, not planned; this tests it on coins and stocks those trades did
not use. Those trades enter intraday on a stop and their return includes
the rest of the entry day, while the count of entries is known only at
that day's close: a day that kept rising pulls more coins through their
highs and also adds to the first coin's gain. Part or all of the gap may
be that. This test measures only from the entry day's close.

- **The breakout:** runs 62–68's settings, one Kestrel backtest per
  symbol (`--bars-from-database`, a fixed quantity worth about 1,000 USD,
  10 bps a side on crypto and 5 bps on stocks; the daily bar walked for
  fills).
- **The signal:** on each day, `n` is the number of the universe's
  symbols with a bar that day and `k` the number of them with an entry,
  the trade itself counted. A trade is **crowded** if `3 × k ≥ n`;
  otherwise **lone**. The universe each day is that day's list (crypto)
  or the symbols with a bar (stocks). `k` is known at the entry day's
  close.
- **Data, judged:** Kraken's coins **ranked 12 to 20** in each quarter's
  ranking (the same rule as the top 11), Jan 2019 – Sep 30 2026: daily
  bars already stored and scanned; no trade of theirs has been counted in
  any test. The 2019 lists rank only 15 to 17 coins, so those quarters
  have 4 to 6 coins (`n` is what is on the list).
- **Data, reported:** the 43 Schwab stocks and ETFs of [The 10-day
  breakout and its volume filter on
  stocks](#the-10-day-breakout-and-its-volume-filter-on-stocks-planned-and-run-dec-10-2026),
  2016 – Nov 2026, and its 13 ETFs, 2000–2015.
- **Measures:** each crypto trade from its entry day's close to its exit
  fill; each stock trade from the next day's open (a stock's `k` is known
  at 4 pm, and the next fill is the open). The entry is charged the same
  cost as an entry fill; the exit fill's price as Kestrel records it
  already includes its slippage, so only its fee is taken off. Over drift:
  its symbol's average daily close-to-close return over the days it is on
  the list in the period (over the period for stocks), times the days
  from the measured entry to the exit. Crowded and lone pooled
  separately; the average a trade with its t clustered by entry day; the
  difference crowded − lone with its clustered t.
- **Left out:** a trade that exits inside its entry bar (a fill stamped
  before the entry bar's close time; Kestrel stamps a daily bar's close at
  the next bar's open, so an exit at the next day's open or in its first
  leg is kept); for stocks, one that exits on its entry date; and a trade
  whose bars have a gap over 7 days (EOS, GNO, REP and XLM have 178-day
  gaps and ICX a 91-day gap in the stored daily bars).
- **Pass (ranks 12–20):** crowded trades above drift with clustered t ≥
  2.24 (one-sided p ≤ 0.0125), and above lone trades with clustered t ≥
  2.24 for the difference. Under 100 crowded trades: untested, not
  failed.
- **Reported:** thresholds of a quarter and a half; 35 bps; each year;
  the same trades measured from the stop fill (as the earlier result
  was), to show how much the entry day carries; for the ranks 12–20, a
  9-slot account buying each crowded day's entering coins at the next
  open and selling with the trade's exit, against BTC and cash at its
  volatility, and its daily correlation with `trend_ensemble` on the top
  11.

**Seen before:** SPY's B1; the breakout on the top 11 and on these stocks
and ETFs. Not seen: the three regions' returns, and any breakout trade on
coins ranked 12 to 20.

**Changed before running (Dec 15 2026):** after a review of this plan,
and before any of it ran: Test A pools Europe, Japan and Asia Pacific ex
Japan, not Developed ex US as a fourth (it holds mostly the same stocks),
matches the benchmark on the pooled series, and adds B1 on EFA's own
closes. Test B measures from the entry day's close (the count of entries
is not known until then), states the crowded count exactly, takes drift
over the days on the list, and notes the 2019 lists' shorter ranks.

**Found while running (Dec 15 2026):**
- **Test A:** Ken French's files run to Oct 30 2026 (9,480 days each, no
  missing-value codes in the market column). EFA, from Schwab's closes and
  Yahoo's dividends, tracks Developed ex US closely (monthly correlation
  0.984, Sep 2001 – Oct 2026) but earned 6.49% a year against the index's
  7.58%; fund costs and taxes withheld on dividends are the likely cause,
  not checked.
- **Test B:** FLOW and LUNA made no trades at about 1,000 USD: Kraken's
  current minimum order sizes (350 FLOW, 100,000 LUNA) refused every
  entry. Both were rerun above the minimum (400 FLOW; 110,000 LUNA on a
  larger paper balance); a trade's return does not depend on its size.
  Ten trades that exited inside their entry bar are left out; none crossed
  a gap of over 7 days. The stock and ETF trades are the stop-entry (S)
  runs of the Dec 10 test, the same settings, reused.

**Results (Dec 15 2026).** One run of each, nothing changed after. Both
fail.

**Test A, volatility management outside the US, fails.** Sharpe over
T-bills, the pooled rule against the three markets and T-bills at its
volatility, and worst falls:

| Period | Rule | Benchmark | Rule's fall | Benchmark's fall |
|---|---|---|---|---|
| P0, Jul 1990 – 1999 | 0.359 | **0.361** | −19.6% | −22.1% |
| P1, 2000–2015 | **0.308** | 0.254 | −37.1% | −41.9% |
| P2, 2016 – Oct 2026 | 0.370 | **0.502** | −29.3% | −27.9% |

p = 0.58. It helped in 2000–2015, the years of two long crashes, and cut
falls there, but not in the 1990s and clearly not since 2016. Alone: Europe
behind in P2 (0.315 against 0.435); Japan behind in P0 and P2; Asia
Pacific ex Japan ahead in P0 and P1, behind in P2; Developed ex US
behind in all three. Volatility rather than variance, a cap at 2, or each
market's own average volatility as the target: all behind in P2. B1 on
EFA's own New York closes: ahead in 2001–2015 (0.403 against 0.264),
behind since (0.350 against 0.430). SPY's result (ahead in both halves,
p = 0.16) does not carry to other markets after 2015.

**Test B, breakout breadth, fails, and the earlier lead was the entry
day.** Ranks 12 to 20, Jan 2019 – Sep 2026, 10 bps, over drift a trade
(t clustered by entry day):

| Measured from | Crowded (a third or more entering) | Lone | Crowded − lone |
|---|---|---|---|
| The entry day's close (judged) | −0.40% (−0.94), 688 trades | −0.33% (−1.42), 979 trades | −0.07% (−0.15) |
| The stop fill (as the Dec 14 result) | +0.62% (1.21) | −0.71% (−2.23) | **+1.34% (2.20)** |

Measured from the stop fill, the same trades show the Dec 14 pattern;
measured from when the count is known, it is gone. The gap between
crowded and lone was the rest of the entry day: a day that kept rising
both pulled more coins through their highs and added to the first coin's
gain. At a quarter or a half, at 35 bps, and in 2016–2026 stocks (−0.17%
against −0.11%) and 2000–2015 ETFs (−0.21% against −0.15%), crowded is
no better than lone. A 9-slot account buying crowded entries at the next
open: Sharpe −0.19 (fall −40.5%) against 0.96 for BTC and cash.

No paper runs. The breadth finding in [the 10-day breakout on the
quarterly
lists](#the-10-day-breakout-on-a-coin-list-chosen-each-quarter-planned-and-run-dec-14-2026)
should be read as an artifact of measuring from the fill.

### End-of-month buying of long Treasuries, and RSI(2) when the VIX is high (planned and run Dec 15 2026)

Two published effects, each judged on years after its paper. Judged with
Tests A and B above as one family of four, so each needs **p ≤ 0.0125**
(one-sided; t ≥ 2.24). Script screens; a pass earns a paper run, not
money. Written down and pushed before any run.

#### Test C: long Treasuries over the last days of each month

Hartley and Schwarz, "Predictable End-of-Month Treasury Returns" (working
paper, 2019): Treasury notes' returns over repo cluster in the last few
trading days of the month, in 1990–2018, which they tie to predictable
month-end buying (insurers' net purchases are largest at month-end).
Checked from the paper's front page and secondary summaries
([Wharton PDF](https://rodneywhitecenter.wharton.upenn.edu/wp-content/uploads/2019/12/17-19.Schwarz.pdf),
[CXO Advisory](https://www.cxoadvisory.com/bonds/term-premium-end-of-month-effect/));
the size claims passed on to us (all the excess return in five days, a
Sharpe near 1) are not checked and not used. Their sample ends in 2018, so
**2019 on is judged**.

- **Data:** TLT's Schwab daily closes (Aug 2002 – Nov 2026). Only closes
  are used, so a bar flagged for a bad high or low keeps its close (Nov 20
  2012, whose low is above its close); the Saturday Jan 6 2007 bar is
  dropped. No TLT bar is flagged in 2019–2026. Its distributions from
  Yahoo (already stored): a holding from date `a` to date `b` gets each
  one with `a < ex-date ≤ b`. FRED's 3-month T-bill (DTB3): each day earns
  the calendar days since the last bar × rate / 360, at the last rate
  published on or before the previous bar's date.
- **The rule:** hold TLT from the close of the sixth-to-last trading day of
  each month to the close of the last (its last five daily returns), in
  T-bills otherwise. Trading days are TLT's own bars; the month's last days
  are known in advance from the exchange calendar. 2 bps a side.
- **Measure:** each month's window, TLT's total return less T-bills over
  the same days, less the round trip's 4 bps.
- **Pass (P2, Jan 2019 – Nov 2026, about 95 months):** the windows' average
  excess above 0 with t ≥ 2.24 (months taken as independent), **and** the
  rule's Sharpe over T-bills (daily × √252) above TLT and T-bills in the
  fixed mix with the rule's realized volatility, rebalanced daily.
- **Reported:** P1 (Aug 2002 – 2018, inside the paper's sample); each year;
  the window at three and seven days; entering at the open of the
  fifth-to-last day and leaving at the next month's first open (what a
  daily Kestrel backtest would fill; it holds over the first-of-month
  ex-date, so it gets that distribution by the rule above); the average
  excess a day inside the window against outside it; worst fall; IEF
  (2018 on, stored) beside TLT. The window is counted on TLT's actual
  bars; in P1 (reported only) that sees Hurricane Sandy's unscheduled
  closure (Oct 29–30 2012) in advance, which is noted, not corrected.

#### Test D: RSI(2) only when the VIX is high

Nagel, "Evaporating Liquidity" (*Review of Financial Studies* 2012):
short-term reversal is pay for providing liquidity, and it is larger when
the VIX is high. Our RSI(2) results point both ways: its edge on ETFs was
there before 2016 and gone since, but its worst years (2008, 2018, 2022)
were high-VIX years. Nagel's sample ends in 2010, so 2011 on is his
out-of-sample.

- **Data:** the 13 ETFs of [Connors RSI(2) on ETFs before
  2016](#connors-rsi2-on-etfs-before-2016-planned-and-run-dec-10-2026)
  (Schwab daily; bars flagged bad left out and bars flagged wick cut to
  their body, as Kestrel does and as Test 3's baseline was checked, so
  EFA's Sep 29 2008 bar is kept) and Cboe's VIX closes (stored, from
  1990).
- **The rule:** Test 3's baseline exactly (RSI(2) ≤ 10 above the 200-day
  average, buy the next open; sell the next open after a close at or over
  the 5-day average or an RSI(2) of 90; 5 bps a side), taking a signal only
  if the VIX closed at **20 or above** on the signal day. The VIX closes at
  4:15 pm, before the next open, so nothing is seen early. The high-VIX
  trades are this gated rule run as its own state machine (what would be
  traded): a skipped signal leaves it flat, so it can enter a day the
  baseline was already holding. The **low-VIX trades** are the same rule
  gated the other way (VIX under 20), also run on its own.
- **Measure:** each trade over drift (its ETF's average daily
  close-to-close return in the period × days held), the average a trade
  with its t clustered by entry day; trades with a gap over 7 days left out
  as before.
- **Periods:** **P1**, 2000–2015; **P2**, 2016 – Nov 2026.
- **Pass:** in each of P1 and P2, the high-VIX trades above drift with
  clustered t ≥ 2.24, **and** above the low-VIX trades on average. Under
  100 high-VIX trades in a period: untested, not failed.
- **Reported:** the difference high − low with its clustered t; the
  baseline's own trades split by the signal day's VIX; thresholds 25 and
  30; VIX thirds; each year; 2011 on alone; the rule without the 200-day
  filter (VIX is mostly high after a fall below it); the 35 stocks of the
  daily stock-setup tests (2016–2026) at the same rule.

**Seen before:** TLT's prices in passing (ETF tests) but never by day of
month; the RSI(2) trades on these ETFs (Dec 10 and Dec 15), never split by
the VIX.

**Changed before running (Dec 15 2026):** after a second review, and
before any test ran: one family of four with Tests A and B (p ≤ 0.0125
each, from two batches at 0.025); Test C's data rules (closes kept for
bars flagged only for a high or low, distributions by ex-date, the
T-bill rate lagged a day), costs inside the measure, and the Sandy note;
Test D's high- and low-VIX rules each run as their own state machine,
the flag handling stated, and the 200-day filter dropped as a report.
Test B: same family threshold, exits inside the entry bar defined by
Kestrel's timestamps, the exit's slippage not taken twice, the 7-day gap
rule, and stocks measured from the next open.

**Found while running (Dec 15 2026):**
- **Test C:** IEF's bars are stored but its distributions were not;
  they were fetched from Yahoo for the IEF report.
- **Test D:** the ungated baseline reproduces Test 3's validation (594,
  704 and 1,009 trades). The doc does not list the 35 stocks by name, so
  the report uses the 43 stored stocks and ETFs, which include them.

**Results (Dec 15 2026).** One run of each, nothing changed after. Both
fail, each on its t.

**Test C, TLT over the last five trading days, fails.** 2019 – Nov 2026,
95 months: the window beat T-bills by +0.28% a month after costs, but
with t = 1.60 (51 months up). The rule's Sharpe was ahead of TLT and
T-bills at its volatility (0.501 against −0.232), the second condition
met. A day inside the window made +6.5 bps over T-bills, outside −4.0
bps.

| | Window over T-bills a month (t) | Notes |
|---|---|---|
| TLT 2019 – Nov 2026 (judged) | +0.279% (1.60) | Sharpe 0.501 against −0.232 |
| TLT Aug 2002 – 2018 | +0.368% (3.37) | inside the paper's sample |
| IEF 2019 – Nov 2026 | +0.187% (2.38) | reported only |
| TLT, last 3 / 7 days, 2019 on | +0.173% (1.27) / +0.419% (1.84) | |
| TLT open to open (Kestrel's fills), 2019 on | +0.168% (1.03) | |

The average is positive in every version and was strong before 2019,
but 95 months since are not enough to tell it from chance at this bar.
The windows' yearly sums: 2019 +9.4%, 2022 −0.6%, 2023 −1.2%, 2025
+10.3%, 2026 (11 months) −2.7%.

**Test D, RSI(2) when the VIX is 20 or above, fails in 2016–2026.** Over
drift a trade (t clustered by entry day), each gate run as its own rule:

| Period | VIX ≥ 20 | VIX < 20 | High − low |
|---|---|---|---|
| P1, 2000–2015 | **+0.487% (2.66)**, 495 trades | +0.167% (1.99), 890 | +0.320% (1.59) |
| P2, 2016 – Nov 2026 | +0.333% (1.91), 395 trades | −0.082% (−0.84), 719 | +0.415% (2.08) |

High-VIX trades beat low-VIX trades in both periods, as Nagel's account
predicts, and the low-VIX trades carry none of the edge since 2016. But
the high-VIX trades since 2016 fall short of t = 2.24. Reported: 2011 on
+0.351% (1.92); VIX ≥ 30, 63 trades in P2, +1.37% (3.03); without the
200-day filter P2's high-VIX trades make nothing (+0.003%), so the filter
helps; the 43 stocks and ETFs in 2016–2026, high VIX +0.554% (2.99)
against −0.040%. Those 43 include the 13 judged ETFs; the 30 others
alone, +0.692% (2.94, 633 trades) against −0.016%. Bad years for the
high-VIX trades: 2008 (−1.50%), 2011 (−0.73%), 2022 (−0.75%).

No paper runs. Test D is the nearest miss of the four. The 30 others'
+0.69% (t 2.94) is reported only and was not judged, and it is not
unseen data: RSI(2) on these symbols in 2016–2026 was the closest of the
[daily stock setups](#summary), and SPYM tracks SPY. It is a lead for a
test on symbols not yet used, not a result.

### RSI(2) when the VIX is high, on ETFs not yet used (planned and run Dec 15 2026)

[RSI(2) when the VIX is
high](#end-of-month-buying-of-long-treasuries-and-rsi2-when-the-vix-is-high-planned-and-run-dec-15-2026)
passed on the 13 ETFs in 2000–2015 (+0.49% a trade over drift, t 2.66),
fell short since (+0.33%, t 1.91), and beat its low-VIX trades in both;
30 other stored symbols made +0.69% (t 2.94) at high VIX, reported only.
This tests it on ETFs never used with RSI(2), under the rules above.
It follows up a lead from a batch of four, so it is the fifth test
counted against that lead: **one-sided p ≤ 0.01** (t ≥ 2.33).

The high-VIX signal is market-wide, so these funds will mostly enter on
the days the 13 ETFs did, and what the market did next drives much of
the result. A pass is weaker evidence than it would be on new dates.
For that reason the US size and style funds, which largely repeat SPY,
QQQ and IWM, are reported but not judged.

- **Data:** Schwab daily bars, fetched with `bars --store` (REST, safe
  beside the recorder) and scanned for bad prints as before (`bad` bars
  left out, `wick` bars cut to the body). Dividends from Yahoo's history,
  as for SPY and TLT. The VIX is the CLOSE column of Cboe's
  `VIX_History.csv` (cdn.cboe.com, downloaded Dec 13 2026).
  - **Judged:** every iShares single-country fund listed by the end of
    2000: EWA, EWC, EWD, EWG, EWH, EWI, EWJ, EWK, EWL, EWM, EWN, EWO,
    EWP, EWQ, EWS, EWT, EWU, EWW, EWY, EWZ; and the four sector SPDRs
    stored but never run with RSI(2): XLB, XLI, XLP, XLY (used only in
    the 200-day test).
  - **Reported only:** the US size and style funds IJR, IVE, IVW, IWB,
    IWD, IWF, IWN, IWO, IWP, IWR, IWS, IYR, MDY. IJH is left out: it holds
    the same S&P 400 as MDY.
  - Days with zero volume are treated as missing: no signal is read
    from them, and an entry or exit due on one moves to the next day
    with volume.
  - A fund whose bars start after 2000 joins from its 201st bar; one
    Schwab does not serve is left out and listed. All of these funds
    still trade; a fund of the same kind that closed since 2000 would be
    missing. No iShares country fund of that age is known to have
    closed, so the bias should be small.
- **Dividends:** the bars carry splits but not dividends, and the
  country funds pay large ones (often 2–5% at once, mostly in June and
  December). An ex-date drop could make a false RSI(2) signal and book
  the payout as a loss. So the closes have dividends added back on their
  ex-dates (a total-return series), and RSI(2), the 200-day average, the
  5-day average and the drift are computed from it. A trade is credited
  a dividend whose ex-date falls after its entry day and on or before its
  exit day. Kestrel's live RSI uses raw closes, so it would need the same
  adjustment before this ran live.
- **The rule:** Test D's high-VIX rule exactly (RSI(2) ≤ 10 above the
  200-day average with the VIX closing at 20 or above on the signal day;
  buy the next open, sell the next open after a close at or over the
  5-day average or an RSI(2) of 90), each gate run as its own rule.
- **Costs:** 10 bps a side on the country funds, which trade far less
  than the ETFs measured at the open (XLK and XLV already had 8–9 bps
  full spreads in the first minute); 5 bps a side on the sector SPDRs.
- **Measure:** each trade over drift (its fund's average daily
  close-to-close total return over its own span in the period × days
  held), the average a trade with its t clustered by entry day; trades
  across a gap over 7 days left out.
- **Periods:** pooled Jan 2000 – Nov 2026 (judged); P1 2000–2015 and P2
  2016 – Nov 2026 reported.
- **Power check, before any trade's return is computed.** It uses only
  counts and the funds' unconditional price behaviour, nothing that
  depends on the signal.
  - **Expected effect:** the 13 ETFs since 2016 made +0.33% net of 5 bps
    a side, about +0.43% before costs. The expected effect is +0.43%
    less twice the trade-weighted average cost a side of the judged
    funds' high-VIX trades (counted, not measured). It is not raised for
    the country funds' higher volatility, though a bounce may scale with
    it; that would make the check easier to pass.
  - **Standard error:** on the 13 ETFs, 2000 – Nov 2026, the high-VIX
    trades' clustered error was 0.128% (890 trades, 398 entry days). It
    is scaled to the judged funds by the ratio of
    σ × √(Σ m(1 + (m − 1)ρ)) / n, new over old, where m is the trades on
    each entry day, n the trades, σ the funds' average standard deviation
    of daily close-to-close total returns, and ρ their average pairwise
    correlation of those returns, both taken over the days of 2000 – Nov
    2026 when the VIX closed at 20 or above (funds move together more in
    selloffs, when this rule trades). Higher
    volatility raises the error; more funds a day that move less
    together lower it.
  - If (2.33 + 0.84) × that error is over the expected effect, the test
    stops there, untested, and nothing else is computed.
- **Pass:** pooled high-VIX trades on the judged funds above drift with
  clustered t ≥ 2.33; above the low-VIX rule's trades on average; and
  neither P1 nor P2 with a high-VIX estimate below zero at t ≤ −1.
- **Reported:** high − low with its clustered t; the trades whose entry
  day was not a high-VIX entry day for any of the 13 ETFs (the only
  truly unseen part); the country funds and the sector SPDRs apart; the
  US size and style funds; costs of 5 and 20 bps a side; signals on raw
  closes; thresholds 25 and 30; each year; the baseline's own trades
  split by the signal day's VIX.

**Seen before:** RSI(2) at high VIX on the 13 ETFs and the 30 other
stored symbols, and so most of the entry days. Not seen: any of these
funds with RSI(2), or any bar of the 33 not yet stored.

**Found while running:**
- **Schwab's history subtracts some distributions as a flat dollar
  amount.** For nine of the funds compared with Yahoo's daily closes,
  every Schwab price before a late-December payout is lower by a fixed
  sum, which often matches that payout to the cent (EWJ $3.061 before Dec
  16 2025, EWG $0.247 before Dec 30 2021, XLV $0.666 before Dec 30 2019).
  A flat subtraction, unlike a ratio, overstates every earlier daily
  move. Over 2000 to each change it overstated them by a median of 33%
  on EWM (up to 160%; $9.60 before Dec 21 2015), 6.6% on EWJ, 6.3% on
  XLE (up to 22%), 3.1% on IVW, 2.1% on XLV, 1.0% on EWG, 0.7% on EEM
  and 0.5% on EWW and EWZ. EEM, XLE and XLV are among the 13 ETFs, so
  every earlier test on them used slightly stretched prices before 2020;
  for those three the stretch is small next to the effects tested, but
  it has not been rerun. The other 41 funds match Yahoo within a cent on
  all but a few days. For this test the offsets were added back (the
  median Yahoo − Schwab difference over the 41 shared days around each
  day, where it is at least 1.5 cents) before the dividends were added.
  A scan of all 85 stored Schwab daily series afterwards found the same
  offsets on F ($0.18 before Feb 15 2024) and PFE ($0.03 before Nov 17
  2020), and no others; see
  [#95](https://github.com/trprice/kestrel/issues/95).
- No fund had a zero-volume day. Schwab served all 33 from 1999 or
  from their launch (2000; IWP, IWR and IWS in 2001).

**Results (Dec 15 2026): stopped at the power check, untested.** Only
counts and the funds' price behaviour on days the VIX closed at 20 or
above were computed; no trade's return was.

| | 13 ETFs (Test D) | 24 judged funds |
|---|---|---|
| High-VIX trades, 2000 – Nov 2026 | 890 | 1,649 (1,277 in country funds) |
| Entry days | 398 | 537 (265 shared with the 13) |
| Daily standard deviation, VIX ≥ 20 | 1.96% | 2.16% |
| Average pairwise correlation, VIX ≥ 20 | 0.48 | 0.67 |
| Clustered standard error a trade | 0.128% (measured) | 0.146% (scaled) |

The smallest effect the test could detect is (2.33 + 0.84) × 0.146% =
0.464% a trade; the expected effect is 0.43% less twice the average
cost (8.9 bps a side) = 0.253%. It would fail even at p ≤ 0.05 alone
(0.363%). Nearly twice the trades give a larger error than the 13 ETFs
had: they bunch onto fewer days per trade, and in selloffs the country
funds move together more (0.67) than the 13 did with TLT and GLD among
them (0.48). More funds on the same dates cannot test this rule; only
new dates can.

### Opening-range breakout on stocks in play (planned and run Dec 15 2026)

Zarattini, Barbon and Aziz, "A Profitable Day Trading Strategy For The
U.S. Equity Market" (SSRN 4729284, Feb 2024), trade a 5-minute
opening-range breakout on the 20 US stocks each day with the highest
opening volume against their own recent opening volume ("stocks in
play"). Over 2016–2023 they report 41.6% a year, Sharpe 2.81, net of a
$0.0035-a-share commission and no other cost. Trades with relative volume
of at least 100% made +0.08R on average, at 30 times or more +0.38R (R:
the stop distance; their Figure 4). This tests the rule on Databento's
data, with costs. A test run alone, no others pending: **one-sided
p ≤ 0.05** (t ≥ 1.645).

- **Data:** Databento's Nasdaq feed (XNAS.ITCH), every symbol, May 2018 –
  Nov 2026: daily bars ($31) first, for the power check; 1-minute bars
  only if it passes (about $80–135 more, a separate purchase). The feed
  has Nasdaq's own trades only, so its opens, volumes and ranges differ
  from the consolidated tape's; the volume filter is scaled to it (below).
  Symbols are not split into stocks and ETFs (that needs the $243
  definitions); funds meeting the filters stay in.
- **The rule, as the paper's:** each day, symbols with an opening price
  over $5, a 14-day average volume of at least 1,000,000 shares
  (consolidated) and a 14-day ATR over $0.50; of those whose first 5
  minutes' volume is at least their 14-day average for the same 5 minutes,
  the 20 highest by that ratio. Up in the first 5 minutes: a buy stop at
  their high; down: a sell stop at their low; unchanged: no trade. A stop
  loss at 10% of the ATR from the fill; otherwise out at the close. Fills
  at the stop level, or at the next bar's open if it gaps through.
- **Volume scaling:** the 1,000,000-share filter becomes 1,000,000 × the
  median ratio of Nasdaq to consolidated daily volume over the stored
  Schwab stocks (AAPL, AMD and the rest, whose Schwab volumes are
  consolidated), May 2018 – Nov 2026. A count, set before anything else.
- **Costs:** 5 bps of price a side, entry and exit (Schwab charges no
  commission; this stands for spread and slippage on a stop order a few
  minutes after the open); 2 and 10 bps reported.
- **Measure:** each trade's net result in R (dollars over the stop
  distance), averaged a trade, with its t clustered by day. Reported: the
  paper's portfolio (1% of equity risked a trade, at most 4 times
  leverage), its Sharpe, and longs and shorts apart.
- **Periods:** pooled May 2018 – Nov 2026 (judged). Reported: May 2018 –
  2023, inside the paper's sample, and 2024 – Nov 2026, after it.
- **Power check, from the daily bars only, before any minute bar is
  bought.** Counts and price behaviour only:
  - **Candidates:** each day, the 20 symbols passing the price, volume and
    ATR filters with the highest whole-day volume against their 14-day
    average (a stand-in for the opening ratio, which needs minute bars).
  - **Expected effect:** +0.08R (the paper's smaller figure, already net
    of its commission) less the candidates' average round-trip cost in R,
    2 × 5 bps × price / (0.1 × ATR).
  - **Standard error:** n = 20 a day × trading days × 0.5 (half the
    orders assumed to fill); the spread of a trade's R taken as the
    standard deviation of max(−1, ±(close − open) / (0.1 × ATR)) over the
    candidates; the day's trades assumed to move together as much as the
    candidates' open-to-close returns did (their average pairwise
    correlation, ρ), so SE = sd × √(1 + 19 × 0.5 × ρ) / √n. Mixing longs
    and shorts would lower ρ; this is the cautious side.
  - If (1.645 + 0.84) × SE is over the expected effect, or the expected
    effect is not above zero, the test stops there, untested, and no
    minute data is bought.
- **Pass:** pooled trades above zero in R with clustered t ≥ 1.645, and
  neither period with an estimate below zero at t ≤ −1.

**Seen before:** nothing of this rule or these data; the paper's sample
overlaps May 2018 – 2023.

**Found while running:**
- **Databento's daily bars cover the whole UTC day, pre-market and
  after-hours included.** Their open is the first trade after midnight
  UTC (near the prior evening's last price), and their high and low span
  the extended sessions. AAPL on Nov 2 2026: Databento open 343.92, low
  323.01; Schwab's regular-session open 342.67, low 335.82. So the ATR
  here is wider than the regular session's, which makes the cost in R
  look smaller than it is, and (close − open) includes the overnight
  move, which widens the spread of R.
- **Splits:** Databento's volumes are as traded, Schwab's are adjusted
  for later splits, so the Nasdaq-to-consolidated ratio reads low for
  NVDA (0.018), TSLA, AMZN and GOOGL. The median over the 20 stocks
  (0.113) is the pre-registered figure; a higher, truer ratio would raise
  the volume filter toward larger stocks, whose ATR is smaller against
  their price, raising the cost in R.
- Databento refuses an all-symbols request with symbol names through its
  direct endpoint (nothing billed); the batch endpoint serves it at the
  same $31. Eight rows had no prices and were skipped.

**Results (Dec 15 2026): stopped at the power check, untested; no
minute data bought.**

| | |
|---|---|
| Symbols; trading days | 24,286; 2,297 |
| Volume filter | 1,000,000 × 0.113 = 113,127 Nasdaq shares |
| Symbols passing the filters a day (median) | 1,567 |
| Candidates a day (median); days with fewer than 20 | 20; 155 |
| Trades assumed (half of the candidates) | 21,428 |
| Round-trip cost in R at 5 bps a side: mean, median | 0.268, 0.218 |
| Expected effect at 5 bps a side (2 bps) | −0.188R (−0.027R) |
| Spread of R; within-day correlation | 17.9; 0.013 |
| Standard error; smallest detectable effect | 0.130R; 0.323R |

The expected effect is below zero, so the test stops on that alone. The
stop sits at 10% of the ATR, about 0.4% of the price for a typical
candidate, so 5 bps a side costs about a quarter of the risk on every
trade, three times the paper's +0.08R; even 2 bps a side takes all of
it. Starting from the paper's best figure instead (+0.38R, relative
volume of 30 times or more) leaves about +0.11R at 5 bps (the average
cost of 0.27R; candidates at 30 times may differ), still under the
0.32R the test could detect. The paper's result rests on its having no
cost beyond about a basis point of commission; the paper's numbers
themselves were not tested.

### Connors RSI(2) on BTC and ETH, daily and 4-hour (planned and run Dec 15 2026)

Connors RSI(2) with the 200-day filter is the one mean-reversion rule
that has come close on stocks and ETFs ([Daily stock setups against
holding](#daily-stock-setups-against-holding), [on ETFs before
2016](#connors-rsi2-on-etfs-before-2016-planned-and-run-dec-10-2026)).
It has never been run on crypto bars longer than a minute: the only
crypto mean-reversion runs are `eth_mr` on 1-minute bars (paper runs 74
and 76, losing) and the RSI(14) band example on BTC/USDT hourly (−2.27%,
not a test). This asks whether the rule works on BTC and ETH over days
or 4-hour spans. A script screen; a pass earns a paper run, not money.

**Family:** a follow-up of the RSI(2) lead, since its expected effect
comes from the stock and ETF results. It is counted with every
pre-registered test that bore on that rule and the batches they ran in:
[ETFs before 2016](#connors-rsi2-on-etfs-before-2016-planned-and-run-dec-10-2026)
(1), the batch with [limit
entries](#three-structural-variations-a-4-hour-trend_ensemble-a-btc-gate-on-altcoins-and-limit-entries-for-rsi2-planned-and-run-dec-15-2026)
(3), the batch with [the high-VIX
rule](#end-of-month-buying-of-long-treasuries-and-rsi2-when-the-vix-is-high-planned-and-run-dec-15-2026)
(4), [the new
ETFs](#rsi2-when-the-vix-is-high-on-etfs-not-yet-used-planned-and-run-dec-15-2026)
(1) and these two versions: eleven, so each version needs **one-sided
p ≤ 0.0045** (t ≥ 2.61).

**Prior:** weak. Crypto's own results run the other way at these
horizons: the 10-day breakout passed on Kraken in 2015–2021, and buying
the week's three worst coins failed (p = 0.92). The stock figure is also
the best of many daily setups tried.

- **Data:** Kraken BTC/USD and ETH/USD from the database, bad bars out
  and wicks clamped (`bar_flags`). **Daily:** Kraken's daily bars (UTC
  days). **4-hour:** Kraken's 1-hour bars grouped into 4-hour bars from
  00:00 UTC, as in [the 4-hour Donchian
  test](#the-posted-btc-donchian-breakout-on-4-hour-bars-planned-and-run-dec-14-2026):
  a 4-hour bar is built from the hours it has, and a span with none is
  skipped. Earlier bars warm up the averages.
- **Periods:** **A** Jan 2016 – Dec 2017, **B** Jan 2018 – Dec 2021,
  **C** Jan 2022 – Sep 30 2026 (the hourly bars end there; the daily
  version ends there too). Judged pooled, as the rules require; each
  reported.
- **The rule, `mean_reversion`'s Connors settings, counted in bars:**
  RSI(2) (Wilder's) at 10 or under at a close above the 200-bar average;
  buy at the next bar's open; sell at the next open after a close at or
  above the 5-bar average or at an RSI(2) of 90 or more. No stop and no
  holding limit, as on stocks. One position a coin; the coins trade
  independently. A signal after a gap of more than 3 days (daily) or 12
  hours (4-hour) in a coin's bars is skipped, and a trade held across
  such a gap is left out.
- **The 4-hour version is a different rule, not Connors's on a faster
  clock:** its 200 bars are a trend filter of about 33 days and its 5
  bars an exit average of 20 hours. A result there says nothing about
  the daily rule.
- **Starts:** BTC from Jan 2016; ETH once its 200-day average is ready
  (about late Feb 2016) on daily bars, from Jan 2016 on 4-hour bars.
- **Costs, judged at the venue where each coin would trade:** Binance.US
  from Jan 15 2027, market orders at its VIP 1 taker rate: **BTC 2.5 bps
  a side, ETH 40 bps a side**. A pass that needs a cost no venue offers
  earns nothing. Reported: 10 bps a side on both (the earlier crypto
  tests' cost) and 80 bps (the Kraken account's taker).
- **Measure:** each trade's net return over drift (the coin's average
  close-to-close return a bar in that period times the bars held),
  averaged a trade over both coins, with t clustered by entry day (the
  calendar day of the entry, for both versions).
- **Power check, before any trade is simulated.** Counts and price
  behaviour only:
  - **Expected effect:** the smaller of the earlier RSI(2) results over
    drift, +0.14% a trade on 35 stocks (2016–2026) and +0.20% on 13 ETFs
    (2008–2015), each divided by its own symbols' average daily
    volatility (standard deviation of daily close-to-close returns over
    the same years) to put it in units of volatility; that number times
    BTC and ETH's average volatility a bar in A–C (daily, or 4-hour for
    that version); less 10 bps for the extra cost of a round trip (those
    results paid 5 bps a side), with each coin's own cost above in place
    of 10 bps: nothing taken off for BTC (its 2.5 bps a side is under
    the 5 those results paid; the saving is not added), 70 bps for ETH. A reversal is a share of
    the move, so it is scaled to the bars' volatility; the unscaled
    figure, which is smaller, is reported.
  - **Standard error:** n is the number of signals over A–C, counted from
    closes alone (RSI, averages, gaps); each trade's spread is the coin's
    volatility a bar, measured over the 20 bars before each signal (the
    rule enters after falls, when volatility runs high; prices before the
    entry only), times √(the average bars held), the holding period
    counted from the exit rule's closes; the day's trades assumed to move
    together as much as BTC and ETH's daily returns do (their
    correlation, ρ), so SE = sd × √(Σ m(1 + (m − 1)ρ)) / n over entry days
    with m trades each.
  - The expected effect and the error are each computed for the two
    coins pooled, trades weighted by count.
  - If (2.61 + 0.84) × SE is over the expected effect, or the expected
    effect is not above zero, that version stops there, untested.
  - **Expected to stop:** at about 4% a day for crypto against 2% for
    stocks, the daily version's effect is near +0.28% before costs, and
    a trade's spread near 8%; passing would need thousands of trades
    against perhaps 150. The check is run all the same, since it costs
    nothing and records why.
- **Pass (each version):** pooled trades over drift above zero with
  clustered t ≥ 2.61, and no period with an estimate below zero at
  t ≤ −1.
- **Reported:** each coin and each period; the version without the
  200-bar filter; the share of bars in the market; the same rules on
  Binance.US's daily BTC/USDT and ETH/USDT bars, 2022 – Sep 30 2026.

**Seen before:** Kraken's BTC and ETH bars in every crypto trend and
breakout test; RSI(2)'s results on stocks and ETFs. Not run: RSI(2) on
any crypto bar longer than a minute.

**Found while running (Dec 15 2026):**
- **The 35 symbols** are the 43 stored stocks and ETFs less the 8 added
  for later tests (BIL, COIN, DKI, IBIT, IEF, PLTR, SHY, SPYM). Their
  volatility, and the 13 ETFs', is from Yahoo's daily closes
  (split-adjusted), which avoids Schwab's flat-dollar offsets
  ([#95](https://github.com/trprice/kestrel/issues/95)).
- **Volatility before signals is not higher** than on ordinary bars:
  0.99× and 1.00× on daily bars, 0.90× and 0.98× on 4-hour bars (BTC,
  ETH). The 200-bar filter takes signals only in uptrends, which are
  calmer; the dips it buys are short. The change made after review did
  not move the error.
- **Gaps:** no signal fell after one; one ETH 4-hour trade crossed one
  and is left out.
- Bars held are counted from closes alone: in at the open after the
  signal, out at the open after the exit close. A signal while a coin is
  held is ignored.

**Results (Dec 15 2026): both versions stop at the power check,
untested.** No trade return was computed. Script: `power.py` (counts,
closes and volatility only).

The earlier results in units of volatility: +0.14% on the 35 symbols
(daily volatility 1.79%) is 0.078 of a day's move; +0.20% on the 13 ETFs
(1.56%) is 0.129. The smaller, 0.078, is used. BTC and ETH's daily
returns correlate at 0.64.

| Version | Coin | Volatility a bar | Trades | Held (bars) | Expected a trade | Unscaled |
|---|---|---|---|---|---|---|
| Daily | BTC | 3.49% | 97 | 3.7 | +0.27% | +0.14% |
| Daily | ETH | 5.05% | 91 | 3.8 | −0.31% (less 70 bps) | −0.56% |
| 4-hour | BTC | 1.42% | 524 | 4.2 | +0.11% | +0.14% |
| 4-hour | ETH | 2.06% | 514 | 4.3 | −0.54% (less 70 bps) | −0.56% |

| Version | Trades (entry days) | Spread a trade | SE | Expected, pooled | Could detect |
|---|---|---|---|---|---|
| Daily | 188 (165) | 8.32% | 0.652% | **−0.01%** | 2.25% |
| 4-hour | 1,038 (805) | 3.47% | 0.122% | **−0.21%** | 0.42% |

- **ETH's cost alone stops both:** 40 bps a side is more than the scaled
  effect on any of its bars, so the pooled expectation is at or below
  zero.
- **BTC alone (reported only) would stop too:** about +0.27% expected
  against about 2.3% detectable on daily bars (97 trades), and +0.11%
  against about 0.40% on 4-hour bars. On daily bars it would need about
  7,000 trades; two coins over ten years give under 200.
- Closed. RSI(2) on crypto at these bars cannot be judged from Kraken's
  history of one or two coins; a wider list would add coins that move
  together on the same days, as the [new ETFs](#rsi2-when-the-vix-is-high-on-etfs-not-yet-used-planned-and-run-dec-15-2026)
  did. No paper run.

### Intraday momentum on BTC at Binance.US's fees from Jan 15 2027 (planned and run Dec 16 2026)

[Intraday momentum](#intraday-momentum) found on 11 pairs' 30-minute
bars (Binance.US, 2022–2026) that the US session so far predicts its
last hour by +3.84 bps, and by +8.5 bps on the strongest fifth of days:
short of the 14 bps of costs then assumed. From Jan 15 2027 Binance.US
charges BTC pairs 0.015% maker and 0.025% taker (VIP 1), and BTC/USDT's
quoted spread there is about a tick (mean 0.12 bps on weekdays 15:00–17:00
New York time, Nov 6–9 2026 recordings). This tests the strong-day signal
on BTC alone, long only, at that cost. A script screen; a pass earns a
paper run, not money.

**Family:** a follow-up of the intraday momentum lead, counted with
[the eight-ETF test](#market-intraday-momentum-on-eight-etfs-planned-and-run-dec-12-2026)
(two signals) that followed the same lead: three, so **one-sided
p ≤ 0.0167** (t ≥ 2.13).

**Prior:** weak. On the eight ETFs, long only from 15:30 worked in
2018–2022 and has reversed since 2023; holding BTC at a fixed time of day
(21:00–23:00 UTC) made at best 4 bps a day. The +8.5 bps is from a
fifth chosen after the fact, over 11 pairs and both directions.

- **Data (judged):** Kraken BTC/USD 1-hour bars from the database, bad
  bars out, **Jan 2016 – Dec 2021**: data the lead never used. Earlier
  bars warm up the threshold.
- **Days:** NYSE trading days (the days SPY has a daily close on Yahoo),
  less the early closes (the day after Thanksgiving, and Jul 3 and
  Dec 24 when they trade). Hours are New York time, daylight saving
  included.
- **The rule:** S = BTC's return from 10:00 to 15:00 (the close of the
  09:00 hour bar to the close of the 14:00 bar). A day is strong if |S|
  is at or above the 80th percentile of |S| over the previous 250 days
  (trailing, no look-ahead). On a strong day with S > 0, buy at 15:00
  (the 15:00 bar's open) and sell at 16:00 (its close). No other day
  trades. A day missing any of the bars from 09:00 to 15:00 is skipped.
- **Costs:** 2.5 bps a side (the taker fee) and 0.06 bps (half the
  spread) a side: 5.1 bps a round trip. Reported: 1.5 bps a side (maker
  entries and exits, if they filled), 0, and 10 bps a side.
- **Measure:** the average net return a trade, t over trades (one a
  day, so no clustering). One hour of BTC's drift is under 0.1 bps and is
  not taken off; it is reported.
- **Power check, before any trade is simulated.** Counts and price
  behaviour only:
  - **Expected effect:** +8.5 bps (the lead's strong-day figure, the
    only one for this rule) less 5.1 bps of cost: **+3.4 bps**.
  - **Standard error:** n is the number of trade days in 2016–2021,
    counted from closes up to 15:00 alone; each trade's spread is the
    standard deviation of BTC's five hourly returns from 10:00 to 15:00
    that day (prices before the entry only; strong days are volatile
    days), as a root mean square over the trade days; SE = that / √n.
  - If (2.13 + 0.84) × SE is over +3.4 bps, the test stops there,
    untested.
- **Pass:** the average net return a trade above zero with t ≥ 2.13 over
  2016–2021, and neither 2016–2018 nor 2019–2021 below zero at t ≤ −1.
- **Reported:** every day with S > 0 (not only strong ones); the last
  half-hour (15:30–16:00) from Binance.US's 30-minute bars, 2022–2026;
  Kraken 2022 – Sep 2026 and Binance.US BTC/USDT 1-hour bars 2022 –
  Dec 2026, both seen by the lead; shorts on strong days with S < 0,
  which Kestrel cannot place on spot.

**Seen before:** Kraken's BTC hourly bars in the 4-hour Donchian and
the 1-hour fills of the 10-day breakout, not at these hours; the lead's
Binance.US pairs 2022–2026. Not run: this signal before 2022.

**Found while running (Dec 16 2026):**
- **The threshold warmed up late.** Kraken's BTC hourly bars before 2016
  are mostly gappy: only 19 days in 2014 and 38 in 2015 have every bar
  from 09:00 to 15:00, against 242–251 a year from 2016. The trailing
  250 days were not full until late 2016, so 2016 has 1 trade day. The
  rule was not changed; a full 2016 would add perhaps 25–30 trades and
  lower the detectable effect by about a tenth.
- **Strong days are volatile days:** BTC's hourly moves from 10:00 to
  15:00 average 96 bps on all days and 168 bps on trade days, so the
  pre-entry volatility the plan asked for matters here (1.7 times).
- **The spread** in the Nov 2026 recordings is about a tick on BTC/USDT
  (median 0.00 bps, mean 0.12 bps at 15:00–17:00 on weekdays), so the
  cost is almost all fee.

**Results (Dec 16 2026): stopped at the power check, untested.** The
15:00–16:00 return was never read. Script: `power_im.py` (counts and
prices to 15:00 only).

| | 2016–2021 |
|---|---|
| NYSE days with every bar | 1,486 |
| Trade days (strong, S > 0) | 147 (2016 1, 2017 52, 2018 15, 2019 23, 2020 27, 2021 29) |
| Hourly volatility before entry, trade days | 168 bps |
| Standard error | 13.9 bps |
| Could detect | **41.2 bps** |
| Expected (+8.5 less 5.1 of cost) | **+3.4 bps** |

- **Twelve times short.** At this spread it would need about 21,600
  trades; one coin gives about 30 a year. Even the lead's whole +8.5 bps
  before any cost is a fifth of what the test could see.
- Closed. Low fees do not rescue this signal on BTC: an hour of BTC on a
  strong day moves about 1.7%, so a few bps of edge, if there is one,
  cannot be found in any history BTC has. No paper run.

### Stocks near their 52-week high, on every Nasdaq-traded symbol (planned and run Dec 16 2026)

George and Hwang, "The 52-Week High and Momentum Investing" (Journal of
Finance 59, Oct 2004), rank stocks each month by their price over their
highest price in the past 12 months. Over Jul 1963 – Dec 2001 (all CRSP
stocks) the 30% nearest their high beat the 30% furthest from it by
**+0.45% a month (t = 2.00)**, each held 6 months (Table I: winners
1.51%, losers 1.06%); excluding Januaries the gap is 1.23% (t = 7.06),
and in Januaries −8.27% (Table II). Kestrel trades long only, so this
tests the winners against all eligible stocks. A test run alone, not a
follow-up of any lead (nothing here has ranked stocks by their 52-week
high): **one-sided p ≤ 0.05** (t ≥ 1.645). A script screen; a pass earns
a pre-registered paper run, not money.

- **Data:** the Databento Nasdaq daily file already bought (XNAS.ITCH
  `ohlcv-1d`, every symbol, May 1 2018 – Nov 30 2026; see [the
  stocks-in-play test](#opening-range-breakout-on-stocks-in-play-planned-and-run-dec-15-2026)).
  Nasdaq trades every US listing, so NYSE stocks are in it; so are ETFs,
  which cannot be told apart without the definitions and stay in.
  Prices are Nasdaq's own trades and include extended hours; rows with an
  empty open or close are dropped.
- **Splits:** the bars are not adjusted. A day-to-day close ratio within
  3% of 2, 3, 4, 5, 8, 10, 20, 1.5 or the inverse of any of them is taken
  as a split, and earlier prices are divided by that factor. The count is
  reported, with the largest moves left in.
- **Eligible at each month end:** a close of at least $5; closes on at
  least 240 of the last 252 trading days; a 14-day average of at least
  113,127 shares on Nasdaq (1,000,000 consolidated, scaled as in the
  stocks-in-play test).
- **The rule, the paper's:** at each month's last close, rank the
  eligible symbols by that close over their highest close of the last
  252 trading days (closes, since the bars' highs include extended
  hours). **Winners:** the top 30%. Each month's winners are held,
  equally weighted, for the next 6 months; a month's return is the
  average of the 6 cohorts formed in the previous 6 month ends, as in the
  paper (no month skipped). **Benchmark:** the same, holding every
  eligible symbol of each cohort.
- **Delistings:** a symbol with no close at a month end earns its return
  to its last close, then nothing; this flatters both sides alike.
- **Costs:** 10 bps a side on the winners' monthly turnover (the share of
  the winner book bought plus sold as cohorts roll), none on the
  benchmark (an index fund). 5 and 25 bps reported.
- **Measure:** the monthly return of winners less the benchmark, net,
  Jun 2019 – Nov 2026 (the first cohort needs 252 days of closes), with a
  Newey–West t (6 lags, as the cohorts overlap).
- **Power check, before any holding return is computed.** Counts, ranks
  and published figures only:
  - **Expected effect:** half the paper's +0.45% (the winners against
    all stocks, if winners and losers sit evenly either side, since the
    paper does not give its middle 40%), **+0.225% a month**, less 10
    bps a side times the winners' monthly turnover, counted from the
    ranks.
  - **Standard error:** the paper's winner-less-loser spread a month,
    0.45 / 2.00 × √462 (its months), halved as above; scaled by the
    ratio of the standard deviation of Ken French's momentum factor
    (`Mom`) over Jun 2019 – Oct 2026 to the same over Jul 1963 – Dec
    2001; divided by √(the test's months). Overlap is in the paper's t
    already.
  - If (1.645 + 0.84) × SE is over the expected effect, the test stops
    there, untested.
- **Pass:** winners less the benchmark, net, above zero with Newey–West
  t ≥ 1.645, and neither Jun 2019 – Dec 2022 nor Jan 2023 – Nov 2026
  below zero at t ≤ −1.
- **Reported:** the losers (bottom 30%) and winners less losers;
  Januaries apart; a one-month skip; the count of eligible symbols and
  winners a month; turnover.

**Seen before:** the file's daily bars, for the stocks-in-play power
check (counts and volatility only). No return of any symbol over a
month has been computed from it. Kestrel's 35 stocks were tested on
daily setups and breakouts, never ranked by their 52-week high.

**Found while running (Dec 16 2026):**
- **Thin UTC days.** Databento's daily bars are UTC days, so after-hours
  trades late on a Friday or before a holiday become a bar dated the
  next day: 154 such days, mostly Saturdays in winter, with 100–550
  symbols against about 9,400 on a trading day. Counted as trading days
  they shortened the 252-day window and failed most symbols on the
  240-day rule (as few as 75 eligible in a month). Fixed: a trading day
  is one with at least half the median count of symbols, and the thin
  days' bars are dropped. The $5 rule was also reading split-adjusted
  closes; fixed to the day's actual close. Both are bugs, fixed before
  the check was read.
- **The split rule catches too much:** 4,002 "splits" on 1,897 of the
  5,610 symbols ever eligible (25,232 across all symbols), several times
  the real number; a 3% band around 1.5, 2 and 3 also takes large
  ordinary moves. Ranks are barely affected, so the check stands, but a
  backtest would need real split dates (Databento's definitions, $243,
  or Yahoo's lists).
- **Counts:** 1,908 eligible symbols a month (median; 1,460–2,439),
  572 winners; the winner book turns over 19.9% a month.
- **The momentum factor** is a little more volatile now than then: Ken
  French's `Mom` has a monthly standard deviation of 4.46% in Jun 2019 –
  Oct 2026 against 3.95% in Jul 1963 – Dec 2001 (ratio 1.13).

**Results (Dec 16 2026): stopped at the power check, untested.** No
holding return was computed. Script: `power.py` (counts, ranks, turnover
and published figures).

| | |
|---|---|
| The paper's winners less losers, a month | +0.45%, t = 2.00 over 462 months: spread 4.84% |
| Winners less all, now (half, × 1.13) | spread 2.73% a month |
| Months, Jun 2019 – Nov 2026 | 90 |
| Standard error | 0.287% |
| Could detect | **0.714% a month** |
| Expected (+0.225% less 0.020% of turnover cost) | **+0.205% a month** |

- **Three and a half times short.** It would need about 1,090 months,
  some 90 years; the paper itself needed 38 years to reach t = 2.00 on
  the wider winners-less-losers spread. More stocks do not help: the
  error is the whole winner book moving against the market, not single
  names. Costs are not the issue (+0.175% even at 25 bps a side).
- Closed. Eight years of any data set cannot judge a monthly
  cross-sectional effect of this size; only a long history (CRSP, or
  Ken French's portfolios sorted on prior returns, which cover momentum
  but not the 52-week high) could. No paper run.

### A viewer's 5-minute trend breakout on Nasdaq-100 futures, 2010–2019 (planned and run Dec 16 2026)

A YouTube video ("A Viewer Built a Day Trading Strategy I Couldn't
Break") tests a viewer's intraday rule for Nasdaq index futures on
5-minute bars. On CME Nasdaq futures' 1-minute bars, January 2020 –
November 2026, with a tick of slippage a fill plus commission, it reports
1,020 trades and **+197R (+0.19R a trade)**, a profit factor of 1.40 and
every year positive. Also reported: +60R median with the same trades in
random directions (best of 100: +131R); all 80 nearby settings
profitable; +157R at a full point of slippage a fill; +270R holding to
15:55 without the trailing stop; S&P 500 +135R, Dow +47R, Russell 2000
−104R; 40% winners, median trade −0.44R, −48R without the best 5% of
trades. The viewer built the rule on CFD prices over 2020–2025, so the
whole reported sample is in-sample but for 2026. Nothing before 2020 was
tested, and this tests that. A test run alone, no others pending:
**one-sided p ≤ 0.05** (t ≥ 1.645).

**Prior:** weak to fair. The noise band is Zarattini, Aziz and Barbon's
("Beat the Market", 2024), whose intraday momentum is published; but the
random-direction result says about a third of the +197R came from the exit
shape and the Nasdaq's rise, not the signal, and the Russell lost.

- **Data:** Databento CME Globex (GLBX.MDP3) 1-minute bars of NQ, the
  front contract by volume (`NQ.v.0`), **June 6 2010 – December 31 2019**
  (3,146,311 bars; quoted at $11.49, a purchase to be approved before it
  is made). None of it was seen by the video or by Kestrel. Times are New
  York, daylight saving included; 5-minute bars are built from the
  1-minute bars of the regular session, 09:30–16:00, labelled by their
  start.
- **Days:** a day trades if it has 1-minute bars at 09:30 and 15:55 and
  every 5-minute bar from 09:30 to 15:55 has at least one minute (so early
  closes drop out). No trade on a day the front contract changes, nor the
  day after (the indicators would mix two contracts).
- **Indicators**, on the regular-session 5-minute bars, carried across
  days (the source does not say which bars or which average; these are
  the choices made here, before any data):
  - the 16-bar simple moving average of closes, rising if above its value
    a bar earlier;
  - the efficiency ratio over 20 bars: |close − close 20 bars before| /
    the sum of the 20 absolute bar-to-bar changes;
  - ATR(14): the 14-bar simple average of the true range;
  - the noise band, as Zarattini, Aziz and Barbon's: for a bar ending at
    time t, σ_t = the mean of |close at t / that day's 09:30 open − 1| over
    the previous 14 trading days; upper = max(today's open, the previous
    day's 16:00 close) × (1 + σ_t), lower = min(the same two) × (1 − σ_t).
- **Entry** (all must hold at a 5-minute bar's close, the bar ending
  between 09:40 and 15:00): long if the close is above the rising 16-bar
  average, above the highest high of the 8 bars before it, and above the
  upper band, with the efficiency ratio over 0.40; short mirrored (below a
  falling average, below the lowest low of the previous 8, below the lower
  band). Filled at the next 1-minute bar's open. **At most one trade a
  day**, the day's first signal (the reported 1,020 trades in about 1,740
  days fit this; the source does not say).
- **Exits**, checked on 1-minute bars: a stop at 2 × ATR(14) of the signal
  bar from the entry; a trailing stop at 3.5 × ATR(14) (of the last
  completed 5-minute bar) below the highest high since entry (above the
  lowest low for shorts), moved only toward the price at each 5-minute
  close; the tighter of the two applies. A stop fills at its level, or at
  the bar's open if the bar opens through it. Anything open is sold at
  the 15:55 bar's open.
- **R** = 2 × ATR(14) at the signal, in points; a trade's result is its
  net points over R.
- **Costs:** a tick (0.25 points) of slippage a fill and $2.50 a side
  commission (0.125 points at $20 a point): **0.75 points a round trip**.
  Reported: a full point of slippage a fill (2.25 points a round trip).
  The cost in R is larger here than in 2020–2026: NQ traded near 2,000 in
  2010 and 9,000 in 2019, against 7,000–22,000 since, so R in points was
  smaller.
- **Measure:** the average net R a trade, t over trades (one a day, so no
  clustering).
- **Power check, before any exit is simulated.** Counts and price
  behaviour only:
  - **n:** the trade days (days with a signal under the entry rule) in
    June 2010 – 2019.
  - **Expected effect:** +0.193R (the reported +197R over 1,020 trades,
    taken as already net of its own small cost) less the average cost in R
    of these trades, 0.75 / R. The cost is subtracted in full, the cautious
    side.
  - **Standard error:** the spread of a trade's R taken as the standard
    deviation of max(−1, X) and max(−1, −X) together, X = (the 15:55 open −
    the entry) / R over the trade days: price behaviour in both
    directions, not the trade's, and without the trailing stop, which
    would narrow it (the cautious side). SE = that / √n.
  - If (1.645 + 0.84) × SE is over the expected effect, or the expected
    effect is not above zero, the test stops there, untested.
- **Pass:** the average net R above zero with t ≥ 1.645 over June 2010 –
  2019, and neither June 2010 – 2014 nor 2015–2019 below zero at t ≤ −1.
- **Reported:** longs and shorts apart; the same entries in random
  directions (1,000 runs: median and 95th percentile), so the signal's
  share shows; the exit at 15:55 without the trailing stop; a full point
  of slippage. Not judged, and none of them can turn a fail into a pass.

**Seen before:** nothing of NQ before 2020. The rule's settings come from
the viewer and are not changed here. A pass earns a paper run, not money:
Kestrel cannot place futures orders through Schwab, so a pass would next
need a test of the same rule on QQQ (whose 1-minute history on Databento's
Nasdaq feed starts in 2018) or a futures venue.

**Found while running (Dec 16 2026):**
- **The download was cut off** after 60 seconds by the script's time
  limit, at Jan 11 2017. The rest was fetched from that minute on (quoted
  at $3.77); the two parts hold 3,146,311 bars, Databento's count. Whether
  the cut-off request was charged in full is not known, so up to $15.26
  was spent against the $11.49 approved.
- **Days:** 2,452 have regular-session minutes; 70 fail the full-session
  rule (CME's holiday sessions that stop at 13:00, and early closes); 78
  are skipped around the contract rolls (about four a year, each skipping
  two days).
- **The cost in R is twice as heavy early on:** R averaged 11.3 points,
  so 0.75 points is 0.098R a trade in June 2010 – 2014 and 0.053R in
  2015–2019.
- The rule signals on 49% of the days it can trade; the video's 1,020
  trades in about 1,740 days are 59%. Whether the source allowed more than
  one trade a day is not known.

**Power check: passed, narrowly.** 1,168 trade days; the spread of R
from moves in both directions 1.544; SE 0.0452R; it could detect
**0.112R** against **0.119R** expected (+0.193R less 0.074R of cost).
Script: `power.py`. So the test ran (`test.py`).

**Results (Dec 16 2026): passes.**

| | Trades | Average net R | t | Total |
|---|---|---|---|---|
| **June 2010 – 2019 (judged)** | 1,168 | **+0.111** | **2.71** | +129R |
| June 2010 – 2014 | 540 | +0.046 | 0.84 | +25R |
| 2015–2019 | 628 | +0.166 | 2.80 | +104R |
| Longs | 616 | +0.148 | 2.90 | +91R |
| Shorts | 552 | +0.069 | 1.06 | +38R |
| Exit at 15:55, no trailing stop | 1,168 | +0.099 | 2.09 | +115R |
| A full point of slippage a fill | 1,168 | −0.037 | −0.89 | −43R |
| No cost | 1,168 | +0.185 | 4.51 | +216R |

- **The signal is real here, not drift.** The same entries in random
  directions made +3.1R at the median (95th percentile +66R, best of
  1,000 +116R); the rule's +129R beat every run. In the video's
  2020–2026 the random median was +60R, which was the Nasdaq's rise.
- **About 57% of the video's figure** (+0.11R against +0.19R), the
  shrinkage expected out of sample. 42% winners, median trade −0.33R,
  profit factor 1.23; without the best 5% of trades (58) it loses
  −105R. Worst fall 29R, 13 losses in a row; 2010 (−12R from June) and
  2013 (−13R) lost.
- **Cost decides it.** Before cost it makes +0.185R a trade; at a full
  point a fill it loses. The judged 0.75 points a round trip assumes a
  tick of slippage on stop exits. With NQ near 20,000 now, R is several
  times larger in points and the same slippage costs far less in R,
  which is why the video's full-point test stayed positive.
- **The trailing stop helps** (+129R against +115R holding to 15:55), the
  reverse of the video's finding; its simpler exit stays a variation, not
  the rule.
- **Next:** a pass earns a paper run, not money, and Kestrel cannot place
  futures orders through Schwab. The rule would next need a pre-registered
  test on QQQ (Databento's Nasdaq 1-minute bars start in 2018, inside the
  video's sample, so any QQQ result before Dec 2026 is not unseen) or a
  forward test of NQ signals logged without trading.

**Checked in Kestrel (Dec 17 2026): the same trades.** Kestrel's
`noise_breakout` ([how it works](strategies/noise-breakout.md)) was
backtested on `test.py`'s own valid days and 5-minute bars, with the
1-minute bars driving the fills, one contract and no cost, and its trades
paired with `test.py`'s day by day (`prep_check.py`, `compare_check.py`).

| | First run | After the fix |
|---|---|---|
| Same side, entry minute and entry price | 1,168 of 1,168 | 1,168 of 1,168 |
| Exit within a cent too | 1,078 | **1,104** |
| Stopped a minute or more late | 26 | **0** |
| Exit in the 15:55 minute at another price | 64 | 64 |
| Missing, extra, or a second trade in a day | 0 | 0 |
| Trades on the 78 roll-skipped days | 44 | 44 |

- **One bug, fixed.** The ATR is kept to 8 places, so a stop that falls
  exactly on a tick could come out a hair past it, and rounding away from
  the price moved it a whole cent; a touch of the true stop then did not
  stop the trade out. Stops from an ATR are now rounded to 6 places before
  the tick.
- **The 64 closing exits** fill at the 15:54 close instead of the 15:55
  open, in the same minute: the backtest fills an order sent by the
  session-closing hook at the last price walked, not the next bar's open.
  It averages +0.03 points a trade, against 0.75 points of cost, and is
  not lookahead (the price was known at 15:55), so it was left.
- **Roll days:** `test.py` skips the roll day and the day after; Kestrel
  does not, which matters only on futures. QQQ has no rolls.

## Summary

| Strategy | Market | Verdict |
|---|---|---|
| `market_maker` | ZEC/USDT and 6 more crypto pairs, quotes | Doesn't beat holding once latency is modelled, on any pair |
| `breakout` range 1h, `trend_sma = 1000` | 7 crypto pairs, 2022–2026 | +0.11% a trade, +0.10% without ZEC, and 2025 lost without ZEC: thin; falls of 50–90% of a trade's size are normal; paper-traded Nov 7–12 2026 (runs 16–21; see Paper runs), stopped |
| `breakout` 10-day high, hold 1 day | 7 crypto pairs, daily, 2022–2026 | +0.80% a trade (+0.82% with the hold fix), 7/7 pairs up: the strongest single-symbol result; beats holding on 5 of 7 pairs, not on ZEC or HYPE |
| `momentum_rotation` | 11 USDT pairs, daily, 2022–2026 | +609% (+51% without ZEC) against +66% for BTC; deep drawdowns |
| Pre-registered test: `trend_ensemble`, the 10-day breakout, `momentum_rotation` | 11 Kraken USD pairs, daily, 2015–2017 and 2018–2021 | `trend_ensemble` passes (Sharpe 3.01 and 1.05 against 2.04 and 0.79 for BTC and cash at its volatility); `[20, 55]` is no better. The breakout passes: +1.99% and +0.67% a trade over drift, above random entries, with two bad prints left out. As one account it fails at 35 bps in 2018–2021 (Sharpe 0.46 against 0.78), and leads at 10 bps and on Binance.US (1.13 against 0.46). `momentum_rotation` fails: behind in both periods, −34% and a 90% drawdown in 2018–2021 |
| Other `breakout` setups (nr, inside, rectangle, pipe, throwback) | crypto, 1h and 15m | Lose, or profit only from the ZEC rally |
| `breakout` double bottom | stocks daily; crypto 1h | Modest edge on daily stocks; none on crypto over the long history |
| `breakout` inverse head-and-shoulders | 33 stocks daily; crypto 1h | +1.35% a trade on daily stocks, positive in both periods, but rare (62 trades in ten years); too rare on crypto 1h |
| `breakout` ascending and symmetrical triangles | 33 stocks daily; crypto 1h | +1.67% and +1.36% a trade on daily stocks (390 and 559 trades), positive in both periods, though most trades lose; mixed on crypto 1h |
| `breakout` cup-and-handle | 33 stocks daily; crypto 1h | +2.35% a trade on daily stocks with a year's window (150 trades), positive in both periods, but only 32% won; lost on crypto 1h |
| `breakout` failed breakdown | 33 stocks, daily | +0.9% a trade, but gone since 2022 except on broad ETFs |
| `mean_reversion` Connors RSI(2) | SPY and QQQ, daily, 2016–2026 | +0.25% to +0.36% a trade, 63–70% won, on both and with or without the 200-day filter; the filter cut SPY's worst fall from −14.7% to −5.8%. In the market 11–16% of days, so 15 shares made +18% to +26% against +85% to +88% for holding them |
| Short-bar stock patterns, opening range | 33 stocks, 1m to 15m | Lose after costs |
| Intraday momentum | crypto 30m; SPY and QQQ | Too small for crypto costs; not significant on 181 days of stocks |
| Fair value gaps (FVG), limit entries and `breakout` `fvg` | 11 crypto pairs 1h/4h/1d; 35 stocks 1d and 30m | Lose on crypto and 30m stocks. On daily stocks the gains are the stocks' drift: none beats holding them. The gap neither fills nor bounces differently from an ordinary 3-bar move of the same size |
| `trend_ensemble` on 13 ETFs (`days_per_year = 252`) | Schwab daily, Sep 2019 – Nov 2026 | +7.9% and +16.8% at 5% volatility; level with SPY and cash at the same risk in 2019–2022, behind it in the holdout (Sharpe 0.79 against 1.21). `[20, 55]` no better |
| `trend_ensemble` on 18 single stocks (pre-registered) | Schwab daily, Aug 2019 – Nov 2026 | Fails: ahead of the same stocks held equally at its volatility in 2019–2022 (Sharpe 1.00 against 0.59, p = 0.16), behind in 2023–2026 (0.80 against 1.27). `[20, 55]` no better |
| `trend_ensemble` on 13 ETFs, 2003–2014 (pre-registered) | Schwab daily, Jan 2003 – Dec 2014 | Fails: ahead of SPY and cash in 2003–2008 (Sharpe 0.44 against 0.10, p = 0.15; −8.0% against −16.0% in the 2007–2008 fall), behind in 2009–2014 (0.48 against 0.82). `[20, 55]` no better; with 2019–2026, closed on ETFs |
| `trend_ensemble`: Kraken's bars, settings and timing (pre-registered) | 11 coins, Kraken and Binance.US; Kraken A8 and B | Stands up: Sharpe 1.18 and 0.65 on Kraken's bars against 0.68 and 0.06 for BTC and cash (Binance.US 1.21 and 0.66, correlation 0.98). All 6 settings and 3 fill delays (1, 4 and 12 hours) keep the verdict in every period; midday fills cost 0.05–0.10 of Sharpe. The 2025–2026 lead is ZEC's on both venues |
| Published ideas screened: crypto trend ensemble, volatility-adjusted rotation, turn of the month, dual momentum, GTAA, IBS | 11 crypto pairs and ETFs, daily, development and holdout periods | None worth building: each loses to holding in the holdout. The crypto ensemble halves the drawdown, but without ZEC did no better than 60% BTC and 40% cash |
| `trend_ensemble` (Zarattini, Pagani and Barbon's rules) | 11 USDT pairs, daily, 2022–2026 | +32% in 2022–2024 and +3% in the 2025–2026 holdout, at 7–8% volatility; beat volatility-matched BTC and cash (+16% and −4%) in both, without ZEC too (−1.6% against −3.8%), with a little over half the fall. Paper-trading |
| Daily stock setups against holding | 35 stocks, daily, 2016–2026 | None beats holding the same stock over the same bars with confidence: most of each trade is drift. Closest: Connors RSI(2) with the 200-day filter, +0.14% a trade over drift (t = 1.9); its entry beats random entries in an uptrend with the same exit (95th percentile +0.05%), but not in either half once they keep its same-day clusters |
| Turtle breakout (20/10 and 55/20, 2 ATR stop) | 10 macro ETFs + BTC (2016–2026), and 11 USDT pairs (2022–2026) | No timing edge on ETFs (+1.90 to −1.91 bps/day against exposure-matched holding, \|t\| < 2); the published 5-asset result comes from up to 5.8× CFD leverage and BTC. Likely edge on BTC (t = 2.33, `breakout` PF 4.32). On 11 coins at the same ~7.8% volatility, Turtle led `trend_ensemble` in the holdout but not significantly (p ≥ 0.085), and `trend_ensemble` with `lookbacks = [20, 55]` covers it |
| 10-day breakout on high volume (`volume_ratio = 1.5`, pre-registered) | 7 Binance.US pairs 2022–2026; Kraken A8 2015–2017 and 11 pairs 2018–2021 | Fails: ahead of the close entry and the stop entry on Binance.US (+1.37% a trade over drift against +0.58% for the stop entry, mostly ZEC and XRP), behind both on Kraken (A8 +1.08% against +2.32%, B +0.04% against +0.68%). The trades it skips do as well as those it takes (pooled t = 0.85) |
| `breakout` chandelier stop (`trail_bars = 22`, `trail_atr = 3`, pre-registered) | Kraken BTC/USD 2016–2026, A8, 11 pairs 2018–2021; 7 Binance.US pairs 2022–2026 | Fails: behind the 20/10 Turtle's 10-day-low trail on every data set (BTC: +0.39% a trade over drift against +4.21%; Sharpe 0.72 against 1.26; worst fall −69.5% against −56.6%). On Kraken's bars it is the tighter stop: more trades, held for fewer bars |
| `squeeze_breakout`, the defaults (pre-registered) | The same crypto data sets, and 43 stocks and ETFs, daily | Fails: +5.19% a trade over drift on crypto (125 trades, t = 1.44) but −0.50% on stocks (179, t = −0.57); pooled t = 1.17. Beats its random entries on crypto (2.00 standard errors over 12 pairs), not on stocks (45.8% over 15). Without its 5 best stock trades, −1.89% a trade |
| VWAP trend (Zarattini and Aziz), long above the session VWAP and short below (pre-registered) | SPY, QQQ and IWM, 1m, May 2018 – Oct 2026 | Fails: the paper's QQQ result reproduces with no costs (+41.5% a year, Sharpe 2.05, to 2022; +9.4% since), but the average trade is +0.65 bps, so it loses 42% a year at 1 bps a side. Long only and midday off no better |
| Noise area (Zarattini, Aziz and Barbon), half-hourly breaks of the day's usual range with a VWAP stop (pre-registered) | The same | Fails as written: on SPY +0.99 bps a day at 1 bps a side (t = 1.06) and flat since 2023; loses on IWM. QQQ alone passes (+3.48 bps a day, t = 2.83, Sharpe 0.97, both halves up, under one trade a day). Retested on DIA, XLK, SMH, GLD and TLT (pre-registered): only XLK passes (+2.63, t = 2.01; correlation 0.80 with QQQ's run), and the pool of the five does not (+0.44, t = 0.67), so it is not built |
| Session VWAP band reversion, 2 deviations on 5m bars (pre-registered) | The same | Fails: nothing before costs on any of the three (average trade −0.29 to +0.18 bps, half won); the ADX filter makes it worse |
| `breakout` 20/10 Turtle sized by `target_vol = 0.25` (pre-registered) | Kraken BTC/USD 2016–2026, A8, 11 pairs 2018–2021; 7 Binance.US pairs 2022–2026 | Fails: the same trades at about half the size; worst fall −25.4% against −56.1% on BTC, but no better Sharpe (above T's on K and D, below on A8 and B) and nothing over T scaled to its volatility (t = −0.44) |
| Pairs, long only: buy the laggard at 2 deviations of a rolling-beta spread (pre-registered) | 8 ETF pairs 2000–2026, 5 Kraken crypto pairs 2016–2026, daily | Fails: +1.85% a trade over drift pooled (t = 2.15), but ETFs +0.01% and negative in 2000–2012, crypto's gain from 2016–2020 and five trades; the long-short spread is not significant (t = 1.40) |
| 10-day breakout held a day, and its volume filter, on stocks (pre-registered) | 43 stocks and ETFs, Schwab daily 2016–2026; 13 ETFs 2000–2015 | Fails: below drift in every period (−0.23%, −0.04% and −0.09% a trade; pooled t = −6.00), worst on the broad ETFs; the volume filter is behind the plain entry in every period and its trades do not beat the ones it skipped (t = 1.58). The crypto edge does not carry over |
| Connors RSI(2) with the 200-day filter on 13 ETFs before 2016 (pre-registered) | Schwab daily, 2000–2007 reported, 2008–2015 judged; 2016–2026 for the trend | Fails: +0.20% a trade over drift in 2008–2015 and above its clustered random entries (1 run in 1,000 reached it), but its 704 trades fall on 357 days, so t = 1.54 by entry day; +0.10% at 10 bps a side. About +0.2% before 2016 and nothing since on these ETFs (trend t = −1.31). No paper run |
| `trend_ensemble` and the 10-day breakout as a 50/50 blend (pre-registered) | Kraken A8 and B, Binance.US 2022–2026, daily | Fails: ahead of the ensemble at the same volatility in 2015–2017, behind it in 2018–2021 (Sharpe 1.02 against 1.05), and a deeper fall in 2022–2026 (−11.6% against −9.7%) despite a better Sharpe (1.20 against 0.93); stacked t = 0.47. A higher `target_vol` on the ensemble does as well |
| 10-day breakout on Kraken's 1-hour fills, and on ADA, LINK, DOGE and SOL before 2022 (pre-registered) | Kraken A8 2015–2017 and 11 pairs 2018–2021, 1-hour fills | Passes: +2.04% (t = 3.17) and +0.62% (t = 2.21) a trade over drift, within 0.07 points of the daily walk; the unseen pairs +3.26% (t = 1.85, 239 trades), mostly DOGE; still fails at 35 bps in 2018–2021 |
| Market intraday momentum (Gao et al., Baltussen et al.; pre-registered) | SPY, QQQ, IWM, DIA, XLK, SMH, GLD and TLT, 1m, May 2018 – Oct 2026 | Fails: long only, the eight-ETF account makes +0.02 (from 10:00) and +0.29 (from 15:30) bps a day before costs, t < 1, and −1.06 and −0.79 at 1 bps a side (t = −3.48, −2.57). Long and short from 15:30 worked in 2018–2022 (+2.58 bps a day to 16:00, t = 2.94) and has reversed since 2023 |
| Leveraged S&P fund over SPY's 200-day average (Gayed and Bilello; pre-registered) | SPY daily with dividends and T-bills, a simulated 2× fund checked against SSO and UPRO, 2000–2015 and 2016–Nov 2026 | Passes as written, only just: Sharpe 0.224 against 0.163 and a −41% against −60% worst fall in 2000–2015, but 0.661 against 0.657 since 2016 (p = 0.37 over both). The same timing does as well at 1×: the edge is the 200-day average, not the leverage. Not built |
| `trend_ensemble` on a coin list chosen each quarter (top 11 Kraken USD pairs by median dollar volume; pre-registered) | Kraken daily, 2015–2017, 2018–2021, 2022 – Sep 2026 | Fails: ahead of BTC and cash in all three periods (Sharpe 2.92, 1.14, 0.65 against 2.04, 0.79, 0.49), but in 2022–2026 only level at 35 bps and behind without SOL (0.46). The hand-picked list flattered 2022–2026 (0.99); 2015–2021 holds up |
| SPY's 200-day average on 16 other ETFs, and SPY sized by its recent volatility (Zakamulin; Moreira and Muir; pre-registered) | Schwab daily with dividends and T-bills, 2000–2015 and 2016–Nov 2026; 18 stocks reported | Fails: the 200-day rule beats its fund and T-bills at the same volatility on 9 of 16 ETFs in 2000–2015 and 3 of 16 since, and is behind pooled in both (p = 0.63); it helps only on deep, long falls (QQQ, XLF, XLK, TLT). Variance-scaled SPY is ahead in both periods (Sharpe 0.327 and 0.756 against 0.210 and 0.710) with shallower falls, but p = 0.16 |
| Writing options on the S&P 500: Cboe's 30-delta covered call (BXMD) and cash-secured put (PUT), less 0.25% a year (pre-registered) | Cboe's indices against SPY with dividends and T-bills, 2000 (PUT 2007)–2015 and 2016–Nov 2026 | Fails: both ahead before 2016 (Sharpe 0.273 and 0.392 against 0.210 and 0.360) and well behind since (0.541 and 0.472 against 0.710), with deeper falls; collars and protective puts no better than holding less SPY. BXMD rebuilt from VIX is 6–9 points a year too high: VIX cannot price options for backtests |
| Momentum and low volatility among large US stocks (Ken French's BIG HiPRIOR and BIG LoVAR, long only, less 0.5% and 0.3% a year; pre-registered) | CRSP-based portfolios, monthly, 2000–2015 and 2016–Oct 2026; 1963–1999 reported | Fails: momentum level with the market at the same volatility in 2000–2015 (0.246) and behind since (0.707 against 0.814), after beating it before 2000; low volatility ahead in 2000–2015 (0.431 against 0.246) and behind since (0.663). No stock-level data bought |
| Trend-following on futures (AQR's time-series momentum factor, long and short across stock index, bond, currency and commodity futures, less 1.5% a year; pre-registered) | AQR's monthly factor and Ken French's market, 2000–2015 and 2016–May 2026; 1985–1999 reported; DBMF, KMLM and CTA reported | Alone, fails: Sharpe 0.908 against 0.246 in 2000–2015, 0.019 against 0.846 since (about T-bills). As a 20% slice beside the market, passes: 0.445 against 0.246 and 0.883 against 0.846, shallower falls, p = 0.002; gained in each of the market's five worst quarters. Goes to step 2 (CME data) |
| A managed-futures ETF beside SPY: 80% SPY and 20% DBMF, rebalanced monthly (pre-registered) | Schwab daily with distributions, Jun 2019 – 2022 and 2023 – Nov 2026 | Fails: ahead in 2019–2022 (Sharpe 0.652 against 0.546, from 2022), behind in 2023–2026 (0.931 against 0.952), falls slightly deeper in both, p = 0.14. DBMF tracked AQR's factor; one crisis in seven years is too few. An $800 account in whole shares does as well as the ideal mix |
| Three crypto tests on Kraken's daily bars: 30% BTC, 20% ETH and 50% cash rebalanced at 5 points of drift; `trend_ensemble`'s cash earning T-bills less 1 point; the quarter's 11 coins' worst 3 of each week (pre-registered) | Kraken daily, 2016–2017, 2018–2021, 2022 – Sep 2026 | All fail. The mix beats BTC and cash in 2016–2021 with deeper falls and trails it since 2022 (0.378 against 0.486): ETH carried it. Interest adds +2.9 points a year to the ensemble in 2022–2026 but as much to BTC and cash; still behind without SOL (0.870 against 0.880). The worst 3 beat the 11 in under half the weeks and trail both benchmarks (p = 0.92) |
| `trend_ensemble` stepping aside from a coin while its 7-day perpetual funding (Binance's archive) is above its trailing-year 90th percentile (pre-registered) | Kraken daily, quarterly lists, Apr 2020 – 2021 and 2022 – Sep 2026 | Fails: behind the unfiltered ensemble in 2020–2021 (Sharpe 1.527 against 1.742), ahead in 2022–2026 at 10 bps (0.712 against 0.653) but not at 35, p = 0.58. High funding does not predict a coin's next week (t = −0.26, 0.17). Kraken's funding agrees with Binance's on 87–94% of days. No feed added |
| A posted BTC Donchian breakout (20/10, 200 EMA filter, 8% trailing stop, ATR 2% sizing, 15% breaker), reproduced with common readings of its missing settings (pre-registered) | Kraken daily BTC/USD, Jan 2020 – Jun 15 2026; 2016–2019 and to Dec 8 2026 reported | Does not reproduce: CAGR 28.5% with a −44.1% fall (post 33.2%, −29.1%); the ATR version 9.6% (post 32.8%). Fails against BTC and cash at the same volatility: ahead in 2020–2022 (1.019 against 0.757), behind since (0.983 against 1.083), p = 0.37. Fills during the bar cut the Sharpe to 0.634 |
| The same posted Donchian breakout on 4-hour bars (the follow-up post's bar size; pre-registered) | Kraken BTC/USD 4-hour bars from hourly, Jan 2020 – Jun 15 2026; 2016–2019 and to Sep 30 2026 reported | Reproduces: CAGR 36.8% with a −32.0% fall (post 33.2%, −29.1%), the ATR version 28.9%, −23.4% (post 32.8%, −25.9%). Edge fails on p only: ahead of BTC and cash at the same volatility in both halves (1.150 and 1.104 against 0.757 and 1.083) with shallower falls, p = 0.25 and 0.16. About 23 trades a year: at 35 bps it falls behind (0.709); 2016–2019 Sharpe 2.07 against 1.30 |
| The same 4-hour Donchian rules on the quarterly top-11 Kraken lists, 11 slots (pre-registered) | Kraken 4-hour bars from hourly, 2016–2019 and 2020 – Sep 2026 | Fails: ahead of BTC and cash and the 11 held equally in both (Sharpe 1.693 and 1.098 against 1.302 and 0.910), shallower falls, but just behind without XRP in 2020–2026 (0.894) and p = 0.21. About 260 trades a year: behind at 35 bps. BTC alone does as well; the seven paper coins, picked with hindsight, 2.136 and 1.528 |
| The 10-day breakout held a day (runs 62–68's settings) on the quarterly top-11 Kraken lists, 1-hour fills (pre-registered) | Kraken 2015–2017, 2018–2021, 2022 – Sep 2026 | Fails: over drift +1.63% (t 2.39), +0.23% (t 0.66) and −0.37% (t −1.55) a trade averaged by entry day; a trade with clustered t, +2.13%, +0.87% (2.10) and +0.42% (1.62). The 11-slot account beats BTC and cash in each (2.58, 1.38, 0.76 against 2.04, 0.79, 0.49), from holding the listed coins, not from timing; days with many breakouts seemed to carry it, but that was the entry day itself (Dec 15). Runs 62–68 stay a forward test |
| 80% SPY and 20% crypto `trend_ensemble` on the quarterly lists, reset monthly (pre-registered) | SPY with dividends and T-bills, Kraken ensemble, 2015–2020 and 2021 – Sep 2026 | Fails on the worst fall alone: Sharpe 0.739 and 0.737 against 0.619 and 0.714 for SPY and T-bills at the same volatility, p = 0.021, but falls of −28.4% and −20.5% against −27.7% and −20.1%. The ensemble gained or held in SPY's worst quarters but makes 2.2% of the variance; 70/30 and `target_vol = 0.5` show the same pattern |
| Three variations judged as a batch (p ≤ 0.017 each): `trend_ensemble` on 4-hour bars; a BTC trend gate on the altcoins; RSI(2) entered by a limit 0.5 ATR below the close (pre-registered) | Kraken quarterly lists 2015 – Sep 2026; 13 ETFs 2000 – Nov 2026 | All fail. 4-hour: ahead in 2015–2021, behind in 2022–2026 (0.570 against 0.653), 6× the fills, far behind at 35 bps, p = 0.32. Gate: almost no change (behind in C, p = 0.59). Limit: twice the edge a trade before 2016 (+0.50%, t 4.04) but 41% filled, less a signal; not significant since 2016 |
| Volatility-managed markets outside the US; breakout breadth (pre-registered, one family of four at p ≤ 0.0125) | French Europe, Japan, Asia Pacific ex Japan 1990 – Oct 2026; Kraken coins ranked 12–20, 2019 – Sep 2026 | Both fail. Volatility management: ahead 2000–2015, behind 1990s and since 2016 (0.370 against 0.502), p = 0.58. Breadth: measured from the close, crowded −0.40% against lone −0.33%; from the stop fill +0.62% against −0.71%, so the Dec 14 lead was the entry day |
| End-of-month TLT; RSI(2) when the VIX ≥ 20 (same family) | TLT 2002 – Nov 2026; 13 ETFs 2000 – Nov 2026 | Both fail on t. TLT's last five days +0.28% a month over T-bills since 2019 (t 1.60; 3.37 before). High-VIX RSI(2) +0.49% (t 2.66) in 2000–2015, +0.33% (t 1.91) since; beats low-VIX in both. The 30 stocks and ETFs outside the 13 at high VIX +0.69% (t 2.94), reported only and not unseen |
| RSI(2) when the VIX ≥ 20 on 20 iShares country funds and XLB, XLI, XLP, XLY (pre-registered, p ≤ 0.01) | Schwab daily with dividends, 2000 – Nov 2026 | Stopped at the power check, untested: it could detect 0.46% a trade against 0.25% expected, because the high-VIX entries fall on the same days and the funds move together in selloffs. Found Schwab's history subtracting some distributions as a flat amount (EWM, EWJ, XLE most) |
| 5-minute opening-range breakout on the day's 20 stocks in play (Zarattini, Barbon and Aziz 2024; pre-registered, p ≤ 0.05) | Databento Nasdaq daily bars, every symbol, May 2018 – Nov 2026 | Stopped at the power check, untested: with the stop at 10% of the ATR, 5 bps a side costs 0.27R a trade against the paper's +0.08R (expected −0.19R; −0.03R at 2 bps). No minute data bought |
| Connors RSI(2) on BTC and ETH, daily and 4-hour bars, each coin at its Binance.US taker cost (pre-registered, a follow-up of the RSI(2) lead, p ≤ 0.0045) | Kraken BTC/USD and ETH/USD, 2016 – Sep 2026 | Stopped at the power check, untested: ETH's 40 bps a side is more than the volatility-scaled effect, so the pooled expectation is −0.01% (daily) and −0.21% (4-hour) a trade. BTC alone would expect +0.27% against 2.3% detectable (97 trades) and +0.11% against 0.40%. Volatility before signals is no higher than usual |
| Intraday momentum on BTC, long 15:00–16:00 New York on strong up days, at Binance.US's Jan 2027 fees (pre-registered, a follow-up of the intraday momentum lead, p ≤ 0.0167) | Kraken BTC/USD hourly, 2016–2021 | Stopped at the power check, untested: 147 trade days could detect 41 bps a trade against +3.4 bps expected (+8.5 less 5.1 bps of fees and spread); strong days move 1.7% an hour |
| Stocks near their 52-week high (George and Hwang 2004): the top 30% by close over the 52-week high, held 6 months, against all eligible symbols, long only (pre-registered, p ≤ 0.05) | Databento Nasdaq daily, every symbol, Jun 2019 – Nov 2026 (about 1,900 eligible a month) | Stopped at the power check, untested: 90 months could detect 0.71% a month against +0.21% expected (half the paper's +0.45%, less turnover cost); it would need about 90 years. Databento's UTC daily bars add thin after-hours days that must be dropped |
| A viewer's 5-minute trend breakout on Nasdaq-100 futures (rising 16-bar average, 8-bar high, efficiency ratio over 0.40, Zarattini noise band, 2 and 3.5 ATR stops; pre-registered, p ≤ 0.05) | Databento CME NQ 1-minute bars, June 2010 – 2019 | Passes: +0.111R a trade (t 2.71) over 1,168 trades at 0.75 points a round trip, +0.046R in 2010–2014 and +0.166R in 2015–2019; beats all 1,000 random-direction runs. Loses at a full point a fill; rests on the best 5% of trades. Kestrel cannot trade futures: next a QQQ or forward test |

## Market maker (ZEC/USDT)

Replays of recorded quotes and trades: Oct 19 (8 h), Oct 30 (24 h) and
Nov 1–3, 2026. The figures are "vs hold" in USDT.

- **Fixed spread, no latency:** 4–6 bps of half-spread did best on both
  days (+5.9 and +10.0 on Oct 30). At 1–2 bps it filled often and lost to
  better-informed traders (2 bps: −10.5 on Oct 30). Most of each result
  came from how much ZEC was held, not from the spread earned.
- **Volatility-scaled spread:** never beat a fixed spread of the same
  average width. Off by default.
- **Order and report latency (130 / 600 ms):** this changed every result.
  Cancels still in flight get filled, and fills are down 3–5 bps a second
  later. Oct 30 at 4 bps went from +5.9 to −2.0.
- **Live check (run 12, 30 min, 43 fills):** with latency, the backtest's
  1 s markout matched live (−2.99 against −3.00 bps), but it filled about
  28% too often.
- **Asymmetric requoting** (`requote_bps = 6`, `requote_toward_bps = 0`):
  removed the loss from a wide requote. At 6 bps it was the best setting:
  +5.4 on Oct 30 and +2.0 on Oct 19.
- **Microprice centring and the order-flow pull:** no improvement at the
  best setting. Both are off by default. Touch size and recent trades
  predict a fraction of a bp, against 5 bps lost a second after a fill.
- **Queue position** (Nov 2026 replays of Oct 19, Oct 30–31, Nov 1–2 and
  Nov 7, post-only): joining the touch instead of quoting inside the
  spread cut the loss at 2 bps (−100 to −72 against holding, summed;
  improving it by a tick, −88), and made no real difference at 4 or 6 bps
  (within a dollar either way); keeping a quote at the touch changed nothing,
  as ZEC's tick is too fine for a quote to sit exactly there. Every
  setting lost to holding over the four windows (6 bps: −19), and without
  post-only quotes the same replays lose several times as much.
- **Stronger inventory skew** (same replays): squaring the lean
  (`skew_power = 2`) lost more at 4 bps and about the same at 6; growing
  the skew with the position's age (`skew_age_ms`, 30 min) was a little
  ahead of the linear skew at both (−27.2 and −16.7 against −30.8 and
  −18.9), though doubling the linear skew did better at 6 bps (−15.2):
  all within the days' noise.
- **Several levels a side** (same replays): two or three levels a
  half-spread apart lost more at 4 bps (−38.6, −42.4 against −30.8) and
  a little more at 6; twice as far apart they were slightly ahead at 6 bps
  (−17.5, −16.6 against −18.9) and behind at 4. The deeper fills capture
  more, but on falling days the extra levels pile up inventory.
- **Pulling quotes when the feed goes quiet** (`quiet_pull_ms`, same
  replays): neutral at 30 or 60 s; at 2 or 5 s it pulled about 42,000
  and 11,000 times in a quiet market and lost more. A safety guard, not
  an edge.
- **Out of sample (Nov 1–3, ZEC falling):** the best setting lost 19.7
  against holding, with a 1 s markout of −6.2 bps.
- **Seven pairs, Nov 7–9 2026** (the best setting: post-only, latency,
  asymmetric requoting; about $60 a quote, $600 of inventory room and
  $2,400 of the coin to start on each): every pair lost to holding at 4
  and 6 bps of half-spread, together −200 and −137. Totals at 6 bps:
  ZEC −37.5, ETH −29.5, XRP −27.7, HYPE −16.5, ADA −10.1, SOL −9.3,
  BTC −6.5.
  - The 1 s markout was negative on every pair and day. On Nov 8 at 6
    bps it was −8 to −18 bps on SOL, ETH, XRP, ADA and HYPE, more than
    the half-spread earned (ZEC −5.8, BTC −2.6).
  - ZEC fell 4–5% on each of the three days and lost on each. The other
    pairs lost most of theirs on Nov 8, when they fell 1–5%; on the
    flatter days they were near even on few fills, and BTC, SOL, XRP and
    ADA made a few dollars on Nov 9 at 6 bps.
  - The other pairs fill far less than ZEC: BTC 114 fills at 6 bps over
    the three days against ZEC's 906. They lose less mainly because they
    trade less.

## Breakout on crypto, May–Oct 2026

The seven pairs on 1h bars, about $1,000 a trade.

- **Setups:** `nr` and `inside` lost on every pair that didn't rally: they
  trade 275–490 times, and costs add up. `range` made +2,102 in total
  (positive on 5 of 7 pairs), but ZEC and HYPE supplied most of it, and
  holding those did better.
- **Throwback entry:** saved fees, but missed the strong breakouts:
  `range` fell to +984.
- **Rectangle:** −52, against `range`'s +2,102. Requiring touches of both
  sides filters out the trending breakouts that paid.
- **Pipe bottom:** +451 on 1h bars, again mostly ZEC and HYPE. On two
  years of daily bars it made money on ETH, ADA and XRP while holding them
  lost, but on 4–8 trades a pair.
- **Failed breakdown:** lost overall (−546 on 1h).
- **24-hour hold cap:** 6 of 7 pairs positive on 1h bars (ZEC +3,048,
  BTC −212). On 15m bars only ZEC was positive: a third of trades hit the
  stop, against one in seven on 1h bars.
- **Filled on 1m bars:** the `range` 1h baseline made +4,677.
  - Volume confirmation (`volume_ratio = 2` on a close-confirmed entry)
    made +2,141, and all 7 pairs were up with `arm_bars = 3`.
  - A 10-bar trailing stop made +4,115, with a smaller drawdown (5.5%
    against 7.0%).
  - Breakeven at 0.5R made +3,743.
  - None beat the baseline.
- **Double bottom, 1h:** +1,386 (61% won, 6 of 7 pairs up, 1.9% worst
  drawdown). On 15m it lost, and triple bottoms almost never formed.
- **Inverse head-and-shoulders, 1h** (`range_bars = 40`): +101 on 20
  trades in six months across the 7 pairs; it hardly forms on hourly bars.
- **Triangles, 1h** (`range_bars = 40`): the symmetrical triangle made
  +1,187 on 236 trades, but +871 of it was ZEC; the ascending triangle
  lost 34 (116 trades). With `min_touches = 3` both traded 14 times.
- **Cup-and-handle, 1h** (`range_bars = 120`): −519 on 108 trades, 31%
  won.
- **Resting target** (`resting_target`, the target a sell limit paired
  with the stop): `range` fell from +4,677 to +3,855 and the double bottom
  from +1,386 to +832, though slightly more trades won. Selling on the
  close past the target catches the bars that close well beyond it; a
  limit stops at the target.
- **Shorts** (`direction = "short"`, with `[paper] allow_short`): `range`
  +937 (725 trades, ZEC +937 and HYPE −509), the double top +367, the
  descending triangle +724 and the falling symmetrical triangle +140,
  against +4,677, +1,386, −34 and +1,187 for the long side.
- **Stop-and-reverse** (`reverse`): `range` +5,541 on 895 trades against
  +4,677, 6 of 7 pairs better; the double bottom +1,183 against +1,386.
- **ATR stop** (`atr_stop`, 14-bar ATR under the broken level, instead of
  the setup's low): 1.5 ATRs +4,571, 2 ATRs +4,935, 3 ATRs +5,053, against
  +4,677 for the setup-low stop. 2 and 3 ATRs cut the worst drawdown from
  7.0% to 5.6%. Without ZEC the order flips: +1,822, +1,436 and +1,102
  against +1,304. No clear winner.
- **Moving-average crossover** (`ma_crossover` 10/30 on 1h): +2,301 (5 of
  7 pairs up, 14% worst drawdown) with simple averages, +1,067 (3 of 7)
  with exponential ones, which turn sooner and were whipsawed more. Both
  are almost all ZEC (+2,023 and +1,053).
- **Rectangle 15m and nr 15m with the new filters:** rectangle's +2,449 is
  all ZEC, and every filter made it worse. `nr` 15m lost on every pair.

## Crypto, 2022 – Oct 2026

The long history overturned the May–Oct results. Figures are the average
return per trade, net of costs.

- **No filter:** range 1h made −0.05% a trade (5,174 trades), and the
  double bottom −0.01%. ZEC was the worst pair over the long history:
  May–Oct 2026 was its best stretch, and also the window that was tuned on.
- **Trend filter (`trend_sma`, entries only above the 1000-hour
  average):**
  - Range 1h rose to +0.11% a trade (2,709 trades), and +0.10% without
    ZEC. Results improved steadily from a 200- to a 1000-bar filter.
  - By year: 2022 −0.04%, 2023 +0.12%, 2024 +0.02%, 2025 0.00% and 2026
    +0.32%. Without ZEC, 2025 averaged −0.30% a trade.
  - This was first reported as +0.17% a trade. That figure counted an ADA
    trade held for 19 months, July 2023 to February 2025, across the gap
    in Binance.US's USD data. The hold limit could not fire with no bars
    arriving, and the trade made +163%. Without it, ADA is −0.14% a trade,
    not +0.44%. The other long-history 1h results have not been rechecked
    for the same gap.
  - The double bottom rose to +0.20%, but still lost in 2022 and 2024.
- **Daily 10-day-high breakout, sold after one day:** +0.80% a trade (697
  trades, 51% won), 7 of 7 pairs up, +0.80% without ZEC. Only 2022 lost
  (−0.29%). Found before the hold fix of Nov 24 2026 (see
  [Pre-registered tests](#pre-registered-tests)):
  a trade whose stop filled at the day's open time was sold a day early.
  Run again with the fix: +0.82% a trade, the same 697 trades, 15 of them
  held a day longer; the table below is from before it. On Kraken's
  2015–2021 bars it passed the pre-registered test: +1.99% and +0.67% a
  trade over drift.
  - Against holding, per pair: the strategy's trades compounded (each
    trade's return on the whole stake, though the backtest bought a fixed
    quantity), against buying at the first bar and holding to the last.

    | Pair | Trades | Average | Compounded | Strategy drawdown | Hold |
    |---|---|---|---|---|---|
    | BTC | 156 | +0.49% | +94% | 18% | +66% |
    | SOL | 145 | +1.18% | +280% | 39% | −45% |
    | ZEC | 148 | +0.79% | +61% | 85% | +767% |
    | ETH | 96 | +0.99% | +128% | 17% | −40% |
    | ADA | 71 | +1.05% | +84% | 25% | −86% |
    | XRP | 35 | +0.33% | +5% | 33% | −43% |
    | HYPE | 46 | +0.19% | −5% | 53% | +155% |

    It beat holding on 5 of 7 pairs, and lost on the two that rose most
    (ZEC and HYPE). Split equally over the pairs it made about +93%
    against +111% for holding; without ZEC, about +98% against +1%. It is
    in the market only on the days it holds (35 to 156 of them), so most
    of the stake sits in cash.
  - Trailing-stop versions averaged more per trade but depend on ZEC.
  - Trend filters of 20–200 days didn't reliably improve it. The 200-day
    filter skips 2022 entirely, at a third of the total.
- **Losing streaks and worst periods** (per pair, as a single-pair run
  trades; in % of one trade's size):

  | | Range 1h, `trend_sma = 1000` | 10-day high, hold 1 day |
  |---|---|---|
  | Longest losing streak | 5–9 trades (ZEC 13) | 4–7 trades |
  | Most losses in one UTC day | 2 (ZEC 3, once) | 1 |
  | Worst trade | −7.6% (BTC) to −25% (ADA) | −12% to −25% |
  | Worst day | −8% to −25% | −12% to −25% |
  | Worst week | −9% to −31% | −12% to −25% |
  | Worst fall from peak | −50% to −87% (ZEC −345%) | −18% to −46% (HYPE −69%, ZEC −170%) |

  - Daily limits hardly bind on one pair. A daily loss limit of 5%, 10%
    or 20% of a trade refused 1–28 of 2,709 range trades and none of the
    daily strategy's, and moved the results by noise.
    `max_consecutive_losses = 2` changed nothing.
  - A drawdown limit, which does not reset, would have ended almost
    every range run early. At 25% or 50% of a trade it stopped all seven
    pairs, SOL in April 2022 before its later trades made +176%. At 100% it stopped only ZEC, in April 2023, before +143%.
  - The range strategy's stop is a median 2–6% below the entry, up to
    12–68% on a wide range. A `max_loss_per_position` inside that closes
    trades before their own stop.
  - With the gate on (BTC and SOL, 2025–26), it refused entries after the
    daily loss limit and after a position-loss close, and closed positions
    at market. The before-and-after P&L there means little: the limits
    were in dollars and the quantities fixed, so a SOL trade was about
    $3,200 at 2025 prices, not $1,000.
- **Time of day (hold BTC 21:00–23:00 UTC):** at best about 4 bps a day,
  against 14 bps of costs. Rejected.

## Momentum rotation

11 Binance.US USDT pairs, daily bars, 2022 – Oct 2026, filled on 1h bars.
The default is to rebalance weekly into the top 3 by 28-day return.

| Lookback, holdings | Return | Drawdown | Without ZEC | Drawdown |
|---|---|---|---|---|
| 28 days, top 3 | +609% | 68% | +51% | 71% |
| 28 days, top 5 | +299% | 62% | +60% | 59% |
| 14 days, top 3 | +437% | 71% | +85% | 71% |
| 7 days, top 1 | +1,212% | 81% | −51% | 84% |
| Hold BTC | +66% | 67% | | |

It beats holding BTC with ZEC, but without it only the 14-day lookback
does (+85% against +66%); ZEC made about 54k of the default's 61k USDT
profit. Short lookbacks with one holding were erratic.

*Rerun Nov 27 2026* on the fixed build (10,000 USDT, 2 bps taker fee and
5 bps slippage, Jan 1 2022 to Nov 1 2026). The table first published here
(+973% for the default, +128% without ZEC, +63% for BTC) does not
reproduce on the build before the fix either, which gives +612% (+52%
without ZEC), so it came from an earlier build or earlier bars; the fix
itself moved these runs by at most 5 points of return (+38 on the 7-day,
top-1 run). The verdict that ZEC made most of it stands, and the claim
that it beat BTC without ZEC no longer does, except at 14 days.

On Kraken's 2015–2021 bars the default failed the pre-registered test:
behind BTC and cash in 2015–2017 (Sharpe 2.99 against 3.32 from its
first trade), and −34% with a 90% drawdown in 2018–2021 (see
[Pre-registered tests](#pre-registered-tests)).

## Intraday momentum

Does the early part of the day predict its last half-hour?

- **Crypto (11 pairs, 30m bars, 2022–2026):** yes, but weakly. The US
  session so far predicts its last half-hour by +2.35 bps, and its last
  hour by +3.84 bps (+8.5 bps on the strongest fifth of days). That's well
  short of 14 bps of costs.
- **SPY and QQQ (30m bars, Feb–Nov 2026, 181 days):** the paper's signal
  (prior close to 10:00) made +2.69 bps a day on QQQ (t = 1.5) and +0.91
  on SPY (t = 0.75). The session-so-far signal was negative on both. The
  sample is far too small to confirm or reject it.

## Breakout on stocks

- **SPY 30m, October 2026:** nr −12.87 (19 trades), inside −10.49 (18),
  range −14.84 (1). Too few trades to judge.
- **Pipe bottom (SPY, AAPL, QQQ, DKI):** on daily bars since 2016, SPY and
  QQQ made +0.2% a trade, about three trades a year, and AAPL −0.8%.
  Holding beat it everywhere except DKI, whose results rest on 1–8 trades.
- **Failed breakdown, 33 stocks and ETFs, daily since 2016:** +0.94% a
  trade (937 trades), but the median trade lost: a few big wins carry many
  small losses.
  - 2016–2021: +2.32% a trade. Since 2022: −0.36%.
  - Only broad ETFs stayed positive in both halves (+0.89% since 2022).
- **Double bottom, same 33 symbols:**
  - Daily: +0.71% a trade (321 trades, median +2.30%), positive in both
    periods (+1.03% since 2022). It trades about once a year per symbol,
    so it times entries rather than replacing holding.
  - 30m: +0.41% a trade (81 trades).
  - Triple bottoms were too rare to judge.
- **Inverse head-and-shoulders, same 33 symbols, daily** (`range_bars =
  60`): +1.35% a trade (62 trades, median +3.08%, 58% won); +0.98% in
  2016–2021 and +1.80% since 2022. On the same window the double bottom
  made +0.69% on 320 trades.
- **Triangles, same 33 symbols, daily** (`range_bars = 60`, 2 touches a
  side): ascending +1.67% a trade (390 trades, 43% won, median −2.25%):
  +1.48% in 2016–2021 and +1.91% since 2022. Symmetrical +1.36% (559
  trades, 38% won): +2.00% and +0.57%. A few large wins carry many small
  losses.
- **Cup-and-handle, same 33 symbols, daily:** with `range_bars = 250`
  and `swing_bars = 3`, +2.35% a trade (150 trades, 32% won, median
  −2.44%): +1.49% in 2016–2021 and +3.28% since 2022. With `range_bars =
  120` and the default swings, +1.06% (289 trades, 27% won). The stop
  under the handle is close, so most trades are stopped out and a few
  large ones carry the result.
- **Resting target, same 33 symbols, daily:** the double bottom went from
  +0.69% to +0.62% a trade, the ascending triangle from +1.67% to +1.27%,
  for the same reason as on crypto.
- **Shorts, same 33 symbols, daily** (each setup upside down; no borrow
  fee): lost on all but one. Double top −0.42% a trade (254 trades),
  descending triangle −1.32% (278), falling symmetrical triangle −1.02%
  (475), inverted cup −0.97% (152). The head-and-shoulders top made +0.77%
  (71), all of it since 2022 (−1.70% in 2016–2021, +3.96% since). Over a
  rising decade the shorts mostly paid for the market's drift.
- **Stop-and-reverse, same 33 symbols, daily:** it lowered every result:
  the double bottom from +0.69% to +0.17% a trade (the reversed shorts
  −0.94%), the ascending triangle from +1.67% to +0.85% (shorts −0.37%).
- **Double bottom on 1m, 5m and 15m (Sep 22 – Nov 6):** negative at every
  bar size: −0.05% to −0.21% a trade with each stock's estimated spread.
  The patterns are tiny, and the stop sits about twice as far as the
  target.
- **Opening range breakout (33 stocks, Sep 22 – Nov 6):** lost 7–19 bps a
  trade in every variant; the best was a 5-minute range on 1m bars. The
  published results trade only "stocks in play" (high volume or a gap),
  which this didn't screen for.

## Mean reversion on stocks

SPY and QQQ, daily bars from Mar 2016 to Nov 4, 2026 (2,687 bars, warmup
from Apr 2015), 15 shares a trade from $10,000, filled at the next open.
Connors RSI(2) buys at an RSI of 10 or under and sells at 90 or a close at
the 5-day average; RSI(14) buys at 35 or under below the lower 20-day
Bollinger band (2 deviations) and sells at 70 or the 20-day average. No
holding limit or stop.

| Symbol | Setup | Return | Worst fall | Trades | Won | A trade | Median held | Days in |
|---|---|---|---|---|---|---|---|---|
| SPY | Connors, 200-day filter | +23.26% | −5.77% | 93 | 70% | +0.33% | 4 days | 11% |
| SPY | Connors, no filter | +26.48% | −14.74% | 125 | 67% | +0.25% | 4 days | 16% |
| SPY | RSI(14) + band, 200-day filter | +4.42% | −13.02% | 16 | 75% | +0.61% | 19 days | 7% |
| QQQ | Connors, 200-day filter | +18.74% | −4.94% | 89 | 66% | +0.36% | 5 days | 12% |
| QQQ | Connors, no filter | +24.30% | −7.84% | 119 | 63% | +0.34% | 5 days | 16% |
| QQQ | RSI(14) + band, 200-day filter | +15.11% | −7.06% | 18 | 83% | +1.36% | 16 days | 7% |

- **Connors RSI(2) made money on both, with or without the filter.** The
  200-day filter cost SPY a little (+23% against +26%) and cut its worst
  fall from −14.7% (the 2020 crash) to −5.8%. On QQQ the filter's fall
  was −4.9% against −7.8%.
- **Holding the same 15 shares made more:** about +$8,530 on SPY (+85% of
  the account) and +$8,790 on QQQ (+88%). The strategy was in the market
  11–16% of days with a fixed 15 shares, so it put far less to work; per
  day invested it did well, and the cash between trades is free for
  something else.
- **RSI(14) under the band is rare:** 16–18 trades in ten years, too few
  to weigh its 75–83% won.
- **A second run agrees:** another model's backtest of the same six
  matched four exactly and was one trade off on the two filtered Connors
  runs (+23.19% and +18.37%, 94 and 90 trades). The cause wasn't found;
  several signals sat within 0.2% of the 200-day average, where a tiny
  difference in a price flips the filter.

## Daily stock setups against holding

Each daily stock setup above was rerun in Kestrel's backtester on the 35
Schwab stocks and ETFs, from Jan 2016 to Nov 2026. Each trade was then
compared with holding the same symbol over the same bars, its average daily
return times the bars held ("less drift"). The stocks rose about 1,355% over
the period, and these setups hold for 15–28 bars, so drift alone is worth
+0.9% to +1.7% a trade.

| Setup | Trades | A trade | Drift | Less drift | t | Symbols up | 2016–21 | 2022–26 | ETFs | Without the best 5 |
|---|---|---|---|---|---|---|---|---|---|---|
| Ascending triangle (`range_bars = 60`) | 407 | +1.90% | +1.24% | +0.67% | 1.3 | 20/35 | +0.35% | +1.05% | +0.09% | +0.06% |
| Cup-and-handle (`range_bars = 250`, `swing_bars = 3`) | 152 | +2.30% | +1.67% | +0.62% | 0.7 | 20/33 | −0.08% | +1.41% | +0.62% | −0.66% |
| Symmetrical triangle (`range_bars = 60`) | 574 | +1.27% | +1.09% | +0.17% | 0.5 | 17/35 | +0.76% | −0.55% | +0.12% | |
| Double bottom (`range_bars = 60`) | 327 | +0.90% | +0.89% | +0.01% | 0.0 | 18/35 | −0.39% | +0.52% | −0.05% | |
| Inverse head-and-shoulders (`range_bars = 60`) | 63 | +1.23% | +1.60% | −0.37% | −0.3 | 14/31 | −1.26% | +0.81% | −0.77% | |
| Failed breakdown | 967 | +0.95% | +1.38% | −0.43% | −1.4 | 15/35 | +0.81% | −1.61% | +0.33% | |
| Connors RSI(2), 200-day filter | 2,384 | +0.42% | +0.28% | +0.14% | 1.9 | 23/34 | +0.17% | +0.10% | +0.02% | |
| Connors RSI(2), no filter | 4,365 | +0.30% | +0.23% | +0.07% | 1.1 | 18/35 | −0.04% | +0.19% | −0.08% | |

- **No setup beats holding with any confidence.** The raw figures match
  the earlier runs (on 33 symbols then), but most of each trade's gain is
  the stock rising while it was held.
- **The two best are a few large trades in volatile stocks.**
  - The ascending triangle's +0.67% falls to +0.06% without its 5 best
    trades. One DKI trade made +90% over drift, and COIN, PLTR, TSLA and
    AMD together made +3.19% a trade.
  - The cup-and-handle falls to −0.66% without its 5 best trades.
  - Both setups were about even on ETFs and on AAPL, AMZN, GOOGL, META,
    MSFT and NVDA.
- **Connors RSI(2) with the 200-day filter comes closest**: +0.14% a trade
  over drift, positive in both periods and on 23 of 34 symbols. It holds
  about 4 bars, so per day in the market it earns about one and a half
  times holding's rate. On ETFs it is only +0.02%, and t = 1.9 is weak.
  Its entry beat random entries (see
  [Pre-registered tests](#pre-registered-tests),
  Nov 25 2026): +0.14% over drift a trade, against a 95th percentile of
  +0.05% for random entries in an uptrend with the same exit. Random
  entries that keep its same-day clusters reach +0.11%: it beats them
  overall, but not in 2016–2021 or 2022–2026 alone.

## Fair value gaps

Three bars in a row whose first high and third low do not overlap leave a
"fair value gap" in the middle bar. The published setup waits for a swing
low and a rally that breaks the last swing high before it, a "change of
character" when the market had been making lower highs and lower lows. It
then rests a buy limit at the midpoint (50%) of a gap the rally left inside
its own 50%–61.8% Fibonacci pullback, with a stop below the gap's middle bar
and a target at 2R.

Gemini 4 Carbon ran the tests, and Claude Opus 5.5 reran them with its own
code. The data:
- 11 continuous Binance.US USDT pairs: `1h` and `1d` from Jan 2022 to Nov
  2026, `4h` from Oct 2024 to Oct 2026.
- 35 Schwab stocks and ETFs: `1d` from Jan 2016 to Nov 2026, `30m` from Feb
  to Nov 2026.

Costs are 0 on resting limit entries and targets, and 7 bps (crypto) or 5 bps
(stocks) on stop and time exits. A limit fills only when price trades
strictly through it. Swings are 3-bar fractals, known 3 bars after they
print.

On daily stocks, a trade's return is also compared with holding the same
symbol over the same bars, its average daily return times the bars held
("less drift"). These 35 stocks rose about 1,355% over the period, so on daily
bars any long position makes money.

- **Does the gap pull price back, or bounce it better?** No.
  - The test compared gaps of at least 0.2 ATR with 3-bar up moves of the
    same ATR-scaled size whose wicks overlapped. A buy rested below each one
    for 20 bars, as deep below the close as the gap's midpoint.
  - Gaps filled about as often as the overlaps: 71–76% against 68–79%.
  - Once filled, both groups hit the middle-bar stop first 62–74% of the
    time.
  - Neither group did consistently better (gaps against overlaps): −0.24R
    against −0.21R on `1h` crypto, +0.04R against −0.14R on `1d` crypto,
    −0.13R against −0.05R on `1d` stocks, and −0.23R against −0.30R on `30m`
    stocks.
  - Gemini first found that gaps filled *less* often (71–76% against
    79–84%), but its control's buy rested at the middle of the 3-bar move,
    which is shallower. At equal depth the difference is between −4 and +3
    points.
- **Resting limits at the gap made nothing on any market or timeframe.**
  Each order rested up to 24 bars, with a `2R` resting target, and trades
  closed after 48 bars. `30m` trades closed at the end of the session. The
  table gives the average return per trade, net of costs, with the number of
  trades in brackets:

  | Variant | Crypto 1h (2022–26) | Crypto 1d (2022–26) | Stocks 1d (2016–26) | Stocks 1d, less drift | Stocks 30m (2026) |
  |---|---|---|---|---|---|
  | Plain 50%–61.8% Fib pullback (no gap) | −0.06% (8,212) | −0.86% (330) | +0.07% (1,563) | −0.13% | −0.05% (838) |
  | Raw gap midpoint | −0.09% (15,382) | +0.05% (518) | +0.16% (2,279) | −0.03% | −0.05% (1,291) |
  | Gap + Fib + change of character (the published setup) | −0.08% (1,562) | −0.31% (66) | +0.03% (184) | −0.11% | +0.01% (33) |
  | Gap + Fib + any break + trend SMA (1000h / 200d) | 0.00% (2,800) | −0.92% (114) | +0.11% (635) | −0.08% | −0.14% (86) |
  | Same, buying the top of the gap | 0.00% (3,138) | −0.95% (127) | +0.56% (790) | +0.12% (t = 0.7) | −0.10% (113) |

  - Crypto `4h` (14 USDT pairs) lost too: −0.13% a trade at the raw gap
    midpoint and −0.23% for the published setup.
  - Removing ZEC left the `1h` results unchanged.
  - Every stock variant that made money did so by holding a rising stock.
    Less drift, all of them landed within ±0.13% a trade, with |t| of 1.5
    or less.
  - The top of the gap, with no other rule, made +0.39% a trade on daily
    stocks (2,714 trades) but only +0.04% less drift. The same buy at an
    overlapping 3-bar move's third low made +0.02% (900 trades).
- **Gemini's simulator was too pessimistic on gapped opens.** When a bar
  opened below a resting buy limit, it filled the buy at the limit, not at
  the lower open. When that open was also below the stop, it booked the whole
  drop from the limit as a loss.
  - A real resting limit fills at the open, and so does Kestrel's backtester.
  - With Gemini's rule, the code here reproduces its figures: −0.19% for the
    raw gap midpoint on `1h` crypto (15,381 and 15,382 trades), and −0.15%
    against Gemini's −0.16% on daily stocks.
  - The rule mattered most where bars open away from the last close: ZEC
    (−0.51% against −0.01% a trade) and daily stocks.
  - Gemini's replay of the `1h` setups on `1m` bars (seven pairs, May–Oct
    2026) used the same rule. It confirms that stop-first ordering within a
    bar changes little (2–3 bps), not that the fills are right.
- **Kestrel's own `breakout` `fvg` setup did no better.** It buys on a stop
  above the gap's third bar (`entry = "stop"`), or with a post-only limit at
  the gap's top after a close above it (`entry = "throwback"`). Results from
  Kestrel's backtester, fees included:
  - Crypto `1h` (`max_hold_bars = 24`): −0.07% a trade with the stop entry
    (8,314 trades) and −0.15% with throwback (9,972). Without ZEC: −0.03% and
    −0.12%.
  - Daily stocks (`min_gap_bps = 50`, `max_hold_bars = 10`): +0.42% a trade
    with the stop entry (3,390 trades, 48% won) and +0.22% with throwback
    (2,753). But holding the same symbols over the same bars made +0.52% and
    +0.28%.
  - Less drift, that is −0.10% and −0.06% (t = −1.1 and −0.8). Since 2022 it
    is −0.32% and −0.19%. The ETFs alone fared no better.
- **What didn't rescue it:**
  - Gemini also tried wider gaps (`0.5` or `1.0` ATR), uncapped bar-close
    targets and swing-low stops. All stayed negative on `1h` crypto and were
    noise on daily bars; these ran with its fill rule and were not rerun.
  - Waiting for a bullish close inside the gap, then buying at that close
    and holding 10 bars, made +0.34% a trade on daily stocks (1,528 trades).
    Gemini's run of this gave +0.35%. Less drift, it is −0.13%. It lost
    0.14% a trade on `1h` crypto.
- Rejected: no variant beats holding the symbol, and the gap adds nothing
  over a plain 3-bar move of the same size.

## Published strategies, screened (Nov 2026)

Five ideas from the literature, screened before building any of them in
Kestrel, in a daily-bar simulation on the same database bars. Prices only,
so neither side earns dividends. Settings were chosen on a development
period, then fixed and run once on a holdout, as so many ideas have now
been tried on the same years:

- **Crypto:** develop on Jan 2022 – Dec 2024, hold out Jan 2025 – Nov
  2026. Universe: `momentum_rotation`'s 11 USDT pairs, filled at the
  daily close, at 7 bps a side.
- **ETFs:** develop on 2016–2022, hold out Jan 2023 – Nov 2026, at 1 bps
  a side. Median spreads in the recorded Schwab quotes are 0.40 bps on
  SPY, 0.46 on QQQ, 0.74 on IWM and 1.6–2.3 on sector ETFs, so the usual
  5 bps would be about ten times too much here. Idle cash earns nothing.
  BIL's price is no proxy for T-bills: it gains about 1.6 bps a day, then
  drops about 32 bps on the first trading day of each month when it pays
  out, and it ended 2023–2026 where it began. T-bills (4–5% a year in
  2023–2025) would add about that rate times the time spent idle. SHY, BIL
  and IEF were fetched for this.

| Idea | Development | Holdout | Benchmark (holdout) |
|---|---|---|---|
| Crypto trend ensemble: Donchian breakouts over 5–80 days, volatility-sized | +112%, 36% fall (BTC +130%, 67%) | +0%, 28% fall; −18%, 35% without ZEC | BTC −28%, 53% fall; 60% BTC and 40% cash −17%, 35%; the 10 coins without ZEC −51%, 65%; all 11 +89% (ZEC) |
| `momentum_rotation` ranked by return / volatility | +204% (current: +246%) | +159% (current: +139%) | |
| ... and sized by inverse volatility | +188% | +17% | |
| Turn of the month, SPY, day −2 to +3 | +23% (19% invested) | +11% | SPY +92%, 19% fall |
| Dual momentum, SPY / EFA, else IEF | +3% (from Oct 2019) | +68%, 19% fall | SPY +92%, 19% fall |
| GTAA-5 (SPY, EFA, EEM, IEF, GLD over the 10-month average) | +8%, 8% fall | +36%, 10% fall | the five held: +50%, 10% fall |
| IBS < 0.2 over the 200-day average, 9 ETFs, 3 slots, next open | +98%, 16% fall (SPY +90%, 34%) | +8% | SPY +92% |
| ... filled at the close | +69% | +17% | |
| ... SPY alone, filled at the close | +16% | +36%, 6% fall | |

- **None is worth building on this evidence.**
- **The crypto trend ensemble cut the drawdown, but showed no timing skill
  in the holdout.**
  - It ran at about 30% volatility, against 50% for BTC, so the fair
    comparison is BTC at that risk: 60% BTC and 40% cash.
  - Without ZEC it did the same as that (−18% against −17%), so its smaller
    loss than the coins' (−51%) came from being half invested, not from
    when it was. With ZEC it made 0%, 17 points ahead, from one coin again.
  - In development it beat 60% BTC (+112% against +78%), but those are the
    years it was set on.
  - Volatility sizing gave it little of ZEC's rally, as ZEC was the most
    volatile coin. Other lookbacks and volatility targets made −17% to +17%
    in the holdout.
  - Still the best candidate for a lower-risk crypto allocation, judged
    against 60% BTC and 40% cash. Built as `trend_ensemble` on the
    paper's own rules, which did better; see
    [Trend ensemble in Kestrel](#trend-ensemble-in-kestrel).
- **Volatility-adjusted rotation:** the risk-adjusted ranking was worse in
  development and better in the holdout, which is noise. Inverse-volatility
  sizing lost in both periods. Rotation's results are still mostly ZEC:
  without it, today's rotation made +245% in development and lost 37% in
  the holdout.
- **Turn of the month:** SPY earned 6.4 bps a day in the window against
  3.8 bps on other days in development, but 6.2 against 7.4 in the
  holdout.
- **Dual momentum and GTAA lost to holding:** by 24 points and by 14,
  with the same worst fall. Dual momentum missed 2020's rebound and still
  fell with SPY in 2022.
- **IBS beat SPY in development at realistic costs, then lost in the
  holdout.** Low-IBS closes are followed by about +8 bps overnight,
  against 3–4 bps on an average night.
  - Filled at the next open, as specified, the basket made +98% against
    SPY's +90% in development with half the fall, then +8% in the holdout.
  - Filled at the close it made +17%.
  - SPY alone at the close made +36% with a 6% fall, but that variant was
    the weakest in development (+16%).
  - It is invested about a quarter to half the time, so it lags holding
    unless the idle cash earns elsewhere.
- **Intraday ideas (opening range on "stocks in play", SPY noise area)**
  were not tested. They need years of 1-minute bars and, for the first, a
  scanner across thousands of stocks.
- **Corrections:** a first version of this section charged 5 bps a side
  on ETFs and counted BIL's price as the cash yield. That cost the IBS
  basket its development lead, and gave turn of the month +21% in the
  holdout, which was BIL's mid-month rise without its monthly drops.
  Another model's review found both.

## Trend ensemble in Kestrel

`trend_ensemble` ([trend-ensemble.md](strategies/trend-ensemble.md)) follows
Zarattini, Pagani and Barbon's rules, which differ from the variant screened
above: an entry on the highest close (not a break of the highest high), a
trailing stop at the channel's midpoint that only rises (not the lowest
low of half the lookback), nine lookbacks from 5 to 360 days, and each model
sized to 25% volatility over 90 days (not a portfolio-wide reference).
These are the paper's settings, not tuned here. Same 11 USDT pairs and
periods as the screen, 1,000 USDT, 2 bps taker fee and 5 bps slippage a
side, filled at the next price after each daily close. Binance.US has
about 850 daily bars before Jan 2022 for most of these pairs, so the
models start with that much history, not the 1,081 bars a live run asks
for:

| 1,000 USDT | Jan 2022 – Dec 2024 | Holdout, Jan 2025 – Nov 14 2026 |
|---|---|---|
| `trend_ensemble` | +31.8%, 7.2% fall, Sharpe 1.21 | +3.4%, 5.8% fall, Sharpe 0.30 |
| ... without ZEC | +35.4%, 7.6% fall, Sharpe 1.28 | −1.6%, 8.1% fall, Sharpe −0.09 |
| The same rules in the daily screen | +35% | +4%; −2% without ZEC |
| BTC and cash, same vol (14.5% / 15.7% BTC) | +16.4%, 13.2% fall, Sharpe 0.68 | −3.7%, 10.2% fall, Sharpe −0.26 |
| Hold BTC | +96%, 67% fall | −32%, 53% fall |

- **The backtest matches the screen** within 3.2 points in each period,
  so the strategy does what the screen did.
- **Rerun Nov 27 2026** on the fixed build (see [Trend ensemble: Kraken's
  bars, and its sensitivity](#trend-ensemble-krakens-bars-and-its-sensitivity-planned-and-run-nov-27-2026)),
  with the holdout to Nov 14 2026. First published: +32.7% (Sharpe 1.26)
  and +2.8% (0.26), and +36.4% (1.33) and −1.6% without ZEC. The build
  before the fix gives +32.2% (1.23) and +2.5% (0.23), so part of that
  gap is from earlier builds; the fix moved it to the figures above.
- **A first run of it was wrong in 2022–2023:** with XRP/USDT delisted
  (no bars from Jan 2021 to Jul 2023), every day waited for XRP's bar and
  completed only on the next day's first bar, ADA's, so ADA was never
  traded and the rest traded a day late. Its models also joined XRP's 2021
  and 2023 prices. Both are fixed (a symbol that misses a period is no
  longer waited for, and a gap of more than 7 bars and a week restarts
  its models); the totals moved by under half a point. Another model's
  review found it.
- **It runs at about 7–8% volatility**, a quarter of the variant above, so
  it is compared with BTC and cash mixed daily to its volatility (14.5%
  and 15.7% BTC). It beat that in both periods (paired 20-day circular
  block bootstrap p = 0.20 and 0.21; combined 2022–2026, Sharpe 0.89
  against 0.37, p = 0.13), and without ZEC too (+35.4% against +17.1% at
  15.1% BTC in 2022–2024, p = 0.17; −1.6% against −3.8% at 15.9% BTC in
  the holdout, p = 0.42), with a little over half the fall. That is the
  first holdout in this file to beat a benchmark of the same risk
  without ZEC, though only by about 2 points over two years of falling
  prices. *Corrected Nov 28 2026:* this table first used a fixed 20% BTC
  mix (10.8% and 8.7% volatility, not the same risk) and holding-BTC
  figures (+130% and −28%) copied from the screen's shorter window above.
  Holding BTC is measured over the same days as the rows above it, from
  the first day's close (+102% and −31% from each period's first open).
- **It made about 10% a year in 2022–2024 and 1.8% a year since,**
  against the paper's 18% over 2015–2025. Its weight per coin is small at
  25% volatility: on average 10% of equity was in coins, at most 40%.
- **Turnover was about five times equity a year:** 5,278 fills in under five
  years, most of them a few USDT as one model of nine changed, which is
  why the account needs to be large enough for Binance.US's 1 USDT minimum.
- Paper-trading on 1,000 USDT on Binance.US as runs 59 (default) and 60
  (`[20, 55]`) since Nov 30 2026 (runs 49 and 51 before them, from Nov 23),
  and on 1,000 USD on Kraken as run 69 since Dec 3; see Paper runs.

### On 13 ETFs (Schwab daily bars, 2019–2026)

The same rules, untuned, with `days_per_year = 252`, on SPY, QQQ, IWM, DIA,
EEM, EFA, GLD, TLT and the XLE, XLF, XLK, XLU and XLV sectors: 100,000 USD
(whole shares need it; on 1,000 USD most ETFs are a share or less of a
symbol's share), no commission, 5 bps slippage a side, filled at the next
price after each close. The full 1,081-bar warm-up of the nine lookbacks
starts the test in Sep 2019. Schwab's bars are split-adjusted but carry no
dividends, and cash earns nothing; both understate holding more than the
strategy, which was about half in cash.

| 100,000 USD | Sep 2019 – Dec 2022 | Holdout, Jan 2023 – Nov 5 2026 |
|---|---|---|
| Default 9 lookbacks | +7.9%, 5.3% vol, Sharpe 0.46, 5.9% fall; 41% invested | +16.8%, 5.3% vol, Sharpe 0.79, 5.5% fall; 48% invested |
| `lookbacks = [20, 55]` | +9.4%, Sharpe 0.51, 5.0% fall | +12.1%, Sharpe 0.60, 7.1% fall |
| SPY and cash at the default's volatility (22%; 35% in the holdout) | +8.0%, Sharpe 0.46, 8.3% fall | +27.4%, Sharpe 1.21, 7.1% fall |
| Hold SPY | +31.5%, Sharpe 0.46, 34.1% fall | +92.5%, Sharpe 1.21, 19.0% fall |
| Hold the 13, equal weight | +27.0%, Sharpe 0.46, 30.5% fall | +67.0%, Sharpe 1.18, 14.0% fall |

- **No edge over SPY at the same risk.** Level in 2019–2022 (0.46 against
  0.46), behind in the holdout (0.79 against 1.21; ahead in 5% of paired
  20-day block resamples). Its worst fall was smaller than the SPY mix's
  in both periods (5.9% against 8.3%, and 5.5% against 7.1%), not enough
  to make up the return. This agrees with the Turtle screen's ETF result
  (no timing edge over holding).
- **`[20, 55]` did no better here**: a little ahead in 2019–2022 and 5
  points behind the default in the holdout, at a quarter of the fills
  (728 and 881 against 3,262 and 3,705).
- **Rerun Nov 27 2026 on the fixed build** (see the single-stock test's
  note); the table is from it. First published: 0.50 (+8.5%) and 0.90
  (+18.9%). The build before the fix gives 0.50 and 0.81 (+17.0%), so
  the holdout's first figures came from an earlier build or earlier bars
  (EEM's were corrected after; see [ETFs,
  2003–2014](#etfs-20032014-planned-and-run-nov-27-2026)), and the fix
  itself moved the default by 0.02–0.04. The benchmark rows
  are from the stored bars as they are now, the same ones the single-stock
  test uses for SPY over the holdout (+92.5%, Sharpe 1.21); the first
  table's +101.4% and 1.30 for holding SPY do not match them.
- **Turnover** was about 10 times equity a year (7.1 million USD traded in
  seven years), most of it small resizes; free at Schwab, but each fill
  pays the spread.
- **Cash yield and dividends** (checked Nov 28 2026 across all six
  stock and ETF periods): crediting 3-month T-bill rates (Federal Reserve
  H.15 `TB3MS` / `DTB3`: averaging 0.89% a year in 2019–2022, 4.48% in
  2023–2026, 2.66% in 2003–2008 and 0.09% in 2009–2014) to each day's
  idle cash on both sides, and historical annual dividend yields to each
  held ETF or stock and to the benchmark, changes no verdict and widens
  the benchmarks' leads in rising markets. At ~5% volatility, SPY and
  cash holds more idle cash (64.5–78.0%) than the 13-ETF strategy
  (51.9–59.1%), as do the 18 stocks and cash (74.0–79.5% against
  70.6–71.4%):
  - 13 ETFs, Sep 2019 – Dec 2022: +12.8% against +11.8% for SPY and
    cash (Sharpe 0.71 against 0.66, excess Sharpe 0.54 against 0.49,
    p = 0.52; cash yield alone, +10.1% against +10.5%).
  - 13 ETFs, Jan 2023 – Nov 2026: +31.8% against +44.8% (Sharpe 1.38
    against 1.84, excess Sharpe 0.54 against 1.00; cash yield alone,
    +27.8% against +42.3%).
  - 13 ETFs, Jan 2003 – Dec 2008: +30.8% against +18.5% (Sharpe 0.86
    against 0.55, excess Sharpe 0.36 against 0.06, p = 0.22; level
    with the 13 held equally at +29.6% and Sharpe 0.83, p = 0.52).
  - 13 ETFs, Jan 2009 – Dec 2014: +23.2% against +35.8% (Sharpe 0.65
    against 0.94, excess Sharpe 0.64 against 0.93).
  - 18 stocks, Aug 2019 – Dec 2022: +25.1% against +15.5% for the 18
    held equally with cash (Sharpe 1.22 against 0.79, excess Sharpe
    1.05 against 0.63, p = 0.15).
  - 18 stocks, Jan 2023 – Nov 2026: +32.9% against +45.9% (Sharpe 1.57
    against 2.08, excess Sharpe 0.64 against 1.15).

### Falls, the rest, and a slice beside SPY (Nov 27 2026)

Two follow-ups to the tests above, from their daily equity curves: not
pre-registered, and with no pass or fail. Each was set up before it was
computed.

**In falls and in the rest.** A fall runs from a peak to the lowest close
before a new high, for declines of 20% or more in SPY (stocks and ETFs) or
30% or more in BTC (crypto). The rest is every other day, recoveries
included. Each strategy is set against its benchmark mixed with cash to
its volatility over the whole span:

| Run | Benchmark | All falls: strategy / benchmark | The rest: strategy / benchmark | Whole span, Sharpe |
|---|---|---|---|---|
| 18 stocks, Aug 2019 – Nov 2026 | the 18 held equally | −13.2% / −17.1% (2 falls, 218 days) | +59.9% / +65.8% | 0.90 / 0.88 |
| 13 ETFs, Aug 2019 – Nov 2026 | SPY | −9.2% / −16.5% (2 falls) | +39.6% / +58.2% | 0.65 / 0.76 |
| Kraken A8, 2015–2017 | BTC | −9.6% / −15.8% (5 falls, 82 days) | +92.6% / +72.7% | 3.01 / 2.04 |
| Kraken B, 2018–2021 | BTC | −8.9% / −22.9% (3 falls, 494 days) | +53.8% / +66.9% | 1.05 / 0.79 |
| Binance.US, 2022 – Nov 18 2026 | BTC | −9.3% / −21.4% (2 falls, 591 days) | +51.0% / +43.4% | 0.90 / 0.36 |

- **It loses less across the falls** in all five runs, by 4 to 14 points.
  Fall by fall it lost less in 12 of 14; the two exceptions are short
  Kraken falls in 2017 (Jan 4–11, −3.1% against −2.8%, and Sep 1–14,
  −4.2% against −3.2%).
- **In the rest it is mixed:** ahead in Kraken 2015–2017 and on Binance.US,
  behind on the stocks, the ETFs and in Kraken 2018–2021.
- **Where it passed or failed follows from the mix:** on crypto the falls
  were long and deep (2018: BTC −81% over 343 days; 2022: −67% over 324
  days), so what it saved there outweighed what it gave up. On the ETFs
  the two falls were short (the Covid fall was 23 days) and the rest was
  a long rise, so it fell behind.
- The stock curve joins the two test periods (B restarted at 100,000 and
  is chained on). The Kraken and Binance.US rows were rerun on Nov 27 2026
  on the fixed build (Sharpe 3.01 and 1.05; +32% in 2022–2024 and +3.4%
  after); first published from the old walk, they moved by at most 1.3
  points (Binance.US's BTC in the rest, +42.1% to +43.4%). The stock and
  ETF rows were rerun the same way: first published at 0.98 and 0.68
  (the stocks' rest +62.9% against +63.9%, level), the fixed build's
  open fills (see the single-stock test's note) lower them to 0.90 and
  0.65, and the stocks now trail in the rest. Their benchmarks are from
  the rebuilt calculation, which gives the first published ones on the
  old build to within 0.6 points and 0.02 of Sharpe.

**Crypto `trend_ensemble` beside SPY.** The Binance.US run's equity curve
(2 bps fee and 5 bps slippage) and SPY, on SPY's trading days from Jan 3
2022 to Nov 18 2026, weights reset on the first trading day of each month.
The crypto value on an SPY day is its last daily close at or before that
day's date, a close three hours after SPY's.

| Mix | Return | Volatility | Sharpe | Worst fall |
|---|---|---|---|---|
| SPY | +52.9% | 17.4% | 0.59 | −25.4% |
| SPY 90%, trend 10% | +51.9% | 15.8% | 0.62 (p = 0.09) | −23.3% |
| SPY 80%, trend 20% | +50.9% | 14.2% | 0.67 (p = 0.10) | −21.3% |
| SPY 60%, trend 40% | +48.3% | 11.4% | 0.77 (p = 0.11) | −17.1% |
| SPY 60%, cash 40% | +30.9% | 10.4% | 0.59 | −15.7% |
| SPY 60%, trend 20%, cash 20% | +39.4% | 10.8% | 0.69 (p = 0.10) | −16.4% |
| Trend alone | +37.1% | 7.8% | 0.87 | −7.6% |

*Rerun Nov 27 2026* on the fixed build's curve. The calculation was
rebuilt (the first script was not kept) and checked on the old build's
curve, where it gives the table first published here to within 0.2
points (the cash mix: +30.9% against +30.7%). The fix moved the trend
mixes by at most 1.0 point of return (trend alone, +36.1% to +37.1%).

- **The daily correlation is +0.19,** so a slice of it lowers the mix's
  volatility and worst fall while giving up little return: 20% of it cut
  the worst fall from 25.4% to 21.3% for 2.0 points of return.
- **In place of cash it did better:** SPY 60%, trend 20% and cash 20% made
  +39.4% against +30.9% for SPY 60% and cash 40%, at about the same
  volatility.
- **None of it is significant** (p = 0.09–0.11 against SPY alone, the
  same Sharpe as SPY and cash at any mix), over one span of under five
  years that held one long crypto fall, and on the crypto result that
  only just beat its benchmark in 2025–2026 (+3.4%).

### Checked against the paper: BTC on Kraken, 2015–2025

To check that the rules are the paper's, they were run on Bitcoin alone
over its period (Jan 1 2015 to Mar 19 2025), on Kraken's daily XBT/USD
bars from Oct 2013 (Kraken's downloadable OHLCVT archive; the paper used
coinmarketcap's prices). A Python replication of the paper's formulas
gave:

| BTC, Jan 2015 – Mar 2025 | CAGR | Vol. | Sharpe | Worst fall |
|---|---|---|---|---|
| Paper, Table 1 Combo (no costs) | 30% | 17% | 1.58 | 19% |
| Replication, no costs | 27.4% | 16.3% | 1.57 | 18.9% |
| Paper, Table 3 BTC (10 bps, 20% threshold) | 30% | 17% | 1.56 | 19% |
| Replication, 10 bps, 20% threshold | 27.3% | 16.6% | 1.53 | 19.5% |
| ... at 50 bps | 24.3% | 16.7% | 1.39 | 23.2% |
| Hold BTC | 73.1% | 70.5% | 1.13 | 83.6% |

- **The replication matches the paper's risk-adjusted results:** Sharpe
  within 0.03 and worst fall within a point for the ensemble, and within
  about 0.1 of Sharpe for each of the nine lookbacks alone. Returns are 2–3
  points a year lower throughout, which looks like the different price
  source (Kraken's thin 2013–2015 market against an index of exchanges).
- **Leverage never mattered on BTC:** its 90-day volatility never fell
  under 26% in the period, so 25% / volatility never reached 100%, and the
  paper's 200% cap and Kestrel's 100% give the same results.
- **Costs matter little:** the 20% threshold keeps turnover to about six
  times equity a year, so even 50 bps a trade leaves a Sharpe of 1.39.
- **Kestrel's `trend_ensemble` gives the same result as the replication.**
  It was run as a Kestrel backtest on the same bars (BTC/USD alone,
  100,000 USD, 10 bps a trade, filled at the close, `invest_fraction` 1).
  It starts on Sep 23 2016, the first day with Kestrel's 1,081 bars of
  warm-up in Kraken's data. From then to Mar 19 2025 both made 28.6% a
  year at 16.4% volatility, a Sharpe of 1.61 and a 19.5% worst fall
  (holding BTC: 79.5% a year, an 83.6% fall). It averaged 20% of equity in
  BTC, and at most 83%.
- **So the lower results above are the period, not the implementation.**
  The same rules on BTC alone, spot, at 10 bps made 34.4% a year (Sharpe
  1.78) in 2015–2021, 16.4% (Sharpe 1.09) in Jan 2022 – Dec 2024, and
  −3.6% (Sharpe −0.28) from Jan 2025 to Sep 2026, when holding BTC made
  −6.2%. The paper's decade includes three crypto bull markets, and our
  test periods include none.

## Turtle breakout screen

Tested from a [HowToTrade guide](https://howtotrade.com/wp-content/uploads/2024/10/The-Turtle-Trading-strategy.pdf)
and a modified long-only Turtle video: buy on a break of the 20-day high
(or 55-day for System 2), exit at whichever comes first of a fixed
`2 · ATR(20)` stop below entry or a trailing 10-day low (20-day for System
2), no profit target, no pyramiding. Single-asset runs use Kestrel's
`breakout` (`setup = "range"`, `atr_stop = 2`, `atr_bars = 20`, `trail_bars =
10` or `20`, `target_multiple = 0`); multi-asset runs simulate a shared
account with Kestrel's intra-bar OHLC walk at 5 bps a side for ETFs and 7 bps
for crypto:

| 5-asset portfolio (SPY, QQQ, GLD, SLV, BTC/USD), Jan 2016 – Sep 2026 | Return | CAGR | Vol. | Sharpe | Worst fall | Avg / peak exposure |
|---|---|---|---|---|---|---|
| Video rules on CFDs: 2% of high-water mark, uncapped (5%/yr swap) | +2,957% | +37.5% | 31.9% | 1.16 | −40.9% | 181% / 584% |
| 1× spot: 2% of high-water mark, first-come to 100% cash | +306% | +13.9% | 15.5% | 0.92 | −22.5% | 67% / 100% |
| 1× spot: 2% of equity, capped at 25% per asset | +578% | +19.5% | 14.2% | 1.32 | −18.2% | 52% / 100% |
| Hold the same 5 assets equally (rebalanced yearly, 1×) | +2,991% | +37.6% | 25.5% | 1.38 | −40.5% | 100% |
| Hold 45% in the 5 assets + 55% cash (same volatility) | +564% | +19.3% | 13.8% | 1.34 | −27.1% | 45% |

- **The video's returns come from hidden CFD leverage and Bitcoin, not ETF
  timing:**
  - A `2 · ATR(20)` stop on SPY or GLD is ~2% wide, so risking 2% of the
    high-water mark puts ~100% of equity into a single ETF and peaks at
    5.8× notional exposure across the five assets (paying ~$759k in swap
    fees on 100,000 USD, with 2018, 2021 and 2022 down and BTC at a 2.98 profit
    factor, matching the video's 3.01). The video's 16:30–18:00 ET flatten
    merely dodges the 17:00 ET CFD rollover fee; spot ETFs and spot BTC pay
    no swap fee.
  - At 1× spot, holding the same five assets equally matched the 5.8× CFD
    return (+37.6% CAGR, Sharpe 1.38), and a 45/55 asset/cash mix matched
    1× spot Turtle (+19.3% against +19.5% CAGR, Sharpe 1.34 against 1.32),
    with Turtle only trimming the worst fall (−18.2% against −27.1%).
- **Zero timing edge on ETFs; likely edge on BTC (`kestrel_app backtest
  breakout`, 2016–2026):**
  - SPY (67 trades, PF 2.97), QQQ (76, PF 1.86), GLD (63, PF 2.07) and SLV
    (70, PF 1.28) look profitable only because sitting long 34–53% of days
    captures upward drift. Tested individually against `exposure × hold`,
    none of 10 macro ETFs (SPY, QQQ, GLD, SLV, TLT, DBC, USO, EFA, EEM, UUP)
    beat drift with confidence (+1.90 bps/day on USO, t = +0.83, down to
    −1.91 bps/day on EFA, t = −1.91; |t| ≤ 0.86 on the other eight; a
    20-day block bootstrap gives the same t-values within 0.15). Filling
    daily levels on `30m` bars (`--fill-timeframe 30m`, Mar–Nov 2026) gave
    the same trades and within 1 bp of `1d` fills.
  - Without BTC, the 4-ETF 1× spot portfolio trailed `50% 4-ETFs + 50% cash`
    on Sharpe in both 2016–2022 (0.54 against 0.72) and the 2023–2026
    holdout (1.22 against 1.38). A 9-ETF macro basket (SPY, QQQ, EFA, EEM,
    TLT, GLD, SLV, DBC, UUP) also trailed passive holding on Sharpe in both
    periods across System 1 (`20/10`), System 2 (`55/20`) and 4-unit
    pyramiding (which fell to +7.9% total in 2016–2022).
  - **BTC/USD** (Kraken, 2016–Sep 2026) was the one asset to beat
    exposure-matched holding (+12.46 against +5.66 bps/day, +6.80 bps/day;
    t = 2.37 on daily returns and 2.33 with a 20-day block bootstrap, so the
    trades' runs of days do not inflate it; but it is one of 11 assets
    tested, so treat it as likely rather than proven, as the crypto trend
    literature also suggests): PF 4.32 on `20/10`
    (79 trades) and 7.82 on `55/20` (42 trades), already runnable as
    single-symbol `breakout`.
- **11 Binance.US USDT pairs (Jan 2022 – Dec 2024 vs Jan 2025 – Nov 14 2026
  holdout, risk-matched against `trend_ensemble`):**
  - The Python Turtle simulation was checked coin by coin against
    `kestrel_app backtest breakout` over 2022–2026 (10,000 USDT, fixed 100
    USDT risk): 10 of 11 coins matched exact trade counts and first-entry
    dates, with returns within 0.7 percentage points (BNB: 43 trades against
    42, and 1.0 point apart). This checks the entry, stop and exit rules; the
    shared account's sizing and per-coin caps are the simulation's own.
  - **Inside Kestrel (`kestrel_app backtest trend_ensemble`, 1,000 USDT, 7
    bps a side):** `lookbacks = [20]`, `[55]` and `[20, 55]` beat the
    default nine lookbacks on Sharpe in the holdout, with and without ZEC,
    and `[20]` and `[20, 55]` in 2022–2024 too (`[55]` trailed there), at
    4–10× fewer fills. Fewer lookbacks diversify less, so they ran at about
    9–10% volatility against 7–8%, and which single lookback did best
    flipped between the periods:

    | `trend_ensemble` in C++ | 2022–2024 (11 coins) | Holdout 2025–2026 | Holdout without ZEC | Fills, both periods |
    |---|---|---|---|---|
    | Default 9 lookbacks | +31.8%, 7.2% fall, Sharpe 1.21 (7.9% vol) | +3.4%, 5.8% fall, Sharpe 0.30 | −1.6%, 8.1% fall, Sharpe −0.09 | 5,278 |
    | `lookbacks = [20]` | +53.3%, 8.7% fall, Sharpe 1.48 (10.0% vol) | +10.7%, 7.9% fall, Sharpe 0.66 | +3.4%, 12.8% fall, Sharpe 0.24 | 1,001 |
    | `lookbacks = [55]` | +38.3%, 11.0% fall, Sharpe 1.14 (9.9% vol) | +10.9%, 5.3% fall, Sharpe 0.69 | +4.5%, 8.9% fall, Sharpe 0.31 | 505 |
    | `lookbacks = [20, 55]` | +44.9%, 9.8% fall, Sharpe 1.34 (9.6% vol) | +11.0%, 5.3% fall, Sharpe 0.71 | +4.3%, 10.7% fall, Sharpe 0.31 | 1,240 |

    *Rerun Nov 27 2026* on the fixed build, holdout to Nov 14 2026. First
    published (old walk): default 1.23, 0.20 and −0.17; `[20]` 1.44, 0.54
    and 0.14; `[55]` 1.14, 0.70 and 0.29; `[20, 55]` 1.31, 0.67 and 0.24.
    The build before the fix gives 1.23, 0.23 and −0.13 for the default,
    so a little of each gap is from earlier builds. The fix raised the
    holdout Sharpes most (default +0.07, `[20]` +0.13 on that build). The
    conclusions above hold.

  - **Volatility-matched Turtle vs `trend_ensemble` (paired 20-day circular
    block bootstrap, 10,000 replicates):** calibrating Turtle's `risk_pct` on
    2022–2024 to match `trend_ensemble`'s 7.8% volatility (`0.153%` for
    `20/10`, `0.154%` for `55/20`, `max_weight` 9%, locked for 2025–2026;
    same period benchmarks: BTC −26.9% / 53% fall, 20% BTC + 80% cash −5.4% /
    13.3% fall) gives the same drawdowns as `trend_ensemble` (−6.3% to −7.1%
    in 2022–2024; −3.6% to −7.2% in the holdout). In the holdout `20/10` made
    +15.9% (−7.0% fall, Sharpe 1.09) with ZEC and +3.5% (−7.2% fall, Sharpe
    0.39) without ZEC (`55/20`: +14.4% and +2.3%, −3.6% fall), ahead on point
    estimates, but no Sharpe gap is significant at 5% (holdout ΔSharpe for
    `20/10` +0.89, 95% CI [−0.08, +1.94], p = 0.085 with ZEC; +0.56, 95% CI
    [−0.28, +1.27], p = 0.15 without ZEC; `55/20` p = 0.20 and 0.24;
    2022–2024 p = 0.22–0.87). The bootstrap pairs each day's returns of
    the two strategies (correlation 0.7–0.9); a first run paired each
    `trend_ensemble` day with the next day's Turtle return (the equity
    CSV stamps a daily bar at its close) and gave p = 0.11–0.91. These
    compare with the `trend_ensemble` curves from before the backtest's
    walk fix; the fixed build's holdout Sharpe is 0.10 higher (0.30
    against 0.20), which narrows each gap, so none becomes significant.
    The Turtle simulation's daily series were not kept, so the p-values
    are not recomputed.
  - **Parameter grid (8 lookback pairs from `10/5` to `80/40` × 3 risk
    levels = 24 cells):** without ZEC, 2022–2024 Sharpe ranged from +0.84 to
    +1.43 (median +1.17) and 2025–2026 holdout Sharpe from −0.13 to +0.43
    (median +0.26, 19/24 positive); with ZEC the holdout ranged from +0.27
    to +1.16 (median +0.97, all 24 positive). Which cells did best did not
    persist between periods (Spearman ρ = −0.04 with ZEC, +0.07 without).
  - **Why not build a separate multi-coin Turtle:** at the same risk its
    drawdowns match `trend_ensemble`'s and no Sharpe gap is significant,
    ZEC drives most of its holdout gain, which lookbacks do best does not
    persist between periods (ρ ≈ 0), and Kestrel already runs the Turtle on
    one coin with `breakout` and 20- and 55-day channels on many with
    `trend_ensemble` (`lookbacks = [20, 55]`; its entry on the highest
    close, midpoint stop and volatility sizing differ from the Turtle's).
  - **What it does suggest:** every check here (risk-matched Turtle, the
    24-cell grid, and `trend_ensemble` with fewer lookbacks) did better
    than the default nine lookbacks in the 2025–2026 holdout, on point
    estimates. Choosing lookbacks after seeing the holdout would be fitting
    it, so the paper's defaults stay in the paper run; a test on Kraken's
    longer history (2016 on) would show whether the shortest and longest
    channels are a drag outside this sample.
    Done Nov 25 2026 (see
    [Pre-registered tests](#pre-registered-tests)):
    on 11 Kraken pairs over 2015–2021, `[20, 55]` was ahead of the default by
    0.01 and 0.10 in Sharpe (p = 0.48 and 0.26). The default stays.

## Stock spreads at the open

Kestrel's daily stock strategies send their orders at the session's open
(`OnSessionOpen`), so a fill pays the spread at 09:30 ET, not the mid-day
spreads quoted above. Median bid-ask spreads in the recorded Schwab
quotes, in bps of the mid, by time of day (ET). Five sessions have the
open recorded (Nov 18–24 2026), six the rest of the day, so these are a
first look:

| Symbol | 09:30:00–09:30:15 | 09:30–09:31 | 09:31–09:35 | 09:35–10:00 | 11:00–14:00 | 15:50–16:00 |
|---|---|---|---|---|---|---|
| SPY | 0.68 | 0.68 | 0.56 | 0.55 | 0.42 | 0.27 |
| QQQ | 1.09 | 0.94 | 0.91 | 0.78 | 0.63 | 0.46 |
| IWM | 1.13 | 1.13 | 0.76 | 0.76 | 0.75 | 0.38 |
| GLD | 1.47 | 1.48 | 1.21 | 0.92 | 0.62 | 0.57 |
| XLK | 8.21 | 6.07 | 3.18 | 1.85 | 1.23 | 0.62 |
| XLV | 8.85 | 7.80 | 3.90 | 2.23 | 1.11 | 0.56 |
| AAPL | 4.81 | 4.24 | 3.71 | 2.53 | 1.44 | 0.86 |
| NVDA | 4.20 | 3.78 | 2.83 | 1.93 | 1.32 | 0.78 |
| MSFT | 9.60 | 7.92 | 6.13 | 3.85 | 2.61 | 1.25 |
| TSLA | 11.71 | 10.09 | 7.36 | 5.98 | 3.93 | 2.08 |
| BA | 28.62 | 27.85 | 15.94 | 11.21 | 7.43 | 2.47 |
| MMM | 103.26 | 69.28 | 44.07 | 16.66 | 8.16 | 3.87 |

- **The first minute's spread is a median 1.9 times mid-day's on the 13
  ETFs** (1.0 to 7.0 times) **and 2.9 times on the stocks** (1.5 to 8.5).
  It narrows over the first half hour and is narrowest at the close.
- **A market order pays half the spread.** At the open that is under
  1 bps on SPY, QQQ and IWM and 2–5 bps on the sector ETFs and the
  largest stocks (TSLA about 6), about the usual 5 bps of slippage. Not
  on mid-caps: BA about 14 bps, DIS about 15 and MMM about 35–50 at the
  open (their whole mid-day spreads are 3–8 bps), and the small caps
  (AKAN, CLRO, FCUV) pay 60–290.
- **For the daily stock tests,** 5 bps a side stays fair for the ETFs and
  the largest stocks (applied to the 20-stock Connors RSI(2) trades above,
  the 09:30–09:31 half-spreads lower +0.239% over drift only to +0.207% a
  trade, +0.164% in the first 15 s, as half the trades fall in those large
  names). A strategy that trades mid-caps at the open should
  use each symbol's open spread, or fill a few minutes later
  (09:35–10:00 spreads are a quarter to four fifths of the first
  minute's, about half on the stocks). Pre-market
  quotes (09:28–09:30) are wider again on most of them (XLV 47 bps).

## Paper runs

In paper mode, from `~/.local/share/kestrel-paper`, on Binance.US market
data at a 2 bps taker fee and 5 bps of slippage unless a run says
otherwise. Each records its fills and P&L to the database (`runs`,
`fills`, `pnl_snapshots`), and `kestrel_app report` gives a line for each.

**Running now** (Jan 1 2027):

| Runs | Strategy | Account | Continues | Judged against |
|---|---|---|---|---|
| 82 | `trend_ensemble`, the paper's defaults, 11 USDT pairs | 1,000 USDT | 78 | BTC and cash at the backtests' volatility (about 15% BTC) |
| 83 | `breakout` BTC/USDT, long-only 20/10 Turtle | 100 USDT | 79 | holding BTC |
| 84 | `breakout` BTC/USDT, 10-day high, sold after a day | 100 USDT | 80 | holding BTC |
| 85 | `trend_ensemble`, the paper's defaults, the same 11 coins against USD on **Kraken**, at 40 bps maker, 80 taker and 5 bps of slippage | 1,000 USD | 81 | run 82, and BTC and cash as for it |
| 90 | `noise_breakout` on NQ, IBKR's paper account and data | one NQ contract | 89 | its plan, under [Upcoming tests](#noise_breakout-on-nq-a-paper-run-on-ibkrs-data-planned-dec-19-2026) |

Runs 82–85 started at 17:55 UTC on Dec 23 2026, with the same build and
settings as the runs they continue (commit 0bfb1bc plus the dated paper
fees, `[[paper.fee_changes]]`, committed as e481fe0), on fresh accounts.
Runs 82–84 pay 2 bps taker until 12:00 UTC on Jan 15 2027, then
[Binance.US's new
fees](https://support.binance.us/en/articles/19013181-updates-to-advanced-spot-trading-fees-effective-january-15-2027)
at its lowest volume tier: maker and taker 1.5 and 2.5 bps on BTC, 25 and 40
on ETH, SOL, BNB and XRP, 50 and 90 on the rest. Runs 86–90 are recorded
under their plan.

**Runs 78–81 ended about 05:27 UTC on Dec 23 2026**, when the machine
rebooted; like the runs before them, none could resume. They had started at
06:07 UTC on Dec 20. P&L at the last snapshot, realized and unrealized, in
the quote currency, except run 80, whose open trade is scored at its exit
(below):

| Run | P&L | Fills | At the end |
|---|---|---|---|
| 78 | −2.73 | 19 | holding 9 coins |
| 79 | 0 | 0 | never entered |
| 80 | −2.63 scored at its exit (−2.65 at the last snapshot) | 1 | long 0.0015 BTC, see below |
| 81 | −3.34 | 16 | holding 9 coins |

Run 80 bought 0.0015 BTC at 48,777.49 at 22:13 UTC on Dec 22, a new 10-day
high, and was cut off still long. Its trade is scored at the exit the
strategy would have made: with `max_hold_bars = 1`, a market sale at the
open after the Dec 23 bar, 00:00 UTC Dec 24, at 47,043.17 (the recorded
open 47,066.70 less the run's 5 bps of slippage), paying its 2 bps fee.
The stop, the 10-bar low (42,516.83) less 10 bps, was never near: Dec 23's low was
46,136.66. The trade lost 2.63 USDT, fees included (2.6% of the account);
BTC fell 3.5% from the entry to that open. At the last snapshot (47,022.42)
it was −2.65.

**Runs 59–69, 76 and 77 ended about 08:44 UTC on Dec 19 2026**, when the
machine stopped without a shutdown. The paper venue keeps its account in
memory, so none could resume. Their end times in `runs`, and those of runs
78–81, were set on Dec 28 to each run's last P&L snapshot. P&L at the last
snapshot, realized and unrealized, in the quote currency:

| Run | P&L | Not started again because |
|---|---|---|
| 59 | −1.63 | (run 78) |
| 60, `trend_ensemble` `[20, 55]` | −1.34 | no better than the default in any test |
| 61, 62 | 0, never entered | (runs 79 and 80) |
| 63 SOL, 67 XRP | 0, never entered | a round trip costs about 0.8% from Jan 15, the backtest's whole average trade |
| 64 ZEC | +0.84 | the same, at about 1.8% |
| 65 ETH | +1.82, still long | as SOL; due to sell at 00:00 UTC Dec 21 |
| 66 ADA | +1.26, still long | as ZEC; due to sell at 00:00 UTC Dec 21 |
| 68 HYPE | −9.97 | as ZEC; its losses also left too little cash for its fixed quantity, so 13 entries were refused |
| 69 | −0.83 | (run 81) |
| 76 `eth_mr` | −21.22 | about its fees and slippage over 1,026 round trips: no edge before costs |
| 77 `trend` | +0.47 | a smaller copy of run 59 |

**The runs that ended Dec 19**, as first listed (Dec 11 2026):


| Runs | Strategy | Account | Build, started | Judged against |
|---|---|---|---|---|
| 59 | `trend_ensemble`, the paper's defaults, 11 USDT pairs | 1,000 USDT | 0c9e077, Nov 30 | BTC and cash at the backtests' volatility (about 15% BTC) |
| 60 | `trend_ensemble`, `lookbacks = [20, 55]`, the same pairs | 1,000 USDT | 0c9e077, Nov 30 | the same, and run 59 |
| 61 | `breakout` BTC/USDT, long-only 20/10 Turtle | 100 USDT | 0c9e077, Nov 30 | holding BTC |
| 62–68 | `breakout` 10-day high, sold after a day: BTC/USDT, SOL/USDT, ZEC/USDT, ETH/USD, ADA/USD, XRP/USD, HYPE/USD, one process each | 100 USDT or USD each | 0c9e077, Nov 30 | holding each pair, and the seven as one account |
| 69 | `trend_ensemble`, the paper's defaults, the same 11 coins against USD on **Kraken**, at the account's real fees (40 bps maker, 80 taker) and 5 bps of slippage | 1,000 USD | 6b0863c, Dec 3 | run 59, and BTC and cash as for it |
| 76, 77 | one process, two strategies (`[[strategies]]`, [#85](https://github.com/trprice/kestrel/issues/85)): `eth_mr`, `mean_reversion` on ETH/USDT 1m (RSI(2) ≤ 10, exit at 70, `atr_stop = 2`, 0.01 ETH), and `trend`, `trend_ensemble` on BTC/USDT and SOL/USDT with `allocation = "500"` | 1,000 USDT shared | 3e0330f, Dec 10 | an operational check of running several strategies at once, not a strategy test |

**Where they stand** (`report`, Dec 11 2026 15:08 UTC; since each run's
start, realized and unrealized, in its quote currency): run 59 −4.40
(holding 5 coins), 60 −1.34 (flat), 61 0 (never entered), 62–68 0 except
ZEC (64) +0.84 and HYPE (68) −7.91 (all flat), 69 −2.93 (holding 4 coins),
76 `eth_mr` −2.28 over 101 round trips, about the fees and slippage on
0.01 ETH, and 77 `trend` −0.26 (holding 0.00024 BTC). Too few trades to
judge any strategy yet
([#23](https://github.com/trprice/kestrel/issues/23)).

**Fills against backtests:**
- Runs 59–69 (checked Dec 9 2026, backtests from 00:00 UTC Nov 30, run 69
  from Dec 3): 26 of 28 paper fills matched the backtest's by day, pair,
  side and quantity; the two that did not were on a bar not yet closed.
  Stop entries filled within a few bps of the backtest; market orders at
  the daily close mostly within ±20 bps, one at +119 bps (NEAR/USDT,
  Dec 5). Starting a backtest inside a bar delays its first entry by a bar
  ([#77](https://github.com/trprice/kestrel/issues/77)).
- `eth_mr` (runs 74 and 76, checked Dec 10 2026; see
  [#26](https://github.com/trprice/kestrel/issues/26)): 51 of 61 paper
  fills matched, under 1 bps apart on average. Every divergence came from
  a stop: the entry price moving the ATR stop, paper stops triggering on
  the bid where the backtest uses the bar's low
  ([#90](https://github.com/trprice/kestrel/issues/90)), and the bar's
  close arriving a second after the next minute starts. The paper runs
  made 3 more round trips and lost about 20% more, so a backtest flatters
  tight-stop intraday strategies a little.

They are runs 49–58 with the same settings, started again on fresh paper
accounts, so run 59 starts from cash; only ZEC's quantity changed (below).
On this build every run also posts a daily bar 30 minutes late, a feed
down for 5 minutes and the risk gate's actions to Discord.

- **`trend_ensemble` (runs 59 and 60, and 49 and 51 before them):** they
  rebalance at each 00:00 UTC close. Over Nov 23–30 run 49 went from
  cash to as many as six coins, each with one or two of its nine models
  long (at most 2.7% invested), made 9 fills and ended down 0.41 USDT
  (999.59). Run 51 found no trends and held cash. With BTC down about
  3.2% over the week, they ended about 4.3 and 4.9 USDT ahead of BTC and
  cash at the backtests' volatility (about 15% BTC), from holding cash.
  - **Against a backtest** (checked Nov 28 2026): from 00:00 UTC Nov 23
    to Nov 28, with `--bars-from-database --fill-at-close` (the bar after
    the Nov 27 rebalance was not yet stored), the backtest placed the
    same six buys as run 49: LINK on Nov 24, LTC and NEAR on Nov 26, and
    ADA, DOGE and XRP on Nov 27, in the same lot-rounded quantities. Run
    49's fills, at live quotes, were 4–20 bps above the closes the orders
    were placed on, and NEAR's was 112. For the three whose next daily
    bar is stored, the fills were 12–35 bps from that bar's open.
  - **Started at 03:03 UTC**, as run 49 was, the same backtest does not
    act on Nov 23's close and buys LINK on Nov 26, not Nov 24; see
    TODO.md, "Backtesting".
  - **Run 60 is the forward test of `[20, 55]`** against the default:
    the Kraken test and the sensitivity checks left the default in place,
    and no setting is changed on these results.
- **The 20/10 Turtle (run 61, and 50 and 48 before it):** `range_bars =
  20`, stop entry, 2-ATR stop over 20 bars, `trail_bars = 10`,
  `risk_per_trade` 2 USDT capped at 0.0015 BTC, with
  `max_loss_per_position` 15, `max_daily_loss` 15 and
  `max_consecutive_losses` 3. It arms a stop at the 20-day high each day
  (75,437 on Nov 30, 28% above BTC), so none of the three has entered.
- **The 10-day breakout (runs 62–68, and 52–58 before them),** the
  pre-registered next step of its pass in the Kraken test, at that test's
  settings (`range_bars = 10`, stop entry, `confirm = "none"`,
  `arm_bars = 1`, `max_hold_bars = 1`, `stop_buffer_bps = 10`, no target
  or trend filter):
  - One process per pair on its own 100, the separate-balances view of
    [The 10-day breakout as one account](#the-10-day-breakout-as-one-account-planned-and-run-nov-25-2026).
  - Each buys a fixed quantity, as the backtests sized it: 0.0015 BTC,
    1.256 SOL, 0.0541 ETH, 607 ADA, 94.9 XRP and 1.416 HYPE, about 90 at
    the Nov 27 close, and 0.088 ZEC. It does not compound.
  - **The entry is a stop at the 10-day high, so its cost is the quantity
    at that high, not at the close it was sized on.** Runs 52–58 armed on
    Nov 29 and 30 with no fills, except ZEC: at its 10-day high (about
    960, then 903, 23–30% above the Nov 27 close) 0.122 ZEC cost 117 and
    110, over its 100 balance and the 105 cap, and both entries were
    refused. Run 64 buys 0.088 ZEC, about 80 at a trigger of 903, which
    fits until ZEC's 10-day high passes about 1,190. ETH and HYPE cost
    99.7 and 99.3 at their Nov 30 triggers, so one that fills above its
    trigger can still be refused for want of cash; such a refusal is in
    its log.
  - `[risk]` is only a guard that does not bind on the tested rule
    (orders up to 105, 4 open). Run 43's loss limits are left out:
    `max_consecutive_losses = 3` would halt a rule that wins about half
    its trades.
  - What to expect, from the one-account test on Binance.US 2022–2026: a
    trade on a pair every few weeks, in the market about 41% of the time
    as seven pairs; its worst day was −6.0% and its worst 7 days −6.3%.
    On Kraken its daily returns moved with `trend_ensemble`'s (+0.59 in
    2015–2017, +0.68 in 2018–2021), so the two are less diversified than
    two strategies would suggest.

**Stopped:**
- **Runs 74 and 75 (Dec 10 2026):** the first half of the multi-strategy
  run on 45ef06f, stopped with SIGINT at 20:30 UTC while `eth_mr` held a
  position, to check the stop (its entries cancelled, its protective stop
  kept) and the restart, which went on as runs 76 and 77 on 3e0330f.
- **Runs 49–58 (Nov 23–30 and Nov 28–30):** stopped cleanly at 16:45 UTC
  Nov 30, each with its end time in `runs`, for the machine's restart,
  and started again as runs 59–68. PostgreSQL restarted a minute before
  the stop, as the updates began, so each logged one "cannot write a P&L
  snapshot" error and reconnected; those alerts were not posted before
  the processes exited.
- **Runs 46, 47 and 48 (Nov 19–23):** `trend_ensemble` default, `[20,
  55]` and the 20/10 Turtle, stopped flat with no trades and restarted as
  runs 49–51 on the build with Discord alerts (c10ad1a).
- **Runs 42 and 43 (Nov 18–19):** `momentum_rotation` (no trades) and the
  10-day breakout on SOL/USDT alone (no fills). Both stopped on Nov 19
  during a database outage, which left them without an end time in
  `runs`; so did runs 35 and 39.
- **`trend_ensemble`, run 45 (Nov 19), and run 44 before it:** the paper's
  defaults on 1,000 USDT, cash throughout. Run 44 (from 23:35 UTC Nov 18)
  was restarted as run 45 at 02:06 UTC Nov 19 on the build with the
  second Gemini review's fixes.
- **Market maker, Binance.US:** an 8-hour paper session (traded, recorded
  and stopped cleanly) and live runs on ZEC/USDT in Oct–Nov 2026. Run 12
  is the one with stored quotes; see the live check above.
- **DKI, `breakout` range 5m (Schwab, one session):** no trades.
- **ZEC/USDT and SOL/USDT, `breakout` range 1h with `trend_sma = 1000`
  (runs 17 and 16, Nov 7–11 2026):**
  - SOL was below its average throughout, so it made no entries.
  - ZEC entered 0.07 ZEC at 1289.23 on Nov 8, its only trade, and lost
    3.82 USDT on it. It was below its average from then on.
- **Restarted with risk limits (runs 19 ZEC, 20 SOL and 21 BTC, Nov 11–12
  2026):** the same settings, plus `max_loss_per_position` 15, 15 and
  10 USDT, `max_daily_loss` 15 and `max_consecutive_losses` 3, from the
  losing-streak test above. Each trade is 70–76 USDT of a 100 USDT
  account.
  - BTC/USDT had no trend filter. It was there to exercise live orders,
    fills, stops and exits while the market was below its averages, at
    an expected small loss (unfiltered, range 1h lost 0.05% a trade).
