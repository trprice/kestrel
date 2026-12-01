# Kestrel TODO

The strategy, risk and backtest code runs on Binance.US, in paper mode and
live, and on Kraken and Schwab in paper mode. Schwab's trading venue traded on
a real account on Nov 13 2026 (see Done), and Kraken's trading venue is
written, but `run` trades live on Kraken and Schwab only with `live_trading =
true` in `[kraken]` or `[schwab]` (see In progress; `NoLiveVenue` in
`factory.cpp`).

Order of this file: Priorities, In progress, Projects (each by priority), then
the reference sections, Known limitations and Done.

## Priorities

From the Nov 20 2026 reviews of this list (GLM-5.3, then Gemini, checked
against the code by Claude), renumbered on Nov 22 once the first three and half
of the sixth were done, on Nov 30 once the alerts heartbeat was done, and on
Dec 1 once the venue-answer checks, the small engineering items and the run
order IDs were done (see Done). Each step's details are in its item under
Projects; the live checks are under In progress.

1. Stopping a run cancels an OCO's protection (Risk), found Dec 1 2026.
   Before any live run with `resting_target`.
2. The real-account checks for Kraken and Schwab, then `live_trading` on by
   default (In progress), when live trading there is planned.
3. Binance.US pushed executions: its user-data stream (Venues), on a
   WebSocket host shared by its bar, quote and user-data streams, built
   first.
4. Schwab pushed executions: `ACCT_ACTIVITY` (Venues).
5. Kraken pushed executions: the v2 `executions` channel (In progress).
6. The `Migrate()` failure tests (Engineering), then quote retention by venue
   (Operations).
7. Continuous crypto recording (Operations), once retention is in.
8. Research: backtest-against-live checks, `backtest --sweep`, the pair
   scanner (Backtesting and research).

Not now: new strategies, the indicator backlog, MSVC, paper shorting fees.

## In progress

### Schwab data source

Market data, authorization and the trading venue are written; how they work,
and what the live API showed beyond Schwab's documents, is in
[docs/venues/schwab.md](docs/venues/schwab.md).

#### Next steps
- [ ] When it happens, note Schwab's error body for an expired or revoked
      refresh token, a login refused for a revoked token, and a
      `STOP_STREAMING` (code 30): none has been seen live. The handling is
      defensive (see Done); renewals work, and do not rotate the refresh
      token, so the 7 days still run from `authorize`.
- [ ] Finish checking the trading venue on a real account (what the Nov 13
      check covered is under Done), then default `[schwab] live_trading` on.
      Checked on the cash account on Nov 30 and Dec 1 2026:
      - [x] a resting limit (1 F at 6.00) and a stop (1 F buy-stop at
        25.00), each placed, read back as open and cancelled by ID;
      - [x] `cancel --all` with only F configured cancelled the F limit
        and left a T limit open;
      - [x] an ETF bought and sold at market (1 SCHB at 28.476 and 28.475,
        fee 0, fill IDs of the usual form);
      - [x] an OCO placed by `breakout` with `resting_target` on 1 F: the
        limit (12.27) and stop (12.16) legs rested together, and cancelling
        one leg took down both.
      Still to check:
      - an OCO leg filling and Schwab cancelling the other (fix the
        stop-time cancel under Risk first, or leave the run up until a leg
        fills);
      - a margin account's balance fields, if one is to be traded.

### Kraken trading venue

`KrakenTradingVenue` is written and unit-tested (`AddOrder`, `validate=true`
for `order --test`, `CancelOrder`, symbol-scoped `CancelAll`, `OpenOrders`,
`QueryOrders`, `TradesHistory` and `BalanceEx`, with unknown-outcome lookup by
`cl_ord_id`). Live `run` stays off until `[kraken] live_trading = true`.

#### Next steps
- [x] `account` on a real Kraken account (Nov 16 2026): the signed calls were
      accepted, and `BalanceEx`, `OpenOrders`, `TradesHistory` with
      `with_cursor=true` and `TradeVolume` with `pair` in the `BTC/USD` form
      all answered. The account was empty (no balances, no orders, no fills in
      30 days), so no balance, order or fill rows were parsed.
- [ ] The rest of the real-account check, then default `[kraken]
      live_trading` on. Blocked on Nov 30 2026: Kraken answered every signed
      call from the test machine with `EAPI:Invalid key`, so a new key (query
      funds, orders and trades; create, modify and cancel orders) goes in its
      `secrets.toml` first, with the account funded for a small fill:
      - `order --test` including `pair = "BTC/USD"` and `timeinforce =
        "FOK"`;
      - a small resting limit placed and cancelled;
      - a stop and a sell through `order --test` (both carry
        `oflags=fciq`);
      - a crossing `post_only` limit;
      - a fill read back through `TradesHistory`;
      - `BalanceEx` with balances (and Kraken Rewards `.F` ones if used);
      - what a real cancel returns, for the `pending: true` item below.
- [ ] `CancelOrder` answers `kCancelled` when Kraken replies `pending: true`
      (kraken_trading_venue.cpp, `CancelOrder`), though the order may still
      be open and fill; the runner, the risk gate and `market_maker` then
      treat it as gone. Confirm with `GetOrder` (or answer that it is not
      settled yet) before live trading.
- [ ] The unknown-outcome lookup reads only the first page of
      `ClosedOrders`, so it misses an order only past 50 closed in its
      5-minute window: page with `ofs` if a strategy ever closes that many.
- [ ] Kraken WebSocket v2 `executions` channel behind
      `KrakenTradingVenue::StreamExecutions`, so fills and order changes are
      pushed instead of polled every 15 s.
- [ ] Batch cancels in `KrakenTradingVenue::CancelAll` via `CancelOrderBatch`
      (up to 50 IDs per call) if strategies with many open orders run on Kraken.

## Projects

Sections in priority order: safety first, then what is in use.

### Risk
- [ ] **Stopping a run cancels an OCO's protection.** Found live on Schwab on
      Dec 1 2026: `breakout` with `resting_target` held 1 F under an OCO
      (sell limit 12.27, sell stop 12.16). On SIGTERM, `EntriesToCancel`
      (runner.cpp) kept the stop, which used up the 1 share held, then
      judged the 1-share limit leg a sell beyond the position (an "entry")
      and cancelled it. Schwab then cancelled the whole OCO, stop included,
      leaving the share unprotected (sold by hand). Any venue with OCOs is
      affected (Binance.US runs live by default). `OrderStatus` does not say
      which orders are legs of one OCO, so the fix needs that link (Schwab's
      `childOrderStrategies`, Binance.US's `orderListId`, the paper venue's
      pair) and `EntriesToCancel` counting a pair's quantity once. Add a test
      with a held position under an OCO.
- [ ] FIFO and specific-lot P&L options in `PnlTracker`, for venues and tax
      reports that use them

### Venues
- [ ] Schwab pushed executions: `ACCT_ACTIVITY` behind
      `SchwabTradingVenue::StreamExecutions`, on `SchwabStreamer`'s one
      connection. Until then fills and order changes are polled, every 5 s.
- [ ] Order-side latency: order acknowledgement, cancel acknowledgement, time
      until a fill shows in `GetFills`, and the venue's clock against ours,
      stored beside `venue_latency`.
- [ ] Binance.US: a WebSocket host for its streams, built first for the
      user-data stream below. The bar and quote streams
      (`binanceus_bar_stream.cpp`, `binanceus_quote_stream.cpp`) each own an
      `ix::WebSocket` with the same combined-stream URL, ping, reconnect
      backoff, message switch and `{"stream", "data"}` unwrapping; the
      user-data stream would be a third copy. One class would own the socket,
      route messages by stream name, call callbacks through
      `data::CallGuarded`, and count reconnects for health checks. Share the
      code, not necessarily the connection: one socket for everything means
      one drop takes down bars and quotes together, and the user-data URL
      changes with each new listen key. Within Binance.US only: Kraken's v2
      channels and Schwab's one streamer connection share little with it.
- [ ] Binance.US user-data stream behind `StreamExecutions`: listen key from
      the API key (no new credentials), keepalive about every 30 minutes,
      `executionReport` to fills and order states, a REST catch-up after a
      reconnect, and the event time against ours for the fill-visibility
      latency. Check the current Binance.US docs first: Binance.com has been
      moving from listen keys to a WebSocket API subscription.
      - Why: until it lands the venue is polled, and polling `GetFills`
        (weight 20 with a symbol, since Jul 30 2026) and `GetOpenOrders`
        (weight 3) every second uses about 1,380 of the 2400 weight per
        minute the client keeps to, per symbol, so a live run on two or
        more symbols needs a longer `fill_poll_interval`.
- [ ] A stop-limit order type, if a venue needs one.
- [ ] `RateLimiter::Penalize` with a hold, to honour `Retry-After`.

### Operations
- [ ] **A live Schwab run and the quote recorder cannot stream at once.**
      Schwab allows one streamer connection per user, so any `stream` or
      `run` on Schwab during the session takes it from the recorder, which
      stops for the day (`takeover_reconnect_ms` = 0); on Dec 1 2026 a
      `stream` price check cost it 19:17-20:33 UTC. Decide how they share:
      quotes over REST for one-off checks, the recorder paused around live
      runs, or a run that records its own quotes with `--store`. Also,
      `record.sh` pipes the log through `sed`, which buffers it, so the
      takeover error reached Discord but not the log file until exit: use
      `sed -u`.
- [ ] Record crypto quotes continuously: `stream --store` under systemd (a
      loop that restarts it) on the server, for several pairs. Crypto
      recordings so far were runs of a few days started by hand; Schwab's
      equity quotes and bars are recorded every weekday session by cron
      (`~/.local/share/kestrel-recorder`). Do the retention item below first.
- [ ] **Quote retention by venue.** Compression is on (see Done and
      docs/database.md#compression): on Nov 20 2026 the compressed `quotes`
      chunks held 1,836 MB in 71 MB (about 26x), the whole table was 714 MB
      (mostly the uncompressed recent days), and the disk had 59 GB free. So
      dropping old quotes is not urgent until 24/7 crypto recording starts.
      Before adding any:
      - Do not use `drop_chunks` or `add_retention_policy` on `quotes` or
        `market_trades`: they drop whole time ranges across every venue, and
        would delete paid Databento imports (stored in `quotes`) while
        `databento_imports` still lists them as imported. Delete by venue
        (and age) instead, or drop only chunks holding no `databento` rows.
      - Test `Migrate()`'s failure paths first (Engineering), since a
        migration that deletes data should not prove itself on the real
        database.
      - Make the ages configurable or documented; decide whether 90 days of
        recorded crypto quotes is enough.
      - `bars`, `runs`, `fills`, `pnl_snapshots`: keep forever (small).
        `venue_latency`: keep 1 year, then review (about 1 MB a day live).
- [ ] A daily P&L report on Discord: `kestrel_app report [--post]`, run once
      a day by a timer on the server, reading the database rather than the
      processes (so a dead process cannot leave a gap, and ten runs give one
      message, not ten). One line per run still going (`runs.ended_at` is
      NULL, which a crashed run also leaves, so a run with no
      `pnl_snapshots` row in the last hour is listed as stale instead):
      strategy and pair, P&L for the day and since the start (realized and
      unrealized, from `pnl_totals`), the day's fills, the position, and for
      a paper run the same pair held over the same days. Posts to its own
      webhook (`report_webhook_url` in the secrets file's `[alerts]`), so
      reports do not bury the error alerts; without `--post` it prints.
      P&L passes `RedactAlert` as alerts do, and equity stays masked: the
      report shows P&L, not the account's size. Needs `[recording]` on the
      runs. Not Healthchecks.io, which only tracks liveness.
- [ ] Sync `account_fills` now and then during a live run (it is synced at the
      start of a recorded live spot run), and compare a run's `fills` against
      it afterwards to catch fills the runner missed.
- [ ] Roll out migration 14 on `cpp-dev` once its build is updated: run
      `kestrel_app -c config/kestrel.toml init-db` (or let the next binary
      start apply it; creates `run_orders` and adds metadata-only
      `account_fills.order_checked` with zero locks on `bars`, `quotes` or
      `market_trades`), restart running `kestrel_app run` processes on the new
      build, and run `kestrel_app -c config/kestrel.toml account
      --backfill-orders` (with live `binanceus` credentials, e.g. `live.toml`)
      once to look up and record the ~197 older Binance.US orders stored in
      `account_fills` (weight 4 each, about 800 weight total; idempotent).
- [ ] Persist orders' final state and strategy decisions to the database (fills
      and P&L snapshots are recorded with `[recording]`, and each placed
      order's IDs in `run_orders`; see `RunRecorder`). Store Kestrel's own
      orders with their final state, not the venue's whole order history: a
      market maker cancels most of what it places (about 125k orders a day at
      the paper run's pace), which would outgrow `quotes`.
- [ ] Health checks: stream reconnect counts and a clock-skew warning
      (stale feeds are already logged; see Done)
- [ ] Run several strategies in one process, sharing data subscriptions
- [ ] Quote `seq` is numbered per process: two recorders of one symbol
      interleave. Check the stored maximum at each flush, or number in SQL.
- [ ] **GitHub release workflow** (`.github/workflows/release.yml` on `v*`
      tags), so Kestrel can be run without compiling C++:
      - run the test suite and build the stripped Ubuntu 26.04 Release
        `kestrel_app` (as `ci.yml` already does for short-lived workflow
        artifacts);
      - publish a versioned tarball plus `SHA256SUMS` to GitHub Releases;
      - bundle everything a person or AI agent needs to configure, verify
        and run Kestrel without cloning the source tree: `kestrel_app`,
        `README.md`, `docs/` (configuration, venues, strategies, database,
        running, strategy-tests), `config/*.example.toml` (including
        `secrets.example.toml`), `scripts/setup_database.sh` and the
        run-container files;
      - with a short operator/agent setup guide: directory layout,
        environment variables, one-shot against long-running commands
        (`init-db`, `authorize`, `bars --store`, `databento`, `backtest`,
        `run`), and live-trading prerequisites (`[risk]`, `live_trading =
        true`).
- [ ] **Run-environment `Dockerfile`**, after the release workflow. The
      current `Dockerfile` is a testbed: `kestrel-entrypoint` compiles
      `/src` from scratch on each `docker run`, runs `ctest` against
      `kestrel_test` and exits; mounting a persistent volume over
      PostgreSQL's data directory hides the cluster created at build time;
      and Ubuntu's `postgresql-18-timescaledb` lacks compression. A second
      one (e.g. `docker/Dockerfile.run` and entrypoint, plus an optional
      `docker-compose.yml`) would:
      - start from Ubuntu 26.04, matching the release binary's
        shared-library ABI in `docs/running.md`;
      - install only the runtime packages (`ca-certificates`, `tzdata`,
        `curl`, `libcpr1`, `libpq5`, `libspdlog1.15`, `libfmt10`,
        `libtomlplusplus3t64`, `libssl3t64`, `zlib1g`) plus PostgreSQL 18 and
        TimescaleDB (Timescale's community package with compression once
        published for 26.04, Ubuntu's Apache build until then);
      - fetch and SHA-256-verify the GitHub release archive into
        `/opt/kestrel` (`ARG KESTREL_VERSION`);
      - on first start with an empty data volume, initialize the PostgreSQL
        cluster with `shared_preload_libraries = 'timescaledb'`, start it,
        and run `setup_database.sh` and `kestrel_app init-db` for the
        `kestrel` role and database (unless pointed at an external
        `[database] host`);
      - run `kestrel_app` as a non-root user against a mounted `/config`
        (writable for Schwab's renewed `tokens.json`), and forward
        `SIGINT`/`SIGTERM` so it cancels resting orders and flushes
        `RunRecorder` before PostgreSQL stops.

### Backtesting and research
- [ ] Review the paper runs (docs/strategy-tests.md, "Paper runs") once each
      has a few weeks of trades: `trend_ensemble` runs 59 and 60 against
      BTC and cash at the backtests' volatility (about 15% BTC) and each
      other; the 10-day breakout runs 62–68 per
      pair against holding it and as one account, and each fill against a
      backtest over the same days (fills, prices and the trades taken);
      the 20/10 Turtle, run 61, once it has entered. Pass
      `--keep-flagged-bars` when checking wick- or bar-sensitive runs
      (runs 61–68) against `backtest`, since `run` reads venue bars
      directly without `bar_flags`.
- [ ] Schwab `pricehistory` refuses a start before a symbol's listing
      (HTTP 400, "StartDate must be miliseconds from epoch"), so `bars`
      with a large count fails for a younger symbol instead of returning
      its bars from the listing. Clip the start, or retry from a later
      one.
- [ ] Bad prints (docs/strategy-tests.md, "Bad prints in the stored
      bars" and the Nov 27 Kraken import check). Stored `bars` stay as the
      venue sent them and `bar_flags` (migrations 12–13),
      `scripts/bar_flags.sql` and `scripts/scan_bad_bars.sh` mark 121
      ranges from the Nov 30 2026 scan (47 `bad`, 66 `wick`, 8 `missing`):
      by default `backtest` drops `bad` bars, cuts `wick` highs and lows to
      `[min(open, close), max(open, close)]` (keeping valid closes for
      close-only strategies) and logs `missing` gaps, while
      `--keep-flagged-bars` replays raw bars (docs/database.md, "Bad
      bars"). Still to do:
      - Apply migrations 12–13 (`init-db`) and load `scripts/bar_flags.sql`
        (`psql -X -v ON_ERROR_STOP=1 ... -f scripts/bar_flags.sql`) into
        cpp-dev's database once its build is updated; neither locks `bars`,
        `quotes` or `runs`, so running paper processes can stay up.
      - Check bars at import (`bars --store`, the Kraken archive, Schwab
        history) by `scripts/scan_bad_bars.sh`'s rules, flagging what
        fails, so new bad prints do not wait for a scan.
      - Rerun the Binance.US breakout with `bar_flags` active: a fake high
        blocks entries for ten days, which dropping the trade after the
        fact did not undo.
      - Refetch the gaps the flags record as missing (XLE Jan 2–3 and May
        1–12 2008, XLF Aug 22 2008, SPYM 2015) and the Schwab bars flagged
        for their shape, and clear the flags that a refetch fixes.
- [ ] Check the backtest against more live runs. Only run 12 (Oct 29,
      30 min) has stored quotes for its window (see Known limitations under
      Backtesting for the result); runs 7 to 11 have only public trades, which
      `--quotes-from-trades` replays without sizes. Keep `stream --store`
      running during live runs, and compare each against its replay.
- [ ] Parameter sweeps and walk-forward testing: `backtest --sweep
      half_spread_bps=2,3,4,6` replaying the loaded quotes once per value and
      printing one table (summary and markouts), then tuning on one day and
      testing on the next. The sweeps so far were shell loops.
- [ ] A random-entry baseline: `backtest` runs N copies of the strategy
      whose entries are random (same exits, filters, side and number of
      trades) and reports where the real result falls among them (its
      percentile, and the random runs' median and spread). It tests whether
      the entry adds anything beyond the exits, the filter and the market's
      drift, for any strategy, where the comparisons so far were built by
      hand (exposure-matched holding in the Turtle screen). From a Nov 2026
      video that ran 36 TradingView indicators against 60 coin-flip traders
      each: with a 200 EMA filter on daily bars the coin flips alone made a
      profit factor of about 1.3
- [ ] A pair scanner: rank a venue's pairs by the market spread against the
      one-minute volatility, trade rate, maker fee and tick size against the
      price. Market making pays where the spread is wide for how fast the
      price moves (ZEC/USDT: about 1.5 bps of half-spread against 11 bps a
      minute), so the pair matters more than tuning.
- [ ] Benchmark comparison against buy-and-hold: the backtest summary's "vs
      hold" covers holding the starting balances; comparing against other
      benchmarks (an index, a basket) is not done

- [ ] The backtest summary keeps every mark of the run; only the markout
      horizons' tail is needed.

### Strategies
- [ ] Agent access (out of scope so far). What it should look
      like isn't defined yet; decide that before building it.
- [ ] Volatility squeeze breakout: Bollinger bands inside Keltner channels,
      entered as they widen (needs `Keltner`)
- [ ] Pairs trading: the z-score of two symbols' spread (long-only on spot)
- [ ] `momentum_rotation` ranked and sized by volatility (`Atr` / close).
      Screened in Nov 2026 (docs/strategy-tests.md): neither helped; low
      priority
- [ ] Grid trading and dollar-cost averaging
- [ ] Session VWAP reversion (needs `SessionVwap`)
- [ ] `mean_reversion`: keep the position across a restart, and a resting
      stop order instead of the check at the close
- [ ] Position sizing helpers: volatility-targeted, for the strategies that
      do not size from equity yet
- [ ] `breakout`: a chandelier trailing stop (`trail_atr`): on each close,
      raise the stop to the highest close of the last `trail_bars` bars less
      `trail_atr` ATRs (Chandelier Exit's defaults: 22 bars, 3 ATR), instead
      of the lowest low. Low priority: test it on BTC daily against the
      20/10 Turtle's `trail_bars = 10` (run 48's settings) before keeping
      it. The same video found Chandelier Exit's edge was in its exit (its
      entries moved one ATR the right way first 52% of the time)
- [ ] Indicators: `Keltner`, `Adx`, `Supertrend` and `SessionVwap` in
      `patterns.hpp`
- [ ] `ma_crossover` trades only on the bar of a cross. A cross that comes
      while an order is working (`Busy()`), or an order the venue refuses,
      is not tried again until the averages cross back and over again: a
      missed buy can sit flat through a whole up-trend, and a missed sell
      stay long through a down-trend. The rule it follows (Brock,
      Lakonishok and LeBaron 1992; docs/strategies/ma-crossover.md) holds
      the position while the fast average is above the slow: buy whenever
      flat with fast above slow, sell whenever long with fast below. Low
      priority: it is the worked example, not a strategy to trade
- [ ] `breakout`, intraday on a market that closes: a target due on the
      bar that closes with the market (the 15:30 bar, at 16:00) is not
      remembered, as orders are refused while closed (`LongBar` keeps
      `mExitDue` only for daily bars). The next session's first bar checks
      again, so if it closes under the target the exit never happens and
      the trade rides on its stop. Keep the due exit intraday too and sell
      at the open (`OnSessionOpen`), as daily bars do
- [ ] `breakout` with `flatten_at_close`: the closing hook flattens only
      a long. A market entry still out at the hook (`kEntering`, after a
      `confirm = "closes"` signal) that fills after it, or an exit that
      closes unfilled after it, leaves the position held overnight
- [ ] `breakout`: if a market `Exit` fails without an answer
      (`MayHaveTakenEffect`), actually filled on the venue, and its fill has
      not yet arrived in `GetFills` by the next bar, `GetOpenOrders` is empty
      and `Exit` sends a second market sell (refused for balance on spot, a
      short on margin): check the holding before resending after an
      unanswered exit. `Breakout::StillHeld` reads it for putting the stop
      back, but answers false both when sold and when it cannot tell, so
      the retry needs a three-way answer (held, sold, unknown) and should
      send on unknown
- [ ] `momentum_rotation` on stock daily bars: the lookback finds its bar
      by time (`lookback_bars` periods of 24 hours back), and stock bars
      skip weekends and holidays. A lookback not a multiple of 7 can land on
      a weekend, and a holiday on the lookback day leaves every symbol
      unranked, so that rebalance is skipped. Count the lookback in bars on
      markets that close (24/7 crypto can keep time, which stops a gap
      lengthening it)
- [ ] `mean_reversion`: the RSI exit at `overbought` cannot be turned off
      (it must be under 100), so Connors's RSI(2), which exits only at the
      5-day average, can only be approximated (`overbought = 90` or 99).
      Allow 0 (or 100) for no RSI exit
- [ ] `market_maker`: an exit the venue answers `kNotFound` for, still not
      settled after 30 minutes (`kSettleExitAfter`), is settled against
      `mInventory` alone, taking the other fills outstanding as not filled.
      A lost quote fill on the exit's side then reads as the exit's: if only
      the quote filled, its balance move is booked under the exit's ID, and
      if the quote's own fill arrives after all it counts a second time, so
      the inventory ends below the venue's by that fill (and may read as a
      short to exit). It needs a lost exit and a lost same-side quote fill
      at once, both unknown to the venue for 30 minutes; the log reports
      it. A fix would reconcile against the venue's fills (`GetFills`) for
      the window rather than the balance, or hold the quote fill's ID as
      settled too
- [ ] `market_maker`: `ReconcileUnconfirmed` asks the venue about one
      unconfirmed fill a quote, in key order, so on a book quoting less than
      once a minute per outstanding fill the later ones wait (the active
      exit has its own lookup)

#### Market maker
Every item here is done (Nov 2026; see Done). The Nov 2026 replays found
none of them an edge on ZEC/USDT: every setting lost to holding over the
four recorded days. Check a change's markouts, not only "vs hold".

### Engineering
From the Nov 2026 project review:
- [ ] Stream callbacks: every dispatch site calls `data::CallGuarded`, but
      nothing makes a new stream do so. The Binance.US WebSocket host
      (Venues) can call it for its streams, or `QuoteCallback` /
      `BarCallback` / `ExecutionCallback` could become a type whose call
      cannot throw.
- [ ] Tests: `Migrate()`'s failure paths, before quote retention
      (Operations) deletes anything.

Other engineering:
- [ ] Exercise the cpr FetchContent fallback in `cmake/KestrelDependencies.cmake`
      (build on a machine with no system cpr or libcurl). It is written but has
      only ever used the system cpr.
- [ ] Sanitize the Docker image's build as well, and run TSan against a long
      paper run (`kestrel_app run`), which the unit tests do not cover
- [ ] Integration tests against venue sandboxes or recorded responses
- [ ] Paper shorting: a borrow fee, and a margin call (or a forced cover)
      when a short rises past its collateral; neither is modelled.
- [ ] MSVC: `Decimal` uses `__int128`, which MSVC lacks; it needs a small
      wide-integer fallback (the TODO in `src/types/decimal.cpp`).

## Known limitations

Things that work but have edges a user could trip over. Each is also noted in
the header of the code concerned.

### Strategy runner (`strategy/runner.hpp`)
- Quotes are conflated per symbol, and queued bars are capped at
  `RunnerOptions::max_queued_bars` (1000; none in backtests): a bar arriving
  past it is dropped, logged, and recovered by the gap backfill, but the
  newest one dropped in a quiet market is not seen until the next bar.
- Fills and order changes are pushed only by venues that implement
  `StreamExecutions` (today only the paper venue). Others are polled, so
  `OnFill` can lag the fill by up to `fill_poll_interval` (default 1 s; 5 s
  on Schwab live).
- With pushes, the backstop poll looks back `Runner::kSeenFillHorizon`
  (10 minutes) behind the newest fill, and a pushed fill older than that is
  dropped as stale. The paper venue pushes at once unless `[paper]
  report_latency_ms` is set.
- The fill poll starts from the time `Begin()` ran and assumes the venue's fill
  times and the runner's clock roughly agree. A fill stamped earlier than the
  start (clock skew) is missed.
- Calendar timeframes (`1M`) get no gap backfill, and warmup sizing for them
  uses a 31-day estimate.
- One `Runner` drives one strategy; running several means one runner (and one
  set of data subscriptions) each.
- Without pushes, `OnOrderUpdate` is found by polling (`GetOpenOrders`, plus
  `GetOrder` for an order that left the list) at `fill_poll_interval`, so a
  quick state change can be seen late or have intermediate states skipped. An order that vanishes
  with `kNotFound` is dropped without an update. A strategy that needs to know
  about an order must have placed it through the runner's venue.
- `Stop()` is not async-signal-safe (it takes a mutex). `kestrel_app run`
  calls it from a watch thread that collects SIGINT/SIGTERM with
  `sigtimedwait`; any other driver must do the same.

### Risk gate (`trading/risk_gate.hpp`)
- Optional in `RunnerOptions`. `run` refuses live mode without `[risk]`
  (`ValidateForRun`); a driver that builds its own `Runner` is not checked.
- Daily loss and drawdown are summed across symbols, so they must share a
  quote asset.
- `max_drawdown`, `max_drawdown_close` and `max_loss_per_position` are
  measured at each order and at each reference price, at most once a second
  (every 10 s live: `kLiveRiskWatchInterval`, as each measurement reads the
  venue's fills) and not while an order is being placed: a peak or trough
  shorter than that can be missed. Only the last two close positions; the
  other loss limits block entries.
- The Runner streams quotes for the gate and the recorder when the strategy
  takes only bars; those quotes get no stale-feed warning and no
  `max_quote_age` check. A backtest of a bar strategy still feeds the gate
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
- `max_consecutive_losses` counts losing sell fills, so a sell that fills in
  several pieces counts each losing piece.
- Daily loss counts only fills at or after the baseline call, relying on the
  venue's and the gate's clocks roughly agreeing. A fill landing between the
  positions snapshot and the baseline time is missed.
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
  its loss count started if that is more. On a venue that reports no
  positions (Binance.US and Kraken spot), the gate limits only what the
  strategy holds, by choice: holdings from before the run are invisible to it,
  so `max_position_notional`, `max_loss_per_position` and the drawdown limits
  do not count them, a starting holding is never closed at market by the
  gate, and a halted gate will not let them be sold. (The recorder, not the
  gate, gives them a cost basis from `account_fills`.) If the fills cannot be
  read, an exit is checked against the venue's position alone, and an entry
  is refused.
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
  (within 20 minutes) is skipped. One order is checked per quote, so a slow
  venue holds up quoting for one call at a time. A venue that cannot answer
  `GetOrder` books nothing (logged once), and the side keeps the room held.
  Only the market maker does this; the cleaner fix may still be in the
  runner (report the fills it drops).
- Backtest ordering: a quote is matched against resting orders first, and
  without `[paper] report_latency_ms` the paper venue pushes the fill and the
  order's state at once, so the strategy hears of the fill before it sees the
  quote that caused it. Set the latencies (see Backtesting below) for
  anything meant to predict a live run.

### Backtesting (`backtest/backtest.hpp`)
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
  fill the venue reports after the final poll at shutdown is missed. Orders,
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
  longer history. Coins received as the quote of another pair (BTC from
  selling ZEC/BTC) have no cost in the run's quote currency and are valued
  like a transfer in, as are coins bought on any pair not in `[general]
  symbols` (even ZEC/USD beside a ZEC/USDT run, so their real USD cost is
  lost): list such pairs in `[general] symbols` to keep their cost. In paper mode a starting balance in
  `[paper] initial_balances` has no position, so selling it realizes nothing.
- Snapshot values in the market maker's own protection P&L and the recorder
  are computed separately and can differ (the strategy's covers only the
  position beyond its starting balance).
- `backtest` records nothing.

### Venues and data
- Schwab's limitations are in
  [docs/venues/schwab.md](docs/venues/schwab.md#known-limitations).
- The Kraken trading venue (live `run` is off until `[kraken] live_trading =
  true`):
  - Polling: fills every 15 s and the risk gate's loss watch every 30 s, to
    stay inside the Starter tier's counter decay of 0.33/s (`TradesHistory`
    costs 2).
  - Fill reads page by cursor (`with_cursor=true`). If a later page fails or
    the cursor stalls, the whole read fails, since callers move their fill
    cursor to the newest fill returned and a partial read would skip the
    older pages.
  - A crossing post-only order shows as rejected only at the next poll, up to
    15 s later, so `market_maker` is not practical live until executions are
    pushed.
  - Fees: `TradesHistory` reports `fee` in the quote asset. Kestrel's orders
    set `fciq`, so it is paid in the quote asset too; a sell placed elsewhere
    pays in the base asset by default.
  - Private calls take one lock per venue instance to keep nonces in order,
    so `account` or `order` during `run` needs a separate API key or a
    non-zero nonce window on Kraken.
  - As on Binance.US, a placement that times out and is not found by the two
    `cl_ord_id` lookups may still appear on the account, untracked, until the
    next `run` cancels it at startup or a manual `cancel`.
  - `PlaceOco` is not implemented: Kraken's conditional close attaches one
    order to an entry, not an OCO pair on a held spot position.
  - `GetPositions` is empty on spot, and `BalanceEx` keeps reward and staking
    suffixes (`.F`, `.S`, `.B`, `.M`) apart from the base asset.
- The Binance.US venue runs live under `run`, polled for fills (no user-data
  stream yet). Its `GetPositions` returns nothing; a recorded live `run`
  works out starting holdings and their cost basis for its P&L from
  `account_fills` and `GetBalances()`, but the risk gate counts only what
  fills during the run (see Risk gate above).
- A Binance.US placement that times out and cannot be found afterwards is
  reported as an error, but the order may still appear later; it would then
  rest on the account untracked by the runner until the next `run` cancels
  it at startup, or a manual `cancel`.
- Binance.US's test endpoint does not check the balance (a test sell of ZEC
  the account does not hold is accepted), so `order --test` proves the
  request, not that it can be paid for.
- The latency rollups cover HTTP round trips only, and a window that fails to
  write is dropped, not retried.
- `PaperTradingVenue` has no leverage, and its shorts (`allow_short`) pay no
  borrow fee and are never called.
- `run` refuses live mode on Kraken and Schwab unless `live_trading = true` is
  set in `[kraken]` or `[schwab]` (`ValidateForRun` / `NoLiveVenue` in
  `factory.cpp`).
- Stream liveness: every WebSocket pings every 20 s, and IXWebSocket closes
  and reconnects one whose pong has not come back by the next ping; Kraken's
  quote stream and Schwab's streamer also reconnect after 60 s without a
  message. `run` logs a symbol's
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
      cancel_entries_on_stop`, `EntriesToCancel`).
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
      Fills are polled; the user-data stream is under Venues in Projects.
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
      the account; `[schwab] live_trading` (default off) lets `run` trade.
- [x] Schwab trading venue checked live (Nov 13 2026, a cash account):
      `order --test` (previewOrder) accepted limit, stop and ETF orders and
      returned Schwab's reason for one larger than the cash; 1 F bought and
      sold at market, and `account` showed fill IDs of the form
      `<orderId>:<activityId>:<leg>`, a fee of 0, and the right average
      price and cash balance; and a 15-minute live
      `ma_crossover` run placed 3 orders with no errors, at about 13
      requests a minute and a median 372 ms per `/orders` poll. The account
      hash stayed out of the logs.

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
- [x] Bar-only backtests walk each bar of the finest series for the paper
      venue (open, nearer extreme, other extreme, close, and every resting
      order's price on the way), so a stop or limit inside a bar fills at its
      own price, a gap through it at the open, and a protective stop placed
      on a fill can trade later in the same bar. Before, the venue saw only
      each close: a stop filled only on a close beyond it, at that close.

### Schwab data, polish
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

### Operations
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
