# Squeeze breakout

`squeeze_breakout` is a long-only volatility squeeze breakout on closed bars,
after John Carter's TTM Squeeze (*Mastering the Trade*, McGraw-Hill, 2005; see
[StockCharts: TTM Squeeze](https://chartschool.stockcharts.com/table-of-contents/technical-indicators-and-overlays/technical-indicators/ttm-squeeze)):
it waits for Bollinger Bands to compress inside Keltner Channels for at least
`squeeze_bars` closed bars and buys when the bands widen back out with an
upside breakout above the upper Bollinger band.

Source: `include/kestrel/strategy/squeeze_breakout.hpp`,
`src/strategy/squeeze_breakout.cpp`.

```
kestrel_app run squeeze_breakout
kestrel_app backtest squeeze_breakout --from 2025-01-01 --to 2026-11-01
```

## The strategy in the source

**Carter's TTM Squeeze** (*Mastering the Trade*, 2005, Chapter 11) measures
quiet consolidation by comparing standard-deviation bands to average-true-range
channels on the same bars:
- *Bollinger Bands:* 20-period simple moving average of the close (`bb_period =
  20`) plus and minus 2.0 population standard deviations (`bb_width = 2.0`).
- *Keltner Channels:* 20-period exponential moving average of the close
  (`kc_ema_period = 20`) plus and minus 1.5 times the 20-bar Average True Range
  (`kc_atr_period = 20`, `kc_multiplier = 1.5`), in the EMA/ATR form of Raschke
  and Connors (*Street Smarts*, 1995).
- *The squeeze:* when both Bollinger bands pull inside the Keltner channels,
  volatility has contracted (Carter draws red dots along the zero line and
  looks for roughly 6 dots or more of compression before the release).
- *The release ("firing"):* the first bar on which the Bollinger bands expand
  back outside the Keltner channels (the first green dot). Carter takes the
  trade in the direction of a momentum histogram (linear regression or close
  relative to the Donchian/SMA midline) and exits once that histogram turns
  against the trade for two consecutive bars, with an initial protective stop.

## How it works

At offset `back` from the newest closed bar (`back = 0` is the newest bar), the
strategy evaluates:
- `Bollinger(bars, bb_period = 20, bb_width = 2.0, back)`
- `Keltner(bars, kc_ema_period = 20, kc_atr_period = 20, kc_multiplier = 1.5, back)`

A bar at offset `back` is **in a squeeze** when both Bollinger bands lie
strictly inside the Keltner channels:

```
bb.upper < kc.upper && bb.lower > kc.lower
```

On each closed bar (`back = 0`), while flat with no order working (and not in
the session-closing window when `flatten_at_close` is set), it buys `quantity`
at market when all of the following hold:
1. **Prior squeeze:** every one of the `squeeze_bars` (default `6`, at least
   `1`) closed bars immediately before the newest bar (`back = 1 ..
   squeeze_bars`) was in a squeeze (`bb.upper < kc.upper && bb.lower >
   kc.lower`).
2. **Widening release:** on the newest bar (`back = 0`), at least one Bollinger
   band is no longer strictly inside the Keltner channels:
   `(bb0.upper >= kc0.upper || bb0.lower <= kc0.lower)`.
3. **Upside breakout:** the newest bar closes strictly above the upper
   Bollinger band (`bar.close > bb0.upper`).
4. **Trend filter (when `trend_sma > 0`):** `bar.close > *Sma(bars,
   trend_sma)`.

While long, its exits split into one default rule and three opt-in rules:
- **Default exit (on by default):** **midline cross** — sells everything at
  market on the first closed bar at or below the Bollinger midline
  (`bar.close <= bb0.middle`, the `bb_period`-bar simple average).
- **Opt-in exits (all off by default):**
  - `atr_stop` (`0` by default): when `> 0`, places a resting sell-stop order
    (`OrderType::kStop`) at the venue `atr_stop` ATRs under the average price
    paid (`entry_price - atr_stop * entry_atr`), using the signal bar's
    `kc0.atr` (the `kc_atr_period`-bar Wilder ATR), rounded down to the tick
    and sized to the held position rounded down to the lot after any base-asset
    fee. If `bar.close - atr_stop * kc0.atr` rounds to zero or below on the
    signal bar, no entry is taken. Before any market exit, the resting stop is
    cancelled first so the shares or coins it locks are free to sell (if the
    stop already filled, no second sell is sent; if it partly filled, only the
    remainder is sold; if the cancel fails, it is retried on the next bar). The
    bar's close is checked against `bar.close <= stop` only while no stop order
    could rest at the venue (`!HasStop()`, for instance after a rejected
    placement when the price has gapped through the stop).
  - `max_hold_bars` (`0` by default): when `> 0`, sells at market once
    `bars_held >= max_hold_bars`.
  - `flatten_at_close` (`false` by default): when `true`, sells at market in
    `OnSessionClosing` (5 minutes before a session closes), cancels any queued
    closed-market buy, flattens any in-flight market buy as soon as it fills,
    and takes no new entry until `OnSessionOpen`. Has no effect on a 24/7
    crypto venue, which has no session close.

On a market that closes, an order due while it is closed is sent at the next
open: an entry goes only if its signal still stands on the last bar before the
open; an exit or protective stop always goes.

Its orders and optional resting stop go through `SingleOrderPosition` (see
[writing-strategies.md](../writing-strategies.md)): one market order at a time,
the position counted from the fills, an order filled in parts waited on until
its last part, a buy's fee in the coin off what is held, and a sell or stop
rounded down to the lot. A sale by another order (by hand, or the risk gate
closing the position) changes what is held: the strategy stays long in what is
left (re-sizing any resting stop to that remainder) until too little remains to
sell, and defers competing sells and stop replacements while a risk-gate close
is active.

Saved-state persistence across restarts (`Context::State` / `StateStore`) is
intentionally omitted (`Requirements::state = false`, `MayAdopt() == false`)
until the strategy passes a pre-registered backtest screen: a restarted `run`
begins flat and does not adopt pre-existing holdings.

## How it differs from the source

| | Carter (*Mastering the Trade*, 2005) | Kestrel (`squeeze_breakout`) |
|---|---|---|
| Bands and channels | 20-SMA ± 2.0 SD Bollinger Bands inside 20-EMA ± 1.5 × 20-ATR Keltner Channels | the same defaults (`bb_period = 20`, `bb_width = 2.0`, `kc_ema_period = 20`, `kc_atr_period = 20`, `kc_multiplier = 1.5`), with population SD and Wilder's ATR |
| Squeeze length | typically ~6 red squeeze dots before firing | `squeeze_bars = 6` consecutive preceding bars strictly inside Keltner (`bb.upper < kc.upper && bb.lower > kc.lower`) by default; configurable (`>= 1`) |
| Release and direction | bands expand outside Keltner; direction from a momentum oscillator histogram | `(bb0.upper >= kc0.upper \|\| bb0.lower <= kc0.lower)` paired directly with a close strictly above the upper Bollinger band (`bar.close > bb0.upper`), plus optional `trend_sma` |
| Entry timing | entered as the squeeze fires | evaluated on the closed bar (`back = 0`); the market buy executes at the next price (next bar's open in a bar backtest) |
| Exits | two bars of waning momentum histogram, plus an initial stop | midline cross (`bar.close <= bb0.middle`) on by default; optional resting `atr_stop` (in `kc0.atr` multiples), `max_hold_bars` and `flatten_at_close` |
| Shorts | trades both upside and downside releases | long only (a downside release where `bb0.lower <= kc0.lower` and `bar.close <= bb0.upper` does not enter) |
| Size | discretionary / account risk | a fixed `quantity` per trade, or volatility-targeted (`target_vol`) from available/allocated quote cash |
| Restarts | not applicable | starts flat (`Requirements::state = false`); saved-state persistence omitted until screened |

## Parameters

In the `[strategy]` table (see [configuration.md](../configuration.md#strategy)).

| Key | Meaning |
|---|---|
| `symbol` | required; must be in `[general] symbols` |
| `quantity` | base units per order, above zero; optional upper cap when `target_vol` is set (0 or omitted: no cap) |
| `target_vol`, `vol_bars`, `days_per_year` | annualized target volatility to size each entry to (`min(target_vol / vol, 0.99)` of available or allocated quote cash at the last close when the order goes out, rounded down to the lot and skipped under the venue's minimums; default 0: off, buys `quantity`), return bars for the sample volatility (default 90; 2 to 10000; asks for `vol_bars + 1` warmup bars), and trading days a year to annualize daily bars (default 365, 252 for US stocks; other timeframes need 365; bars other than daily are annualized as trading round the clock, so on a stock's intraday bars the volatility reads about 2.3 times too high and entries come out that much smaller) |
| `allocation` | with `target_vol`, cap the quote-asset cash sized from and spent (default 0: the whole available balance; reduced by net losses, not raised by profits; required above 0 when sharing a quote asset across `[[strategies]]` slots) |
| `timeframe` | the bars it trades (default `1h`) |
| `bb_period` | Bollinger SMA and standard-deviation period (default `20`; at least `2`) |
| `bb_width` | Bollinger band width in population standard deviations (default `2.0`; above zero) |
| `kc_ema_period` | Keltner midline EMA period (default `20`; at least `1`) |
| `kc_atr_period` | Keltner Wilder ATR period, also used by `atr_stop` (default `20`; at least `1`) |
| `kc_multiplier` | Keltner channel half-width in ATRs (default `1.5`; above zero) |
| `squeeze_bars` | consecutive preceding bars (`back = 1 .. squeeze_bars`) that must be strictly inside Keltner before the release bar (default `6`; at least `1`) |
| `trend_sma` | buy only when `bar.close` is strictly above this simple average; `0` (default) for none, else at least `2` |
| `atr_stop` | resting sell-stop distance under the average entry price, in `kc_atr_period`-bar ATRs (`kc0.atr`); `0` (default) for none |
| `max_hold_bars` | sell after this many closed bars held; `0` (default) for no limit. A bar that closes while an order is working is not counted |
| `flatten_at_close` | sell in `OnSessionClosing` before the session closes and block new entries until `OnSessionOpen` (default `false`) |

The warmup is `max(bb_period + squeeze_bars, max(3 * kc_ema_period, 6 *
kc_atr_period + 1) + squeeze_bars, trend_sma)` (`127` bars at the defaults; and
at least `vol_bars + 1` with `target_vol`), so
both the EMA and Wilder's ATR inside `Keltner` have settled across all
`squeeze_bars + 1` evaluated bars.

### Example: Carter's 6-bar TTM Squeeze on hourly crypto, with ATR stop

```toml
[general]
provider = "binanceus"
mode     = "paper"
symbols  = ["BTC/USDT"]

[strategy]
symbol        = "BTC/USDT"
quantity      = "0.01"
timeframe     = "1h"
bb_period     = 20
bb_width      = 2.0
kc_ema_period = 20
kc_atr_period = 20
kc_multiplier = 1.5
squeeze_bars  = 6
trend_sma     = 200
atr_stop      = 2.0
```

### Example: Intraday US equity squeeze, flattened before the close

```toml
[general]
provider = "schwab"
mode     = "paper"
symbols  = ["SPY"]

[strategy]
symbol           = "SPY"
quantity         = "10"
timeframe        = "15m"
squeeze_bars     = 6
atr_stop         = 2.0
max_hold_bars    = 16
flatten_at_close = true
```
