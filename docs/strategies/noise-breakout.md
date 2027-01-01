# Noise breakout

`noise_breakout` trades an intraday trend breakout out of the "noise area" of
Zarattini, Aziz and Barbon, long and short, at most once a session. It is the
rule a viewer posted under the video "A Viewer Built a Day Trading Strategy I
Couldn't Break". Kestrel's pre-registered test of it on Nasdaq-100 futures,
June 2010 – 2019, passed: see
[strategy-tests.md](../strategy-tests.md#a-viewers-5-minute-trend-breakout-on-nasdaq-100-futures-20102019-planned-and-run-dec-16-2026).

Source: `include/kestrel/strategy/noise_breakout.hpp`,
`src/strategy/noise_breakout.cpp`; the indicators (`SimpleAtr`,
`EfficiencyRatio`, `NoiseAreaOf`) are in
`include/kestrel/strategy/patterns.hpp`.

```
kestrel_app run noise_breakout
kestrel_app backtest noise_breakout --from 2026-01-01 --to 2026-11-01
```

## The strategy in the source

The viewer's rules, on 5-minute bars in New York time:
- a rising 16-bar average, with the close above it;
- the close above the high of the 8 bars before;
- Kaufman's efficiency ratio over 20 bars above 0.40;
- the close above the noise area's upper band;
- signal bars ending from 09:40 to 15:00, one trade a day;
- a stop 2 ATRs (14 bars) from the entry, trailed 3.5 ATRs from the best price
  since the entry;
- flat at 15:55.

Shorts are the mirror image. The viewer tested it on CME Nasdaq-100 futures
from 2020 to November 2026.

**The noise area** is from Zarattini, Aziz and Barbon, "Beat the Market: An
Effective Intraday Momentum Strategy for S&P500 ETF (SPY)" (2024).
- **Sigma** at a time of day is the mean, over the last 14 sessions, of
  |close / that session's open − 1| at that time.
- **The bands** are max(today's open, yesterday's close) × (1 + sigma) and
  min(the same two) × (1 − sigma).
- A move outside them is taken as more than the day's usual noise.

## How it works

The indicators see only bars that open inside the regular session
(`MarketHours::Regular()`), so pre- and after-market bars from a data source
with extended hours change nothing. Over those bars, as one series running
across days:
- `Sma(sma_bars)` now and a bar ago;
- `RangeOf` the `breakout_bars` bars before the newest (the newest is not one
  of them);
- `EfficiencyRatio(er_bars)`;
- `SimpleAtr(atr_bars)`: the plain mean of the last `atr_bars` true ranges, not
  Wilder's smoothed `Atr`;
- `NoiseAreaOf(noise_days)`. It passes over a session that lacks the bar at
  that time of day (an early close, a gap) and uses the one before.

**Entries.** On each bar that closes while flat and the market is open, it
checks that:
- the bar is in the regular session and ends from `entry_after_open_minutes`
  after the open to `entry_before_close_minutes` before the close;
- no signal has come yet this session.

It then enters **long** at market when:

```
ER > min_er  and  close > SMA > SMA a bar ago
             and  close > the high of the breakout_bars bars before
             and  close > the noise area's upper band
```

and **short** at market on the mirror image (below a falling average, the low
and the lower band). The first signal of a session uses up its trade, whether
or not an entry follows (as in the test).

**Size.**
- With `risk_per_trade`, the size is `risk_per_trade / (atr_stop × ATR)`,
  rounded down to the lot and capped at `quantity` if that is set. A stop hit
  at its price then loses `risk_per_trade`.
- Without it, the size is `quantity`.

**The stop.**
- Once the entry has filled, a stop rests at the venue `atr_stop` ATRs (the
  signal bar's) from the price paid: a sell-stop under a long, a buy-stop over
  a short.
- At each bar's close in the trade, the trail is `trail_atr` ATRs (that bar's)
  from the best price since the entry: the highest high for a long, the lowest
  low for a short.
- The stop moves to the trail when that is tighter; it never loosens.
  `trail_atr = 0` leaves the stop where it started.
- Stop prices are rounded to the tick away from the price.
- If no stop could be placed, a close through it closes the trade at market.

**The exit.** The position is closed at market when either comes first:
- a bar ending `exit_before_close_minutes` before the close closes;
- the runner's session-closing hook fires (5 minutes before the close).

An entry still filling when either happens is closed as soon as it fills. A
position still open at a session's open is closed then.

**Shorts** need a venue that can short. Today that is the paper venue with
`[paper] allow_short = true`. Elsewhere the sale is refused and logged.

**Restarts.** The strategy saves its state (`Requirements::state`):
- the trade in progress (side, size, price paid, the signal's ATR, the stop,
  the best price);
- the session last traded.

After a restart it takes the trade up again, adopting the resting stop or
placing one, and does not trade a second time in a session. A saved state
that cannot be read stops it from trading. On a saved paper account
(`[paper] account`) the size comes from the account, an entry that filled just
before a crash is taken up too, and the bars missed move the trail.

**Missed bars.** Bars missed in a disconnect come late, all at once. They
update the indicators and the trail. A signal from one of them is not traded
if the time for the bar after it to close has already passed: it is logged as
missed and uses up its session's trade. A trade still held from an
earlier session is closed.

The market must have sessions: on an always-open market (crypto) there is no
noise area, and it logs an error and does not trade.

## How it differs from the source

- **Market and timing.** The test traded NQ futures, simulating entries at the
  next 1-minute open and stops inside 1-minute bars. Kestrel trades what its
  venues offer: an ETF such as QQQ or a stock. Entries are market orders when
  the signal bar closes, and stops rest at the venue.
- **Session-relative times.** The entry window and the exit are times relative
  to the session: 10 minutes after the open, 60 and 5 minutes before the close.
  On a full US day they are 09:40, 15:00 and 15:55. On an early-close day they
  move with the close, a day the test left out.
- **NQ on IBKR.** `config/ibkr-nq-noise-breakout.example.toml` runs the
  tested rule on NQ in paper mode on IBKR's data (see
  [strategy-tests.md](../strategy-tests.md#noise_breakout-on-nq-a-paper-run-on-ibkrs-data-planned-dec-19-2026)).
- **Rolls.** The test skipped futures roll days. On a futures provider that
  reports its contract (IBKR), the first two sessions on a new contract take
  no entry, as the test skipped the day the front contract changed and the
  day after: the averages, breakout range, ratio, ATR and the noise band's
  previous close still hold the old contract's bars. A run started after the
  roll warms up on the new contract alone and trades at once. Stocks and
  ETFs have no rolls.

## Parameters

In the `[strategy]` table (see [configuration.md](../configuration.md#strategy)).

| Key | Meaning |
|---|---|
| `symbol` | required; must be in `[general] symbols` |
| `timeframe` | the bars it trades (default `5m`); intraday only |
| `quantity` | without `risk_per_trade`: the units of every entry (required, above zero); with it: the most an entry trades (0 or omitted: no cap) |
| `risk_per_trade` | quote asset lost if the starting stop is hit, from which each entry is sized (default 0: off) |
| `direction` | `both` (default), `long` or `short` |
| `sma_bars` | the average that must rise (fall) with the close above (below) it (default `16`; at least `2`) |
| `breakout_bars` | the bars before the signal bar whose high (low) the close must pass (default `8`) |
| `er_bars`, `min_er` | the efficiency ratio's bars and the level it must exceed (defaults `20` and `0.40`; `min_er` from 0 to under 1) |
| `noise_days` | the sessions the noise area averages (default `14`) |
| `atr_bars` | the simple ATR's bars (default `14`) |
| `atr_stop` | the starting stop, in ATRs from the price paid (default `2`; above zero) |
| `trail_atr` | the trail, in ATRs from the best price since the entry (default `3.5`; `0`: no trail) |
| `entry_after_open_minutes` | signal bars must end at least this long after the regular session's open (default `10`) |
| `entry_before_close_minutes` | and at least this long before its close (default `60`; not under `exit_before_close_minutes`) |
| `exit_before_close_minutes` | the bar ending this long before the close closes the position (default `5`) |
| `warmup_bars` | bars kept for the indicators (default 0: `noise_days + 2` regular US sessions of the timeframe, 1,248 for 5-minute bars; at least what the bar indicators need, `max(sma_bars, breakout_bars, er_bars, atr_bars) + 1`) |

The default warmup assumes 390-minute US sessions. For another market, set
`warmup_bars` to cover `noise_days + 2` of its sessions (today's, the
`noise_days` before it, and one to spare for a session passed over). With too few bars the
noise area cannot be worked out, and a warning is logged each session.

### Example: QQQ on paper, long and short

```toml
[general]
provider = "schwab"
mode     = "paper"
symbols  = ["QQQ"]

[paper]
allow_short = true
default_quote_asset = "USD"
initial_balances = { USD = "5000" }

[strategy]
symbol         = "QQQ"
timeframe      = "5m"
risk_per_trade = "10"
quantity       = "25"
```
