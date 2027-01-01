# Kestrel TODO

The strategy, risk and backtest code runs on Binance.US and Kraken, in paper
mode and live, and on Schwab in paper mode and live. Schwab's trading venue was checked on a
real account from Nov 13 to Dec 9 2026 (see Done), and `live_trading = false`
in `[schwab]` or `[kraken]` turns that venue's live `run` off (`NoLiveVenue`
in `factory.cpp`).

Open work is tracked as [GitHub issues](https://github.com/trprice/kestrel/issues)
(converted from this file on Dec 2 2026); each item below links to its issue,
which holds the details. Order of this file: Priorities, In progress, Projects
(each by priority), then the reference sections, Known limitations and Done.

## Priorities

From the Dec 29 2026 review of every open issue. The paper runs, and the NQ
run above all, are the work in hand, so what keeps them going and what judges
them come first. Each step's details are in its issues, labelled
`priority: N`; every other open issue is `priority: low`.

1. Backtests that match the paper runs: stops on the bid and ask ([#90]), the
   first bar after `--from` ([#77]), and Schwab's distorted daily history
   ([#95]).
2. Judging the paper runs: orders' final state and strategy decisions in the
   database ([#17]), the review of the runs ([#23]), and more checks of the
   backtest against live ones ([#26]).
3. Small fixes: sizing refused on a coarse tick ([#89]), a live Schwab run
   against the recorder ([#11]), the overflow on a huge balance ([#76]), the
   clock-skew checks ([#63], [#64]), and entries on late bars ([#102]).
4. Data: quote retention by venue ([#13]), then continuous crypto recording
   ([#12]); the paid Databento re-import ([#74]).

Waiting: the IBKR trading venue ([#96]) on the NQ paper run, and options
([#91]-[#94]) on an options strategy that passes a pre-registered test.

[#11]: https://github.com/trprice/kestrel/issues/11
[#12]: https://github.com/trprice/kestrel/issues/12
[#13]: https://github.com/trprice/kestrel/issues/13
[#17]: https://github.com/trprice/kestrel/issues/17
[#23]: https://github.com/trprice/kestrel/issues/23
[#26]: https://github.com/trprice/kestrel/issues/26
[#63]: https://github.com/trprice/kestrel/issues/63
[#64]: https://github.com/trprice/kestrel/issues/64
[#74]: https://github.com/trprice/kestrel/issues/74
[#76]: https://github.com/trprice/kestrel/issues/76
[#77]: https://github.com/trprice/kestrel/issues/77
[#89]: https://github.com/trprice/kestrel/issues/89
[#90]: https://github.com/trprice/kestrel/issues/90
[#91]: https://github.com/trprice/kestrel/issues/91
[#94]: https://github.com/trprice/kestrel/issues/94
[#95]: https://github.com/trprice/kestrel/issues/95
[#96]: https://github.com/trprice/kestrel/issues/96
[#102]: https://github.com/trprice/kestrel/issues/102

Not now: new strategies, MSVC.

## In progress

### Schwab data source

Market data, authorization and the trading venue are written; how they work,
and what the live API showed beyond Schwab's documents, is in
[docs/venues/schwab.md](docs/venues/schwab.md).

#### Next steps
- [#1](https://github.com/trprice/kestrel/issues/1) Schwab: note the error bodies for a revoked token and `STOP_STREAMING`

### Kraken trading venue

`KrakenTradingVenue` is written, checked live, and on by default (`[kraken]
live_trading = false` turns live `run` off): `AddOrder`, `validate=true` for
`order --test`, `CancelOrder`, symbol-scoped `CancelAll`, `OpenOrders`,
`QueryOrders`, `TradesHistory`, `BalanceEx` and `StreamExecutions` over the
private v2 `executions` WebSocket, with unknown-outcome lookup by
`cl_ord_id`, and `KrakenDataSource::StreamBars` over the public v2 `ohlc`
WebSocket.

#### Next steps
- [x] `account` on a real Kraken account (Nov 16 2026): the signed calls were
      accepted, and `BalanceEx`, `OpenOrders`, `TradesHistory` with
      `with_cursor=true` and `TradeVolume` with `pair` in the `BTC/USD` form
      all answered. The account was empty (no balances, no orders, no fills in
      30 days), so no balance, order or fill rows were parsed.
- [x] The rest of the real-account check (Dec 2 2026, [#3](https://github.com/trprice/kestrel/issues/3)):
      `order --test`, a resting limit cancelled, a crossing `post_only`
      rejected, and a market buy and sell whose fills arrived over
      `StreamExecutions` and matched `TradesHistory`.
- [x] Stream bars over the v2 `ohlc` WebSocket and default `[kraken]
      live_trading` on (Dec 2 2026, [#57](https://github.com/trprice/kestrel/issues/57)).
- [x] Confirm `CancelOrder` with `GetOrder` when Kraken replies `pending: true`
      (Dec 3 2026, [#4](https://github.com/trprice/kestrel/issues/4)).
- [x] The unknown-outcome lookup pages `ClosedOrders` (up to 20 pages), and
      `CancelAll` cancels through `CancelOrderBatch`, 50 orders a call,
      falling back to one `CancelOrder` each on a batch error (Dec 7 2026,
      [#5](https://github.com/trprice/kestrel/issues/5),
      [#6](https://github.com/trprice/kestrel/issues/6)).

## Projects

Sections in priority order: safety first, then what is in use.

### Risk
- [#7](https://github.com/trprice/kestrel/issues/7) FIFO and specific-lot P&L options in `PnlTracker`

### Venues
- [#10](https://github.com/trprice/kestrel/issues/10) `RateLimiter::Penalize` with a hold, to honour `Retry-After`
- [#71](https://github.com/trprice/kestrel/issues/71) Binance.US: check a pushed-execution stream reconnect on a real account
- [#72](https://github.com/trprice/kestrel/issues/72) Binance.US: check a key without the user-data stream permission is refused cleanly
- [#74](https://github.com/trprice/kestrel/issues/74) Databento: re-import SPY, QQQ and IWM under a venue per dataset (the `[databento] venue` setting is in)
- [#91](https://github.com/trprice/kestrel/issues/91) Options, first step: single-leg SPY and QQQ options on Schwab, paper first
- [#92](https://github.com/trprice/kestrel/issues/92) Options: cash-secured puts
- [#93](https://github.com/trprice/kestrel/issues/93) Options: multi-leg orders
- [#94](https://github.com/trprice/kestrel/issues/94) Options: uncovered short options and margin
- [#95](https://github.com/trprice/kestrel/issues/95) Schwab daily history: flat-dollar distribution offsets stretch earlier prices
- [#96](https://github.com/trprice/kestrel/issues/96) IBKR trading venue for futures (NQ, MNQ), pending the `noise_breakout` paper run

### Operations
- [#11](https://github.com/trprice/kestrel/issues/11) A live Schwab run and the quote recorder cannot stream at once
- [#12](https://github.com/trprice/kestrel/issues/12) Record crypto quotes continuously under systemd
- [#13](https://github.com/trprice/kestrel/issues/13) Quote retention by venue
- [#17](https://github.com/trprice/kestrel/issues/17) Persist orders' final state and strategy decisions
- [#21](https://github.com/trprice/kestrel/issues/21) GitHub release workflow
- [#22](https://github.com/trprice/kestrel/issues/22) Run-environment `Dockerfile`
- [#63](https://github.com/trprice/kestrel/issues/63) Clock skew: check the venue's server time at startup (Binance.US, Kraken)
- [#64](https://github.com/trprice/kestrel/issues/64) Runner: quote subscription for the clock-skew check in runs that need no quotes
- [#98](https://github.com/trprice/kestrel/issues/98) Paper account: a run that lost its lock can overwrite the strategies' notes until it notices
- [#99](https://github.com/trprice/kestrel/issues/99) Paper account: a run that fails late in its start has already claimed the account
- [#101](https://github.com/trprice/kestrel/issues/101) `report`: a run that failed to start is shown as going

### Backtesting and research
- [#23](https://github.com/trprice/kestrel/issues/23) Review the paper runs once each has a few weeks of trades
- [#26](https://github.com/trprice/kestrel/issues/26) Check the backtest against more live runs
- [#29](https://github.com/trprice/kestrel/issues/29) A pair scanner
- [#30](https://github.com/trprice/kestrel/issues/30) Benchmark comparison against buy-and-hold
- [#77](https://github.com/trprice/kestrel/issues/77) Backtest: the first bar after `--from` is not traded
- [#90](https://github.com/trprice/kestrel/issues/90) Backtest: stops on bars trigger on trade lows and highs, live stops on the bid and ask

### Strategies
- [#88](https://github.com/trprice/kestrel/issues/88) `target_vol`: annualize a stock's intraday bars by its sessions, not round the clock
- [#89](https://github.com/trprice/kestrel/issues/89) Sizing up to 0.99 of the cash is refused for funds on a symbol whose tick is large against its price

#### Market maker
Every item here is done (Nov 2026; see Done). The Nov 2026 replays found
none of them an edge on ZEC/USDT: every setting lost to holding over the
four recorded days. Check a change's markouts, not only "vs hold".

### Engineering
From the Nov 2026 project review:
- [#50](https://github.com/trprice/kestrel/issues/50) Stream callbacks that cannot throw
- [#76](https://github.com/trprice/kestrel/issues/76) `backtest` crashes with "Decimal overflow" on a starting balance of 10^11 or more

Other engineering:
- [#52](https://github.com/trprice/kestrel/issues/52) Exercise the cpr FetchContent fallback
- [#53](https://github.com/trprice/kestrel/issues/53) Sanitize the Docker image's build and run TSan on a long paper run
- [#54](https://github.com/trprice/kestrel/issues/54) Integration tests against venue sandboxes or recorded responses

## Known limitations

Things that work but have edges a user could trip over. Each is also noted in
the header of the code concerned.

### Strategy runner (`strategy/runner.hpp`)
- Quotes are conflated per symbol, and queued bars are capped at
  `RunnerOptions::max_queued_bars` (1000; none in backtests): a bar arriving
  past it is dropped, logged, and recovered by the gap backfill, but the
  newest one dropped in a quiet market is not seen until the next bar.
- Fills and order changes are pushed only by venues that implement
  `StreamExecutions` (today the paper, Binance.US, Schwab and Kraken venues).
  Others are polled, so `OnFill` can lag the fill by up to
  `fill_poll_interval` (default 1 s), as it does on a live venue whose stream
  is not live (1 s on Binance.US, 5 s on Schwab, 15 s on Kraken).
- With pushes, the backstop poll looks back `Runner::kSeenFillHorizon`
  (10 minutes) behind the newest fill, and a pushed fill older than that is
  dropped as stale. The paper venue pushes at once unless `[paper]
  report_latency_ms` is set.
- The fill poll starts `Runner::kFillStartLead` (30 s) before the time
  `Begin()` ran, for a venue whose clock is behind ours, and delivers a fill
  stamped before the start only if its order is one the run placed (not one
  it adopted with `TrackOrder` in `OnStart`). Such a fill whose order is not
  known at all yet, or whose ownership cannot be checked, is looked at again
  until 30 s after the start, then dropped. A
  fill stamped further back than the lead (a local clock more than 30 s
  ahead) is missed; `clock_skew_warning` reports the skew.
- Calendar timeframes (`1M`) get no gap backfill, and warmup sizing for them
  uses a 31-day estimate.
- One `Runner` drives one strategy, or several as `[[strategies]]` slots
  sharing one data source, venue and risk gate. Slots may not share a symbol
  or a base asset, and startup refuses a session where one slot's quote asset
  is another's base (ETH/BTC beside BTC/USD; no issue filed yet). The account
  holds one BTC balance that would be one slot's cash and the other's
  position, and nothing tells them apart: `CheckHoldings` and adoption would
  count the ETH/BTC slot's cash as the BTC/USD slot's holding (false drift
  warnings, or adopting and later selling it), the BTC/USD slot's sells could
  spend cash the ETH/BTC slot's resting buys need (the reserved-cash overlay
  reserves buys only), the ETH/BTC slot's buys could spend BTC the other
  counts as held, and the risk gate's position and share limits for BTC/USD
  would include that cash. Allowing it needs a per-slot ledger for the shared
  asset: the base slot's position from its own fills, the quote slot's cash
  capped by a required `allocation`, the base slot's open sells reserved
  against the quote slot's cash, and holdings checks, adoption and risk limits
  read from the ledger instead of the balance. Until then, run such pairs on
  separate accounts.
- `allocation` (`trend_ensemble`, `momentum_rotation`, `breakout`, and with
  `target_vol` `ma_crossover`, `mean_reversion` and `squeeze_breakout`) shrinks
  by a slot's net losses, counted in memory from the start of the run (#87). No
  saved state keeps that count, so a restarted `run` starts with the whole
  `allocation` again (except a position `mean_reversion` restores at startup,
  whose subsequent loss in the new run still counts) and a slot that lost can
  draw on the shared cash its siblings count on. Lower `allocation` by hand
  before restarting after losses; keeping the count needs saved state for these
  strategies.
- `target_vol` (`ma_crossover`, `mean_reversion`, `squeeze_breakout`,
  `breakout`, and `trend_ensemble`'s own) annualizes bars other than daily as
  trading round the clock (365 days of them), and refuses another
  `days_per_year` on them. On a stock's intraday bars (6.5 hours, about 252
  days) the volatility so reads about 2.3 times too high, and entries come out
  that much smaller. Use daily bars, or raise `target_vol` to make up for it;
  a fix would count the bars in a regular session from the market's hours
  ([#88](https://github.com/trprice/kestrel/issues/88)).
- Without pushes, `OnOrderUpdate` is found by polling (`GetOpenOrders`, plus
  `GetOrder` for an order that left the list) at `fill_poll_interval`, so a
  quick state change can be seen late or have intermediate states skipped. An
  order that vanishes with `kNotFound` for `missing_order_polls` polls in a row
  (default 3) is ended with a synthesized `kExpired` update. An order
  acknowledged as filled whose fills are late is not: if `GetOrder` confirms
  it filled, the runner logs an error once and waits for its fills. A strategy that needs to know about an order
  must have placed it through the runner's venue (or adopted it with
  `Context::TrackOrder`).
- `Stop()` is not async-signal-safe (it takes a mutex). `kestrel_app run`
  calls it from a watch thread that collects SIGINT/SIGTERM with
  `sigtimedwait`; any other driver must do the same.

### Risk gate (`trading/risk_gate.hpp`)
- Optional in `RunnerOptions`. `run` refuses live mode without `[risk]`
  (`ValidateForRun`); a driver that builds its own `Runner` is not checked.
- Daily loss and drawdown are summed across symbols, so they must share a
  quote asset.
- While the gate's own close works on a symbol (`max_loss_per_position`,
  `max_drawdown_close`; a minute at most), orders that would reduce the
  position are refused and entries blocked. A strategy can ask
  (`TradingVenue::ClosingPosition`), as `SingleOrderPosition` and `breakout`
  do, and hold its exits and stops back; one that does not has them refused.
  At each order the venue is asked about the close at most once a second, so
  an order can be refused that long after the close has ended.
- What a close's order shows filled is counted as sold until the venue's
  fills show it, so a second close or a strategy's sell cannot sell it twice
  while the fills lag. If the venue cannot say what an earlier close filled
  and still shows a holding, the symbol is closed again on what was last
  known. A sale by hand of the whole position that fills in parts does not
  go through the gate: on a margin account a strategy's exit between its
  fills could open a short.
- `max_drawdown`, `max_drawdown_close` and `max_loss_per_position` are
  measured at each order and at each reference price, at most once a second
  (every 10 s live: `kLiveRiskWatchInterval`, as each measurement reads the
  venue's fills) and not while an order is being placed: a peak or trough
  shorter than that can be missed. Only the last two close positions; the
  other loss limits block entries.
- The Runner streams quotes for the gate and the recorder when the strategy
  takes only bars; those quotes get no stale-feed warning for a
  single symbol, except the one that comes with `max_quote_age`. A backtest of
  a bar strategy still feeds the gate
  bar closes only: the prices the venue walks inside a bar do not reach it,
  so a limit acts up to a bar late there. With `--fill-delay`, a follow-up
  order placed when a held order fills is checked against that last
  strategy bar close, so `[risk] max_price_age_ms` shorter than
  `--fill-delay` refuses it. Feeding the gate the walked prices would need
  the walk to stop at the limit's own price, as it does for a resting
  order, or the close would be taken at the bar's extreme.
- A close cancels the symbol's orders and sells at market straight away, so
  a cancel still on its way (venue latency) can let the strategy's stop sell
  too; on a spot venue the second sale is refused for want of the coin.
- While the market is closed (`MarketHours`), `max_drawdown_close` halts and
  calls `CancelAll` at once, and its close is sent at the open even if the
  price has recovered meanwhile. `max_loss_per_position` pauses the symbol
  at once, and cancels and closes only if the loss stands at a price from
  the session that is open. The regular session is meant, with
  `extended_hours` too: a live market order waits for it (Schwab queues one
  sent as session `NORMAL` until 09:30), so in the extended hours the gate
  blocks entries but closes nothing, in paper mode as well. With
  `extended_hours`, a drawdown close that waited is sent within a minute of
  09:30 (at the next quote or order, or the Runner's next pass).
- The strategy can hear of its stop's cancel before the close's fill (and
  run a bar in between): `breakout` then places the stop again, or its time
  exit, which the venue refuses for want of the coin, and logs that it is
  held without a stop until the fill reaches it. Seen in a daily BTC
  backtest with `max_loss_per_position = 15`: harmless, but noisy.
- `max_symbol_share` reads the venue's balances at every entry, and values a
  coin by the reference price of `COIN/QUOTE` (the quote of the order's
  symbol): a coin traded against another quote is left out of equity.
- `max_quote_age` relies on the runner's check every 10 seconds, so an entry
  can pass up to 10 s after the age is reached; backtests do not check it.
  During an outage shorter than it, or with none set, paper orders can still
  fill at the last quote from before the outage.
- The bar strategies other than `noise_breakout` (`breakout`, `ma_crossover`,
  `mean_reversion`, `momentum_rotation`, `squeeze_breakout` and
  `trend_ensemble`) can still trade signals from bars that arrive late after
  an outage ([#102](https://github.com/trprice/kestrel/issues/102)).
- `max_consecutive_losses` counts losing sell fills, so a sell that fills in
  several pieces counts each losing piece.
- Daily loss counts only fills at or after the baseline call, or, from the
  Runner, up to `kFillStartLead` (30 s) before it for the run's own orders,
  relying on the venue's and the gate's clocks agreeing that closely. A fill
  of another order landing between the positions snapshot and the baseline
  time is missed.
- A fee in an asset that is neither the quote nor the base (e.g. BNB) is
  valued from `<FEE>/<QUOTE>` (or `<QUOTE>/<FEE>`, with a 1m/1h bar fallback
  from the runner when the pair is outside the strategy's symbols); if neither
  mark is available, `PnlTracker` raises a notice once per `(symbol, fee_asset)`
  pair and omits the fee rather than counting it 1:1 as quote currency.
- Market orders are valued at the last reference price (bar close or quote
  mid). `max_price_age` is unset by default, so a price never goes stale.
- Spot only, unless `RiskLimits::shorts` (set for a paper venue with
  `allow_short`): a sell larger than the holding is treated as not reducing a
  position.
- What is held is the venue's position, or what the gate has seen fill since
  its loss count started, plus what the strategy adopted at its start
  (`AdoptPositions`), if that is more. On a venue that reports no positions
  (Binance.US and Kraken spot), the gate limits only what the strategy holds,
  by choice: holdings from before the run that the strategy does not claim
  (`Strategy::AdoptedPositions`) are invisible to it, so
  `max_position_notional`, `max_loss_per_position` and the drawdown limits do
  not count them, they are never closed at market by the gate, and a halted
  gate will not let them be sold. What the strategy adopts is counted at its
  cost from `account_fills` (as the recorder works it out, so only with a
  `[database]` on a live spot venue), or at the startup price, with a
  warning, which forgives a loss before the restart. That cost is the
  account's average, so trades of the same coin by hand or by another run
  blend in. The gate's peak equity restarts at that cost on each start, so a
  gain given back before a restart is not counted by the drawdown limits. If
  the fills cannot be read, an exit is checked against the venue's position
  alone, and an entry is refused.
- With a loss, drawdown or consecutive-loss limit set, an order is refused,
  exits included, while the venue's fills cannot be read.
- Checks and the venue call run under one lock, so concurrent orders are
  serialized (intended), and a slow venue call delays other orders.
- `Halt()` cancels at once, then waits for any order already inside
  `PlaceOrder` to land and cancels again. A slow venue call therefore delays
  `Halt` returning (not the first cancel). A position-reducing limit order
  placed after the halt is allowed and stays open.

### P&L (`trading/pnl_tracker.hpp`)
- Average-cost accounting only. Brokers and tax reports often use FIFO or
  specific-lot; figures will differ.
- Amounts are kept to 8 decimal places.
- A sell of more than is held realizes nothing on the excess (no known cost
  basis).
- `PaperTradingVenue` reports positions only while open, so a closed
  position's realized P&L is not visible through `GetPositions`.

### Paper venue (`trading/paper_trading_venue.hpp`)
- `run` keeps the newest 100,000 fills and closed orders
  (`PaperOptions::max_fills`, `max_closed_orders`): `GetFills` from before
  the oldest kept returns what is kept, and `GetOrder` of a forgotten order
  is kNotFound. Backtests keep everything, so their memory grows with the
  orders placed.
- In `run` the venue's quotes come from the Runner's stream, opened in
  `Begin`, for the strategy's symbols only. A market order before a symbol's
  first quote fails ("no quote available yet"), and a coin in
  `initial_balances` outside the strategy's symbols has no book. No strategy
  trades at `OnStart` today; one that did would need the runner to wait for a
  first quote per symbol.
- Market orders fill the whole remaining quantity against a single quote with
  fixed-bps slippage: no book depth and no size-aware slippage, so paper
  results flatter anything above retail size. Limit fills can be capped at
  the touch (`cap_limit_fills_at_quote_size`); market fills should have the
  same option.
- With `allow_short`, a base asset can be short on one symbol at a time: a
  sell on a second symbol that would open or add to the short is refused,
  or cancelled at its fill if the other short opened while it rested.

### Market maker (`strategy/market_maker.hpp`)
- Protection rules (stop loss, loss and drawdown caps, spike stand-down,
  downtrend and momentum filters, post-stop cooldown) are opt-in and off by
  default. They come from the Oct 2026 live and replay ZEC/USDT runs; those
  replays were one down-trending 4 h sample with an uncalibrated fill model,
  so the default thresholds are hints, not tuned values. Tighter stops than
  40 bps and the cooldown showed no reliable gain.
- Protection P&L covers only the position beyond the starting balance, so a
  fall in the starting holding itself trips nothing. It values the position
  at the mid, and exits are market orders (taker fee and slippage).
- With `loss_cap`, `drawdown_cap`, `spike_standdown` or
  `cooldown_after_stop` on and a `[database]`, the halt, the P&L, its peak
  and the stand-down and cooldown ends are kept in `strategy_state`, so a
  restart carries on from them and a halted maker stays halted until
  `reset_state = true`. The position is kept too, with its entry and the
  mid it was marked at, and taken back on at restart (as much of it as the
  account still holds), so its later moves count, the stop loss watches it
  and a halted maker exits it. The P&L saved is marked at the mid of the
  last quote before the save (at least once a minute, at once after a fill
  or a halt), so a crash loses the move since then. In paper mode the
  venue starts each run from `[paper] initial_balances`, so a carried
  position is assumed out of them. Two makers on one symbol, provider and
  mode share one saved state.
- Rules run only when a quote arrives, so a silent feed trips none of them;
  `quiet_pull_ms` pulls the quotes after a silence, but checks no rule.
- Volatility scaling of the spread (`vol_multiplier`) did not beat a fixed
  spread of the same average width on the two recorded ZEC/USDT quote days
  (2026-10-19, 8 h; 2026-10-30, 24 h; conservative fills). Fixed 4 bps made
  +5.9 / +6.4 USDT vs hold; scaled at base 3, multiplier 0.4 (averaging
  4.4-4.8 bps) +2.9 / +6.4, and other windows (1-30 min) and multipliers no
  better. Both beat the 2 bps example, which lost 10.5 vs hold on Oct 30.
  The amounts are mostly inventory timing, so retest on more recorded days
  before choosing; until then it stays off by default.
- Inventory is the base-asset balance at start and the fills since, less any
  fee charged in the base asset (Binance.US takes a taker buy's fee from the
  ZEC bought). Before that was deducted, live run 10 (2026-10-29) had 99 sells
  refused for the balance. The fee leaves dust under the lot size that is
  never sold.
- `post_only = true` stops a quote from filling as a taker when the book
  moves through it while the order is in flight (41 of 106 fills in run 10).
  A refused quote is retried on the next quote. A backtest sees refusals
  only with `[paper] order_latency_ms` set, as a pushed kRejected rather
  than an error from PlaceOrder, so they are not in the "post-only quote(s)
  refused" count.
- Each requote goes to the back of the queue, so a tight `requote_bps` costs
  fills under `limit_fill_model = "conservative"`. The ZEC/USDT example
  replaces a quote on about every other update (29.5k placements for 51k
  quotes).
- `requote_toward_bps = 0` (replace a quote as soon as the market moves a
  tick towards it) with a wide `requote_bps` did best in the ZEC/USDT
  replays with 130 / 600 ms latency. Vs hold in USDT, Oct 30 / Oct 19:

      half-spread, requote_bps   symmetric        toward 0
      4 bps, 1                   -2.0 /  +0.7     -2.6 / +1.6
      4 bps, 6                  -49.2 / -12.3     +0.6 / +1.4
      6 bps, 1                   +4.6 /  -0.6     +4.4 / -1.7
      6 bps, 6                  -17.2 /  -2.6     +5.4 / +2.0
      2 bps, 6                 -109.1 / -24.5    -13.9 / -4.1

  It removes the loss from leaving a quote in the market's path (Oct 30 at
  4 bps, requote 6: 8542 fills down to 402), and 6 / 6 / 0 sent fewer
  orders than the old 1 bps symmetric (59k against 102k on Oct 30, about
  41 a minute). The 1 s markout of the fills left did not improve (still -4
  to -5 bps on Oct 30): with 130 ms to cancel, a quote the market reaches
  in one jump is still filled, which only pulling on a faster signal or
  quoting wider avoids. Run 12's settings with `max_orders_per_minute = 60`
  had 2512 orders refused by the risk gate and 12 fills, so the order limit
  has to allow for it. Two days; retest on more.
- Centring on the microprice (`microprice_weight`) did not help. With 6 / 0
  requoting and 130 / 600 ms latency, vs hold in USDT, Oct 30 / Oct 19:

      weight        0               0.25            0.5             1
      4 bps     +0.6 / +1.4     -2.9 / -2.1     -4.6 / +0.8     -0.4 / +1.1
      6 bps     +5.4 / +2.0     +1.6 / -0.7     +1.1 / +0.5     -0.3 / +0.5

  and the 1 s markout did not improve. It moved the centre about 1 bps on
  average and sent 10-15% more orders on Oct 30. The touch imbalance does
  predict the next move of the mid on ZEC/USDT, but weakly: with under 20%
  of the touch size on the bid, the next move was up 33% of the time
  (average -0.33 bps) against the microprice's -1.69 bps; over 80%, up 70%
  (+0.51 against +2.18); in between, close to even. That is small against
  the 5 bps the fills lose within a second, which come from jumps the touch
  does not foretell. Using an extreme imbalance only to pull the threatened
  quote, rather than to move both, is untested.
- Pulling the quote recent trades run against (`flow_pull_imbalance`,
  `flow_window_ms`) helped at tight spreads but not at the best setting.
  With 6 / 0 requoting and 130 / 600 ms latency, vs hold in USDT and the
  1 s markout in bps, Oct 30 / Oct 19:

      half-spread, pull        Oct 30              Oct 19
      2 bps, off            -13.9  -3.47        -4.1  -1.64
      2 bps, 0.5 / 2 s       -8.0  -3.57        -3.6  -1.06
      2 bps, 0.2 / 5 s       -9.4  -3.36        -2.4  -0.79
      4 bps, off             +0.6  -5.04        +1.4  +0.55
      4 bps, 0.5 / 2 s       +1.7  -4.29        +0.5  +1.18
      4 bps, 0.2 / 2 s       +2.8  -4.08        +0.1  +1.14
      6 bps, off             +5.4  -5.08        +2.0  +1.79
      6 bps, 0.5 / 2 s       +3.1  -5.18        +0.9  +2.06
      6 bps, 1 / 15 s        +5.5  -5.44        +3.1  +2.18

  (thresholds 0.2, 0.5 and 1 and windows 1, 2, 5 and 15 s were run; these
  are representative). Each side was pulled 4-18% of the time, and fills
  fell 15-30%. At 2 and 4 bps the markout improved by up to 1 bps and the
  loss at 2 bps shrank on both days; at 6 bps the markout did not improve
  on Oct 30 and vs hold fell for most settings, with too few fills (60-145)
  to tell the 1 / 15 s result from noise. Measured before building it:
  fills after flow against them did 2-9 bps worse at 1 s than fills after
  flow with them, but two-thirds of fills had no trade in the 5 s before
  them, and many warning trades come within 200 ms of the fill (a sweep),
  too late to cancel. The flow barely predicts the mid (+0.3 to +0.7 bps
  after a 2 s window of all buying), so leaning the quotes on it was not
  built. The live runner conflates quotes that queue up, so a burst of
  trades counts as its last one there; replays see every trade.
- Fills the venue has reported but `OnFill` has not delivered
  (`mUnconfirmed`) hold their side's room until they arrive. After a minute
  the order is checked with the venue (`GetOrder`, at most once a minute):
  a smaller fill than the acknowledgement assumed is corrected, and one all
  of which has arrived is dropped. After about 11 minutes, past the
  runner's `kSeenFillHorizon`, the missing part is booked at the order's
  average price (else its own), without a fee, and a copy arriving later
  (within 20 minutes) is skipped. Up to four due orders are checked per
  quote (`kMaxReconcilePerQuote`), each at most once a minute, so a slow
  venue can hold a quote up for several calls. A venue that cannot answer
  `GetOrder` books nothing (logged once), and the side keeps the room held.
  Only the market maker does this; the cleaner fix may still be in the
  runner (report the fills it drops).
- Backtest ordering: a quote is matched against resting orders first, and
  without `[paper] report_latency_ms` the paper venue pushes the fill and the
  order's state at once, so the strategy hears of the fill before it sees the
  quote that caused it. Set the latencies (see Backtesting below) for
  anything meant to predict a live run.

### Backtesting (`backtest/backtest.hpp`)
- `--random-entries` does not cover `breakout`, `noise_breakout`,
  `trend_ensemble`, `momentum_rotation` or `market_maker`: they have no
  `SetEntryOverride`.
- Latency is off unless `[paper] order_latency_ms` / `report_latency_ms` are
  set, and it changes the results more than any strategy parameter. On the
  ZEC/USDT quote days with 130 ms / 600 ms, the market maker filled 3 to 6
  times as often, mostly orders filled while their cancel was in flight, and
  its 1 s markout fell to -3 to -5 bps on Oct 30: 4 bps went from +5.9 to
  -2.0 vs hold, 2 bps from -10.5 to -33.1, and 6 bps kept +4.6 only on
  inventory. Each latency is one fixed delay, without jitter, and an order
  or cancel takes effect at the first quote at or after it is due.
- Replayed over live run 12's window (Oct 29 23:28-23:58, its settings and
  starting balances, `conservative` fills), the backtest with 130 / 600 ms
  matched the live 1 s markout (-2.99 bps against -3.00) but filled more
  often (55 fills against 43) and at worse prices against the mid at the
  fill (-0.74 bps against +0.76). Without latency the 1 s markout was
  -2.43 bps. Live fill times are the exchange's and the quotes' are ours,
  about 60 ms apart; shifting them makes little difference. The P&L at the
  end differs by inventory timing (+0.0004 against -0.138 USDT on about
  54 USDT traded), so it is no check. One 30 minute run, 43 fills: a hint,
  not a calibration.
- Warmup bars are loaded from a span of wall-clock time before `--from`
  (`warmup_bars + 1` bar lengths), so on a market that closes (stocks)
  far fewer bars than `warmup_bars` arrive, and indicators smoothed over
  the window (an EMA crossover, an ATR stop) start the backtest less
  settled than they would live.
- Monthly timeframes are rejected with `kUnsupported`. Strategies that need
  quotes replay stored quotes (`QuoteStore`); there are no stored quotes for
  a range that was never recorded. `--quotes-from-trades` replays quotes
  rebuilt from stored public trades (`trades --store`, Binance.US) instead:
  stale between trades, no size at the touch (so the conservative model
  never fills at our price, only through it), and a side missing until it
  has traded. How far it moves results from a quote-based replay is still to
  be measured on a range that has both.
- Resting limit orders fill per `[paper] limit_fill_model`. `cross` (the
  default) is optimistic for quoting strategies. `conservative` models queue
  position from trades, so it needs stored quotes carrying `last`/`last_size`
  (Binance.US does; Kraken's ticker has no trade size, so only price-through
  fills happen there). A trade at our price counts only if its taker was on
  the other side (`last_taker_side`; quotes stored before 2026-11-02 had it
  filled in from `market_trades`). It assumes our order joins at the back of
  the displayed size, takes no account of our own orders moving the market,
  and cannot see trades that print at our price while a better-priced level
  still stands. Identical back-to-back trades (same price, size, side and
  exchange time) look like one.
- Counting only trades from the other side at our price changed little: on
  the Oct 19, Oct 30 and run 12 replays at 2, 4 and 6 bps, with and without
  latency, at most 50 fills of 1172 went (Oct 30, 2 bps, no latency) and vs
  hold moved by under 0.4 USDT. Most fills come from the opposite touch or
  trades through our price, not from trades at it.
- Bar-only backtests walk each bar as open, nearer extreme, other extreme
  and close: an order placed on a bar's close fills at the next price walked
  (normally the next open), and a resting stop or limit at its own price
  inside a bar. Which extreme came first is a guess unless
  `--fill-timeframe` supplies finer bars.
- A backtest whose `--from` falls inside a strategy bar can decide
  differently from a live run started at the same moment. Run 49
  (`trend_ensemble`, 11 Binance.US USDT pairs) started at 03:03 UTC Nov
  23 and bought LINK/USDT on Nov 24, on Nov 23's close, a 5-day breakout
  (9.014 over 8.985). A backtest from 00:00 UTC Nov 23 does the same. A
  backtest from 03:03 UTC loads the same bars (Nov 23's among them) but
  finds no trend on Nov 24 or 25, and buys LINK on Nov 26. The cause is
  not found yet. Until it is, start a backtest that is checked against a
  paper run at the start of the run's first bar (docs/strategy-tests.md,
  "Paper runs").
- An order placed in `OnStart` is rejected because no quote exists yet.
- The summary has no annualized figures (Sharpe and the like); one day of
  data is too little for them. Its realized P&L gives the starting holding
  the first mark as cost basis, so on a trending day it includes the move on
  what was sold; "vs hold" is the figure that leaves the move out.
- Markouts take the mid from the replayed quotes: at the fill, the last mid
  stamped before the fill's time, so a quote in the same millisecond is not
  counted as before it. A fill closer to the end than a horizon is left out
  of that horizon. Fees are not included.
- `backtest` takes symbol info (tick, lot, minimum size) from the
  provider as it is today, not as it was over the replayed range; a direct
  `RunBacktest` caller must set it for every symbol.

### Run recording (`strategy/run_recorder.hpp`)
- Fills are recorded as the runner delivers them (pushed, or polled), so a
  fill the venue reports after the final poll at shutdown is missed
  (`account --check-run` lists it). Orders,
  fills and snapshots are written on the strategy thread, so a slow database
  delays the strategy.
- Unwritten orders and fills are kept in memory (up to 100k each) while the
  database is down; a snapshot that fails is skipped. A process that dies loses
  what was queued.
- P&L is only as good as the start: if the venue's positions (or, on spot,
  `account_fills` and balances) cannot be read at startup the recorder warns
  and counts from zero, and coins older than the stored `account_fills` are
  valued at the startup reference price. The sync at startup fetches 7 days
  for a symbol never synced; run `account --store --days N` first for a
  longer history.
- `account_fills` is synced every `account_sync_interval_ms` (an hour) and as
  the run ends (waiting at most 60 s); a run that dies, or whose last sync
  fails, leaves the fills since its last sync out until `account --store`, and
  `account --check-run` exits 3 (not verifiable) until then, as it does
  straight after a clean end (a sync marks its symbols 5 minutes before it
  started). A fill the venue shows more than 5 minutes late can pass a
  check. The check pairs fills by fill ID: a Schwab fill whose execution has
  no `activityId` is keyed by its time and place in the list, which can
  differ between the push and the trade history. A final sync given up on
  after 60 s is asked to stop and joined before the process exits, leaving
  its mark unwritten.
- Coins received as the quote of another pair (BTC from selling ZEC/BTC) have
  no cost in the run's quote currency and are valued like a transfer in, as
  are coins bought on any pair not in `[general] symbols` (even ZEC/USD beside
  a ZEC/USDT run, so their real USD cost is lost): list such pairs in
  `[general] symbols` to keep their cost. In paper mode a starting balance in
  `[paper] initial_balances` has no position, so selling it realizes nothing.
- Snapshot values in the market maker's own protection P&L and the recorder
  are computed separately and can differ (the strategy's covers only the
  position beyond its starting balance).
- `backtest` records nothing.

### Venues and data
- Schwab's limitations are in
  [docs/venues/schwab.md](docs/venues/schwab.md#known-limitations).
- The Kraken trading venue (`[kraken] live_trading` defaults to `true`):
  - Polling: 30 s REST backstop while the v2 `executions` stream is live (15 s
    while not live), and the risk gate's loss watch every 30 s, to stay inside
    the Starter tier's counter decay of 0.33/s (`TradesHistory` costs 2).
  - Fill reads page by cursor (`with_cursor=true`). If a later page fails or
    the cursor stalls, the whole read fails, since callers move their fill
    cursor to the newest fill returned and a partial read would skip the
    older pages.
  - A crossing post-only order is accepted with a `txid` and cancelled at once
    with reason `"Post only order"`, mapped to `kRejected` on the `executions`
    stream and on REST order polls.
  - Fees: `TradesHistory` reports `fee` in the quote asset. Kestrel's orders
    set `fciq`, so it is paid in the quote asset too; a sell placed elsewhere
    pays in the base asset by default.
  - Private calls take one lock per venue instance to keep nonces in order,
    so `account` or `order` during `run` needs a separate API key or a
    non-zero nonce window on Kraken (`account --check-run` alone makes no
    venue call). A recorded live run's `account_fills` sync shares the run's
    instance, and its `TradesHistory` pages (2 each) come out of the same
    counter as the fill poll.
  - As on Binance.US, a placement that times out and is not found by the two
    `cl_ord_id` lookups may still appear on the account, untracked, until the
    next `run` cancels it at startup or a manual `cancel`.
  - `PlaceOco` is not implemented: Kraken's conditional close attaches one
    order to an entry, not an OCO pair on a held spot position.
  - `GetPositions` is empty on spot, and `BalanceEx` keeps reward and staking
    suffixes (`.F`, `.S`, `.B`, `.M`) apart from the base asset.
- The Binance.US venue runs live under `run`, its fills pushed over the
  WebSocket API's user-data stream with a 30 s REST backstop (checked on a
  real account on Dec 5 2026, #60). Its `GetPositions` returns nothing; a
  recorded live `run` works out starting holdings and their cost basis for
  its P&L from `account_fills` and `GetBalances()`, but the risk gate counts
  only what fills during the run (see Risk gate above).
- A Binance.US placement that times out and cannot be found afterwards is
  reported as an error, but the order may still appear later; it would then
  rest on the account untracked by the runner until the next `run` cancels
  it at startup, or a manual `cancel`.
- Binance.US's test endpoint does not check the balance (a test sell of ZEC
  the account does not hold is accepted), so `order --test` proves the
  request, not that it can be paid for.
- A latency rollup window (`venue_latency` or `order_latency`) that fails to
  write is dropped, not retried.
- `PaperTradingVenue` has no leverage (its shorts lock quote-asset collateral).
- Databento imports are stored under `[databento] venue`. Two datasets under
  one venue would overwrite each other's bars: an HTTP import that would is
  refused unless `--force`, which clears the slices first; `--file` imports
  are not checked. The SPY, QQQ and IWM 1-minute bars stored so far hold
  `XNAS.ITCH` volume to Jan 2025 and `EQUS.MINI` volume from Feb 2025, until
  they are imported again
  ([#74](https://github.com/trprice/kestrel/issues/74)).
- `run` refuses live mode on Schwab or Kraken if `live_trading = false` is
  set in `[schwab]` or `[kraken]` (`ValidateForRun` / `NoLiveVenue` in
  `factory.cpp`).
- Stream liveness: every WebSocket pings every 20 s, and IXWebSocket closes
  and reconnects one whose pong has not come back by the next ping; Kraken's
  quote, bar and executions streams and Schwab's streamer also reconnect after
  60 s without a message. `run` logs a symbol's
  quote feed quiet for 2 minutes of open market time (and with `[risk]
  max_quote_age_ms` the gate refuses new positions in it until quotes return),
  `run` and `stream` log an error when no symbol has had a quote for 5 minutes
  of regular open market time (on a single-symbol run a 5-minute trading halt
  looks the same), and `run` logs an error when a daily (or longer) bar is 30
  minutes late. Intraday bar streams are not checked: on a closing market, a
  bar with no trade in its last minute closes only with the next trade.

## Done

### Overall
- [x] The planned Kraken 2015–2021 test, all its steps (docs/strategy-tests.md,
      "Pre-registered and upcoming tests"): run Nov 25 2026 (`trend_ensemble`
      passes, `[20, 55]` does not replace the default, the 10-day breakout
      passes, `momentum_rotation` fails), the bad-print scan and the
      breakout as one account the same day, and the breakout's paper run on
      Binance.US started Nov 28 2026 (runs 52–58, one process per pair)
- [x] Alerts: a heartbeat (`[alerts] heartbeat_slug`, `heartbeat_interval_ms`,
      `heartbeat_base_url`, with `heartbeat_ping_key` in the secrets file;
      `net::Alerter`, `kestrel_app alert --heartbeat`): `run` and `stream
      --store` ping `<base_url>/<ping_key>/<slug>` (default
      `https://hc-ping.com`, Healthchecks.io's per-slug URL so processes
      sharing `secrets.toml` each have their own check) from the alerter
      thread only while the main loop's lock-free timestamp keeps turning,
      pausing pings (and posting one Discord notice when configured) if the
      loop stalls (Nov 30 2026)
- [x] Alerts for outages and the risk gate: no quote for any symbol for 5
      minutes of open market (`run`, `stream`) and a daily bar 30 minutes
      late (`run`) log one error each; the risk gate's halts, closes,
      pauses and loss-limit refusals (once a day) are posted as notices
      (`util::Notice`), as is a database disk under 10% or 5 GB free at
      startup (`[database] disk_path`); a second Ctrl-C forces an exit
      while `run` and `stream` post their last alerts (Nov 23 2026)
- [x] Alerts for the Schwab quote recorder: `stream` and `bars` with
      `--store` post their error lines and start/finish notices; `stream`
      stops cleanly on Ctrl-C or SIGTERM, storing what it has; a Schwab
      login under 3 days from expiring, or expired mid-run, logs one
      error per authorization in each process (Nov 23 2026)
- [x] Alerts to Discord: `run` posts its error lines, and a notice when it
      starts and stops, to a webhook from the secrets file (`[alerts]`;
      `net::Alerter`). An spdlog sink queues each line without blocking
      (64 at most, the rest counted); one thread masks credentials,
      account hashes and balances, sends a line at most once in 5 minutes
      (repeats summarised), batches a burst into one message, and backs off
      on 429s and failures. `kestrel_app alert` posts a test (Nov 22 2026)
- [x] Stream callbacks are called through one guard, `data::CallGuarded`
      (`data/guarded_callback.hpp`), which logs and swallows anything they
      throw, not only a `std::exception`: Kraken's and Binance.US's quote
      streams, Binance.US's bar stream, Schwab's streamer, the paper venue's
      executions, and Schwab's daily-bar poller, whose callback was not
      guarded at all (a throw there ended the process) (Nov 22 2026)
- [x] Unknown-outcome recovery by client ID shared: `LookUpPlaced` and
      `NoteLookup` (`trading/order_recovery.hpp`) do the rounds of lookups
      and the error's wording for Binance.US's `PlaceOrder` and `PlaceOco`
      and Kraken's `PlaceOrder`. Schwab takes no client ID and matches
      recent orders by content, so it keeps its own; all three decide
      through `Error::MayHaveTakenEffect()` (Nov 22 2026)
- [x] Timeframe lists checked against Kraken's and Binance.US's docs (Nov 21
      2026 review): Kraken OHLC 1, 5, 15, 30, 60, 240, 1440, 10080 and 21600
      minutes; Binance.US klines 1m to 1M, without Binance.com's 1s
- [x] Build system, `Decimal`, shared types, `Error` / `std::expected`
- [x] `DataSource` / `TradingVenue` interfaces, `Configuration`, factory
- [x] `PaperTradingVenue` (works with any `DataSource`)
- [x] `KrakenDataSource`: REST bars and symbol info, WebSocket quotes (tested
      live)
- [x] `BinanceUSDataSource`: klines, symbol info, WebSocket quotes, closed-bar
      stream
- [x] Database: PostgreSQL + TimescaleDB `bars` and `quotes` hypertables,
      `BarStore`, `QuoteStore` / `QuoteWriter`, Binance.US closed-bar stream
      (tested live)
- [x] `PnlTracker`: realized P&L from fills, used by the paper venue and the
      risk gate (tested with fakes)
- [x] Strategy interface, `Runner` (event queue, warmup, gap backfill, fill
      polling to `OnFill`), example `MaCrossover` (tested with fakes)
- [x] `RiskGatedVenue`: order and position size, open orders, order rate,
      daily loss, symbol allowlist, kill switch (tested with fakes)
- [x] `ReplayDataSource` and `RunBacktest`: the same `Runner`, a paper venue
      and a simulated clock (tested with fakes)
- [x] `kestrel_app run` and `backtest`, `[risk]` and `[strategy]` config,
      strategy registry
- [x] `MarketMaker` strategy with opt-in drawdown protection
- [x] Run recording: fills and P&L snapshots in the database (`[recording]`)

### Strategy system and risk gate
- [x] Volatility-targeted position sizing helpers
      (`strategy/position_sizing.hpp`: `VolatilitySizer`, `QuoteBudget`,
      `SizePositionForNotional`, `VolatilityTargetWeight`,
      `AnnualizedVolatility`, `ActiveBarSegment`, `PeriodsPerYear`) wired
      into `ma_crossover`, `mean_reversion`, `squeeze_breakout` and
      `breakout` (`target_vol`, `vol_bars`, `days_per_year`, `allocation`,
      with `quantity` optional as an upper cap when `target_vol > 0`,
      `SingleOrderPosition` quote-budget tracking across fills, restored
      positions and settled overdue stops, and `[[strategies]]` shared-quote
      `allocation > 0` enforcement)
      ([#39](https://github.com/trprice/kestrel/issues/39), Dec 10 2026).
- [x] `SingleOrderPosition` stays long in what is left when another order
      sells part of the position, with a stop or without. The risk gate
      refuses orders beside its own close and tells strategies through
      `TradingVenue::ClosingPosition`; `SingleOrderPosition` and `breakout`
      hold their exits and stops back until it is over. The gate allows for
      what each close order filled until the venue's fills show it
      ([#75](https://github.com/trprice/kestrel/issues/75)).
- [x] `squeeze_breakout`: buys a close above the upper Bollinger band as
      the bands widen out of the Keltner channel after `squeeze_bars`
      squeezed bars, and sells at the midline, a resting `atr_stop`,
      `max_hold_bars` or the session's close; on `SingleOrderPosition`,
      with `backtest --random-entries`. No saved state yet: a restart starts
      flat. It fails its test (docs/strategy-tests.md): not passed on
      crypto (Dec 8 2026), and on stocks (Dec 9) pooled t = 1.17 and the
      random-entry check at −0.56 SE, so it gets no saved state and no paper
      run ([#33](https://github.com/trprice/kestrel/issues/33)).
- [x] `mean_reversion` keeps its position, entry price and ATR, stop level
      and bars held across a restart (`Context::State()`), taking the
      lesser of what was saved and what the venue holds, and with
      `atr_stop` rests a sell-stop order at the venue in place of the check
      at each close. The stop handling and the restoration are in
      `SingleOrderPosition` (`SetStop`, `SyncStop`, `Tick`, `Restore`);
      `ma_crossover` uses neither
      ([#38](https://github.com/trprice/kestrel/issues/38)).
- [x] `ma_crossover` trades on the averages' state, not only on the bar of
      a cross: it buys when flat with the fast average above the slow and
      sells when long with it below, so a start inside a trend enters on
      the first full window and a refused order is retried
      ([#42](https://github.com/trprice/kestrel/issues/42)).
- [x] `market_maker`: up to four due unconfirmed orders are checked per
      quote (`kMaxReconcilePerQuote`), and a lost exit is settled against
      the balance across the exit and its side's unconfirmed quote fills,
      which are marked booked so a copy arriving later is skipped
      ([#49](https://github.com/trprice/kestrel/issues/49),
      [#48](https://github.com/trprice/kestrel/issues/48)).
- [x] The risk gate counts what the strategy adopts at its start
      (`Strategy::AdoptedPositions`, `RiskGatedVenue::AdoptPositions`) at its
      cost from `account_fills`, or the startup price with a warning
      ([#70](https://github.com/trprice/kestrel/issues/70)); the fill poll
      and the gate's loss count start `kFillStartLead` (30 s) early, taking
      pre-start fills of the run's own orders only
      ([#62](https://github.com/trprice/kestrel/issues/62)).
- [x] `mean_reversion`: `overbought = 0` or `100` turns off the RSI exit
      ([#47](https://github.com/trprice/kestrel/issues/47)).
- [x] Hold new entries, alert, and claim late fills after unanswered placements
      ([#58](https://github.com/trprice/kestrel/issues/58)).
- [x] `Runner`: active orders answered `kNotFound` for `missing_order_polls`
      consecutive polls (default 3) log an error and end with a synthesized
      `kExpired` `OnOrderUpdate`; an overdue `kFilled` order the venue confirms
      filled is alerted and waited for, not ended
      ([#59](https://github.com/trprice/kestrel/issues/59)).
- [x] `Strategy` / `Context` / `Requirements` interface
- [x] `Runner`: queue, warmup, gap backfill, duplicate bars dropped, hook
      exceptions contained, fill polling, `Begin`/`Drain`/`End` for
      deterministic drivers
- [x] `MaCrossover` example strategy
- [x] `mean_reversion`: RSI mean reversion (classic RSI(14) or Connors
      RSI(2)) with a Bollinger band, trend and exit averages, an ATR stop and
      a holding limit
- [x] `SingleOrderPosition`, the order handling `ma_crossover` and
      `mean_reversion` share (orders filled in parts, coin fees, lots), and
      the order helpers in `strategy/orders.hpp`
- [x] `OnOrderUpdate` hook and `TradingVenue::GetOrder`; the runner tracks the
      strategy's active orders and reports state changes; `MaCrossover` stops
      waiting on an order that closed without a fill
- [x] Per-symbol quote conflation in the runner
- [x] `RiskGatedVenue::Halt` cancels again after an in-flight order lands
- [x] `RiskGatedVenue`: order and position notional, open orders, order rate,
      daily loss, symbol allowlist, price staleness, kill switch
- [x] `PnlTracker` as the single P&L implementation, used by both the paper
      venue and the risk gate
- [x] `ReplayDataSource` and `RunBacktest`
- [x] Backtest fill model: an order placed on a bar's close trades at the
      next price replayed (the next bar's open), not at that close
      (`PaperTradingVenue::SetDeferMatching`); `backtest --fill-at-close`
      keeps the old model.
- [x] The runner's bar queue is bounded (`RunnerOptions::max_queued_bars`,
      1000): a bar arriving past it is dropped and logged, and the gap
      backfill fetches it once the strategy catches up.
- [x] Paper history is bounded for `run`: the newest 100,000 fills and
      closed orders (`PaperOptions::max_fills`, `max_closed_orders`;
      backtests keep everything). `GetFills` already binary-searches by time.
- [x] `run` cancels entries when it stops and keeps the orders that close a
      position, so a protective stop stays (`RunnerOptions::
      cancel_entries_on_stop`, `EntriesToCancel`); `OrderStatus::oco_id`
      links the two legs of an OCO across Schwab (`childOrderStrategies`),
      Binance.US (`orderListId`) and `PaperTradingVenue`, so `EntriesToCancel`
      and `RiskGatedVenue`'s open-side quantity checks count an OCO pair's
      quantity once instead of cancelling its target leg (and taking down its
      stop with it) on shutdown (Dec 1 2026).
- [x] `backtest --fill-timeframe 1m` (`BacktestOptions::fill_timeframe`):
      the paper venue walks finer bars than the strategy takes, so the path
      within a strategy bar is the recorded one rather than the open,
      nearer extreme, other extreme, close guess.
- [x] `backtest --fill-delay` (`BacktestOptions::fill_delay`,
      `PaperOptions::deferred_fill_delay`), time-ordered bar walks and
      finer-first timeframe order: every walked bar's open, inner points
      and close are each replayed at their own time, merged across symbols,
      before the strategy sees the bars closing then; bars of several
      timeframes closing together reach the strategy finer first;
      and `--fill-delay` holds the orders placed on a strategy bar's close
      (IOC and FOK included) without holding follow-up orders placed when
      they fill; on closing markets it counts open-market time on intraday
      bars and refuses daily or longer strategy bars (Nov 27 2026).
- [x] Checks on what the venue answers (Nov 30 2026):
      - Acknowledgements and recovery lookups (`CheckAcknowledgement`,
        `CheckPlacedOrder` across Binance.US, Kraken, Schwab and
        `RiskGatedVenue`): Binance.US (`PlaceOrder`/`PlaceOco`), Schwab
        `PlaceOco` (which `GET`s the placed order) and all three venues'
        `LookUpPlaced` recovery paths verify `order_id`, `client_order_id`,
        `symbol`, `side` and post-rule `quantity` in full, while direct Schwab
        `PlaceOrder` (`201` empty body + `Location`) checks a non-zero order ID
        (and body fields only if echoed) and direct Kraken `AddOrder` checks
        `txid` count/format (and `cl_ord_id` if echoed) without adding extra
        per-order `GET` round trips; on mismatch, log `spdlog::error`, cancel
        active orders best-effort, halt the symbol via
        `RiskGatedVenue::HaltSymbol` (`util::Notice`), and return a
        non-transient `kParse` error.
      - Impossible values and overfills: Binance.US, Kraken and Schwab
        `GetFills` skip trade rows with `price <= 0`, `quantity <= 0`,
        `fee < 0` or empty/invalid IDs, logging `spdlog::error` and raising
        `util::Notice` once per bad fill ID (`BadFillTracker`) so polling and
        `CatchUpFills` never wedge; order parsers reject impossible order
        fields; `SingleOrderPosition` keeps `quantity == 0` meaning the rest of
        the order, rejects `price <= 0`, `quantity < 0` and `fee < 0`, and logs
        an error on overfill; `Runner::DeliverFill`, `RiskGatedVenue`,
        `SpotBook` and `OrderTracker` retain defense-in-depth checks and log
        cumulative overfills on tracked orders.
      - Periodic holdings reconciliation in `Runner::Run()` (every 5 minutes
        when no immediate order is settling; skipped in `Drain()` backtests):
        compares `Strategy::HeldPositions()` plus un-adopted starting balances
        against `GetBalances()` / `GetPositions()` within `lot_size` plus fee
        slack, re-polling fills once before counting a strike (so a resting
        `market_maker` quote filling between `GetFills` and `GetBalances` never
        false-alerts), warning on the first unexplained drift and emitting
        `mLog.Error` + `util::Notice` if it persists on the next check.
      - Overdue fills for `OrderState::kFilled` acknowledgements:
        `OrderTracker` watches `kFilled` orders across `GetFills` polls and,
        after 3 polls without a fill, warns once and calls
        `GetOrder(symbol, order_id)`, logging an error and delivering
        `OnOrderUpdate` when not actually filled.
      - Fills from another run: `AcquireLiveRunLock` holds a host-local
        advisory `flock` per `(provider, account, symbol)` and pair base asset
        during live `run`, and shared `OwnedOrders` in `Runner` and
        `RiskGatedVenue` matches live fills across hosts against placed/adopted
        order IDs and `ClientOrderIdPrefix()` (`starts_with` on `kst-...`, via
        a cached one-shot `GetOrder(symbol, order_id)` lookup that retries
        transient errors without advancing the fill cursor past unverified
        fills).
- [x] CLI subcommands `run <strategy>` and `backtest <strategy> --from --to`
      (one class per command in `app/commands/`); SIGINT/SIGTERM stop the
      runner through a watch thread
- [x] Per-strategy risk limits (`[risk.<strategy>]` over `[risk]`), and
      `max_orders_per_day`, `max_consecutive_losses` and `max_drawdown`
- [x] `[risk]` and `[strategy]` config sections (unknown keys are errors);
      strategy registry (`CreateStrategy`) in `factory.cpp`
- [x] Live runs need `[risk]` limits and a non-stub venue, checked at startup
      (`ValidateForRun`); the daily-loss baseline is started at startup and a
      failure is fatal
- [x] `CreateRunner` (factory) builds a ready-to-run runner and takes its
      provider connection as an argument, so the paper, no-limits and
      failed-baseline paths are tested with fakes; `LoadReplayData`
      (backtest) and `types::ParseTimestamp` hold the logic the `backtest`
      command used to carry; `cli_*` tests check the exit code and message
      for bad arguments
- [x] Run the runner against Binance.US data end to end in paper mode: an 8 hour
      `market_maker` session traded, recorded and stopped cleanly
- [x] `backtest` loads bars from `BarStore` first and falls back to the
      provider (`LoadReplayData`), saving what it fetched
- [x] Document how to write a strategy (docs/writing-strategies.md: hooks,
      threading rules, `Context`, the risk gate)
- [x] Backtest summary: equity, return, return against holding the starting
      balances, max drawdown, realized and unrealized P&L, fills, volume,
      fees, closing sells won, inventory range, and the equity curve
      (`--equity-csv`)
- [x] Paper venue latency: `[paper] order_latency_ms` (orders and cancels
      reach the book later, so an order can fill while its cancel is in
      flight, and post-only and fill-or-kill are checked on arrival) and
      `report_latency_ms` (pushed fills and order states arrive later)
- [x] Backtest markouts: each fill against the mid before it (spread
      captured), 1 s, 10 s, 1 min and 5 min after it, and at the end (equal
      to vs hold plus quote-asset fees)
- [x] Market maker volatility scaling of the spread (`vol_multiplier`,
      `vol_window_ms`, `max_half_spread_bps`), off by default
- [x] Market maker asymmetric requoting (`requote_toward_bps`): a quote the
      market moves towards is replaced on a smaller move than one it moves
      away from
- [x] Market maker microprice centring (`microprice_weight`), off by default
- [x] Market maker order-flow pull (`flow_pull_imbalance`,
      `flow_window_ms`): no quote on the side recent trades run against,
      off by default
- [x] Market maker queue position, off by default: `touch = "join"` /
      `"improve"` holds a computed price to the best price on its side (or
      a tick inside it), and `keep_at_touch` keeps a quote at the touch
      when its target moves away. Replayed on ZEC/USDT (Oct 19, Oct 30-31,
      Nov 1-2, Nov 7; post-only, 130 / 600 ms latency, conservative fills),
      vs hold summed over the four: at 2 bps -100.3, join -72.1, improve
      -88.1; at 4 bps -30.8 / -31.6 / -30.3; at 6 bps -18.9 / -19.6 /
      -19.7. keep_at_touch changed nothing: ZEC's tick is 0.08 bps, so a
      computed quote is seldom exactly at the touch, and with join a target
      is never better than the touch, so a quote there never moves away.
      Untested on a wide-tick pair. The
      same replays without post-only lose far more (4 bps: -134.4), as
      quotes the book moved through in flight fill as takers.
- [x] `OnTimer` (`Requirements::timer_interval`): a strategy hook called on
      the runner's clock whether or not anything arrives; `Run()` wakes for
      it, and backtests tick it at simulated times between events.
- [x] Market maker `quiet_pull_ms`: pulls both quotes after that long with
      no quote, on the timer. In the same replays, 30 and 60 s were
      neutral (vs hold within 0.3; 32 and 5 pulls in four days), while 2
      and 5 s pulled 41,819 and 11,399 times and lost more (4 bps: -34.2
      and -41.2 against -30.8): Binance.US's book stream is silent while
      the book is unchanged, over 10 s 2,695 times on ZEC/USDT. It guards
      against a stalled feed; it is not an edge.
- [x] Market maker inventory skew: `skew_power` (the lean raised to a
      power, Avellaneda-Stoikov's quadratic at 2) and `skew_age_ms` (the
      skew grows with how long the position has been held, doubling at
      that age). Off by default. Same replays, vs hold summed, 4 / 6 bps,
      skew_bps 4: linear -30.8 / -18.9; power 2 -42.9 / -19.4, and with
      skew_bps 8 -34.7 / -17.5; age 10 min -29.5 / -19.4, 30 min
      -27.2 / -16.7; linear skew_bps 8 -32.1 / -15.2. The days swing by
      several USDT each, so none is clearly better; a 30 min age was
      ahead of the linear skew_bps 4 on both spreads.
- [x] Market maker `levels` and `level_step_bps`: several quotes a side, a
      step apart, sharing max_inventory. Same replays, vs hold summed, 4 /
      6 bps: one level -30.8 / -18.9; two at the half-spread step -38.6 /
      -21.3, three -42.4 / -19.4; at twice the half-spread step, two
      -33.4 / -17.5, three -35.4 / -16.6. Deeper fills capture more at the
      fill, but on the falling days (Nov 1-2) the extra levels build more
      inventory (two levels at 4 bps: -19.6 against -11.8). Three levels
      sent three times the orders (162k against 54k on Nov 7).
- [x] Market maker state kept across restarts: a `strategy::StateStore`
      (`Requirements::state`, `Context::State`), kept in the database's
      `strategy_state` table (migration 9) and scoped by provider and mode.
      The halt, the protection P&L and its peak, and the stand-down and
      cooldown ends carry over, so the loss and drawdown caps count every
      run until `reset_state`. A state it cannot read stops it quoting; a
      live run without a [database] is refused.
- [x] Market maker reconciles unconfirmed fills: `GetOrder` after a
      minute corrects an assumed size, and a fill still missing after
      about 11 minutes (past the runner's duplicate check) is booked, with
      a late copy skipped. It does not resync the inventory to the venue's
      balance: that also holds fills still on their way, which would then
      count twice.
- [x] Risk gate holdings: the larger of the venue's position and what the
      gate has seen fill since its count started, so on Binance.US (no
      positions) a halt or loss limit still lets the exit of what the run
      bought through, and `max_position_notional` counts it (review item, Nov
      2026)
- [x] `order` goes through the risk gate with the limits one order can trip
      (`ManualOrderLimits`), `--test` included; `--no-risk` skips it with a
      warning
- [x] Portfolio limits: `max_total_notional` (every symbol's position
      together) and `max_symbol_share` (one symbol's position as a share of
      the account's equity, from the venue's balances)
- [x] Drawdown measured at each reference price as well as each order, and
      `max_drawdown_close`, which halts and closes every position at market
- [x] `max_loss_per_position`: a position's unrealized loss from its cost;
      the gate closes it at market and pauses the symbol for the UTC day
- [x] Risk gate closes (`max_drawdown_close` and `max_loss_per_position`)
      wait for the market to open (`MarketHours`): halting and `CancelAll`,
      or pausing the symbol, happen at once. The drawdown close is sent at
      the regular session's open; a position's, only if its loss stands at
      a price from that session
- [x] `PnlTracker` takes a fee paid in the base asset off what is held, so
      the risk gate's holdings count (and `RunRecorder`'s `pnl_snapshots`)
      are net of coin fees
- [x] `max_quote_age_ms`: no new positions in a symbol whose quotes have
      stopped while its market is open, until they return
- [x] `breakout` `risk_per_trade`: entries sized from the distance to the
      stop, capped at `quantity`
- [x] Per-strategy structured log context (`strategy::LogContext`,
      `Context::Log()`, `RunnerOptions::log`): prepends the strategy name and
      `key=value` fields (including `symbol=<symbol>` for single-symbol
      strategies) to every runner, recorder and strategy log line

### Venues
- [x] `[databento] venue`: the venue Databento imports are stored under; an
      import over another dataset's slices under the same venue is refused
      unless `--force`, which replaces them in one transaction
      (`Database::BeginTransaction`). The re-import of the mixed bars is
      open ([#74](https://github.com/trprice/kestrel/issues/74)).
- [x] Order-side latency (`trading::OrderLatencyStats`, migration 15
      `order_latency`, `TradeLog::WriteOrderLatency`, `RunRecorder`, `Runner`):
      records live `order_ack`, `cancel_ack`, `fill_visibility` (`GetFills`)
      and signed `clock_skew` in `[recording] latency` windows and logs the
      whole-run summary on stop
      ([#8](https://github.com/trprice/kestrel/issues/8)).
- [x] Kraken `StreamBars` over the public v2 `ohlc` WebSocket (`1m` to `15d`)
      and `[kraken] live_trading` defaulted on ([#57](https://github.com/trprice/kestrel/issues/57)).
- [x] Binance.US WebSocket host (`BinanceUSWsHost`): shared socket, JSON, 60 s
      silence watchdog and `CallGuarded` dispatch across Binance.US streams.
- [x] Binance.US pushed executions (`StreamExecutions`): signed WebSocket API
      `userDataStream` (`[binanceus] ws_api_url`), with liveness and catch-up.
- [x] Schwab `StreamExecutions` over `ACCT_ACTIVITY` on `SchwabStreamer`'s
      shared connection, reconciling bursts via `GET /orders/{id}`.
- [x] Kraken pushed executions: `KrakenTradingVenue::StreamExecutions` over
      the v2 `executions` WebSocket (`GetWebSocketsToken`, `ws_auth_url`).
- [x] HTTP response-time recording: `TimedHttpClient` on every factory HTTP
      client, a summary when `run` stops, and one-minute rollups in
      `venue_latency` with `[recording]`. `[http] slow_request_ms` sets the
      slow-call warning.
- [x] Pushed executions: `TradingVenue::StreamExecutions`, the runner queues
      pushed fills and order changes as events and drops to a 30 s backstop
      poll, and the paper venue pushes. `MarketMaker` counts fills the venue
      has reported but `OnFill` has not delivered against its inventory room.
- [x] Schwab `GetBars` on `/pricehistory` (10-day pages of minute bars,
      trimmed to the range, daily and longer at 00:00 UTC of their date,
      `[schwab] extended_hours`) and `GetSymbolInfo` from US equity rules;
      share classes map `BRK.B` to Schwab's `BRK/B`
- [x] Schwab daily bars for `run`: `StreamBars` with `1d` fetches each
      day's own candle from `/pricehistory` after 00:00 UTC (retried for up
      to 3 hours; days without a session skipped), so daily strategies such
      as `breakout` run on the bars their backtests used
- [x] Schwab `StreamQuotes` on the streamer's LEVELONE_EQUITIES, over one
      connection shared by the process (`SchwabStreamer`): login with a
      current token, ADD and UNSUBS as subscriptions come and go, one token
      renewal on a denied login, and a stop when another connection takes
      over (or, with `[schwab] takeover_reconnect_ms`, a reconnect after that
      wait). `bars` and `run` now work on Schwab in paper mode.
- [x] Schwab `StreamBars` on CHART_EQUITY, on the same connection: 1-minute
      bars, and 5 to 30 minutes built from them, in the regular session
      unless `[schwab] extended_hours`. Bar strategies run on Schwab in paper
      mode.
- [x] Binance.US order statuses with an unknown side, type or time in force
      fail with kParse instead of being read as a buy, a limit order or GTC
      (a missing time in force, as on market orders, is still GTC)
- [x] Binance.US trading venue: `PlaceOrder` (LIMIT GTC/IOC/FOK, MARKET,
      STOP_LOSS, LIMIT_MAKER; `kst-` client order IDs, never resent, looked
      up by client ID after a timeout or 5xx), `CancelOrder` (-2011 looked up
      to tell filled from closed), `CancelAll`, a 9/s order-rate limit, the
      minimum order value, and request weight kept to 2400 of the 6000 a
      minute advertised. Checked live (a resting order placed and cancelled
      on 2026-10-29), and `market_maker` traded live on ZEC/USDT in Oct-Nov
      2026. `run` cancels every open order on its symbols before starting.
      Fills are pushed over the user-data stream since 29b1d75, checked live
      on Dec 5 2026 (#60).
- [x] Shared `Error::MayHaveTakenEffect()` (`kNetwork`, `kTimeout`,
      `kServer`, `kParse`) across Binance.US, Kraken, Schwab and `breakout`;
      Binance.US `PlaceOrder`, `PlaceOco` and `CancelOrder` now look up 2xx
      responses whose bodies fail to parse instead of returning a bare parse
      error.
- [x] Schwab trading venue (`SchwabTradingVenue`), on `SchwabAuth` and its
      own `SchwabApi`: market, limit and stop orders, OCO, previewOrder
      (`order --test`), cancels, open orders, fills, positions and balances
      (cash and margin accounts, with the shares held). Only the configured
      symbols' orders and fills count, so `CancelAll` leaves the rest of the
      account alone. Order fetches start at the oldest order working at the
      last one, not 180 days back each poll. `[schwab] account_number` picks
      the account; `[schwab] live_trading` (default on since Dec 9 2026, [#2](https://github.com/trprice/kestrel/issues/2)) lets `run` trade.
- [x] Schwab trading venue checked live (Nov 13 2026, a cash account):
      `order --test` (previewOrder) accepted limit, stop and ETF orders and
      returned Schwab's reason for one larger than the cash; 1 F bought and
      sold at market, and `account` showed fill IDs of the form
      `<orderId>:<activityId>:<leg>`, a fee of 0, and the right average
      price and cash balance; and a 15-minute live
      `ma_crossover` run placed 3 orders with no errors, at about 13
      requests a minute and a median 372 ms per `/orders` poll. The account
      hash stayed out of the logs.
- [x] The rest of the Schwab real-account checks, then `[schwab]
      live_trading` on by default (Nov 30 to Dec 9 2026,
      [#2](https://github.com/trprice/kestrel/issues/2)): resting limit and
      stop orders, symbol-scoped `cancel --all`, an ETF at market, OCO legs
      (placed, cancelled together, one filling and Schwab cancelling the
      other, left open on stop), `ACCT_ACTIVITY` pushed executions with
      `SchwabOrderID` read from each message, and a margin account's balances
      (cash read as available, not buying power).

### Market hours
- [x] `DataSource::Hours()`: always open for crypto; for Schwab, the US
      equity calendar (`UsEquityCalendar`, matching NYSE's published 2024 to
      2027 holidays and early closes, and Schwab's `/markets` for the rest of
      2026) checked against `/markets` (`SchwabCalendar`). `ParseIso8601`
      reads UTC offsets.
- [x] The runner skips gap backfill across closed time, refuses orders while
      the market is closed (`SessionGatedVenue`), and calls
      `OnSessionOpen` and `OnSessionClosing`; `Context::MarketOpen` and
      `CurrentOrNextSession`. Backtests step their clock through the session
      events. The paper venue fills nothing while closed. The bar stream's
      regular-session filter uses the calendar (early closes, holidays).

### Breakout strategy
- [x] `breakout`: `trail_atr`, a chandelier trailing stop from the highest
      close of the last `trail_bars` bars less `trail_atr` ATRs. It failed
      its test (docs/strategy-tests.md, Dec 8 2026): behind the 20/10
      Turtle's 10-day-low trail on every data set (Kraken BTC +0.39% a trade
      over drift against +4.21%, worst fall −69.5% against −56.6%), so it is
      off by default and gets no paper run
      ([#40](https://github.com/trprice/kestrel/issues/40), closed Dec 10).
- [x] `breakout`: fills and order updates delivered inside `Exit`'s
      `PlaceOrder` call are counted
      ([#69](https://github.com/trprice/kestrel/issues/69)); a holding
      too small to sell (`SymbolInfo::CheckDust`: lot size, minimum order
      size, minimum notional) counts as flat in `breakout`, the risk gate
      and the runner's unprotected-holding warning
      ([#73](https://github.com/trprice/kestrel/issues/73)).
- [x] `breakout`: sell close-bar due exits at `OnSessionOpen` and flatten
      in-flight entries and unfilled exits under `flatten_at_close`
      ([#43](https://github.com/trprice/kestrel/issues/43),
      [#44](https://github.com/trprice/kestrel/issues/44)).
- [x] `breakout`: hold unanswered entries and adopt recovered orders or late
      fills ([#58](https://github.com/trprice/kestrel/issues/58)).
- [x] `breakout`: check the holding (`StillHeld`: held, sold, unknown) before
      resending an unanswered exit
      ([#45](https://github.com/trprice/kestrel/issues/45)).
- [x] `breakout` (`strategy/breakout.hpp`): long-only breakout of an NR,
      inside-bar or N-bar range setup, with a buy-stop entry (or `closes` /
      `percent` confirmation), a protective stop below the setup, a target
      at its height checked on closes, `arm_bars`, `max_hold_bars`, a
      `trend_sma` filter and `flatten_at_close`; market-hours aware.
- [x] Review fixes for live venues: an entry that closes partly filled is
      held with a stop for what it bought (and a late part resizes the
      stop); a failed entry cancel stays armed and retries each bar; when the
      stop or the exit sells out, the other is cancelled, and a fill the
      state machine does not expect is logged as an error.
- [x] Bar-only backtests walk each symbol's own finest series with bars, so
      a symbol missing the finer data still trades.
- [x] `entry = "throwback"`: after a confirming close above the trigger, a
      post-only limit buy at the broken level for `throwback_bars` bars, for
      every setup (the deck's throwback; a maker fill, no slippage).
- [x] `setup = "rectangle"`: the last `range_bars` bars' range once both
      bounds have been touched `min_touches` times (within `touch_zone` of
      the height), optionally after a `shortfall`; `RectangleOf` in
      `patterns.hpp`.
- [x] `setup = "pipe"`: the deck's pipe bottom (two-bar reversal) after a
      `decline_bars` low, entered above the second bar; `PipeBottomOf` in
      `patterns.hpp`.
- [x] `setup = "failed_breakdown"`: the long side of the deck's false
      breakout (a close back above a broken range low within
      `reclaim_bars`), stopped below the false low; `FailedBreakdownOf` in
      `patterns.hpp`. On daily bars for 33 stocks and ETFs since 2016:
      +0.9% a trade pooled (+2.3% in 2016-2021, -0.4% since); only broad
      index ETFs stayed positive in both halves.
- [x] `setup = "double_bottom"` / `"triple_bottom"`: 2 or 3 swing lows
      within `touch_zone` of the height, entered above the neckline;
      `SwingPoints` and `MultipleBottomOf` in `patterns.hpp` (swing points
      also underlie triangles, head-and-shoulders and cup-and-handle).
- [x] `setup = "inverse_head_shoulders"`: three swing lows, the middle
      lowest, bought above a neckline through the highest highs between
      them, which may slope; `InverseHeadShouldersOf` in `patterns.hpp`.
- [x] `setup = "ascending_triangle"` / `"symmetrical_triangle"`: flat or
      falling swing highs (a least-squares line through the falling ones)
      over rising swing lows, `min_touches` of each, bought above the
      resistance and stopped below the newest low; `TriangleOf` in
      `patterns.hpp`.
- [x] `resting_target`: `breakout` rests its target as a sell limit
      paired with the protective stop, one-cancels-other
      (`TradingVenue::PlaceOco`, on the paper and Binance.US venues), instead
      of selling at market on a close past it.
- [x] `setup = "cup_handle"`: two swing-high rims around a rounded cup
      and a short handle in its upper half, bought above the right rim and
      stopped below the handle; `CupHandleOf` in `patterns.hpp`. The last
      of the deck's patterns.
- [x] Shorting: the paper venue sells short with `[paper] allow_short`
      (quote-asset collateral, `short_margin`), `PnlTracker` keeps signed
      positions, the risk gate counts shorts, and `breakout` trades
      `direction = "short"` (each setup mirrored) and `reverse`
      (stop-and-reverse on a failed breakout).
- [x] `setup = "opening_range"`: the session's first `opening_bars` bars
      (`OpeningRangeOf` in `patterns.hpp`), a setup once a session on the
      close of the last of them; the UTC day on a market that never closes.
- [x] `setup = "fvg"` (`"fair_value_gap"`): three-bar fair value gap
      (`FairValueGapOf` in `patterns.hpp`), at least `min_gap_bps` high,
      stopped below the first bar's high. `entry = "throwback"` rests its
      post-only limit at the top of the gap (the third bar's low), and
      `entry = "stop"` triggers above the third bar's high.
- [x] `backtest` keeps the equity curve only for `--equity-csv`, sampled
      every `--equity-interval` (default 1m): it had sampled every minute
      regardless, 2.9 GB for 11 pairs over five years; now 156 MB. What is
      left grows with the run: the bar timeline and the summary's mark
      history (each symbol's mark at every event, for the markouts).
- [x] `momentum_rotation`: hold the `top_n` of `[general] symbols` by their
      return over `lookback_bars`, rebalanced every `rebalance_bars`. On 11
      Binance.US USDT pairs, daily bars, 2022 to Oct 2026 (1h fills, 2 bps
      fees, 5 bps slippage), 28 days and the top 3 made +973% (drawdown
      68%), +76k of the +97k from ZEC; without ZEC +128% (drawdown 56%),
      against +63% (67%) for holding BTC: by year -41% / +167% / +53% /
      -12% / +7% against BTC's -64% / +156% / +121% / -6% / -12%. Short
      lookbacks with one holding were erratic without ZEC.
- [x] `momentum_rotation` `adopt_holdings`: at startup it counts the coins of
      its universe the account holds as held, so a restarted run sells or
      keeps what the last one bought instead of stranding it (off by
      default: for an account of its own).
- [x] `momentum_rotation`: count `lookback_bars` in bars on markets that close
      (taking the latest lookback bar across the universe), keeping exact time
      on 24/7 markets ([#46](https://github.com/trprice/kestrel/issues/46)).
- [x] Database size: migration 10 drops two quote indexes no query used
      (over a third of the table's indexes, 1.8 to 1.1 GB), and `Migrate`
      turns on TimescaleDB compression for `quotes`, `market_trades` and
      `bars` where the community edition is installed (see
      docs/database.md#compression).
- [x] Databento historical US equity importer (`provider = "databento"`,
      `kestrel_app databento`; see docs/venues/databento.md): HTTP pulls
      against `hist.databento.com/v0` with a required `metadata.get_cost`
      guard (`--dry-run` or `--max-cost --store`) and resumable `databento_imports`
      ledger, plus bounded-memory `--file` streaming for portal CSV batch
      archives; supports `ohlcv-1m` (with session-aligned `--rollup`),
      `ohlcv-1h`, `ohlcv-1d`, `bbo-1s`/`1m`, `tbbo`, `mbp-1` and `trades`,
      with `seq` / `trade_id` from each record's nanosecond timestamp, kept
      unique within its millisecond, so out-of-order backfills keep
      `QuoteStore::Load` chronological and re-imports skip duplicates
      however they were sliced.
- [x] Schwab re-authorization while a process runs: a `stream` or `run`
      started before `authorize` saved its older tokens over the new ones
      at its next access-token renewal, so the authorization was undone
      and expired on the old deadline. Saves now take an flock on the
      token file's directory, a renewal never saves over a later
      authorization, running processes take up a newer unexpired one before
      renewing (or while refused or expired), and the streamer waits for
      re-authorization instead of stopping on an expired or refused token.
- [x] `trend_ensemble`: Zarattini, Pagani and Barbon's crypto trend
      ensemble (nine Donchian models per coin, sized to 25% volatility,
      a 20% rebalance threshold), long only on spot; see
      docs/strategies/trend-ensemble.md. `momentum_rotation`'s order
      bookkeeping moved into `SpotBook`, which both use; `Volatility` in
      `patterns.hpp`; `[strategy]` takes arrays of whole numbers.
      Backtest 2022–2026: +33% then +3% in the holdout, at 7–8% volatility.
- [x] Volume confirmation (`volume_ratio`, `volume_bars`) for entries
      confirmed on a close, and a moving stop: breakeven (`breakeven_r`)
      and trailing (`trail_bars`). From Kraken's day-trading guide. Range 1h
      on 7 crypto pairs, May-Oct 2026, filled on 1m bars: the buy-stop
      baseline made +4,677; a close-confirmed entry +686, and +2,141 with
      `volume_ratio = 2` (+1,845 and all 7 pairs up with `arm_bars = 3`);
      `trail_bars = 10` +4,115 with a smaller drawdown (5.5% against 7.0%),
      `trail_bars = 3` +3,141; `breakeven_r = 0.5` +3,743, and at 1 no
      change, as the target comes first. None beat the baseline there.
- [x] Daily bars on a market that closes: breakout places a daily setup's
      entry, and sells a target or time exit, at the next open (it never
      traded on daily stock bars before), and the backtest walks a daily
      bar through its session with the open's hooks after the open quote.
- [x] `breakout` live-safety and percentage risk sizing: an unanswered
      protective stop or OCO pair (`Error::MayHaveTakenEffect()`) is checked
      against `GetOpenOrders` before placing or exiting again (adopting a
      matching stop or pair via `Context::TrackOrder` and cancelling any
      unadoptable closing order while open), a raised stop whose placement
      times out is deferred rather than sold at market, a long whose market
      exit got no answer gets a plain stop back at once while the venue
      still shows the position and the price is above the stop (else, and
      for a short, it waits a bar), and a late-appearing exit is adopted and
      the stop put back cancelled,
      and `risk_fraction` (up to `0.1`, exclusive with `risk_per_trade`, with
      an optional `allocation` cap; an entry costs at most 99% of the
      balance, leaving room for costs) sizes entries from the quote asset's
      available balance. Reversals are sized from the stop's fill price.
- [x] `market_maker` live-safety fixes: a crossed, locked or one-sided quote
      pulls resting quotes at once and runs `Protect` on the last good mid
      (using a one-sided book's live closing side for `stop_loss`, without
      pushing stale mids onto the move history); market exits exclude
      unconfirmed closing fills, reconcile missing fills and missed closing
      updates through `ReconcileUnconfirmed` (falling back to `GetBalances`
      past the fill horizon when `GetOrder` no longer finds the exit), and
      immediately exit any unfilled remainder of a part-filled exit; and
      `cancel_raced` clears once an order's fills cover its size or after a
      60 s timeout (handing any unseen remainder to `ReconcileUnconfirmed`), so
      an order the runner forgot after `GetOrder` answered `kNotFound` cannot
      block the stop loss. A quote or exit the venue answers `kNotFound` for
      is settled from the base balance after 11 minutes, only when the other
      fills outstanding cannot change the answer (an exit waits at most 30
      minutes, then is settled against what is held alone); other lookup
      errors settle nothing, so a working exit is never cleared (Nov 2026,
      after Gemini's version was reviewed)

### Bar patterns
- [x] `strategy/patterns.hpp`: `Range`, `IsNarrowRange` (NR4 and the like),
      `IsInsideBar`, `RangeOf` (the last N bars' high and low) and `Sma`,
      which `MaCrossover` now uses instead of its own.
- [x] Indicators in `patterns.hpp`: `Ema`, `Rsi` and `Atr` (Wilder's),
      `TrueRange`, `Bollinger` (population deviation) and `Macd`, in
      `Decimal`, each checked against an exact rational computation.
- [x] Indicators in `patterns.hpp`: `Keltner`, `Adx` and `Supertrend`, in
      `Decimal`, each checked against exact rational values
      ([#41](https://github.com/trprice/kestrel/issues/41)).
- [x] `SessionVwap` in `patterns.hpp`: the session's volume-weighted
      average of typical price with its deviation bands, over the bars from
      a session's start, in exact integer arithmetic
      ([#41](https://github.com/trprice/kestrel/issues/41)).
- [x] Strategies on the indicators: `ma_crossover` takes `average =
      "ema"`, and `breakout` an ATR stop (`atr_stop`, `atr_bars`); its
      trailing stop's low comes from `RangeOf`. With the options off,
      backtests are identical to before. Range 1h on 7 crypto pairs,
      May-Oct 2026, 1m fills: the setup-low stop made +4,677 (7.0% worst
      drawdown); ATR stops of 1.5 / 2 / 3 ATRs +4,571 / +4,935 / +5,053
      (7.2% / 5.6% / 5.6%), but +1,822 / +1,436 / +1,102 without ZEC
      against +1,304. The EMA crossover (10/30, 1h) made +1,067 against the
      SMA's +2,301, 3 of 7 pairs up against 5.

### Backtest fills within a bar
- [x] `backtest::SummaryBuilder` advances markouts online as fills arrive
      (`NoteFill`) and prunes each symbol's mark deque past the 5-minute
      markout horizon and oldest pending fill, keeping one anchor mark for
      quiet symbols ([#31](https://github.com/trprice/kestrel/issues/31)).
- [x] Bar-only backtests walk each bar of the finest series for the paper
      venue (open, nearer extreme, other extreme, close, and every resting
      order's price on the way), so a stop or limit inside a bar fills at its
      own price, a gap through it at the open, and a protective stop placed
      on a fill can trade later in the same bar. Before, the venue saw only
      each close: a stop filled only on a close beyond it, at that close.

### Schwab data, polish
- [x] Schwab `GetBars` clamps pre-1970 starts to the Unix epoch and searches
      forward when `/pricehistory` refuses a `startDate` before a symbol's
      listing ([#24](https://github.com/trprice/kestrel/issues/24)).
- [x] `config/schwab.example.toml`: a commented paper setup with the
      authorization steps; `config/schwab.toml` and the token file's
      temporary files are git- and docker-ignored.
- [x] `data::RecentBars`: the newest N closed bars across closed time (the
      span doubles until it has them). The runner's warmup uses it, so a
      30-minute strategy on Schwab starts with its full window rather than
      the ~13 bars of the last 16 hours; and `bars <tf> <count>` prints
      exactly `count`.
- [x] Schwab `GetSymbolInfo` checks the symbol with a quote: unknown is
      kNotFound (and `bars` skips it), a non-equity kUnsupported, and a
      stock under $1 gets a 0.0001 tick. The runner fetches every symbol's
      info in `Begin`, so an unknown symbol stops a run (or a backtest)
      before it starts, and orders never wait on the request.
- [x] Defensive Schwab handling for what has not been seen live: a token
      renewal refused with a 4xx RefusesTheRefreshToken does not recognise
      is an authorization error once the access token has run out (the
      streamer stops on it, with the re-authorization instructions); a
      STOP_STREAMING closes the connection and reconnects after 30 s.
- [x] Stale feeds: Schwab's streamer reconnects after 60 s without even a
      heartbeat; `run` logs a quote feed quiet for
      `RunnerOptions::stale_quote_warning` (2 min) of open market time
      (`MarketHours::OpenDuration`), and its recovery the same way.

### Build and operations hygiene
- [x] `nlohmann_json`'s release tarball pinned with `URL_HASH`;
      `.dockerignore` leaves out the `build-*/` directories (about 2 GB)
- [x] `setup_database.sh` sends the password to psql on stdin (a `\set`
      line) instead of `psql -v`, which put it in the process list
- [x] `-Wall -Wextra -Wpedantic` on `kestrel_app` and the tests too, with
      their warnings fixed; `KESTREL_WERROR`, on in CI
- [x] The Schwab token file is written to a temporary file unique to the
      process and call, created 0600, synced, renamed over the file, and the
      directory synced

### Recording and configuration
- [x] Schwab `GetBars` retries each page on a timeout, 429 or 5xx
      (`util::Retry`, honouring Retry-After), as the other providers do
- [x] `QuoteStore::Save` skips quotes already stored (`ON CONFLICT ... DO
      NOTHING`), so a retried flush no longer fails forever and drops quotes
- [x] Database connections: a 10 s connect timeout, TCP keepalives and
      user timeout, and `[database] statement_timeout_ms` (default 5 min)
- [x] Unknown keys in every config table, and unknown tables, are errors at
      load; the shipped examples are loaded by a test

### Backtesting and research
- [x] `backtest --sweep KEY=V1,V2...` (repeatable Cartesian grid, including
      bracketed array values) and `--walk-forward TRAIN:TEST` (`CreateStrategy`
      params overload, `backtest::RunSweep`, `backtest::RunWalkForward`):
      validates all combinations up front, loads market data once over the
      merged `Requirements`, prints one summary and markout table ranked by
      `vs hold`, and runs rolling train/test walk-forward folds with
      aggregated out-of-sample metrics and markouts
      ([#27](https://github.com/trprice/kestrel/issues/27))
- [x] Import-time bad-bar checking in `BarStore::Save` (`db::ScanBars`,
      `db::ScanSubBarLeaks`, `db::ReconcileBarFlags`; part of
      [#25](https://github.com/trprice/kestrel/issues/25))
- [x] `backtest --random-entries N [--seed N]`: a random-entry baseline for
      `mean_reversion` and `ma_crossover` (`Strategy::SetEntryOverride`,
      `backtest::RunRandomBaseline`), ranking the real run among N runs
      entering at random at its own rate with its own filters and exits
      ([#28](https://github.com/trprice/kestrel/issues/28))
- [x] Pre-registered checks of `trend_ensemble` (docs/strategy-tests.md,
      "Trend ensemble: Kraken's bars, and its sensitivity"): imported
      11,993 Kraken daily bars (ADA, BNB, DOGE, LINK, NEAR and SOL) and
      checked the 2022–2026 run on Kraken's bars (Sharpe 1.18 and 0.65 vs
      0.68 and 0.06 for BTC and cash; daily correlation 0.98 with
      Binance.US) and across 6 parameter settings and 3 fill delays (1h,
      4h, 12h); all keep the verdict, with 2025–2026 gains driven by ZEC
      on both venues (Nov 27 2026)
- [x] Load backtest bars from the database (`BarStore`) instead of building
      `ReplayDataSource` by hand
- [x] The aggressor side of trades: `market_trades.taker_side` for the trade
      history, and `Quote::last_taker_side` in the live quote stream (the
      Binance.US `m` flag), stored in `quotes`, and used by the conservative
      fill model
- [x] Pre-registered screens of three intraday rules on 1-minute
      Databento bars (docs/strategy-tests.md, Dec 8–9 2026), none built:
      the VWAP trend rule (Zarattini and Aziz) reproduces the paper's QQQ
      result before costs but loses 42% a year at 1 bps a side
      ([#65](https://github.com/trprice/kestrel/issues/65)); the noise area
      rule (Zarattini, Aziz and Barbon) passes on QQQ alone, and on five
      symbols it had not seen (DIA, XLK, SMH, GLD, TLT) only XLK passes
      (correlation 0.80 with QQQ's run) and the pool does not (+0.44 bps a
      day, t = 0.67); session VWAP band reversion fails

### Operations
- [x] Paper runs that survive a restart (`[paper] account`, #97): the account
      saved with each fill in one transaction, taken up again after any stop
      with the strategy's trade, its stop, the risk counters and the P&L;
      `noise_breakout`, `breakout`, `trend_ensemble` and `momentum_rotation`.
      Checked on live Kraken prices with `breakout`, killed and restarted
      (#100; Dec 29 2026)
- [x] Several strategies in one process (`[[strategies]]`): one data
      source, venue, risk gate and state store shared by labelled slots,
      each with its own symbols, orders, fills, saved state
      (`slot/<label>/` keys), log label, faults and recorded run;
      `[risk.<label>]` per-slot limits and counters; shared quote cash
      net of every slot's unfilled buys, with `allocation` for
      `trend_ensemble` and `momentum_rotation`; `run` and `backtest`
      without a strategy name, and a backtest section per slot; the
      account fill sync covers every `[general]` symbol (Dec 10 2026,
      [#19](https://github.com/trprice/kestrel/issues/19)).
- [x] Quote `seq` numbered at each flush under one advisory lock
      (`QuoteStore::Append`), continuing from the highest stored value, so
      two recorders of one symbol no longer interleave
      ([#20](https://github.com/trprice/kestrel/issues/20)).
- [x] Migrations 14 and 15 applied on `cpp-dev` and the older orders
      backfilled with `account --backfill-orders` (Dec 5 2026,
      [#16](https://github.com/trprice/kestrel/issues/16)).
- [x] `kestrel_app report [--post]`: a daily P&L report of the recorded runs
      (going, ended in the day, stale), posted to `[alerts]
      report_webhook_url` in parts that fit Discord's limit
      ([#14](https://github.com/trprice/kestrel/issues/14)).
- [x] `account_fills` synced during recorded live runs (every
      `[recording] account_sync_interval_ms`, an hour, and as the run ends;
      sync marks in `account_fill_syncs` and `runs.symbols`, migration 16),
      and `account --check-run RUN_ID` to compare a run's fills with the
      venue's (exit 0 clean, 1 disagreement, 3 not verifiable)
      ([#15](https://github.com/trprice/kestrel/issues/15)).
- [x] Stream reconnect counts (`Subscription::ReconnectCount`, deduplicated
      for shared streams) and a 5 s live clock-skew warning
      ([#18](https://github.com/trprice/kestrel/issues/18)).
- [x] Kestrel's order IDs recorded per run (`run_orders` and
      `account_fills.order_checked`, migration 14; `TradeStore::WriteOrders`,
      `RunRecorder::NoteOrder`, `SetRunId`, `ClientOrderIdPrefix`,
      `AccountFillStore::LoadWithRuns`, `kestrel_app account
      --backfill-orders`): recorded runs on Binance.US and Kraken tag client
      order IDs with `run_id` and a 4-character per-process random tag
      (`kst-<run_id>-<tag4>-<n>`, fitting Kraken's 18-character and
      Binance.US's 36-character limits cleanly across databases, with a
      once-only warning fallback to the random tag if exceeded, plus a
      `not_before` time guard on Binance.US post-timeout `origClientOrderId`
      lookups; recorded paper runs scope `order_id` to
      `PAPER-<run_id>-O000001`); every acknowledged strategy order, OCO leg,
      risk-gate market close and one-shot `order --confirm` (`run_id` NULL) is
      recorded in `run_orders` keyed by `(venue, symbol, order_id)`;
      `AccountFillStore` left-joins `run_orders` to populate missing
      `client_order_id`s and report Kestrel ownership and `run_id`; and
      `account --backfill-orders` idempotently looks up unchecked Binance.US
      `account_fills` orders via `GET /api/v3/order` (weight 4 each, verifying
      `runs.venue` and timestamp plausibility before linking `run_id` and
      marking `order_checked = TRUE` without polluting `client_order_id`)
- [x] Starting cost basis from `account_fills` for the P&L of live spot runs:
      at startup the runner syncs `account_fills` from the venue, and
      `ReconcileStartingPositions` replays it through `PnlTracker` (coins
      spent as another pair's quote included), zeroes historical realized
      P&L, and reconciles each base asset against `GetBalances()` (valuing
      transfers in or pre-sync holdings at the startup reference price,
      leaving unpriceable excess out of the basis, clamping withdrawals down
      to the wallet balance; warnings, or info for dust). Seeds `RunRecorder`
      only: the risk gate limits only what the strategy holds.
- [x] Store the account's own trade history: `account_fills`, synced
      incrementally by `kestrel_app account --store` (live mode).
- [x] Database rows that do not parse (a NULL or a bad number in a fill or
      snapshot row) are kParse errors, not exceptions or zero
      (`sql::ParseNumber`, `sql::ParseDecimal`).

### Engineering
- [x] Real-data `[[strategies]]` backtest checks passed across Binance.US,
      Kraken and Schwab ([#78](https://github.com/trprice/kestrel/issues/78),
      [#79](https://github.com/trprice/kestrel/issues/79),
      [#80](https://github.com/trprice/kestrel/issues/80),
      [#81](https://github.com/trprice/kestrel/issues/81),
      [#82](https://github.com/trprice/kestrel/issues/82),
      [#83](https://github.com/trprice/kestrel/issues/83),
      [#84](https://github.com/trprice/kestrel/issues/84)), fixing two bugs
      exposed by `#83`: buy fills already processed on the venue and sitting in
      `Runner`'s queue are no longer double-deducted from `GetBalances()`
      ([#86](https://github.com/trprice/kestrel/issues/86)), and `allocation`
      in `SpotBook` and `Breakout` shrinks on net losses rather than refilling
      from shared account cash
      ([#87](https://github.com/trprice/kestrel/issues/87)) (Dec 10 2026).
- [x] `Migrate()`'s failure paths tested (`MigrateTest`, in scratch schemas;
      `MigrationListTest`): a migration that ends its own transaction is
      reported unrecorded, applied migrations are matched by version and
      name, no reconnect while migrating, and the unlock is exception-safe
      ([#51](https://github.com/trprice/kestrel/issues/51)).
- [x] Paper shorting borrow fees (`short_borrow_bps`) and margin calls
      (`short_maintenance_margin`) in `PaperTradingVenue`
      ([#55](https://github.com/trprice/kestrel/issues/55)).
- [x] Paper shorts: a sell that would short a base asset already short on
      another symbol is refused
      ([#67](https://github.com/trprice/kestrel/issues/67)), a margin
      call's cover fill is delivered before its cancels
      ([#66](https://github.com/trprice/kestrel/issues/66)), and borrow
      across a closed-market gap accrues at the last mark before it
      ([#68](https://github.com/trprice/kestrel/issues/68)).
- [x] `SchwabDailyBarsTest` runs on a stepped clock (`daily_bar_park`) instead
      of real time ([#61](https://github.com/trprice/kestrel/issues/61)).
- [x] Third-asset fees (e.g. BNB) valued at market price in `PnlTracker`,
      `RiskGatedVenue` and `RunRecorder` (`<fee_asset>/<quote>` or inverse
      `<quote>/<fee_asset>`, with a cached 1m/1h bar lookup from `Runner` when
      outside the strategy's subscribed symbols; raises `util::Notice` once per
      `(symbol, fee_asset)` pair and omits when unpriced instead of counting
      1:1 as quote currency) (Nov 30 2026)
- [x] Paper venue: gapped buy-stops (`OrderType::kStop`) whose execution price
      plus fee exceeds the reserved plus free quote balance now fill as many
      whole lots as cash covers (when `>= min_order_size` and `>= min_notional`)
      and cancel the unfillable remainder (`"insufficient funds at fill time"`),
      rather than dropping the whole entry or cover; instant `TimeInForce::kFok`
      expiries are pushed to `StreamExecutions`; execution listeners are invoked
      outside `mListeners->mutex` (`ExecutionSubscription::Stop()` waits for
      in-flight callbacks on other threads via `done_cv`, re-entrant venue calls
      defer per thread, and cross-thread `Deliver()` serializes in FIFO order);
      and the repeated public-method prologue is factored into
      `PaperTradingVenue::Prologue` (Nov 30 2026)
- [x] `ApplySymbolRules` refuses `limit_price` on `OrderType::kStop`
      (`kInvalidArgument`, `"stop order is a stop-market and takes no limit
      price"`) instead of ignoring it (Nov 30 2026)
- [x] `KrakenQuoteStream` silence watchdog (`silence_timeout`, default 60 s,
      matching `SchwabStreamer`): closes and reconnects an open WebSocket that
      receives neither quotes nor heartbeats within the timeout (Nov 30 2026)
- [x] `MakeTimedHttpClient` (and `databento`) shares one process-wide
      `SharedHttpClient()` `CprHttpClient` connection pool (held via `weak_ptr`
      so curl handles close when the last owner drops its `shared_ptr` before
      static teardown) with per-request `HttpRequest::timeout` overrides and
      per-wrapper slow thresholds (Nov 30 2026)
- [x] `ConfigParser::Common()` reads and permission-checks `secrets.toml` once
      per `LoadConfiguration` / `*Configuration::Parse` instead of three times
      (`[database]`, `[alerts]`, provider), emitting at most one permission
      warning per load; `util::Base64Decode` enforces strict RFC 4648 length,
      alphabet, padding position and zero padding bits; `RunBacktest` extracts
      `BuildTimeline`; and `tests/time_test.cpp` covers `types/time.cpp`
      round-trips, leap years, pre-epoch floor toward `-infinity`, sub-ms
      truncation, UTC offsets, leap seconds and invalid dates (Nov 30 2026)
- [x] Database tests isolate venues, scopes and strategy names per GTest case
      (`CurrentTestPrefix`, `ScopeFixtureData`) and carry `RUN_SERIAL` under
      `ctest -j` (`docker/entrypoint.sh`, `KESTREL_JOBS=4` in CI) so unit and
      CLI tests run in parallel while TimescaleDB chunk operations never race;
      both `ctest` (`CTestCustom.cmake`) and `kestrel_tests`
      (`DatabaseSkipNoticeListener`) print a loud warning banner when
      `KESTREL_TEST_DBNAME` is unset; and `scripts/ci_clang_tidy.sh` runs
      `clang-tidy` locally and in `.github/workflows/ci.yml` on changed C++
      translation units (Nov 30 2026)
- [x] Sanitizer builds: `-DKESTREL_SANITIZE=address,undefined` and `=thread`;
      the whole suite passes under both
- [x] CI runs the suite under ASan/UBSan and TSan on every push (the
      `sanitizers` jobs, through `KESTREL_SANITIZE` in
      `docker/entrypoint.sh`). Their first run on the Nov 22 2026 tree found
      two test bugs, no product ones: a `trend_ensemble` test helper read an
      order after `OnFill` had moved the vector it was in, and the fake
      venue's `last_fills_since` was written from the runner's poll thread
      and the risk gate's at once
- [x] `CreateComponents` no longer starts the paper venue's quote stream as a
      side effect; the `Runner` feeds a `PaperTradingVenue` from its own quote
      stream, so `bars` and `account` open no WebSocket and a paper run opens
      one quote stream rather than two
- [x] `CprHttpClient` refuses 3xx redirects (`cpr::Redirect{false}`) rather
      than forwarding custom signed headers (`API-Key`, `API-Sign`,
      `X-MBX-APIKEY`) across redirects

### Documentation
- [x] A document for each strategy in `docs/strategies/` (how it works,
      what Kestrel does for it, its parameters, moved from
      `configuration.md`), with the strategy headers' descriptions moved
      into them; the code's comments keep to why it does what it does.
