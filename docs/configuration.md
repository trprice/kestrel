# Configuration

```sh
cp config/kestrel.example.toml config/kestrel.toml
```

Every command takes the file with `-c/--config`. `config/kestrel.example.toml`
is a commented Kraken setup with every table except the `[binanceus]` and
`[schwab]` provider tables (see [Provider tables](#provider-tables)).
`config/schwab.example.toml` is a commented setup for US stocks on Schwab in
paper mode, with the authorization steps, and
`config/binanceus-zec-marketmaker.example.toml` a complete Binance.US
market-making setup. Unknown keys, in any table, and
unknown tables are errors when the config is loaded, so a misspelled setting
is never silently replaced by its default. One exception: a config may
carry all three provider tables, and only its own provider's is read and
checked. Unknown `[strategy]` and `[[strategies]]` keys are errors too,
but only when a strategy is built (`run` and `backtest`), since the valid
keys depend on the strategy.

## `[general]`

| Key | Meaning |
|---|---|
| `provider` | `kraken`, `binanceus`, `schwab`, `databento` or `ibkr` |
| `mode` | `paper` (simulated venue; no credentials except Schwab's for market data) or `live` |
| `symbols` | the symbols to trade and stream; with [`[[strategies]]`](#strategies-several-strategies-in-one-process), optional (see there) |
| `secrets_file` | where the secrets file is (default: `secrets.toml` next to the config, if present) |

Symbols are normalized everywhere outside provider classes: `BTC/USD`, `AAPL`.

## Credentials

**Credentials never go in the main config** (it is rejected if they do). Use
either environment variables or a git-ignored secrets file
(`config/secrets.example.toml` → `config/secrets.toml`, `chmod 600`; Kestrel
warns if other users can read it):

| Provider | Environment variables | Secrets file |
|---|---|---|
| Kraken | `KESTREL_KRAKEN_API_KEY`, `KESTREL_KRAKEN_API_SECRET` | `[kraken] api_key`, `api_secret` |
| Binance.US | `KESTREL_BINANCEUS_API_KEY`, `KESTREL_BINANCEUS_API_SECRET` | `[binanceus] api_key`, `api_secret` |
| Schwab | `KESTREL_SCHWAB_APP_KEY`, `KESTREL_SCHWAB_APP_SECRET` | `[schwab] app_key`, `app_secret` |
| Databento | `KESTREL_DATABENTO_API_KEY` | `[databento] api_key` |
| Database | `KESTREL_DATABASE_PASSWORD` | `[database] password` |
| Alerts | `KESTREL_ALERTS_DISCORD_WEBHOOK_URL`, `KESTREL_ALERTS_HEARTBEAT_PING_KEY`, `KESTREL_ALERTS_REPORT_WEBHOOK_URL` | `[alerts] discord_webhook_url`, `heartbeat_ping_key`, `report_webhook_url` |

Environment variables win over the file, and a venue key and its secret must
both be given (the `[alerts]` credentials are independent of each other).
`KESTREL_SECRETS_FILE` or `[general] secrets_file` points at a different
file. Kraken and Binance.US market data need no credentials, so paper mode on
them needs none at all. Schwab's market data is behind OAuth, so Schwab needs
its app key and secret, and tokens, in paper mode too. Live mode without
credentials fails at startup.

A Binance.US key needs read permission for `account` and trading permission
for `order` and `run`; never enable withdrawals. The same key and secret sign
the WebSocket API user-data subscription (`StreamExecutions`).

**Schwab tokens** come from `kestrel_app authorize` (see
[running.md](running.md#authorizing-schwab)) and are kept in `[schwab]
token_file` (default `schwab_tokens.json` next to the config, mode 0600; keep
it out of version control). The access token lasts 30 minutes and is renewed
automatically, and each renewal is saved to the file. The refresh token lasts
7 days from the authorization, and renewing does not extend it; only running
`authorize` again replaces it. Kestrel logs a warning in its last 24 hours,
and a `SCHWAB RE-AUTHORIZATION REQUIRED` error, saying to run `authorize`,
once it has expired or Schwab refuses it. Each process also logs one error
when it sees the login has under 3 days left ("the Schwab login expires in
N h"), and one when it expires while running, so the
[Discord alerts](#alerts) send them.

## Provider tables

`[kraken]` and `[binanceus]` take `rest_url` and `ws_url` (defaults: the
production endpoints); `[binanceus]` also takes `ws_api_url` (default
`wss://ws-api.binance.us:443/ws-api/v3`, for `StreamExecutions`'s
`userDataStream.subscribe.signature` subscription, separate from `ws_url`'s
combined market-data stream); `[kraken]` also takes `ws_auth_url` (default
`wss://ws-auth.kraken.com/v2`, for the private v2 `executions` stream) and
`live_trading` (default `true`; set `false` to make `run` refuse live mode on
Kraken). Live `run` streams fills and order changes over `ws_auth_url` with a
30-second REST backstop poll once live, polling every 15 seconds whenever the
stream is not live, and the risk gate watches losses every 30 seconds so idle
reads stay inside Kraken's Starter-tier counter decay, while heavy order churn
waits on the local counter limiter rather than risking an API ban.
`[schwab]` takes `redirect_uri` (default
`https://127.0.0.1:8182`), which must match the app's callback URL in the
Schwab developer portal exactly, `token_file`, and `extended_hours` (default
`false`): intraday bars from outside the regular session too (pre-market,
after hours and the overnight session), from `GetBars` and from the bar
stream alike, and, in paper mode, orders in Schwab's extended hours (07:00
to 09:30 and the close to 20:00 New York time; not overnight). Without it,
orders are refused outside the regular session. Live orders are always for
the regular session. The trading days, holidays and early closes come
from Kestrel's US equity calendar, checked against Schwab's `/markets` for the
coming days.

Schwab allows one streamer connection per user, so when another one logs in
(another `kestrel_app`, or thinkorswim streaming quotes) Kestrel's quote and
bar streams are disconnected. `[schwab] takeover_reconnect_ms` says what then
happens: 0, the default, stops the streams for good (the other one is presumed
to be wanted), and their subscriptions go quiet; more than 0 waits that long
and reconnects, which in turn disconnects the other one.

Live trading on Schwab is on by default; `[schwab] live_trading = false`
makes `run` refuse live mode on Schwab. With more than one account on the login, `[schwab]
account_number` (a string, the number or its hashValue) picks the one to
trade; otherwise it is the first.
Live, the runner polls Schwab for fills every 5 seconds, and only orders and
fills on `[general] symbols` are Kestrel's: orders on other symbols are left
alone, at startup and by the risk gate's kill switch.

`[databento]` takes `dataset` (default `EQUS.MINI`), `venue` (default
`databento`, the database `venue` key written by `databento --store` and read
by `backtest`; set a distinct name such as `databento-equs` to keep two
datasets side by side without overwriting), `rest_url` (default
`https://hist.databento.com`), and `extended_hours` (default `false`, keeping
07:00 to 20:00 New York time when `true`); see
[venues/databento.md](venues/databento.md). `backtest` and `databento --file`
need no API key; HTTP pulls use `KESTREL_DATABENTO_API_KEY` or `[databento]
api_key` in `secrets.toml`.

`[ibkr]` takes `host` (default `127.0.0.1`) and `port` (default `4002`, IB
Gateway's paper login; `4001` live, `7497`/`7496` on TWS) of a running IB
Gateway or TWS, `client_id` (default `1`; each connection to the gateway needs
its own), `exchange` (default `CME`) and `currency` (default `USD`) of the
futures, `roll_days_before_expiry` (default `8`), `extended_hours` (default
`false`: only bars of the 09:30-16:00 New York session, though IBKR's regular
CME hours run to 17:00) and `market_data` (`live`, the default, or `delayed`, which needs no
subscription: quotes 15-20 minutes late, and fetched bars about 15 minutes
late, but no streamed bars, so `stream-bars` and `run` need `live`). No credentials: the gateway holds the login. Paper mode only;
see [venues/ibkr.md](venues/ibkr.md).

## `[paper]`

Used in paper mode, by `run` and by `backtest`.

| Key | Meaning |
|---|---|
| `account` | a name for the account, so that `run` keeps it in the `[database]` and goes on with it after a restart; see [running.md](running.md#paper-runs-that-survive-a-restart). Unset (the default), a paper run starts afresh each time. A backtest ignores it |
| `initial_balances` | starting balances by asset, e.g. `{ USDT = "50", ZEC = "0.041" }` |
| `maker_fee_bps`, `taker_fee_bps` | fees in basis points |
| `fee_changes` | later fees, as `[[paper.fee_changes]]` tables; see [below](#fees-that-change-on-a-date) |
| `slippage_bps` | how far through the touch a market order fills |
| `default_quote_asset` | quote asset for symbols that have none (equities) |
| `cap_limit_fills_at_quote_size` | limit fills capped at the size shown at the touch |
| `order_latency_ms` | how long an order or a cancel takes to reach the book (default 0); until then a new order cannot fill and an order being cancelled still can. Post-only and fill-or-kill are checked when it arrives. For a backtest, use the whole REST round trip (about 130 ms to Binance.US from the US West Coast), since the replayed quotes already carry the market data's delay |
| `report_latency_ms` | how long a fill or an order's new state takes to reach the strategy (default 0). Live Binance.US pushes executions over its WebSocket API |
| `allow_short` | sell short (default `false`): a sell of more than the free base asset sells what is free and shorts the rest. The base balance and the position go below zero, and the sale's proceeds and more stay locked in the quote asset as collateral. Only one symbol may hold a base asset short at a time: while it is short on one symbol, a sell on another symbol with that base that would open or add to the short is refused (or cancelled at fill if the other short opened while it rested); buys on either symbol are unaffected. A buy in the short's quote asset covering the short is paid from that collateral and reserves no cash of its own (a second order covering the same short is an ordinary buy). No live venue here shorts: on Binance.US such a sale is refused for want of the asset |
| `short_margin` | the collateral, as a multiple of what the short sold for (default 1.5, Reg T's 150%: the proceeds and half as much again; at least 1). Placing a short sale reserves the part its proceeds will not cover; if that is no longer free at its fill, the order is cancelled |
| `short_maintenance_margin` | the collateral that must remain behind an open short, as a multiple of its current buy-to-cover value (default 1, called once the short rises past its collateral; 1.3 for FINRA's 30% maintenance on stocks at $5 or more; at least 1 and at most `short_margin`). When breached while the market is open, the short is covered at market and active orders on the symbol are then cancelled (`reason = "margin call"`, logged as a warning; the cover fill is delivered before the cancels so a strategy sees itself flat when its stop is cancelled), allowing the quote balance to go negative if a gap exceeds equity. Each short is checked against its own collateral only: unlike a broker, which counts the whole account's equity, free cash elsewhere in the account does not hold off the call |
| `short_borrow_bps` | annualized borrow fee in basis points on open shorts (`|short_qty| * mark * rate / 365 days`, default 0; non-negative), deducted from the quote balance and collateral as time passes (across a closed market gap, at the last mark before the gap, as brokers do) and attributed pro rata to each covering `Fill::fee` |
| `limit_fill_model` | `cross` (optimistic: the touch reaches the limit) or `conservative` (the touch goes through it, a trade prints through it, or trades at it clear the queue ahead, counting only takers from the other side when the quote says which side took); use `conservative` for anything that rests limit orders |

Set both latencies for any backtest meant to predict a live run. Without
them a cancel takes effect at once, so a quote is never filled after the
strategy decided to move it, which flatters a market maker more than any of
its parameters.

### Fees that change on a date

```toml
[[paper.fee_changes]]
from          = "2027-01-15T12:00:00Z"
maker_fee_bps = 50
taker_fee_bps = 90

[[paper.fee_changes]]
from          = "2027-01-15T12:00:00Z"
maker_fee_bps = 1.5
taker_fee_bps = 2.5
symbols       = ["BTC/USDT"]
```

A fill pays the latest change in force for its symbol when it fills, whenever
its order was placed; before any, `maker_fee_bps` and `taker_fee_bps`. Without
`symbols` a change covers every symbol; of two from the same time, the one
naming the symbol applies. `from` is a time with `Z` or an offset, or a date
(midnight UTC). In a backtest the replayed time decides. An order's cash is
set aside at the fees in force when it is placed, so one resting across a rise
is cancelled at its fill if the account cannot pay the difference.

The paper venue applies the same symbol rules as a live one: tick, lot,
minimum size and minimum order value.

## `[risk]`

Optional in paper mode, required for a live `run`. Every limit is optional;
omit one to leave it unchecked. Amounts are in the quote asset.

| Key | Limit |
|---|---|
| `max_order_notional` | one order's value |
| `max_position_notional` | a position's value: what is held, plus open orders that add to it, plus the new order |
| `max_total_notional` | every symbol's position, counted that way, together; each at its reference price. Refused if a symbol held or on order has no price |
| `max_symbol_share` | a symbol's position as a share of the account's equity (above 0, at most 1). Equity is every balance on the venue: the quote asset at 1, other assets at their symbol's price; an asset with no price is left out (logged once). Refused if balances cannot be read or equity is not above zero |
| `max_open_orders` | orders open at once |
| `max_orders_per_minute` | order rate |
| `max_daily_loss` | realized loss, net of fees, since the start of the UTC day (or of the run) |
| `allowed_symbols` | the only symbols that may be traded |
| `max_price_age_ms` | refuse orders valued at a reference price older than this |
| `max_orders_per_day` | then only position-reducing orders |
| `max_consecutive_losses` | closing fills in a row that lost (net of fees); resets on one that did not, break-even included, or a new UTC day |
| `max_drawdown` | fall from peak equity (realized + unrealized), measured at each order and each price (at most once a second; every 10 seconds in live mode, or 30 seconds on Kraken, where each measurement reads the venue's fills); then only position-reducing orders. Does not reset at midnight |
| `max_drawdown_close` | the same fall, at which the gate halts, cancels every open order and closes every position at market; trading stays halted until the next run, and what is still held is closed again each minute while the fall stands. Set it above `max_drawdown`, or alone |
| `max_loss_per_position` | one position's unrealized loss from its average cost, measured the same way; the gate cancels that symbol's orders, closes the position at market, and refuses new positions in the symbol for the rest of the UTC day. A backstop for the strategy's own stop |
| `max_quote_age_ms` | refuse new positions in a symbol whose quotes have stopped this long while its market is open, or have had no bid or no ask for this long, until there are both again (a last trade stands in for a missing one, except on IBKR, whose quotes say when a side is empty) (checked every 10 s; for strategies on bars alone too). In paper mode a closing order, which is still allowed, waits for the next quote with its side instead of filling at the last one, whatever its time in force. Unset, or for a shorter gap, the last quote stands |

`[risk.<strategy>]` lays keys over `[risk]` for that strategy only (a section
naming an unknown strategy is an error). With `[[strategies]]` the section
names a slot's label instead, and works differently; see [Risk limits per
slot](#risk-limits-per-slot). When a loss, drawdown, order-count
or stale-quote limit is hit, only orders that reduce a position are allowed.
Only `max_drawdown_close` and `max_loss_per_position` close positions: with
market orders the gate sends itself, outside the other limits, rounded down to
the lot and to the coin's balance. The strategy sees their fills as it sees
any other (`breakout` goes flat when its holding is sold, though it may first
log that its stop was cancelled and could not be placed again), and a symbol
is closed at most once a minute. Nothing is closed while the market is shut:
outside the regular session, even with `extended_hours`, as a live market
order waits for the regular session anyway (in paper mode the close waits
the same way). `max_drawdown_close` still halts and cancels open orders at
once, and sends its close when the market opens, even if the price has
recovered by then. `max_loss_per_position` still pauses the symbol at once,
but cancels the symbol's orders and closes it only if the loss stands at a
price from the session that is open (an after-hours quote, or the last
session's close, can be far from where the market opens).
`max_orders_per_day`, `max_consecutive_losses` and `max_drawdown` suit a
trend follower like `ma_crossover`.

What is held is the venue's positions, what fills during the run, and what
the strategy takes over at its start as its own (`adopt_holdings`, the
position `market_maker` carries over in its saved state), at its cost from
the fill history (synced from the venue at startup when there is a
`[database]`), or the startup price without one; coins on the account the
strategy does not claim (`market_maker`'s starting inventory among them) are
outside the limits (see
[running.md](running.md#backtesting-and-running-strategies)).

The prices are the quotes' midpoints and the bar closes. `run` streams quotes
for the gate even when the strategy takes only bars, so a loss limit follows
the market between a bar strategy's closes. The strategy does not see those
quotes; on a market that closes, the gate takes them only in the hours the
strategy's bars cover (regular, or extended when configured), so with the
regular session alone a pre-market print does not pause or halt it. `run` does not
start if the subscription is refused, and logs an error when no symbol has had
a quote for 5 minutes of regular open market time. One symbol's quotes going
quiet are warned of only with `max_quote_age_ms`, which pauses entries too (not
in a backtest). A backtest of a bar
strategy has no quotes: there the gate sees each bar's close only, so a limit
acts up to a bar later than it would in `run`.

## `[strategy]`

The parameters of the strategy named on the command line: strings, numbers,
`true` or `false`, or (where a strategy takes a list) an array of whole
numbers. Unknown parameters are errors, and the symbol must be listed in
`[general] symbols`.

Each strategy's document lists its parameters:

| Strategy | Parameters |
|---|---|
| `breakout` | [strategies/breakout.md](strategies/breakout.md#parameters) |
| `market_maker` | [strategies/market-maker.md](strategies/market-maker.md#parameters) |
| `momentum_rotation` | [strategies/momentum-rotation.md](strategies/momentum-rotation.md#parameters) |
| `trend_ensemble` | [strategies/trend-ensemble.md](strategies/trend-ensemble.md#parameters) |
| `mean_reversion` | [strategies/mean-reversion.md](strategies/mean-reversion.md#parameters) |
| `squeeze_breakout` | [strategies/squeeze-breakout.md](strategies/squeeze-breakout.md#parameters) |
| `noise_breakout` | [strategies/noise-breakout.md](strategies/noise-breakout.md#parameters) |
| `ma_crossover` | [strategies/ma-crossover.md](strategies/ma-crossover.md#parameters) |

## `[[strategies]]`: several strategies in one process

Instead of `[strategy]`, a config may list several strategies ("slots") as
`[[strategies]]` tables, and `run` and `backtest` are then given no strategy
name. The slots share one process and one provider session: one data
source (each bar or quote subscribed to once), one trading venue, one
account, one risk gate and, with `[database]`, one connection. Each slot
keeps its own symbols, orders, fills, saved state, log lines (tagged with
its label), faults and, with `[recording]`, its own recorded run.

```toml
[[strategies]]
label = "trend"
strategy = "trend_ensemble"
symbols = ["BTC/USDT", "SOL/USDT"]
allocation = "5000"

[[strategies]]
label = "zec_bo"
strategy = "breakout"
symbol = "ZEC/USDT"
quantity = "100"
risk_fraction = "0.01"
allocation = "2000"
```

- **Each entry** has `strategy`, an optional `label` (default: the
  strategy's name) and the strategy's parameters, as `[strategy]` takes
  them, where a list may also be of strings. A label is 1 to 64 of
  `A-Z a-z 0-9 _ -`, unique, and neither `slot` nor a `[risk]` key's name.
  `[strategy]` and `[[strategies]]` together are an error, as is an empty
  `[[strategies]]`.
- **Symbols.** Every entry names its own: `symbols = [...]` for
  `trend_ensemble` and `momentum_rotation`, `symbol` for the others; none
  falls back to `[general] symbols`. Without `[general] symbols`, it is the
  slots' symbols in the order declared. If given, it must hold them all;
  any more are used only to reconcile the account (the fills synced into
  `account_fills`), and are neither streamed nor traded nor cancelled.
- **No two slots may share a symbol or a coin** (`BTC/USD` and `BTC/USDT`
  are both BTC), and **one slot's quote asset may not be another's coin**
  (ETH/BTC beside BTC/USD: the account's BTC would be one slot's cash and
  the other's position, and nothing tells them apart). Run such pairs on
  separate accounts. A symbol without a quote asset (a stock) is in
  `[paper] default_quote_asset` in paper mode and USD live.
- **Sharing the cash.** Slots on the same quote asset share its balance.
  Each sees as available the cash not already promised: the balance less
  every slot's open or unanswered buys that open or add to a position,
  each at its limit price (stop price for a stop, the higher of the two for
  an OCO, the last quote or close for a market buy), counting only what the
  venue has not already set aside. A slot that sizes by a share of what it
  sees should be given its own `allocation`, a cap on what it may spend:
  `trend_ensemble` and `momentum_rotation` (as a decimal, default 0: all of
  it), `breakout` with `risk_fraction` or `target_vol`, and `ma_crossover`,
  `mean_reversion` and `squeeze_breakout` with `target_vol`. When two or more
  slots share a quote asset, every one of those that sizes by a share
  (`invest_fraction`, `breakout`'s `risk_fraction`, or `target_vol`) must set
  `allocation` above 0. With it,
  `trend_ensemble` and `momentum_rotation` count as their equity what they
  hold, what they have on order to buy, and as cash what is left of
  `allocation` (no more than the shared free cash); `breakout` and the
  `target_vol` single-symbol strategies size from
  the smaller of the free cash and what is left of `allocation`. Net losses
  in a run reduce what is left of `allocation`, while profits do not raise
  the cap. The count is kept in memory only: a restarted `run` starts again
  with the whole `allocation`, however much the slot lost before (except any
  position `mean_reversion` restores at startup, whose subsequent loss in the
  new run still counts), so after losses lower `allocation` before
  restarting. A slot with a fixed `quantity` takes what it needs while the
  cash lasts. A single strategy, `[strategy]` included, sees its cash the same
  way, less its own orders only.
- **Saved state** (`[strategy]` keys such as `market_maker`'s) is kept per
  slot: its keys gain `slot/<label>/` (see
  [database.md](database.md#tables)), so a strategy moved from `[strategy]`
  into `[[strategies]]` starts without its old state.
- **Faults.** A slot that fails to start (an error, or an exception from
  its `OnStart`) stops the whole `run` or `backtest`, after cancelling the
  entries the slots before it placed (their stops stay). In `run`, a slot
  that throws later is stopped alone: its symbols are halted at the risk
  gate, its entries cancelled (its stops stay), and it is called no more,
  while the others carry on. In `backtest`, any exception fails the
  backtest.

### Risk limits per slot

`[risk]` still applies to the whole account; `[risk.<label>]` sets a slot's
own, and a section matching no label is an error.

- **Account-wide limits** may be set only in `[risk]`: `max_total_notional`,
  `max_symbol_share`, `max_daily_loss`, `max_drawdown` and
  `max_drawdown_close`.
- **Per-symbol limits** in `[risk.<label>]` replace `[risk]`'s, key by key,
  for the slot's symbols: `max_order_notional`, `max_position_notional`,
  `max_loss_per_position`, `max_price_age_ms`, `max_quote_age_ms` and
  `allowed_symbols` (there, a non-empty list of the slot's own symbols). A
  key left out keeps `[risk]`'s value. In `[risk]`, `allowed_symbols` must
  be among `[general] symbols`.
- **Order and loss counters** in `[risk.<label>]` count the slot's own
  orders and fills: `max_open_orders`, `max_orders_per_minute`,
  `max_orders_per_day` and `max_consecutive_losses`. An order must pass both
  the slot's and `[risk]`'s, and one refused by either counts toward
  neither. When a slot's daily order count or losing streak trips, only
  that slot is held to orders that reduce a position, until the next UTC
  day or its own next winning close; when `[risk]`'s trips, every slot is.
- A live `run` still needs at least one limit, which may be in a
  `[risk.<label>]` alone.

## `[recording]`

Whether `run` stores what it does in the `[database]`; see
[database.md](database.md#recording-a-run).

| Key | Meaning |
|---|---|
| `enabled` | default `false`; needs `[database]` |
| `pnl_interval_ms` | P&L snapshot period (default 60000; 0: only the last one) |
| `latency` | also store venue HTTP and order-side latency (`venue_latency`, `order_latency`; default `true`) |
| `latency_interval_ms` | one row per endpoint or metric per window (default 60000) |
| `account_sync_interval_ms` | live runs on Binance.US, Kraken and Schwab: how often the account's fills are synced into `account_fills` while the run goes on, and once more as it ends, so the run can be checked against them (`account --check-run`); default 3600000 (an hour), at least 60000, 0 never |

## `[http]`

| Key | Meaning |
|---|---|
| `slow_request_ms` | log a warning for any HTTP call at least this slow (default 2000) |

## `[alerts]`

`[alerts]` drives two independent channels on one background thread:

- **Discord webhook:** `run`, and `stream` and `bars` when recording
  (`--store`, as the Schwab quote recorder does), post their error lines,
  notices, and a message when they start and stop. Looking at quotes or bars
  without `--store` posts nothing. Make a webhook in Discord under Edit
  Channel → Integrations → Webhooks, put it in `[alerts] discord_webhook_url`
  in the secrets file or `KESTREL_ALERTS_DISCORD_WEBHOOK_URL` (it must be
  `https://discord.com/api/webhooks/<id>/<token>`), and check it with
  `kestrel_app -c config/kestrel.toml alert`.
- **Dead-man's-switch heartbeat:** `run` and `stream --store` send `GET
  <heartbeat_base_url>/<heartbeat_ping_key>/<heartbeat_slug>` (by default
  `https://hc-ping.com/<key>/<slug>`, Healthchecks.io's per-slug URL) every
  `heartbeat_interval_ms`, so a crash, `SIGKILL`, out-of-memory kill or VM
  restart is caught when the pings stop. Put the project's ping key in
  `[alerts] heartbeat_ping_key` in the secrets file or
  `KESTREL_ALERTS_HEARTBEAT_PING_KEY` (1-128 ASCII letters, digits, `_` or
  `-`), set a distinct `heartbeat_slug` in each process's config file, and
  check it with `kestrel_app -c config/kestrel.toml alert --heartbeat`.

A third credential, `report_webhook_url` (or
`KESTREL_ALERTS_REPORT_WEBHOOK_URL`), is where `kestrel_app report --post`
posts the daily P&L report (see [running.md](running.md#the-daily-pl-report)).
Give it a webhook of its own, in another channel, so the reports do not bury
the error alerts; it is never used for anything else, and the report never
falls back to `discord_webhook_url`.

Why `heartbeat_slug` goes in each config rather than the secrets file:
processes on one host often share `secrets.toml`. Sharing one check URL would
let surviving processes mask a dead one; pairing the shared
`heartbeat_ping_key` with a per-config `heartbeat_slug` gives each process its
own check, and leaves ad-hoc configs without `heartbeat_slug` quiet.

Set the checks up in Healthchecks.io before the run:

- **Create a check for each slug** (in the project whose ping key is in the
  secrets file, with the slug as its name or slug). A ping to a slug with no
  check gets a 404, which stops the heartbeat for the run; with a webhook
  configured, Discord gets a notice saying so, but Healthchecks itself never
  reports a check that does not exist. `alert --heartbeat` shows the 404
  before a run.
- **Set its period to `heartbeat_interval_ms`** (2 minutes by default) and a
  grace time of a few minutes. A new Healthchecks.io check defaults to a
  1-day period and 1-hour grace, which would report a dead process up to a
  day late.
- **Pause the check before a planned stop or restart.** A stop ends the
  pings like a crash does, so an unpaused check goes down after its grace
  time; the first ping after the restart resumes it.

Credentials (`discord_webhook_url`, `report_webhook_url`, `webhook_url`,
`heartbeat_ping_key`, `ping_key`, `heartbeat_url`) are refused in the main
config, as are unknown keys in the secrets file's `[alerts]`. Either channel
can run without the other, or both together. When `enabled` is `true`, setting
`heartbeat_slug` without `heartbeat_ping_key` logs a warning and leaves the
heartbeat off; an `[alerts]` table with neither a webhook nor a configured
heartbeat warns too.

| Key | Meaning |
|---|---|
| `enabled` | default `true`; `false` mutes both a configured webhook and heartbeat, and `report --post` prints instead of posting |
| `lifecycle` | Discord: also post when the command starts and stops (default `true`); a start with no stop before it means the process died |
| `name` | Discord: what the messages call this process: 1-100 bytes on one line (default the config file's name, e.g. `trend-paper`); also heads the daily report |
| `heartbeat_slug` | Heartbeat: this process's check slug (1-100 of `a-z`, `0-9`, `_`, `-`); omit for no heartbeat |
| `heartbeat_interval_ms` | Heartbeat: period between pings in ms (default 120000, 2 minutes; 5000–3600000) |
| `heartbeat_base_url` | Heartbeat: `https://` base URL without credentials, query or fragment (default `"https://hc-ping.com"`; one trailing `/` is stripped, and `//` is refused) |

Each Discord message is headed with the name, the strategy, the mode and the
provider. Lines are sent at most once in 5 minutes: repeats (lines that
differ only in their digits) are counted and summarised when the 5 minutes
are up. A burst goes out as one message, at most one post every 2 seconds.
Logging never waits for Discord: up to 64 lines wait to be posted, and the
rest are counted and reported as dropped. When Discord refuses the webhook
(401, 403 or 404), Discord alerts stop for the rest of the run, with a warning
in the log, without affecting the heartbeat; a message Discord rejects
(another 4xx, such as a 400) is dropped, with a warning, and the next is sent;
a 429 is retried after the wait Discord asks for, other failures after 5
seconds, doubling to a minute. Stopping posts what is left, a post every half
second, for up to 10 seconds (less when a retry would come after that), and
logs how many lines it could not send.

Before a message leaves the machine, every credential in the configuration
(`heartbeat_ping_key` included, even when shorter than 32 characters),
the Schwab account number and the webhooks (and their tokens on their own) are
masked, as is any run of 32 or more letters and digits (a
Schwab account hash, a token) and the amount after "balance of", "balance
is", "balance is still" and "equity" (in any case, with or without a `$`).
The amounts are matched by wording, so a new log line that prints a balance
another way is not masked. Prices, quantities, P&L and order IDs are kept. A
line is cut at 4 KB, after the masking. Heartbeat HTTP errors label the
request `"heartbeat"` and redact any error body, never logging
`<heartbeat_ping_key>`.

Besides the error lines, these are posted as notices (logged as warnings):
what the risk gate does on its own (a halt, a close at market, a symbol
paused for the day, and a loss limit's refusal of an order that adds to a
position, once a day), a stalled main loop (below), and a database disk
nearly full at startup (see `[database]`). Some problems log an error so that
they reach Discord: no quote for any symbol for 5 minutes of regular open
market (`run`, and `stream --store`; plain `stream` logs it locally; the
stream is down, where one quiet symbol only warns), and a daily bar 30
minutes late (`run`; the bar stream may be down). Each is posted once, and
its end is logged.

**Dead processes and hung loops.** The alerter sends heartbeats only after the
main loop stamps a lock-free liveness timestamp (`Runner::Run` on each pass,
waking at least four times per `heartbeat_interval_ms` even on an idle 24/7
feed, and `stream --store` every `min(10 s, heartbeat_interval_ms / 4)` when
its duration is above zero; one-shot `bars --store` never stamps and never
pings) and stops scheduling them as soon as shutdown begins. If the loop has
not turned within `heartbeat_interval_ms`, the alerter withholds the ping so
the external check goes late, logs a warning once (and queues one Discord
notice if a webhook is active), and resumes pinging immediately when the loop
turns again. When the heartbeat server refuses the check (400, 401, 403 or
404), heartbeats stop for the rest of the run: the alerter logs an error and,
with a webhook, posts a Discord notice that the process is not monitored
(Discord alerts carry on). 408s, 429s, 5xx responses and network failures
back off up to `heartbeat_interval_ms` (honoring `Retry-After`) and log when
pings recover.

## `[database]`

`host` (omit for the local socket), `port`, `dbname`, `user`, `sslmode`. The
password comes from `KESTREL_DATABASE_PASSWORD`, `[database] password` in the
secrets file, or libpq's `PGPASSWORD` / `~/.pgpass`. Use `host = "localhost"`
when the role has a password, since the local socket normally uses peer
authentication. See [database.md](database.md) for setting the database up.

`disk_path`: a path on the database's disk. `run`, `stream --store` and
`bars --store` post a notice at startup when that disk has under 10% or
5 GB free. The default is `/` when the database is on this machine (no
`host`, a socket directory, `localhost`, `127.0.0.1` or `::1`); set it to
where PostgreSQL keeps its data if that is another disk, or to `""` for no
check. A remote database is not checked unless set.

`statement_timeout_ms` (default 300000, 5 minutes; 0 for no limit) cancels a
statement that runs longer. The connection also gives up connecting after
10 s and notices a dead server or network with TCP keepalives (about a
minute), so a database that stops answering fails the call instead of
hanging it.
