# Venues

How Kestrel connects to a market: where its prices come from, how orders
reach an exchange or broker, and what is the same on every provider. Each
provider's own details are in its document:

| Provider | Document | Market | Live trading |
|---|---|---|---|
| `binanceus` | below, under [Binance.US](#binanceus) | crypto spot | yes |
| `kraken` | below, under [Kraken](#kraken) | crypto spot | yes |
| `schwab` | [schwab.md](schwab.md) | US stocks and ETFs | yes |
| `databento` | [databento.md](databento.md) | US stocks and ETFs (historical) | no (`databento` import + `backtest` only) |
| `ibkr` | [ibkr.md](ibkr.md) | futures (market data through IB Gateway) | no (paper runs only so far) |

The config file's `[general] provider` picks the provider and `[general]
mode` picks `paper` or `live` (see
[configuration.md](../configuration.md#general)).

## Terms

- **Provider**: a company Kestrel talks to (Binance.US, Kraken, Schwab), and
  the `provider` name in the config.
- **Data source**: Kestrel's read-only connection to a provider's market data
  (`data::DataSource`): historical bars, live quotes and bars, symbol rules
  and market hours.
- **Trading venue**: where orders go (`trading::TradingVenue`): placing and
  cancelling orders, and reading open orders, fills, positions and balances.
- **Paper venue**: a trading venue simulated inside Kestrel
  (`PaperTradingVenue`). It fills orders against the data source's live
  quotes and never sends an order anywhere.
- **Live venue**: a trading venue that sends orders to the provider and trades
  the real account (`BinanceUSTradingVenue`, `KrakenTradingVenue`,
  `SchwabTradingVenue`).
- **Symbol**: Kestrel writes every symbol one way, whatever the provider
  calls it: `BTC/USD` for a pair (base/quote), `AAPL` or `BRK.B` for a stock.
  Each provider class converts to and from its own form, and nothing outside
  it sees the provider's form.
- **Tick size**: the smallest price step a symbol trades in. **Lot size**:
  the smallest quantity step. **Minimum order size** and **minimum notional**
  (price times quantity): the smallest order the provider accepts.
- **Bar**: open, high, low, close and volume over one timeframe (`1m`, `1h`,
  `1d`, ...). A bar is **closed** once its time is over, and **forming**
  until then.
- **Maker** and **taker**: an order that rests on the book and is filled by
  someone else's is the maker; the order that trades against it at once is
  the taker. Many venues charge the taker more.
- **Quote**: the best bid and ask, with their sizes, and the last trade.
- **Fill**: one execution of an order, whole or part. An order may fill in
  several pieces.
- **OCO** (one-cancels-other): a limit order and a stop order on the same
  quantity; when one fills, the venue cancels the other. Used for a take-profit
  and a stop-loss on one position.
- **Time in force**: how long an order lasts: GTC (good till cancelled), Day
  (until the session's close), IOC (immediate or cancel: what does not fill
  at once is cancelled) or FOK (fill or kill: all at once or nothing).

## Paper and live

The same strategy code runs on either. Only the trading venue changes; the
data source is the provider's live one in both:

| | Paper (`mode = "paper"`) | Live (`mode = "live"`) |
|---|---|---|
| Market data | the provider's, live | the provider's, live |
| Orders | filled by `PaperTradingVenue` against the live quotes, with the fees, slippage and latency in `[paper]` | sent to the provider |
| Balances | `[paper] initial_balances` | the account's |
| Credentials | none, except Schwab, whose market data needs them | the provider's API key and secret, or Schwab's tokens |
| `[risk]` limits | optional | required by `run` |

`backtest` uses the paper venue too, on a `ReplayDataSource` that plays back
stored bars and quotes instead of a live feed.

`kestrel_app` builds both halves in one place, `factory.cpp`
(`CreateComponents`), from the provider and mode. `run` refuses live mode on
Schwab until `live_trading = true` is set in `[schwab]` (and on Kraken if
`[kraken] live_trading = false` is set; `NoLiveVenue` in `factory.cpp`).

## The layers between a strategy and the venue

A strategy never holds the trading venue itself. The runner puts these in
front of it, each a `TradingVenue` that wraps the next:

```
  Strategy  (Context::Venue())
     |
  OrderTracker       remembers the strategy's active orders, so the runner
     |               can poll their state
  SessionGatedVenue  refuses new orders while the market is closed (only
     |               for a data source whose market closes: Schwab)
  RiskGatedVenue     refuses orders that break a [risk] limit, and can close
     |               positions itself (only with a [risk] table)
  the venue          PaperTradingVenue, BinanceUSTradingVenue,
                     KrakenTradingVenue or SchwabTradingVenue
```

Cancels and reads pass through every layer unchanged, so a strategy can always
take its orders down. The `order` command checks a manual order against the
`[risk]` limits that apply to one order (see
[running.md](../running.md#live-trading-on-binanceus)); `account` and `cancel`
use the venue directly.

## Market data

What every data source does (`include/kestrel/data/data_source.hpp`):

- **`GetBars(symbol, timeframe, start, end)`**: the closed bars that open
  from `start` up to `end`, oldest first, fetched in as many requests as the
  provider needs. The forming bar is never returned.
- **`StreamQuotes(symbols)`**: live quotes over a WebSocket. A provider that
  sends only the fields that changed has them merged, so every quote carries
  the latest value of each field. The stream reconnects by itself after a
  disconnect.
- **`StreamBars(symbols, timeframe)`**: each bar once, when it closes. Bars
  that closed while the stream was disconnected are not replayed; the runner
  fetches them with `GetBars` (it **backfills the gap**). A provider without a
  bar stream returns `kNotImplemented`.
- **`GetSymbolInfo(symbol)`**: the symbol's tick size, lot size and minimums,
  fetched once and then cached. The runner fetches every symbol's at startup,
  so an unknown symbol stops a run before it starts.
- **`GetTrades(symbol, start, end)`**: the market's public trades, for
  `trades --store` and `backtest --quotes-from-trades`. Binance.US only.
- **`Hours()`**: when the market can be traded. Crypto never closes. For US
  stocks it is the exchange calendar (see [schwab.md](schwab.md#market-hours)).

Stream callbacks run on the WebSocket library's thread, never the caller's,
so the runner only queues what they deliver; its own thread hands each event
to the strategy (see [design.md](../design.md#threads)).

Every WebSocket is pinged every 20 seconds and reconnected when the answer
does not come back by the next ping. `run` logs a quote stream that has been
quiet for 2 minutes of open market time, and with `[risk] max_quote_age_ms`
the risk gate refuses new positions until quotes return. For a strategy that
takes only bars, the quotes `run` streams for its risk gate and its recorded
P&L are checked symbol by symbol only with `max_quote_age_ms`; the error for no
quote of any symbol in 5 minutes comes either way. Its bars are not checked,
unless they are daily or longer.

## Orders

What every trading venue does (`include/kestrel/trading/trading_venue.hpp`):

- **`PlaceOrder`**: a market, limit or stop order. Before it is sent, the
  order is fitted to the symbol's rules (`ApplySymbolRules`): a buy limit's
  price is rounded down to the tick and a sell limit's up, a stop price to the
  nearest tick, and the quantity down to the lot size. An order under the
  minimum size, or a limit order under the minimum notional, is refused
  without being sent. Returns the venue's order ID and the order's first
  state.
- **`PlaceOco`**: a one-cancels-other pair. Optional: the paper, Binance.US
  and Schwab venues have it.
- **`CancelOrder`**: says whether the order was cancelled, had already filled
  (a normal outcome, not an error), or was already closed. An unknown ID is
  `kNotFound`.
- **`CancelAll`**: cancels every open order; on a live venue, only those on
  the configured symbols.
- **`GetOpenOrders`**, **`GetOrder(id)`**: the orders still working, and one
  order's current state, open or closed.
- **`GetFills(since)`**: every fill at or after `since`, partial ones
  included. Each fill has an ID unique on its venue, so the same fill seen
  twice is counted once.
- **`GetPositions`**, **`GetBalances`**: what the account holds.
- **`StreamExecutions`**: fills and order changes pushed as they happen, along
  with stream liveness (`ExecutionUpdate{.live = true}` once subscribed and
  after each reconnect, `ExecutionUpdate{.live = false}` when disconnected) and
  catch-up requests (`ExecutionUpdate{.catch_up = true}` when an event could
  not be parsed or matched). Optional: the paper, Binance.US, Schwab and Kraken
  venues have it (see [schwab.md](schwab.md#fills-and-order-changes-during-a-run)
  for Schwab's); a venue without it returns `kNotImplemented` and callers poll.

Not every venue takes every order. Which time-in-force values and order
options a venue refuses is in its section or document.

### How fills reach the strategy

The strategy hears of fills through `OnFill` and of order changes through
`OnOrderUpdate`. The runner learns of them in one of two ways:

- **Pushed**: a venue with `StreamExecutions` tells the runner the moment a
  fill or order change happens. Until the stream confirms `live = true` (and
  whenever it drops with `live = false`), the runner polls at
  `fill_poll_interval`; once `live = true` arrives after startup, it
  immediately polls `GetFills` and active order states over REST to catch
  anything missed, and while `live = true` holds it runs only a backstop poll
  every 30 seconds (`fill_backstop_interval`). A `catch_up = true` request
  polls as soon as `fill_poll_interval` has passed since the last poll, so a
  stream that keeps dropping events costs no more requests than polling.
- **Polled**: otherwise a second thread asks the venue for new fills and the
  state of the strategy's orders every `fill_poll_interval`: 1 second by
  default, 5 seconds on Schwab and 15 seconds on Kraken, whose requests count
  against smaller limits.

Either way the same fill is delivered once, checked by its fill ID.

## Rules every live venue keeps

- **A placement is never sent twice.** Placing and cancelling are not retried,
  since the first attempt may have taken effect. When a placement ends
  without an answer (a timeout, a dropped connection, a server error, or an
  unparseable 2xx), the venue looks for the order on the account instead:
  found, it is acknowledged as it stands; not found, the error is returned, and
  the order may still appear later. Reads are retried with backoff.
- **Requests stay under the provider's rate limits**, which each venue keeps
  with its own counters (`util::RateLimiter`), and a provider's request to
  slow down (HTTP 429, `Retry-After`) is honoured.
- **Only the configured symbols are Kestrel's.** `CancelAll`, the open orders
  and the fills cover the symbols in `[general] symbols` only, so orders on
  other symbols are left alone.
- **One trader per account.** `run` cancels every open order on its symbols
  when it starts, and assumes nothing else trades them while it runs. See
  [running.md](../running.md#one-trader-per-account) for why.
- **When `run` stops**, it cancels its strategy's open entry orders and keeps
  the orders that protect a position, such as its stop.
- **Secrets stay out of logs.** API keys, tokens and account numbers are never
  logged or put in an error message.

## The paper venue

`PaperTradingVenue` fills orders from the data source's quote stream, on any
provider: market orders at the bid or ask plus `[paper] slippage_bps` (taker
fee), resting limit orders at their price (maker fee), and stop orders become
market orders when the price reaches them. It keeps balances, reserves the
funds an open buy needs, and pushes its fills. While the market is closed it
fills nothing. Its options, including order and report latency and short
selling, are in [configuration.md](../configuration.md#paper), and the details
of its fill model in [design.md](../design.md#design-notes).

On a provider whose symbols have no quote asset (US stocks), balances are
kept in `[paper] default_quote_asset` (default `USD`).

## Binance.US

- **Market data** needs no credentials: REST bars and symbol info, and the
  WebSocket for quotes and bars. Public trades too (`GetTrades`), with the
  side that took liquidity.
- **Trading** (`BinanceUSTradingVenue`) signs each request with the API key.
  Orders: market, limit (GTC, IOC or FOK; post-only as `LIMIT_MAKER`), stop
  (a stop-market, GTC only) and OCO. Binance.US has no day orders. Each order
  gets a client order ID, `kst-`, a tag for the process and a counter,
  unless one is given, which is
  how a placement that timed out is found again. `order --test` sends an
  order to Binance's test endpoint, which checks it without placing it, but
  not the balance.
- **Pushed executions:** `StreamExecutions` subscribes on `[binanceus]
  ws_api_url` (`wss://ws-api.binance.us:443/ws-api/v3`) with
  `userDataStream.subscribe.signature` signed by the API key and secret (no
  `listenKey` or periodic REST keepalive), turns `executionReport` events on
  `[general] symbols` into order updates and `<symbol>:<tradeId>` fills
  matching `GetFills`, records event-to-receipt latency (`WS binanceus
  executionReport`), and reports stream liveness (`live = true` / `false`) and
  catch-up notices (`catch_up = true`) so the runner polls at 1 second until
  subscribed, catches up over REST on reconnect or dropped events, and slows to
  its 30-second backstop poll while live. Quotes, bars and user data share
  `BinanceUSWsHost` on separate sockets.
- **No positions:** spot accounts have only balances, so `GetPositions` is
  empty, and the risk gate counts what it has seen fill since the run started
  (see [running.md](../running.md#one-trader-per-account)).

## Kraken

- **Market data** needs no credentials: REST bars (only the newest 720 of a
  timeframe; older ranges are `kUnsupported`), symbol info (`tick_size`,
  `ordermin`, `lot_decimals` and `costmin`; e.g. `0.00006` BTC minimum on
  `BTC/USDT`), and quotes and bars (`1m` to `15d` on the v2 `ohlc` channel,
  emitted once each candle closes, either on the next interval's first update
  or after a short quiet-boundary grace window while connected, and an
  interval without trades as a zero-volume bar at the previous close, as REST
  has it) over the v2 WebSocket. No public trade history.
- **Trading** (`KrakenTradingVenue`) posts signed requests to
  `/0/private/*`: `API-Key` and `API-Sign`, an HMAC-SHA512 over the path and
  a SHA-256 of the `nonce` and body (form-encoded, or JSON for
  `CancelOrderBatch`). Live `run` is on by default; set
  `[kraken] live_trading = false` to turn it off.
- **Nonces:** nonce assignment and the HTTP round trip share one lock per
  venue instance, so threads never deliver nonces out of order when the API
  key's nonce window is zero. A slow poll can delay a placement by one round
  trip. Running `account` or `order` while `run` is active needs a separate
  API key or a non-zero nonce window on Kraken.
- **Orders:** market, limit (GTC, IOC or FOK) and stop (`stop-loss`, GTC
  only, trigger in `price`). Kraken has no day orders and no OCO pair on a
  held spot position (`PlaceOco` returns `kNotImplemented`). `order --test`
  sends `AddOrder` with `validate=true`. `CancelAll` cancels open orders on
  `[general] symbols` in batches of up to 50 IDs with `CancelOrderBatch`,
  falling back to `CancelOrder` one by one for any batch that fails.
- **Post-only** is sent as `oflags=post`. Kraken normally accepts a crossing
  post-only order with a `txid` and cancels it at once with reason `"Post
  only order"`; Kestrel maps that cancel (`cum_qty == 0`) to `kRejected` on
  both the v2 `executions` stream and REST order polls.
- **Pushed executions:** `StreamExecutions` fetches a private WebSocket token
  from `/0/private/GetWebSocketsToken` (and a fresh one on every reconnect;
  never logged) and subscribes to Kraken's v2 `executions` channel on
  `[kraken] ws_auth_url` (`wss://ws-auth.kraken.com/v2`, with
  `snap_orders: true, snap_trades: false` and a 60 s silence watchdog). Static
  order fields from `snapshot`, `pending_new` and `new` frames are cached per
  `order_id` for the connection so delta `update` frames produce full
  `OrderStatus` updates, `fill_id` uses `exec_id` to deduplicate 1:1 against
  `TradesHistory`, `fees[].qty` and fee assets are normalized with
  `FromKrakenAsset`, `ExecutionUpdate{.live = true}` / `{.live = false}` tracks
  subscription liveness (catching up over REST on every subscribe ack and
  falling back to 15 s polling while down), and `ExecutionUpdate{.catch_up =
  true}` asks for a REST catch-up (no sooner than 15 s after the last poll) if
  a non-ignored frame is dropped.
- **Fees:** every order carries `oflags=fciq`, so the fee is taken in the
  quote asset, as the fills report it. Kraken's default takes a sell's fee in
  the base asset.
- **Fee rates:** `GetFees` reads the account's maker and taker fees on given
  pairs, with the next volume tier, from `TradeVolume`; `account` prints them
  for the `[general] symbols`. At zero 30-day volume (up to 2,500 USD),
  Kraken's tier is 40 bps maker and 80 bps taker (about 1.6% on a taker round
  trip, far above the `taker_fee_bps = 2` used in earlier paper and backtest
  configurations).
- **Client order IDs:** each order gets a `cl_ord_id`, either `kst<tag><n>`
  (at most 18 characters) or the caller's own (a UUID, or 1-18 letters,
  digits, `-` or `_`). When a placement ends without an answer, the venue
  looks it up in `OpenOrders` and `ClosedOrders`, paging `ClosedOrders` with
  `ofs` until the order is found, the 5-minute window is covered, or no closed
  orders remain.
- **Rate limits:** private reads draw from a counter sized below Kraken's
  Starter tier (max 15, decaying 0.33/s). Once `StreamExecutions` confirms
  `live = true`, live `run` drops to its 30 s REST backstop poll (polling every
  15 s until then and whenever the stream is down) and runs the risk gate's
  loss watch every 30 s, so idle reads stay inside the refill rate while heavy
  order churn waits on the local limiter rather than risking a lockout.
- **Fill reads** page through `TradesHistory` by cursor (`with_cursor=true`,
  `limit=100`; each page costs 2). If a later page fails or the cursor
  stalls, the whole read fails: callers move their fill cursor to the newest
  fill returned, so a partial read would skip the older fills.
- **No positions:** spot accounts have only balances (`BalanceEx`, with legacy
  codes like `XXBT` and `ZUSD` mapped back, and reward/staking suffixes like
  `.F` and `.S` kept distinct), so `GetPositions` is empty.

## Where the code is

| Code | What it is |
|---|---|
| `include/kestrel/data/data_source.hpp` | the `DataSource` interface |
| `include/kestrel/trading/trading_venue.hpp` | the `TradingVenue` interface |
| `include/kestrel/data/<provider>_*.hpp` | each provider's data source and streams |
| `include/kestrel/trading/<provider>_*.hpp` | each provider's trading venue (and Binance.US's signed API client) |
| `include/kestrel/data/symbols.hpp` | symbol conversion to and from each provider's form |
| `include/kestrel/trading/paper_trading_venue.hpp` | the paper venue |
| `include/kestrel/trading/order_rules.hpp` | `ApplySymbolRules` |
| `include/kestrel/trading/session_gated_venue.hpp`, `risk_gate.hpp` | the layers in front of a venue |
| `src/factory.cpp` | which classes a provider and mode get |
