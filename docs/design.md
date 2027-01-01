# Design

Kestrel is a library plus a thin command-line app. Everything the strategy
code touches is an interface, so the same `Runner` and strategy run against a
live feed, a recorded one (backtest), or a paper or live venue. Market data and
order execution are separate interfaces (`data::DataSource`,
`trading::TradingVenue`); only the execution side changes between paper and
live trading, and a factory picks the right one from the config.

## How information flows

```
  Provider: Kraken, Binance.US, Schwab (REST + WebSocket)
        |
        v
  DataSource  ----------------------------->  --store: BarStore, QuoteWriter
  GetBars, GetSymbolInfo,                              |
  StreamQuotes, StreamBars                             v
        |                                      PostgreSQL / TimescaleDB
        | bars, quotes (WebSocket thread, enqueue only)  ^
        v                                                |
  Runner: event queue, warmup, gap backfill              |
        |                                                |
        | one event at a time (Run() thread)             |
        v                                                |
  Strategy: OnBar / OnQuote / OnFill / OnOrderUpdate     |
        |                       ^                        |
        | PlaceOrder,           | fills and order        |
        | CancelOrder           | changes, pushed/polled |
        v                       |                        |
  OrderTracker  (tracks active, filled & owned orders)   |
        |                       |                        |
        v                       |                        |
  RiskGatedVenue  (optional: limits, kill switch)        |
        |                       |                        |
        v                       |                        |
  TradingVenue: PaperTradingVenue or a live venue         |
        ^                                                |
        | quotes (paper only: matches resting orders)    |
        +---- DataSource                                 |
                                                         |
  Runner --> RunRecorder (fills + marks) --> PnlTracker  |
                  |                                      |
                  v                                      |
              TradeLog = TradeStore ---------------------+
              (runs, fills, pnl_snapshots, venue_latency, order_latency)
```

In words:

1. The **data source** turns a provider's REST and WebSocket APIs into bars,
   quotes and symbol info, with no provider types leaking out.
2. The **runner** subscribes to what the strategy's `Needs()` asks for, loads
   warmup bars, and queues the callbacks from the WebSocket thread. A single
   thread takes events off the queue and calls the strategy's hooks, and
   `OnTimer` every `timer_interval` when the strategy asks for one.
3. The **strategy** places orders through `Context::Venue()`. The call passes
   through the order tracker and the optional risk gate to the real venue.
   Binance.US (`PlaceOrder`/`PlaceOco`), Schwab `PlaceOco` (which `GET`s the
   placed order), and all three live venues' `LookUpPlaced` recovery paths
   verify `symbol`, `side`, `quantity` and `client_order_id` in full; direct
   Schwab `PlaceOrder` (`201` empty body + `Location`) checks a non-zero order
   ID (and body fields if echoed) and direct Kraken `AddOrder` checks `txid`
   count/format without extra per-order `GET` calls.
4. The runner hands fills and order changes back to the strategy as `OnFill`
   and `OnOrderUpdate`. A venue that **pushes executions**
   (`TradingVenue::StreamExecutions`; today the paper, Binance.US, Schwab and
   Kraken venues) has them queued as events the moment they happen, and while
   the stream is live the runner **polls** only as a backstop every
   `fill_backstop_interval` (30 s). Otherwise it polls every
   `fill_poll_interval` (1 s; 5 s on Schwab and 15 s on Kraken). Polling runs
   on a thread of its own and queues what it finds as an event, so the
   strategy never waits for a poll's HTTP calls.
5. If recording is on, the runner also gives each fill and the latest prices to
   the **recorder**, which keeps P&L and writes it to the database.

`kestrel_app backtest` is the same picture with a `ReplayDataSource` in place
of the live one: `RunBacktest` pushes recorded bars and quotes in, in time
order, on one thread and a simulated clock.

## Major classes

| Class | Role |
|---|---|
| `Configuration` (`config/`) | The parsed TOML file plus credentials from the environment or the secrets file. Rejects credentials in the main config and unknown keys. |
| `factory.hpp` | The only place that knows which concrete class goes with a provider name or strategy name. `CreateComponents` makes the data source and venue, `CreateStrategy` the strategy, `ResolveRiskLimits` the limits, `CreateRunner` wires them into a ready-to-run `Runner`, and `AcquireLiveRunLock` holds a host-local advisory `flock` per `(provider, account, symbol)` and pair base asset during a live `run`. |
| `DataSource` (`data/`) | Read-only market data: `GetBars`, `GetSymbolInfo`, and `StreamQuotes`/`StreamBars`, which return a `Subscription` to stop. Implemented by `KrakenDataSource`, `BinanceUSDataSource` and `ReplayDataSource`; `SchwabDataSource` too (its two streams share one Schwab streamer connection); and `DatabentoDataSource`, which only serves backtests on data imported with `kestrel_app databento` (it fetches nothing itself and has no streams). `Hours()` says when its market trades (`types::MarketHours`): always for crypto; for US stocks, `UsEquityCalendar`'s rules checked against Schwab's `/markets` (`SchwabCalendar`). The runner refuses orders while it is closed (`SessionGatedVenue`) and calls the strategy's session hooks. |
| `TradingVenue` (`trading/`) | Execution: place and cancel orders, list open orders and fills, positions and balances, and optionally push executions and place one-cancels-other pairs (`PlaceOco`: a resting limit and a stop on one quantity: the paper, Binance.US and Schwab venues). Implemented by `PaperTradingVenue`, `BinanceUSTradingVenue`, `KrakenTradingVenue` and `SchwabTradingVenue` (off live until `[schwab] live_trading`). See [venues/](venues/README.md). |
| `PaperTradingVenue` | A simulated exchange built on any `DataSource`. It fills orders from the quote stream with fees, slippage, a configurable limit-fill model and optional order and report latency, keeps balances, and pushes its fills. A `run` keeps its newest 100,000 fills and closed orders; a backtest keeps all. |
| `BinanceUSTradingVenue` / `BinanceUSApi` | The live Binance.US venue. `BinanceUSApi` signs requests, keeps the server clock offset, holds calls to the request-weight budget and stops calling during a ban; the venue maps orders, cancels, fills and balances onto it, and never sends a placement twice. |
| `RiskGatedVenue` | A `TradingVenue` that wraps another one and refuses orders that break a limit (size, open orders, order rate, daily loss, drawdown, symbol allowlist). It has a global kill switch (`Halt()`) and a per-symbol halt (`HaltSymbol()`, triggered automatically when a venue returns a mismatched order acknowledgement), and shares an `OwnedOrders` registry with the runner so live account-wide `GetFills` calls ignore foreign fills. |
| `ApplySymbolRules` | Rounds an order to the symbol's tick and lot and refuses one under its minimum size or value; used by every venue. |
| `PnlTracker` | The single average-cost P&L calculation, built from fills alone. Used by the paper venue, the risk gate and the recorder. |
| `Strategy` / `Context` (`strategy/`) | A strategy implements the hooks (`OnStart`, `OnBar`, `OnQuote`, `OnFill`, `OnOrderUpdate`, `OnSessionOpen`, `OnSessionClosing`, `OnTimer`, `OnStop`) and declares `Requirements`. `Context` is what it can see: the clock, its venue, symbol info, its bar history, the market's hours and, if asked for, its state store. Eight are included: `MaCrossover` (SMA or EMA crossover), `MeanReversion` (RSI / Bollinger pullbacks), `SqueezeBreakout` (Bollinger-in-Keltner volatility squeeze breakouts), `NoiseBreakout` (intraday breakouts out of the noise area, long or short), `MarketMaker` (quotes both sides from the quote stream), `Breakout` (bar-pattern setups from `patterns.hpp`, with an optional trend filter and ATR stop), `MomentumRotation` and `TrendEnsemble` (several symbols at once); each is described in [strategies/](strategies/README.md). |
| `Runner` | Owns one strategy, run on one thread, with venue polling on a second. Cancels every order already open on the venue's symbols before the strategy starts (it assumes sole control of the account's orders), and with `cancel_entries_on_stop` (`run`) cancels the entries left open when it stops, keeping the orders that close a position. Queues events (conflating quotes per symbol; at most `max_queued_bars` bars, past which a bar is dropped and later backfilled), runs the strategy on one thread, calls its timer, takes fills and order updates pushed by the venue or polls for them (filtering impossible values, overfills and foreign fills, looking up `kFilled` orders whose fills are overdue, and periodically reconciling expected holdings against `GetBalances()` / `GetPositions()` in `Run()`), and puts the order tracker and risk gate between the strategy and the venue. `Begin`/`Drain`/`End` let a backtest drive it step by step. |
| `TimedHttpClient` (`net/`) | Wraps any `HttpClient` and times each call into `LatencyStats`, per endpoint. The factory wraps every client it builds, so all venue traffic is measured. |
| `Alerter` (`net/`) / `Notice` (`util/`) | Posts error-level log lines and `util::Notice` messages (risk-gate actions, low database disk, start/stop, stalled main loop) to a Discord webhook and pings a dead-man's-switch heartbeat URL while the main loop stamps liveness (`NoteAlive`), all on one background thread, batching bursts, deduplicating repeated errors, and redacting credentials, hashes and balances. |
| `FeedWatch` (`data/`) | Tracks open-market silence across a whole quote stream so `Runner` and `stream` log one error when the stream is down and one info line when quotes return. |
| `RunRecorder` | Inside the runner. Tracks P&L from the fills the runner sees and the latest marks, and writes fills, periodic snapshots and response-time windows to a `TradeLog`. Failures are logged and retried, never fatal. |
| `StateStore` / `StrategyStateStore` | A key-value store a strategy keeps state in across restarts (`Context::State`, when `Requirements::state` asks); `StrategyStateStore` implements it on the `strategy_state` table, scoped by provider and mode. |
| `PaperAccountStore` (`trading/`, `db/`) | Where a paper run with `[paper] account` keeps its account. `PaperTradingVenue` saves through the interface after each fill and before anyone hears of it; the database's version writes the account and its new fills in one transaction, holds an advisory lock so that one process has the account, takes it over, and links the run to it, only at the first save (`ClaimAccount`, once the run is ready to trade), and refuses writes, the strategies' state included, from a process that lost it. `KeepAccount` checks once a minute, for a run with nothing to save. The runner hands the account as resumed to the strategy (`Context::ResumedAccount`), the recorder and the risk gate. |
| `TradeLog` / `TradeStore` | `TradeLog` is the recorder's output interface; `TradeStore` implements it on PostgreSQL (`runs`, `fills`, `pnl_snapshots`, `venue_latency`, `order_latency`). |
| `Database`, `BarStore`, `QuoteStore`/`QuoteWriter`, `AccountFillStore`, `MarketTradeStore` (`db/`) | The connection, schema migrations, and the bar, quote, account-fill and public-trade tables. `QuoteWriter` buffers on the WebSocket thread and inserts from a background thread. |
| `app/commands/*` | One class per subcommand. Each parses its arguments, calls the factory and drives the result; `run` also owns the signal-watching thread that calls `Runner::Stop()`. |

Dependencies point one way: `app` uses `factory`, which uses everything else;
`strategy` uses the `DataSource` and `TradingVenue` interfaces but no concrete
provider; the providers know nothing about strategies.

## Threads

- **WebSocket thread** (one per stream): runs the data source's callbacks. The
  runner's callbacks only enqueue (and note when a quote came, for
  `max_quote_age_ms`), and `QuoteWriter` only buffers. Do not call
  `Stop()` or destroy a subscription from inside a callback. The paper venue
  pushes executions from here too (a resting order filled by a quote), or
  from the Run() thread when an order fills or closes inside `PlaceOrder` /
  `CancelOrder`; the runner's execution callback also only enqueues. With
  `[paper] account` the thread that filled an order first writes the account
  to the database, on a connection of its own; the server ends a
  write after 10 seconds (a dead network, after about a minute), and it is
  tried again later. This is the one place a quote callback does more than
  enqueue: the fill has to be saved before anyone hears of it.
- **Run() thread**: the only thread that calls the strategy. It is free to call
  the venue over HTTP, take fills, and write to the database.
- **Poller thread** (`Run()` only, when polling is on): every poll interval it
  asks the venue for fills and for the state of the strategy's orders, and
  queues what is new as one event. It reads the order tracker and a published
  fill cursor, nothing else of the runner's; the duplicate check and every
  hook stay on the Run() thread. `End()` joins it before the final poll and
  `OnStop`. `Drain()` (backtests) polls on the calling thread instead, so a
  backtest stays deterministic. A venue the poller calls must be safe to call
  from two threads at once, as the paper and Binance.US venues are.
- **Watch thread** (`run`, `stream`): collects SIGINT and SIGTERM so the first
  signal stops cleanly and a second exits immediately.
- **Quote writer thread** (`--store` only): inserts buffered quotes in batches.
- **Alert worker thread** (`run`, `stream --store`, `bars --store`, when a
  Discord webhook or heartbeat is configured): redacts, batches and posts
  queued error lines and notices to Discord, and (`run`, `stream --store`)
  pings the heartbeat URL while the main loop's atomic liveness timestamp stays
  fresh, without blocking callers.

## Design notes

- **Decimal**: int64 mantissa + scale (0–18). No floating point for prices or
  quantities; JSON numbers are parsed from their literal text
  (`util::ParseJson`). `RoundToIncrement(inc, kUp|kDown|kNearest)`; up/down are
  toward ±infinity, nearest breaks ties away from zero.
- **Errors**: recoverable failures return `std::expected<T, types::Error>`
  (category, message, HTTP status, provider code, retry-after). Exceptions are
  for programming errors (e.g. `Decimal` overflow, bad scale).
- **HTTP connections**: `CprHttpClient` keeps up to four idle sessions and
  reuses them, so calls after the first go over an open connection. Binance.US
  serves its REST API from Tokyo through a CloudFront edge; with the
  connection kept, a call's median fell from 429 ms to 129 ms (measured from
  California on 2026-10-29). A session whose request failed in transport is
  dropped, so a broken connection is not reused.
- **Retries / limits**: `util::Retry` does exponential backoff with jitter on
  transient categories (network, timeout, rate limit, server) and honors
  `Retry-After`; `util::RateLimiter` is a token bucket (Kraken public REST: 1/s;
  Binance.US request weight and new orders). Writes to a venue are never
  retried blindly, since the first attempt may have taken effect.
- **Timestamps**: `std::chrono::sys_time<milliseconds>` (UTC).
- **Threading**: quote callbacks run on IXWebSocket's background thread. Do not
  call `Stop()` or destroy the subscription from inside the callback.
  `PaperTradingVenue` guards all state with one mutex and does no network I/O
  while holding it.
- **Kraken bars**: `GetBars` returns `start <= open < end`, excluding the
  still-forming bar. Kraken's OHLC endpoint only keeps the latest 720 bars per
  interval, so older ranges return `kUnsupported` rather than truncated data.
  The v2 ticker has no last-trade size, so `Quote::last_size` is empty.
- **Paper venue**: spot, or with `allow_short` short sales against quote-asset
  collateral (`short_margin`, `short_maintenance_margin` margin calls while
  open, and `short_borrow_bps` annualized borrow fees). Market orders fill at
  ask/bid ± slippage (taker fee); marketable limits take the touch; resting
  limits fill at their price (maker fee); stops become market orders when
  triggered. Without a bid or an ask the last trade stands in, unless the
  quote is the whole book (`Quote::full_book`): then that side is empty and
  nothing fills there. In `run`, with `[risk] max_quote_age_ms`, an order on
  a quote older than that waits for the next one with its side.
  Buys reserve funds including worst-case fees (`Balance::locked`). Supports
  GTC/IOC/FOK/Day and optional partial fills from quote size. Positions only
  track quantity bought through the venue (initial holdings have no cost basis).
  `GetFills(since)` returns fills with `time >= since`.
- **Timeframes**: Schwab 1m 5m 10m 15m 30m 1d 1w 1M; Kraken 1m 5m 15m 30m 1h 4h
  1d 1w 15d; Binance.US 1m 3m 5m 15m 30m 1h 2h 4h 6h 8h 12h 1d 3d 1w 1M.
  Unsupported ones return `kUnsupported`. These lists come from memory of each
  provider's docs and should be re-verified before the stubs are completed (see
  [TODO.md](../TODO.md)).

## Source layout

```
include/kestrel/   public headers, one directory per area:
  types/             Decimal, Symbol, Timeframe, orders, errors, latency
  util/              retry, rate limiter, HMAC, JSON, notices
  net/               HTTP client, its timing wrapper, Discord and heartbeat
                     alerter
  config/            configuration, credentials, Schwab token store
  data/              DataSource and the provider data sources, streams,
                     FeedWatch
  db/                database; bar, quote, trade, account-fill,
                     market-trade and strategy-state stores
  trading/           TradingVenue, paper and live venues, Binance.US API,
                     order rules, PnlTracker, RiskGatedVenue
  strategy/          Strategy, Runner, LogContext, RunRecorder, the strategies
                     (MaCrossover, MeanReversion, SqueezeBreakout,
                     NoiseBreakout, MarketMaker, Breakout, MomentumRotation,
                     TrendEnsemble), TradeSide (shorts in long terms) and bar
                     patterns and indicators (patterns.hpp: SMA, EMA, RSI, ATR,
                     simple ATR, Bollinger, Keltner, MACD, efficiency ratio,
                     noise area)
  backtest/          ReplayDataSource, LoadReplayData, RunBacktest,
                     SummaryBuilder (the P&L summary and markouts)
  factory.hpp        builds a provider's data source and venue, a strategy by
                     name, resolved risk limits, and a ready-to-run Runner
src/               implementation, same directories (plus factory.cpp)
app/main.cpp       kestrel_app: parses the command line and runs one command
app/commands/      one class per subcommand (bars, account, order, cancel,
                   stream, stream-bars, init-db, run, backtest, trades,
                   authorize, alerts);
                   command.hpp is the interface
app/common.*       helpers shared by the commands (argument validators, printing)
tests/             kestrel_tests; tests/data and cli_check.cmake drive the cli_* tests
                   that run the built kestrel_app with bad arguments
config/            example configuration files
docs/              this documentation
scripts/           database setup and test-data export
cmake/             dependency handling
docker/            the test image's entrypoint
```
