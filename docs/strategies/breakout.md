# Breakout

`breakout` trades the break out of a bar pattern, after Fidelity's
"Identifying Chart Patterns with Technical Analysis" webinar deck, with
Charles D. Kirkpatrick II
([PDF](https://media.fidelity.com/assets/Fidelity.com_VMS/904/347/TA_Session_3_Identifying_Chart_Patterns.pdf)),
which draws on Kirkpatrick and Dahlquist, *Technical Analysis: The Complete
Resource for Financial Market Technicians* (2nd ed.). It waits for a setup,
enters when the price breaks above the setup's high, protects the trade with
a stop below the setup's low, and takes profit at the setup's height above
the entry. With `direction = "short"` it does all of this upside down.

Source: `include/kestrel/strategy/breakout.hpp`, `src/strategy/breakout.cpp`;
the pattern detectors are in `include/kestrel/strategy/patterns.hpp`. Results
are in [strategy-tests.md](../strategy-tests.md): [crypto](../strategy-tests.md#breakout-on-crypto-mayoct-2026) and [stocks](../strategy-tests.md#breakout-on-stocks).

## The method in the deck

**Breakouts.** A breakout is the price going through a trend line, a
support or resistance level, or an earlier turning point. It signals that
buyers and sellers have changed their behaviour, and the start or end of a
trend.
- *Confirmation:* a filter decides whether a breakout has happened. The
  deck lists five: within the bar, a number of closes beyond the level, a
  time, a percentage or a number of points, and an amount of money.
- *Entry:* a buy-stop order enters once the price breaks out.
- *Protective stop:* set before the entry, so the risk is known. It goes
  beyond the trend line or the support level, with a filter (a percentage,
  points or money).
- *False and failed breakouts:* a false breakout goes through the level and
  comes straight back. A failed one (a trap) then breaks out the other way.
  The deck trades both sides: enter on the breakout with a protective stop
  just beyond the breakout bar's other end, and an entry stop the other way
  at the same price, a stop-and-reverse.
- *Throwbacks:* after a breakout up, the price often comes back to the
  level (a throwback; after a breakout down, a pullback). Waiting for one
  gets a better price, but throwbacks do not always come, and performance
  can suffer.
- *Targets:* most patterns' price target is the pattern's height added to
  the breakout price.

**The patterns** (with their targets):
- *Double and triple bottoms:* two or three troughs at about one price,
  separated by peaks; complete on a break above the peaks. The target is
  the height from the troughs to the highest peak, added to the breakout
  price (for a triple, to the highest peak).
- *Rectangles:* a range between support and resistance, with many false
  breakouts. A shortfall (a swing that turns before reaching the other
  side) often shows the breakout's direction. The target is the range's
  height beyond the line broken.
- *Triangles:* symmetrical (a falling upper line and a rising lower one,
  each touched at least twice), ascending (flat top, rising bottom) and
  descending (falling top, flat bottom). Each can break either way; the
  target is the height from the highest peak to the lowest trough, from
  the breakout price.
- *Head and shoulders:* for a bottom, three troughs with the middle one
  lowest, complete on a break of the neckline through the peaks between
  them. The target is the head's distance from the neckline, from the
  neckline.
- *Cup and handle:* a rounded (not V-shaped) bottom between two lips, then
  a small handle, complete on a break above the lips. The target is the
  depth from the right lip, added to the breakout price.
- *Pipe bottom:* two wide bars at the end of a long fall, the first ideally
  closing at its low and the second in the upper half of its range; more
  reliable on weekly bars. Entry is on a break above the second bar; the
  target is the pair's height (the higher high to the lower low) added to
  the higher high.
- *Narrow range (NR4) and inside bars:* low volatility before a move. An NR4
  is a bar narrower than the three before it, traded on a break of its high
  or low. An inside bar, within the range of the bar before, is bought on
  the next bar's open above the inside bar's close.
- *Also covered:* wedges, flags and pennants, gaps (the "explosion gap
  pivot", bought above the gap bar's high after a throwback that does not
  fill the gap), and candlestick patterns.

## How a trade goes

The description below is of the long side; for a short, read it with every
price mirrored (see [Shorts](#shorts)).

**Flat.** On each closed bar the strategy looks for its setup. A setup arms an
entry, provided that with `trend_sma` the close is above its average. The
entry is a buy-stop one tick above the setup's high, raised by
`confirm_percent` with `confirm = "percent"`. With `confirm = "closes"` it is
a watch instead, which buys at market once `confirm_closes` closes in a row
are above the trigger. An entry that has not triggered within `arm_bars` bars
is cancelled, and the next setup can arm.

**Throwback entries.** With `entry = "throwback"` the breakout is not bought
but waited for. First comes a close above the trigger within `arm_bars`
(`confirm_closes` of them with `closes`, above the raised trigger with
`percent`). Then a post-only limit buy rests at the level broken, the setup's
high, for `throwback_bars` bars. It fills only if the price comes back to
that level, and then as a maker: no slippage, and the maker fee (zero on many
Binance.US pairs) instead of the taker fee. The stop and target sit where they
would for a stop entry, so the target is the same height above the lower
fill. A breakout that runs without looking back is missed, which is the
deck's caveat that throwbacks do not always occur.

**Long.** When the entry fills, a sell-stop rests at the setup's low less
`stop_buffer_bps` (with `atr_stop`, that many ATRs under the level broken).
The target is checked on closes: a bar closing at or above it sells at market,
cancelling the stop first, because a spot account cannot hold the same shares
for two sell orders. The `max_hold_bars`-th whole bar held does the same, and
so does the session's closing hook with `flatten_at_close`.

**Resting target.** With `resting_target`, the target rests at the venue as a
sell limit paired with the stop, one-cancels-other (`TradingVenue::PlaceOco`).
Whichever fills first, the venue closes the other. If the target fills only in
part, the pair is taken down and the rest sold at market. The paper venue,
Binance.US and Schwab have such pairs. On a venue without them, or when the
venue refuses the pair (the price already past the target, or a risk limit the
pair's two orders break), the stop rests alone and the target is left to the
close for the rest of the trade. A pair whose placement got no answer (a
timeout, network error, 5xx or unparseable 2xx) may be resting, so nothing else
is placed until `GetOpenOrders` has been checked: if both legs are open they
are adopted (and tracked for order updates), a lone matching stop leg is
adopted with the target left to the close, and any other active closing-side
order on the symbol is cancelled while the market is open before placing again
(assuming Kestrel is the sole trader on the symbol; see
[running.md](../running.md)). A pair that came back half closed is taken down
and tried again on the next bar.

**Moving the stop.** With `breakeven_r` or `trail_bars`, a close that is not
an exit can raise the stop. `trail_bars` trails the lowest low of the last
`trail_bars` bars less `stop_buffer_bps`, or, with `trail_atr`, the highest
close of those bars less `trail_atr` `atr_bars`-bar ATRs (Chuck LeBeau's
Chandelier Exit, whose usual settings are `trail_bars = 22` and
`trail_atr = 3`). The resting stop is cancelled and placed again at the new
level. A raised stop is never lowered, and never placed at or above the close.
While the market is closed (daily bars, or a bar that closes the session) the
new stop is placed at the next open. If the venue refuses it there (an open
that gapped below it), the position is sold at market, as it is when a stop to
be placed again has been closed through; an unanswered or rate-limited
placement waits for the next bar instead.

**Volume.** With `volume_ratio`, the first close above the trigger (of
`confirm_closes`, or the throwback's) must come on a bar that traded at least
`volume_ratio` times the average volume of the `volume_bars` bars before it.
A close on less does not count, as if it had closed below. Bars without volume
never confirm. A buy-stop fills before its bar's volume is known, so this
needs `confirm = "closes"` or `entry = "throwback"`.

**Orders that go wrong.** Orders are tracked through `OnFill` and
`OnOrderUpdate`:

- An entry that closes unfilled returns to flat; one that closes partly
  filled (a live venue) is held as a smaller long, with its stop.
- A protective stop that closes unfilled (cancelled, rejected or expired) is
  placed again at once; one that could not be placed is tried again at the
  next bar (adopting it from `GetOpenOrders` first if its placement ended
  without an answer).
- An exit (a target or time exit, or `flatten_at_close`) whose market sell
  got no answer is tried again at the next bar, after `GetOpenOrders` is
  checked for it (a sell still working is adopted as the exit, and any stop
  put back meanwhile cancelled). A long gets a plain stop back at once if the
  venue still shows the position (its position, or else the base asset's
  balance) and the last close is above the stop. Otherwise it stays without
  one until the retry: a stop beside a sale that went through would sell
  short on a margin account, and one past the price would be refused or sell
  at once. A short always waits, since a buy-stop beside a cover that went
  through would open a long. A base balance that holds more than the trade
  (coins bought outside it) counts as still held.
- An entry whose cancel fails stays armed, and the cancel is retried each bar.
- A market exit whose `PlaceOrder` delivers fills or a terminal order update
  synchronously before returning (as in paper trading or an immediate execution
  callback) records the exit order at once and counts those fills against both
  what is held and what remains on the exit.
- When the stop or the exit sells out the position, the other is cancelled.

**A risk gate's close.** While the risk gate is closing the position
(`max_loss_per_position` or `max_drawdown_close`), it cancels the stop and
refuses any other order that would close the position, so that two orders
cannot sell it twice. The strategy asks first (`ClosingPosition`): it places
no stop and sends no exit of its own until the gate's order is done, and holds
the exit that fell due meanwhile. If the gate's order ends with part of the
position still held, the next bar puts the stop back for what is left, or
sends that exit.

**Dust.** A positive long holding below the symbol's `lot_size`,
`min_order_size`, or `min_notional` at the current price cannot be sold on its
own (`SymbolInfo::IsDust`). `breakout` ignores starting dust on the account
(never adopting it or changing the entry size) and treats any dust remnant from
a base-asset fee, partly filled entry, or exit as flat, placing no protective
stop and allowing new setups to arm.

## Markets that close

On a market that closes (Schwab), with intraday bars:

- Nothing is armed while the market is closed, and an armed entry is
  cancelled in the closing hook, so a setup never carries into the next
  session's open. A watch for `confirm = "closes"` or a throwback is
  dropped there too: closes do not count across the night.
- A target or time exit due on a bar that closes with or after the market
  (the 15:30 bar, at 16:00) waits with the protective stop resting overnight
  and sells at the next open, unless the open gaps through the stop first.
- With `flatten_at_close`, the closing hook flattens a held position, cancels
  or flattens any entry still in flight (selling on arrival while open, or at
  the next open if it fills after the close), retries an exit that closes
  unfilled, and neither arms a new setup nor reverses until the next open.
- No order can be placed while the market is closed, a stop included: a
  position that fills or is left without its stop after the close (a late
  entry fill, an exit that closes unfilled) is held unprotected until the
  open, which sells it if an exit is due or places its stop.

Daily (and longer) bars all close after the market:

- A setup is pending until the next open, where the entry is placed; a
  buy-stop the open gaps through fills at the open.
- An untriggered entry is cancelled at each close and placed again at the next
  open while `arm_bars` remain.
- A target or time exit is sold at the next open.

## Shorts

With `direction = "short"`, every setup is turned upside down: a range's low
broken, a double top, a head-and-shoulders top, a descending triangle, an
inverted cup. The trade is sold short below the setup's low, with the stop
above its high and the target below the entry. The strategy does this by
negating prices on the way in (bars) and out (orders) and back on fills, so
the same setup code serves both sides.

A short needs a venue that can sell short: the paper venue with
`[paper] allow_short` (see [configuration.md](../configuration.md#paper)).
Binance.US, the live venue here, refuses a sale of what the account does not
hold.

**Stop-and-reverse.** With `reverse = true`, a failed breakout is traded the
other way. When the protective stop, never moved, closes the whole trade, the
strategy enters the other direction at once at market. The new stop is
`stop_buffer_bps` beyond the level the failed trade broke, and the target is
the setup's height times `target_multiple` away. A reversed trade does not
reverse again, and a raised or trailed stop, a target or a time exit never
reverses. A late fill of the failed trade's orders after a reversal is logged
and ignored. A reversed trade is sized as any entry (with `risk_per_trade` or
`risk_fraction`, from the stop fill price that triggered it) but skips the
entry filters: `trend_sma`, volume and
`confirm`. Reversing a long sells short, so it needs a venue that can: on
Binance.US the short is refused and the strategy stays flat.

## The setups

Each setup arms an entry one tick above the level shown (a buy-stop, or with
`confirm = "closes"` or `entry = "throwback"` a watch for closes above it),
with the protective stop `stop_buffer_bps` below the low shown and the target
the height shown above the fill.

| Setup | Pattern | Level | Low | Height |
|---|---|---|---|---|
| `nr` | the newest bar narrower than each of the `nr_bars - 1` before it | its high | its low | its range |
| `inside` | the newest bar inside the bar before | its high | its low | its range |
| `range` | the high and low of the last `range_bars` bars | the high | the low | the range |
| `rectangle` | that range, once the price has touched its high and its low `min_touches` times each | the high | the low | the range |
| `pipe` | a pipe bottom: after a `decline_bars` low, a wide bar closing in the lower quarter of its range, then a wide bar closing in the upper half of its own | the second bar's high | the lower low | both bars |
| `failed_breakdown` | the long side of the deck's false breakout: a close back above the low of the `range_bars` range, the bar after a close below it | that bar's high | the false low | the range |
| `double_bottom`, `triple_bottom` | in the last `range_bars` bars, the newest 2 (or 3) swing lows, each pair separated by a swing high and all within `touch_zone` of the pattern's height of each other, not yet broken out above the neckline (the highest high between the first and last low; for a triple, the higher peak) nor failed below the lows; no prior decline is required, and a formed triple also counts as a `double_bottom` of its newest two lows | the neckline | the lowest low | neckline to lowest low |
| `inverse_head_shoulders` | in the last `range_bars` bars, the newest 3 swing lows, a swing high between each pair, the middle (the head) below each shoulder by more than `touch_zone` of the height, and each shoulder at least half the height below the neckline. The neckline runs through the highest high between each shoulder and the head, so it may slope; the level is where it will be at the next bar (or the newest bar's high, if higher), rounded up to the tick, and stays there while the entry is armed. No bar since the neckline's second point above it yet, and none since the right shoulder below it by more than the zone | the neckline | the head | the neckline at the head to the head |
| `ascending_triangle` | in the last `range_bars` bars, the newest `min_touches` swing highs and swing lows, overlapping in time: the highs within `touch_zone` of the height of the highest, the lows each above the one before, and the lows' least-squares line still under the highs at the next bar. Not yet broken out above the highest high nor failed below the last low by more than the zone | the highest high | the newest swing low | lowest low to highest high |
| `symmetrical_triangle` | the same, but the highs each below the one before, and the resistance the least-squares line through them; the level is that line at the next bar (or the newest bar's high, if higher), rounded up to the tick | the line | the newest swing low | lowest low to highest high |
| `cup_handle` | in the last `range_bars` bars, two swing highs (the rims) within `touch_zone` of the depth of each other, with a rounded cup between: no high above the lower rim, and at least two-fifths of its bars with lows in the bottom third of its depth (a V is not a cup). Every bar since the right rim is the handle: at most half as many bars as the cup, pulled back from the rim by more than the zone but staying in the upper half of the depth, and not yet above the rim. If several rims make one, the deepest cup is used. Mainly a daily-bar pattern; give `range_bars` room for the whole cup | the right rim | the handle's low | the cup's depth |
| `fvg` (`fair_value_gap`) | a three-bar fair value gap: the newest bar's low is above the first bar's high, leaving a zone the first and third bars' ranges do not cover (only the middle bar traded there), and at least `min_gap_bps` high. With `entry = "throwback"` the third bar's own close can confirm it (see `entry`) | the third bar's high (`throwback`: the third bar's low, the top of the gap) | the first bar's high (the bottom of the gap) | all three bars |
| `opening_range` | the session's first `opening_bars` bars, on the close of the last of them (once a session) | the range's high | the range's low | the range |

A sloping neckline or triangle line moves on while the entry is armed, so with
`arm_bars` above 1 the trigger stays the one worked out at the setup.

**The opening range.** The session is the data source's
(`Context::CurrentOrNextSession`; with Schwab's `extended_hours`, from the
pre-market open), and on a market that never closes it is the UTC day. The
range is the first `opening_bars` bars to open at or after the open, counted
rather than timed:

- A bar straddling the open is skipped, so `1h` bars on a 09:30 open make the
  range from 10:00.
- A missing bar (a minute with no trades) delays the setup by a bar. Bars
  missing at the open itself start the range at the first bar that does
  open: with `1m` bars and no trade until 09:35, the range runs from 09:35.
- A run started after a session's range has formed waits for the next
  session.

Its entry lasts `arm_bars` bars like any other. For the usual opening range
breakout, set `arm_bars` to the session's remaining bars and
`flatten_at_close = true`.

**Backtests.** A bar-only backtest walks each bar as open, the extreme nearer
the open, the other extreme, then the close, and the strategy runs at each
point. The entry, the stop and a resting target fill inside the bar at their
own prices, or at the open when it gaps through them. A stop, the entry's
included, pays the paper venue's slippage; a resting limit (a throwback or a
resting target) fills at its price as a maker. Fills inside a bar depend on
that assumed path (see `RunBacktest`).

## How it differs from the deck

| | The deck | Kestrel |
|---|---|---|
| Patterns | the list above | no wedges, flags, pennants, gaps or candlestick patterns. The short side mirrors the long, so a descending triangle broken upward and an ascending one broken downward are not traded |
| Setups not in the deck | not covered | `range` (a channel breakout of the last `range_bars` bars), `fvg` (a three-bar fair value gap, a retail trading pattern, not the deck's explosion gap pivot) and `opening_range` (the opening range breakout, after Toby Crabel) |
| Inside bar | bought on the next bar's open above the inside bar's close | a buy-stop one tick above its high, as every setup |
| Targets | the height from the breakout price (a triple bottom's from its highest peak, a pipe bottom's from the higher of its two highs) | the height from the entry's fill, so an open gapping through the trigger raises the target with it |
| Confirmation | within the bar, closes, time, percentage or points, money | within the bar (`none`), `closes` or `percent`; no time or money filter. A volume filter (`volume_ratio`) is Kestrel's own |
| Protective stop | beyond the support or trend line, with a filter | `stop_buffer_bps` under the setup's low, which is the deck's line with a filter in basis points; or, with `atr_stop`, a number of ATRs under the level broken |
| Stop-and-reverse | the stop just beyond the breakout bar, and the reverse entry at the same price, so a false breakout is caught quickly | `reverse` enters the other way at market when the stop under the whole setup fills (a failed long sells short, a failed short buys), which is later and further from the breakout |
| Throwbacks | waited for, with the warning that they do not always come | `entry = "throwback"`: once a close confirms the breakout, a post-only limit at the level broken, for `throwback_bars` bars. If the venue refuses the limit (the price is already back at the level, so it would take), the setup is dropped |
| Pattern details | rules of thumb on charts read by eye | each pattern made exact, with thresholds the deck does not give (see [the setups](#the-setups)): a pipe bottom's first bar closing in the lower quarter of its range, a head and shoulders' shoulders at least half the height below the neckline, at least two-fifths of a cup's bars with lows in its bottom third. Double bottoms need no fall before them, though the deck says a triple does best after one |
| Moving the stop, exits | not covered | breakeven, trailing, time and session exits, and a resting target paired with the stop, all optional |

The deck's notes on which patterns do best come from Kirkpatrick and
Dahlquist's book. In Kestrel's backtests most setups lost on crypto. On
daily stocks several made money, but none beat holding the same stock over
the same days with confidence (see
[strategy-tests.md](../strategy-tests.md#summary)).

## Parameters

In the `[strategy]` table (see [configuration.md](../configuration.md#strategy)).

| Key | Meaning |
|---|---|
| `symbol`, `quantity` | `symbol` is required; `quantity` is base units (shares) per entry, or an upper cap with `risk_per_trade`, `risk_fraction` or `target_vol` (required above zero unless `target_vol` is set, where 0 or omitting `quantity` leaves the base-unit size uncapped) |
| `risk_per_trade` | size each entry so that a fill at the entry and a sale at the protective stop lose this much, in the quote asset, before fees and slippage (default 0: every entry buys `quantity`). The size is this over the entry's distance to the stop, rounded down to the lot and capped at `quantity`; an entry under the venue's minimum size or value is skipped. A stop-entry is sized from its trigger, a throwback from its limit, a market entry from the last close, so a gap past the trigger or the stop loses more. Exclusive with `risk_fraction` and `target_vol` |
| `risk_fraction` | size each entry to risk this share of the quote asset's available balance (for equities, `USD` in live mode or `[paper] default_quote_asset` in paper mode), read from `GetBalances` when the entry is sized (at most `0.1`; default 0: off). Exclusive with `risk_per_trade` and `target_vol`; the entry also costs at most 99% of that available balance (or of `allocation`), leaving room for the fee and slippage, `quantity` still caps the base-asset size, and no entry is placed if the balance cannot be read or none is available |
| `target_vol`, `vol_bars`, `days_per_year` | size each entry to an annualized target volatility (`min(target_vol / vol, 0.99)` of the available or allocated quote balance divided by the entry trigger, throwback limit, or market reference price, capped at `quantity` when positive, rounded down to the lot, and skipped under the venue's minimums; default 0: off). Exclusive with `risk_per_trade` and `risk_fraction`. `vol_bars` (default 90; 2 to 10000; asks for `vol_bars + 1` warmup bars) sets the close-to-close return window since the last >7-bar / >7-day gap, and `days_per_year` (default 365, 252 for US stocks; other timeframes need 365) annualizes daily bars; bars other than daily are annualized as trading round the clock, so on a stock's intraday bars the volatility reads about 2.3 times too high and entries come out that much smaller |
| `allocation` | with `risk_fraction` or `target_vol`, cap the quote-asset balance sized from and spent (default 0: the whole available balance): it sizes from the smaller of the free cash and what is left of `allocation` (net losses reduce what is left; profits do not raise it; a restart forgets the losses, except on a saved paper account, so lower `allocation` before restarting after them). Useful on accounts such as Schwab where cash is the whole account's rather than one strategy's, and required above 0 with `risk_fraction` or `target_vol` when another [`[[strategies]]`](../configuration.md#strategies-several-strategies-in-one-process) slot shares the quote asset |
| `timeframe` | the bars it trades (default `1h`; Schwab has `30m` or shorter and `1d`) |
| `setup` | `nr`, `inside`, `range`, `rectangle`, `pipe`, `failed_breakdown`, `double_bottom`, `triple_bottom`, `inverse_head_shoulders`, `ascending_triangle`, `symmetrical_triangle`, `cup_handle`, `fvg` (`fair_value_gap`) or `opening_range` (default `nr`); see [the setups](#the-setups) |
| `direction` | `long` (default) or `short`; see [Shorts](#shorts) |
| `reverse` | stop-and-reverse on a failed breakout (default `false`); see [Shorts](#shorts) |
| `nr_bars`, `range_bars` | 4 (NR4, at least 2) and 20 |
| `touch_zone` | a fraction of the pattern's height (default 0.1). `rectangle`: a bar touches a bound when it comes within it of the bound (consecutive touching bars count once). `double_bottom`, `triple_bottom`: how far apart the lows may be, and how far below them the price may go before the pattern has failed. `inverse_head_shoulders`: how far the head must be below each shoulder, and how far below the right shoulder the price may go. Triangles: how flat an ascending triangle's highs must be, and how far below the last swing low the price may go. `cup_handle`: how far apart the rims may be, and the least the handle must pull back, as a fraction of the cup's depth. Must be above 0 and below 0.5 |
| `min_touches` | `rectangle`: touches needed of each bound; triangles: the swing highs and the swing lows used, at least 2 (default 2) |
| `decline_bars` | `pipe`: the first bar's low must be below all of these bars before it, and both bars wider than their average range (default 10) |
| `swing_bars` | `double_bottom`, `triple_bottom`, `inverse_head_shoulders`, triangles, `cup_handle`: a swing point is beyond this many bars before it and no less extreme than this many after (default 2), so it is seen that many bars late. `range_bars` must be at least `2·swing_bars + 1 + (bottoms − 1)·(swing_bars + 1)` (8 for a double, 11 for a triple or a head-and-shoulders at the default); for a triangle, `2·swing_bars + 2 + (min_touches − 1)·(swing_bars + 1)` (9 at the defaults); for `cup_handle`, `4·swing_bars + 2` (10) |
| `opening_bars` | `opening_range`: the bars of the session's opening range (default 6: the first half hour of 5-minute bars). Intraday bars only |
| `reclaim_bars` | `failed_breakdown`: the range is the `range_bars` bars before the newest `reclaim_bars + 1`, so the break below it must start within these bars (default 3) |
| `shortfall` | `rectangle`: also require the deck's shortfall: since the last touch of the top, a fall below the middle that turned before reaching the bottom (default `false`) |
| `confirm` | `none` (a buy-stop one tick above the high), `closes` (buy at market after `confirm_closes` closes above it) or `percent` (a buy-stop `confirm_percent` % above the high) (default `none`) |
| `confirm_closes`, `confirm_percent` | 2 and 0.5 |
| `entry` | `stop` (enter as `confirm` says) or `throwback` (after a close above the trigger, rest a post-only limit buy at the level broken (the setup's high; for `pipe` and `failed_breakdown`, the high of the bar the entry triggers above; for `fvg`, the top of the gap) for `throwback_bars` bars) (default `stop`). With `throwback`, `confirm` decides the close: with `closes`, `confirm_closes` of them in a row; with `percent`, above the raised trigger. The first must come within `arm_bars` bars of the setup, so with the default of 1 a breakout that closes above it only two bars later is missed: raise `arm_bars` to wait longer. For `fvg`, the third bar's close is checked as the first, without spending one of the `arm_bars` if it does not confirm. As the gap's top is that bar's own low, it nearly always confirms: with `confirm = "none"` the limit rests on the bar that made the gap (daily bars: from the next open) unless that bar closed within a tick of its low or on too little volume, so `arm_bars` rarely matters; `percent` or `closes` asks for more |
| `throwback_bars` | bars the throwback's limit rests before it is cancelled (default 3) |
| `min_gap_bps` | `fvg`: the least height of the gap, in basis points of the price at its top (for a short, its bottom) (default 0: any gap). With `entry = "throwback"` the stop sits just under the gap, so a gap of a few ticks puts the stop within the market's noise, where it is hit often however large the target looks |
| `stop_buffer_bps` | how far below the setup's low the protective stop sits (default 10) |
| `atr_stop`, `atr_bars` | instead, put the protective stop `atr_stop` average true ranges (Wilder's, over `atr_bars` bars, measured at the setup) below the level broken, so its distance follows the market's volatility rather than the setup's shape (defaults 0: off, and 14). The ATR is smoothed over the bars loaded, so it asks for `6 · atr_bars + 1` of warmup. A setup whose ATR stop would fall to zero or below arms nothing. `breakeven_r` measures the risk from this stop, `trail_bars` can still raise it, and the target is still the setup's height. A tight stop can sit above a `confirm = "closes"` market entry that gaps down: the venue then refuses the stop or fills it at once; without a stop in place, the next close at or below it sells at market, and a close above it places the stop again |
| `target_multiple` | the target is the entry plus this many times the setup's height (default 1; 0: none) |
| `resting_target` | rest the target at the venue, paired with the stop (default `false`); see [Resting target](#how-a-trade-goes) |
| `arm_bars` | bars an untriggered entry stays (default 1); with `closes`, bars for the closes to start |
| `max_hold_bars` | exit after this many whole bars held, not counting the bar the entry filled inside (default 0: never) |
| `trend_sma` | enter only while the close is above this many bars' average close (default 0: off) |
| `flatten_at_close` | sell in the closing hook, before the session closes (default `false`) |
| `volume_ratio`, `volume_bars` | volume confirmation (defaults 0: off, and 20); see [Volume](#how-a-trade-goes) |
| `breakeven_r` | once a bar closes this many times the trade's risk (the entry less the first stop) above the entry, the stop is raised to the entry (rounded down to the tick), so the trade loses little more than fees, unless the price gaps through it (default 0: off). With the default `target_multiple` of 1 the target usually comes first when the stop is under the full pattern, as the risk is about the setup's height; when the stop is tighter (under a handle, the newest swing low or a fair value gap), the risk is smaller than the height and `breakeven_r = 1` can be reached before the target |
| `trail_bars` | on each close, raise the stop to the lowest low of the last `trail_bars` bars less `stop_buffer_bps` (default 0: off) |
| `trail_atr` | with `trail_bars`, trail from the highest close of the last `trail_bars` bars less `trail_atr` `atr_bars`-bar average true ranges instead of the lowest low less `stop_buffer_bps` (Chuck LeBeau's Chandelier Exit, whose usual settings are `trail_bars = 22` and `trail_atr = 3`; default 0: off). Asks for `6 · atr_bars + 1` of warmup, and skips a level at or below zero |

`stop_buffer_bps`, `confirm_percent`, `target_multiple`, `volume_ratio`,
`breakeven_r`, `atr_stop`, `trail_atr`, `risk_per_trade`, `risk_fraction`,
`target_vol`, `allocation` and `min_gap_bps` cannot be negative, `trail_atr`
requires `trail_bars`, and the bar counts must be positive.

## Restarts

It keeps nothing across a restart, except in a paper run with
[`[paper] account`](../running.md#paper-runs-that-survive-a-restart): then it
takes the trade up with its stop, target and bars held, counting the bars
missed, and arms a setup again for the bars it has left. A setup that needs
closes it did not see is dropped, and so is one whose entry price, or the open
it waited for, passed meanwhile.
