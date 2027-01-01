# Running Kestrel

## Required packages

A machine that only runs `kestrel_app`, without building it, needs the shared
libraries it links against. The Release binary that CI builds on Ubuntu 26.04
(the `kestrel_app-<commit>` artifact) runs on a clean Ubuntu 26.04 with:

```sh
sudo apt install --no-install-recommends ca-certificates libcpr1 libpq5 \
    libspdlog1.15 libfmt10 libtomlplusplus3t64 libssl3t64 zlib1g
```

| Package | Why |
|---|---|
| `ca-certificates` | verifies the venues' TLS certificates (REST and WebSocket) |
| `libcpr1` | HTTP client; pulls in libcurl |
| `libssl3t64`, `zlib1g` | TLS and compression, also for the WebSocket client (IXWebSocket is linked in) |
| `libpq5` | PostgreSQL client, for `--store`, `init-db`, `backtest` and `[recording]`; needed to start even without a database |
| `libspdlog1.15`, `libfmt10` | logging |
| `libtomlplusplus3t64` | reading the config file |

The package names and versions are Ubuntu 26.04's. A binary built elsewhere
links against whatever that machine had installed, and dependencies fetched
during the build (see [building.md](building.md)) are linked in rather than
needed at run time; `ldd kestrel_app` lists what a given binary needs, and any
line saying `not found` is a missing package.

The database is only needed by the commands above that use it. It can be on
another machine; the one that holds it needs PostgreSQL with TimescaleDB
(`postgresql-18 postgresql-18-timescaledb` on Ubuntu 26.04), and setting it up
with `scripts/setup_database.sh` needs `psql`. See [database.md](database.md).

## Usage

```sh
./build/kestrel_app --config config/kestrel.toml bars 1h 24
```

`kestrel_app` takes the global options `-c/--config` (required) and
`-v/--verbose`, then one subcommand, which does only what its name says.
`kestrel_app --help` and `kestrel_app <subcommand> --help` list the arguments.
The global options may also come after the subcommand's arguments. The example
above prints the last 24 hourly bars. See [configuration.md](configuration.md)
for the config file.

| Subcommand | Does |
|---|---|
| `bars <timeframe> <count> [--store]` | the last `count` completed bars per symbol, preceded by symbol info and followed by the venue's balances; with `--store` and a Discord webhook, posts its error lines and a notice when it starts and finishes |
| `stream <seconds> [--store]` | live quotes for that many seconds; Ctrl-C or SIGTERM stops it early, with the quotes stored; with `--store`, posts its error lines and start/stop notices to a configured Discord webhook and pings a configured heartbeat |
| `stream-bars <timeframe> <seconds> [--store]` | completed bars as they close, for that many seconds (providers that offer it) |
| `init-db` | creates or updates the database schema |
| `backtest [<strategy>] --from <date> --to <date> [--quotes-from-trades] [--bars-from-database] [--keep-flagged-bars] [--fill-at-close] [--fill-timeframe TF [--fill-delay TF]] [--equity-csv FILE [--equity-interval TF]] [--random-entries N [--seed N]] [--sweep KEY=V1,V2... [--walk-forward TRAIN:TEST]]` | replays a strategy over stored bars and quotes (or quotes rebuilt from stored trades) and prints a P&L summary; `--bars-from-database` never fetches bars from the provider; `--keep-flagged-bars` leaves bars marked `bad` or `wick` in `bar_flags` untouched instead of dropping or clamping them; `--fill-at-close` fills orders placed on a bar's close at that close; `--fill-timeframe` fills on finer bars (e.g. `1m`) than the strategy's; `--fill-delay` holds the orders placed on a close for that fixed timeframe (e.g. `4h`, a whole number of `--fill-timeframe` bars and shorter than the strategy's; not with `--fill-at-close` or daily bars on a closing market) before they fill; `--equity-csv` also writes the equity curve, sampled every `--equity-interval` (default `1m`; use `1h` or `1d` for a backtest of years); without it only the curve's ends are kept; `--random-entries` also runs the strategy N times entering at random and ranks the real run among them; `--sweep` (repeatable) loads the market data once and replays each `[strategy]` parameter combination into one summary and markout table, or with `--walk-forward` tunes on `<train>` and evaluates out-of-sample on `<test>` across the range |
| `trades --from <date> --to <date> [--store]` | the venue's public trades per symbol, a day at a time (Binance.US); `--store` saves them for `backtest --quotes-from-trades` |
| `run [<strategy>]` | trades a strategy on live data, through the paper or live venue (with [`[[strategies]]`](#several-strategies-at-once), every slot, and no strategy is named); with `[alerts]` configured, posts error lines, notices and start/stop messages to Discord and pings a dead-man's-switch heartbeat while the runner's loop turns (see [configuration.md](configuration.md#alerts)) |
| `report [--post]` | the daily P&L report from the `[database]`: a line per recorded run still going or ended in the last 24 hours, stale runs flagged; printed, or posted to `[alerts] report_webhook_url` with `--post`; see [below](#the-daily-pl-report) |
| `alert [message] [--heartbeat]` | sends a test message to the Discord webhook, a test ping to the configured heartbeat (`--heartbeat`), or both, to check `[alerts]` before a run |
| `account [--days N] [--order ID] [--store] [--backfill-orders] [--check-run RUN_ID]` | the venue's balances, positions, open orders and the fills of the last `N` days (default 7), and one order by ID; on Kraken, also the account's maker and taker fees on the `[general] symbols`; `--store` syncs fills into `account_fills`; `--backfill-orders` looks up unchecked Binance.US `account_fills` orders (`GET /api/v3/order`, weight 4 each) and records Kestrel's orders in `run_orders`; `--check-run` checks a live run's fills against `account_fills` (alone, it reads only the database); read-only on the venue |
| `order <buy\|sell> <symbol> <quantity> [--limit P \| --stop P] [--tif gtc\|ioc\|fok\|day] [--post-only] [--client-id ID] [--no-risk] (--test \| --confirm)` | one order on the live venue, checked against the `[risk]` limits that apply to one order; Binance.US refuses `day`, and a stop order must be `gtc` (the default); `--post-only` makes a limit order refused rather than take liquidity; `--confirm` with a `[database]` also records the order in `run_orders` (`run_id` NULL) |
| `cancel <order_id> \| --all --confirm` | cancels one order, or every open order on the configured symbols, on the live venue |
| `screen [--index I]... [--sort S]... [--frequency F] [--symbol SYM]... [--symbol-file PATH]... [--no-movers] [filters...] [--order O] [--limit N] [--format table\|csv\|symbols] [--show-dropped] [--store]` | Schwab only: a stock screen from Schwab's market movers and your own symbols, quoted and filtered for liquidity and activity, largest move first; saved to the database with `--store`; see [below](#a-stock-screen-schwab) |
| `authorize [--status]` | Schwab only: authorizes Kestrel to use the account and saves its tokens; `--status` shows when they expire |
| `databento --schema <S> (--from <date> --to <date> (--dry-run \| --max-cost <USD> --store) \| --file <path\|-> [--store]) [--dataset D] [--rollup TFS] [--force]` | Databento only: imports historical US equity bars (`ohlcv-1m`/`1h`/`1d`), quotes (`bbo-1s`/`1m`, `tbbo`, `mbp-1`) or `trades` over HTTP (checking `metadata.get_cost` first) or from a CSV stream; see [venues/databento.md](venues/databento.md) |

`--store` writes what a command fetches to the `[database]`; see
[database.md](database.md).

## Authorizing Schwab

Schwab's API needs OAuth tokens for everything, market data included, so
authorize once before any other command on `provider = "schwab"`:

1. Register an app at developer.schwab.com with the Market Data Production
   and Accounts and Trading Production products, and set its callback URL to
   `[schwab] redirect_uri` (default `https://127.0.0.1:8182`) exactly. Wait
   for its status to be Ready For Use.
2. Give Kestrel the app's key and secret (see
   [configuration.md](configuration.md#credentials)).
3. Run `kestrel_app -c config/schwab.toml authorize`. Open the page it prints,
   log in to Schwab and approve access. Schwab sends the browser to the
   callback URL, which shows an error page because nothing listens there;
   that is expected. Paste the whole address from the address bar into the
   prompt straight away, since the code in it is short-lived.

The browser can be on any machine: Schwab never connects to the callback URL,
it only sends the browser there. The tokens are saved to `[schwab]
token_file`. After that the access token is renewed automatically, but the
refresh token expires 7 days after the authorization; run `authorize` again
before then (`authorize --status` shows when). Processes already running take
up the new authorization at their next renewal (or within seconds if the old
refresh token had expired or been refused); there is no need to restart them.

## A stock screen (Schwab)

`screen` lists the liquid stocks moving most today, the way a day trader's
screener starts the morning. It asks Schwab's movers endpoint
(`GET /marketdata/v1/movers/{index}`) for each `--index` ranked by each
`--sort`, adds any `--symbol` and the symbols in any `--symbol-file` (a
watchlist, or a universe of your own), quotes them all
(`GET /marketdata/v1/quotes`, fields `quote,fundamental,reference`, 100
symbols a request) and keeps those that pass every filter, checked in this
order:

| Filter | Default | Keeps |
|---|---|---|
| `--all-types` | off | only stocks and ETFs (`assetMainType` `EQUITY`) unless given |
| `--min-price` | 5 | a last price at least this |
| `--min-avg-volume` | 1,000,000 | a 10-day average volume (`avg10DaysVolume`) at least this many shares |
| `--min-dollar-volume` | 0 | a 10-day average volume times the last price at least this many dollars |
| `--max-spread-bps` | 20 | a bid-ask spread at most this many bps of the midpoint |
| `--min-rel-volume` | 0 | today's volume at least this multiple of the 10-day average |
| `--min-pace` | 0 | a relative volume at least this multiple of the share of the regular session gone (below) |
| `--min-change` | 0 | a move from the previous close of at least this many percent, either way |
| `--direction` | `either` | `up` or `down` from the previous close |
| `--min-gap` | 0 | today's open at least this many percent from the previous close, either way |
| `--max-below-high` | 0 | a last price at most this many percent under the 52-week high |

Zero turns a filter off. A filter whose input Schwab left out fails (no bid
and ask fails the spread limit, no open the gap limit; Schwab's 0 for a
price it has none of counts as left out). The defaults rank `EQUITY_ALL` by
`up`, `down` and `volume`; `--index` takes `DJI`, `COMPX`, `SPX`, `NYSE`,
`NASDAQ`, `OTCBB`, `INDEX_ALL` or `EQUITY_ALL`, and `--sort` `up`, `down`,
`volume` or `trades`. Schwab gives about ten movers an answer, and the
all-equity up and down lists are mostly stocks under $5, so most are
dropped; `--show-dropped` lists each with the filter it failed. For a
broader screen, give your own list with `--symbol-file` (and `--no-movers`
to screen only that).

`--symbol` takes symbols in any case, repeated or comma-separated;
`--symbol-file` reads symbols separated by commas, spaces or lines, with
anything after a `#` on a line a comment. Each symbol is asked for once (a
quote Schwab sends for a symbol not asked for is left out).

The kept stocks are ranked by `--order`: `change` (the move either way, the
default), `rel-volume`, `pace`, `volume`, `dollar-volume`, `gap` (either
way), all largest first, or `spread`, narrowest first; a stock without the
figure comes last. `--limit N` prints the first N (and says how many more
were kept). `--format` picks the output:

- `table` (the default): for reading, with the header, the dropped and notes.
- `csv`: a header line, then one line for each kept stock with every figure
  (prices, change, gap, distance under the 52-week high, volumes, dollar
  volume, relative volume, pace, spread, and Schwab's quote time, so a stale
  quote shows).
- `symbols`: the kept symbols, one a line, to paste into `[general] symbols`
  or pass to `--symbol` (`paste -sd, -` joins them).

With `csv` or `symbols` only the stocks go to stdout; the header, the
dropped, the notes and any log line go to stderr, so the output can be
piped or redirected.

```sh
./build/kestrel_app -c config/schwab.toml screen
./build/kestrel_app -c config/schwab.toml screen --index SPX --index NASDAQ --min-pace 1.5 --order pace
./build/kestrel_app -c config/schwab.toml screen --no-movers --symbol AAPL --symbol NVDA
./build/kestrel_app -c config/schwab.toml screen --no-movers --symbol-file watchlist.txt --min-gap 2 --format csv > gaps.csv
./build/kestrel_app -c config/schwab.toml screen --direction up --max-below-high 5 --format symbols --limit 10
```

**Relative volume and pace.** `REL VOL` is today's volume so far over the
10-day average of whole days, so it reads low early in the session. `PACE`
divides it by the share of the regular session (09:30 to 16:00 New York,
13:00 on an early close) gone, so 1.00x is an ordinary day's pace at any
time of day. The share is of time, not of volume: volume is heaviest in the
first and last half hours, so pace reads high in the first half hour and
very high in the first few minutes (when nearly every stock shows several
times, so `--min-pace` keeps most of them), and a little low at midday. Before the open there is no pace (today's volume is only
pre-market trading), and `--min-pace` drops every stock; after the close,
and on a day the market is shut, pace equals relative volume (today's
volume then includes after-hours trading).

**Saving screens.** `--store` saves each screen to the `[database]`: when it
ran, what it asked for, the limits, how much of the session had gone, and
every symbol it looked at, kept (with its rank) or dropped (with why), with
the quote it saw (tables `screens` and `screen_rows`; see
[database.md](database.md#tables)). Saving screens every morning builds the
record needed to check later whether the screened stocks went on to move.
The database is opened before any request, so a missing `[database]` costs
none; a screen that cannot be saved is still printed, and the command then
exits 1.

The screen finds what is moving, not what will keep moving: the
[stocks-in-play
test](strategy-tests.md#opening-range-breakout-on-stocks-in-play-planned-and-run-dec-15-2026)
found costs larger than the published edge of trading such a list. It uses
REST alone, no streamer connection, so it can run beside the recorder or a
live run. Its requests (one for each index and sort, one for each 100
symbols quoted) count against Schwab's limit of about 120 a minute, which
every process on the app shares; each process keeps its own pace, so a
screen beside a busy run can draw a 429, which is retried.

## Backtesting and running strategies

```sh
./build/kestrel_app -c config/kestrel.toml backtest ma_crossover --from 2026-09-01 --to 2026-10-01
./build/kestrel_app -c config/kestrel.toml run ma_crossover
```

- `backtest <strategy> --from <date> --to <date>` fetches the strategy's
  bars (plus its warmup) from the database, falling back to the provider for
  missing bars, replays them and any stored quotes through the same `Runner`
  and a paper venue using `[paper]`, and prints the fills, positions,
  balances and a summary (below). `--to` is exclusive; dates are
  `YYYY-MM-DD` or ISO 8601 UTC with the `Z` (`2026-10-19T17:00:00Z`).
  `backtest` records no run, fills or P&L. With a `[database]`, it does save
  the bars it had to fetch from the provider, so the next backtest finds them.
- **Flagged bars.** With a `[database]`, `backtest` applies `bar_flags`
  (see [database.md](database.md#bad-bars)) to the bars it replays, whether
  from the database or the provider: `bad` bars are left out, `wick` bars
  are kept with `high` and `low` cut to `[min(open, close), max(open,
  close)]` (leaving `open`, `close` and `volume` intact), and every
  overlapped flag is logged, `missing` gaps included. Flags match per
  `(venue, symbol, timeframe)`, so `--fill-timeframe` bars are filtered by
  their own timeframe's flags, not inherited from `1d`.
  `--keep-flagged-bars` replays both `bad` and `wick` bars unchanged; pass
  it when checking a live or paper `run` against a `backtest` on a wick- or
  bar-sensitive strategy, since `run` reads venue bars directly without
  `bar_flags`. Stored bars are never changed.
- **`--bars-from-database`** replays only the bars the database holds, for
  history the provider no longer serves: Kraken's API keeps only the newest
  720 bars of each pair, so older years come from its downloadable archive.
  A database that starts after the warm-up (a pair listed later), ends
  early (a delisting) or has gaps is replayed as it is, not topped up from
  the provider; a pair with no bars in the range is replayed without any
  (logged). Only bars are affected: `--fill-timeframe` bars come from the
  database too, while quotes and `--quotes-from-trades` work as without it.
  Symbol info still comes from the provider. A pair the provider answers it
  no longer lists (Kraken's REP/USD and EOS/USD) gets lots and ticks of
  1e-8 and no minimum, with a warning, if the database has bars for it at
  any time, in the range or not; with none it is the provider's error, as
  a mistyped symbol would be. This is for crypto: a stock Schwab no longer
  knows stays an error. It needs a `[database]`.
- **Fills.** Without recorded quotes, each bar is walked as open, the
  extreme nearer the open, the other extreme, close, and a resting stop or
  limit trades at its own price on the way. An order a strategy places on a
  bar's close (a market buy after a crossover, a target or time exit) trades
  at the next price replayed, since a signal computed from a close cannot
  also be filled at it: the next bar's open, the next session's open if the
  market has closed, or with recorded quotes the next quote. One placed on
  the last close replayed never fills. A buy that gaps above the funds the
  account has free is cancelled at the fill. `--fill-at-close` fills these
  orders at the close instead, the optimistic model of earlier versions.
  Orders placed elsewhere (in session hooks, on quotes, after a fill inside a
  bar) trade at once, as do immediate-or-cancel and fill-or-kill orders, which
  are decided against the quote they are placed on unless delayed by
  `[paper] order_latency_ms` or `--fill-delay`.
  Which extreme of a bar came first is a guess (the nearer one), so a bar
  that reaches both an entry and its stop is decided by it.
  `--fill-timeframe 1m` walks 1-minute bars for the venue instead, so the
  path within each strategy bar is the recorded one; the strategy still
  sees only its own bars. A strategy bar with no 1-minute bars inside it
  (before the provider's 1-minute history, or a gap) is walked whole, and
  the report counts those. Not for a strategy that takes quotes, which
  fills on them.
  The bars of all the symbols that close at the same time are walked side
  by side: every open, then each third of the bar in turn (a symbol
  falling back to a coarser bar steps at that bar's own thirds alongside
  the others), before the strategy sees any of them. So no price is
  replayed after a later one, and an order placed when one symbol's order
  fills (a rebalance's buys, once its sells are in) meets the other
  symbols at that time. Bars of several timeframes that close together
  reach the strategy finer first.
  `--fill-delay 4h` (with `--fill-timeframe` and not `--fill-at-close`; a
  fixed timeframe such as `1h`, `4h` or `12h` that is a whole number of
  `--fill-timeframe` bars and shorter than the strategy's timeframe) holds
  the orders placed on a strategy bar's close for that long, then fills
  them at the first price walked at or after the close plus the delay,
  still sized from the close. Orders placed after them, such as a buy
  placed on a held sell's fill, are not held again, so the whole rebalance
  trades at the one time. An immediate-or-cancel or fill-or-kill order
  placed on the close is held too, and decided against that price. On a
  market that closes, the delay counts open-market time on intraday bars
  (one ending at or after the session's close fills at the next open),
  and `--fill-delay` is refused when the strategy's bars are daily or
  longer, since those close while the market is shut and place their
  orders at the next open. `[paper] order_latency_ms` instead delays every
  order, each in turn, and adds on top of `--fill-delay`.
- **The backtest summary** values every balance in the quote asset after
  each quote (at its mid, or the last trade when a side is missing) or, for
  a strategy without quotes, each bar close:

  ```
  summary (USDT), 2026-10-30T17:50:23.391Z to 2026-10-31T17:49:00.000Z
    start equity   12465.73
    end equity     12560.242185
    return         +0.76% (+94.512185)
    hold start     12570.79  (the starting balances valued at the end)
    vs hold        -10.547815
    max drawdown   -0.70% (-88.634435, 2026-10-31T01:37:45.765Z to 2026-10-31T04:55:35.511Z)
    realized       +88.45651371
    unrealized     +6.05567129
    fills          1172 (495 buy, 677 sell; 1172 maker, 0 taker)
    volume         55314.00937
    fees           0
    closing fills  677, 440 won (64%)
    markouts       against the mid, fees not included
      at the fill  +1.37 bps (+7.589135, 1172 fills)
      1 s          -1.02 bps (-5.617535, 1172 fills)
      10 s         -1.21 bps (-6.711875, 1172 fills)
      1 min        -1.30 bps (-7.209975, 1172 fills)
      5 min        -1.99 bps (-11.002845, 1170 fills)
      at the end   -1.91 bps (-10.547815, 1172 fills)
    ZEC/USDT  1232.865 -> 1285.395; held 1.711 .. 2.406 ZEC (start 2, end 2.009)
  ```

  - **vs hold** is the end equity less what the starting balances alone are
    worth at the end: what trading added beyond holding them. Read it before
    the return, which on a day the price moves is mostly the move.
  - **max drawdown** is the largest fall from a peak, checked at every price.
  - **realized** is average cost, fees included, with the starting holding
    given the first mark as its cost basis; **unrealized** is the rest of the
    change in equity.
  - **closing fills** are sells of something held and buys covering a short,
    and **won** those that realized more than zero: the rule the risk gate
    counts losing sells by.
  - **markouts** split what the fills made: for a buy, (the mid then - the
    price) * quantity, the reverse for a sell, in quote asset and in bps of
    the fills' volume. **at the fill** is against the mid before the fill:
    the spread captured. The fall from there to 1 s, 10 s, 1 min and 5 min
    is adverse selection, the price moving against the fill; above, quotes
    2 bps wide captured +1.37 bps and lost it within a second. **at the end**
    is what the fills made in all, equal to vs hold plus the fees, so what
    it gains after 5 min is the inventory riding the price rather than the
    quoting. A fill closer to the end than a horizon is left out of it.
  - The summary needs the symbols to share a quote asset, and every starting
    balance to be that asset or a symbol's base; otherwise it is skipped
    with the reason.
  - `--equity-csv FILE` also writes the equity curve: a row when every
    balance first has a price, then one every `--equity-interval` from
    `--from` (default `1m`; `1h` or `1d` keeps a backtest of years small),
    and a last one at `--to`: `time`, `equity`, `hold_equity`, and
    each symbol's mark and base asset held. A path that cannot be written is
    refused before anything is loaded.
- **`--random-entries N`** is a random-entry baseline: after the backtest,
  the strategy runs N more times over the same data with its entry signal
  replaced by a coin flip, and the real run is ranked among them. It asks
  whether the entry adds anything beyond the exits, the filters and the
  market's drift.
  - Only the entry is random. The strategy is asked at every bar where it
    could enter (flat, nothing working, its filters passing), and its own
    exits, stop and sizing stay. `mean_reversion`'s filters are
    `trend_sma` and, with `atr_stop`, an ATR giving a stop above zero; the
    RSI and Bollinger conditions are the signal replaced.
    `squeeze_breakout`'s filters are `trend_sma`, not being in the closing
    window with `flatten_at_close`, and, with `atr_stop`, a Keltner ATR giving
    a stop above zero; the prior-squeeze and widening upper-band breakout
    conditions are the signal replaced. `ma_crossover` has
    no filter: every flat bar with both averages known. A random entry made
    without a cross up leaves on any bar with the fast average under the
    slow one, not only on the cross down: it can start under, where a cross
    down would wait for a cross up first. An entry on a cross up keeps the
    cross down, so the real run is unchanged. Other
    strategies (`breakout`, `trend_ensemble`, `momentum_rotation`) are
    refused for now.
  - The coin's chance is the real run's rate: its signals over the bars
    where it could have entered. A random run enters about as often per
    bar it is flat, but, holding for different lengths, not exactly as many
    times; the report gives the positions each opened (the real count and
    the random runs' mean, and how many random runs opened none). A signal
    can open none, such as an order the risk gate refuses.
    An entry due at the next open (a bar closing while the market is shut)
    is asked again on each flat bar before the open, as the real signal
    must still stand then.
  - `--seed N` (default 1) seeds the coin; the same seed gives the same
    runs. The strategy's logs are muted during the random runs (errors
    still show).

  The report, after the summary (the numbers are illustrative):

  ```
  random entries (100 runs, seed 1): an entry on 4.12% of the bars where the strategy could enter (its 31 signals in 752 bars); filters, exits and sizing its own
    return         real +12.34%; random median +3.21%, 5th to 95th percentile -8.10% to +14.20%
    real beats     83.5% of the random runs (ties count half)
    max drawdown   real -10.20%; random median -12.30%
    entries        real 31; random mean 30.4
  ```

  Percentiles interpolate between the nearest runs. A run that cannot be
  summarized fails the command.
- **`--sweep KEY=V1,V2...` and `--walk-forward TRAIN:TEST`.** `--sweep`
  replaces `[strategy]` keys with each candidate value and replays the
  loaded bars and quotes once per combination, printing one table of
  summary figures and markouts (`0s`, `1s`, `10s`, `1m`, `5m` and `end`,
  in bps against the mid when fills have markouts; `-` when a horizon has
  none). Repeat `--sweep` for a multi-parameter Cartesian grid in row-major
  order; bracket array-valued parameters such as `trend_ensemble`'s
  `lookbacks` (`--sweep "lookbacks=[5,10,20],[20,55]"`).
  - Every combination is built and checked up front (unknown keys, invalid
    values, calendar timeframes and incompatible fill options fail before
    opening the database or provider), and `LoadReplayData` runs once over
    the union of all combinations' symbols, timeframes (plus
    `--fill-timeframe`), quotes and warmup lengths. Strategy logs are muted
    to errors during the replays, equity curve sampling is off, and
    `--sweep` cannot be combined with `--equity-csv` or `--random-entries`.
  - Candidates are ranked on `vs hold` (`end_equity - hold_equity`, equal
    to net P&L on all-cash runs and stripping inventory drift on
    `market_maker`; excess return over hold when a symbol sweep mixes quote
    assets); ties prefer runs with fills over 0-fill runs, then lower
    `max_drawdown_fraction` (and `max_drawdown` when the quote asset is
    shared), then earlier grid order.
  - `--walk-forward TRAIN:TEST` (with `--sweep`; positive fixed durations
    in `s`, `m`, `h`, `d` or `w`, such as `1d:1d` or `7d:1d`) steps by
    `TEST` across `--from..--to`: each fold tunes the grid on `[t, t +
    TRAIN)`, picks the top-ranked candidate, and evaluates it out-of-sample
    on `[t + TRAIN, t + TRAIN + TEST)`, reusing the single loaded replay
    source so earlier bars warm up each window. Each window is a backtest of
    its own: it starts flat with the `[paper]` balances, and what a test
    window still holds at its end is valued there, not carried into the
    next, so a strategy that holds for longer than `TEST` is measured on
    pieces of its trades. A fold whose train or test window replays nothing
    (a weekend or holiday on a market that closes) for any combination is
    skipped and listed under the table; the command fails only if every
    fold is. A plain `--sweep` fails if any combination replays nothing. Ranges
    shorter than one `TRAIN + TEST` fold are refused; a trailing remainder
    shorter than `TEST` is noted and left out. The report prints one row per fold (chosen
    parameters, in-sample `vs hold`, and out-of-sample summary and
    markouts) followed by the aggregated out-of-sample `vs hold`,
    compounded return, worst fold drawdown, fill counts and volume-weighted
    markouts.
- `run <strategy>` trades on live data through the paper or live venue until
  Ctrl-C or SIGTERM (a second signal exits immediately), and logs each HTTP
  endpoint's response times when it stops. If `[risk]` sets any limit, orders
  go through the risk gate, and the daily-loss count starts at startup. The
  gate is fed quotes as well as bar closes, whether or not the strategy
  takes quotes; for a bar strategy, only in the hours its bars cover (a
  backtest of a bar strategy feeds it bar closes only). Positive holdings that
  are dust (below the symbol's `lot_size`, `min_order_size`, or `min_notional`
  at the current price) are ignored by the gate's adopted/starting holdings and
  position-closing checks.
  Without `[risk]` it warns and trades unchecked in paper mode. Live mode is
  refused without `[risk]`, and on Schwab or Kraken if `live_trading = false`
  is set in `[schwab]` or `[kraken]`; Binance.US, Kraken and Schwab run live
  by default.
  Read [One trader per account](#one-trader-per-account) before a live run.
- **`run` cancels every open order first.** Before the strategy starts,
  `run` cancels every order open on the `[general] symbols` (with
  `[[strategies]]`, the slots' symbols), whoever placed
  it, and logs the IDs it cancelled. If the cancel fails, `run` exits without
  trading. See [One trader per account](#one-trader-per-account).
- **On stop, `run` cancels entries and keeps exits.** Before the strategy's
  `OnStop`, `run` cancels the orders open on its symbols that would open or
  add to a position (a breakout's buy-stop, a resting buy) and leaves those
  that close one: sells up to what is held when long (buys when short),
  stops first, with the two legs of a one-cancels-other pair (`OrderStatus::
  oco_id`) kept or cancelled together and their quantity counted once. So a
  position keeps its protective stop (and a resting OCO target paired with it)
  while nothing runs, and no entry fills unwatched. An entry that filled first
  still reaches the strategy's `OnFill`, which places its stop, before
  `OnStop`. It logs what it cancelled and what it left, and warns about a
  symbol held with no closing order left—unless that positive holding is dust
  (below `lot_size`, `min_order_size`, or `min_notional` at the current price),
  in which case the warning is suppressed and the stop summary reports a
  `dust: ...` line instead (for example,
  `dust: 0.00000995 BTC on BTC/USDT, below the 0.00001 lot`). A sell beyond
  what is held is
  cancelled. If the holdings cannot be read, it keeps every sell and cancels
  every buy. The next `run` cancels what was left before it starts, and does
  not know the position it protected: close that position or watch it.
- **Checks on venue answers and holdings.** Binance.US (`PlaceOrder` and
  `PlaceOco`), Schwab `PlaceOco` (which `GET`s the placed order), and all three
  live venues' `LookUpPlaced` recovery paths compare `order_id`,
  `client_order_id`, `symbol`, `side` and post-rule `quantity` against what was
  sent; direct Schwab `PlaceOrder` (`201` empty body + `Location`) checks a
  valid non-zero order ID (and body fields only if echoed), and direct Kraken
  `AddOrder` checks `txid` count/format (and `cl_ord_id` if echoed) without
  adding extra per-order `GET` round trips. On mismatch, the venue and
  `RiskGatedVenue` log an error, cancel active orders best-effort, and halt new
  entries on that symbol for the rest of the run (`RiskGatedVenue::HaltSymbol`).
  Live `GetFills` skips any trade row with impossible numbers (`price <= 0`,
  `quantity <= 0`, `fee < 0` or empty/invalid IDs), logging an error and
  emitting `util::Notice` once per bad fill ID so polling and `CatchUpFills`
  never wedge; order parsers fail closed on impossible order fields, and
  `Runner::DeliverFill`, `RiskGatedVenue::CatchUpFills`, `SpotBook::OnFill` and
  `SingleOrderPosition::OnFill` retain defense-in-depth checks and log
  cumulative overfills. Orders acknowledged as `kFilled` are watched until
  their fills arrive; after 3 empty fill polls the runner warns once, checks
  `GetOrder(symbol, order_id)`. If the venue confirms it filled, the fills are
  late, not lost: it logs an error once and keeps waiting for them (ending it
  would hand the strategy a late fill for an order it was told had ended). If
  the venue answers `kNotFound`, it ends the order with a synthesized `kExpired`
  update, as it does after 3 consecutive `kNotFound` lookups on an order that
  left `GetOpenOrders`. When `PlaceOrder` or `PlaceOco` ends without a
  definitive answer (`Error::MayHaveTakenEffect()`), `Runner` and
  `RiskGatedVenue` alert immediately (`error` and `util::Notice`), hold new
  entries on that symbol while still allowing position-reducing exits, stops,
  closing OCOs and cancels (without shorts, every sale), and check the venue on
  each poll (matching client order IDs on Binance.US and Kraken, and on Schwab,
  which has none, an order with the same details created within 5 minutes of
  the placement) for up to `unanswered_order_polls` (default 3) before alerting
  again and releasing the hold. A Schwab slot left unclaimed is kept for a day
  to claim a late fill, but never for an order created later than that
  window, so a manual order of the same size is not taken for it.
  Every 5 minutes in `run` (when no immediate
  order is settling), the runner compares the strategy's expected base-asset
  holdings (plus any un-adopted starting balances) against `GetBalances()` /
  `GetPositions()`; if a drift exceeds `lot_size` plus fee slack, it re-polls
  fills once first (skipping the check if a resting quote filled in between),
  then warns on the first unexplained drift and alerts (`error` and
  `util::Notice`) if it persists on the next check.
- With `[recording] enabled = true`, `run` stores its placed orders
  (`run_orders`), fills, P&L snapshots and response times as it goes, and tags
  Binance.US and Kraken client order IDs with `run_id` and a 4-character
  per-process tag (`kst-<run_id>-<tag4>-<n>`); see
  [database.md](database.md#recording-a-run).
- `run` warns when the quotes of a symbol whose strategy takes quotes have gone
  quiet for 2 minutes of open market time (nights and weekends do not count).
  For any strategy, `[risk] max_quote_age_ms` refuses new positions in a symbol
  without usable quotes, and has paper orders wait for a new one (see
  [configuration.md](configuration.md)). `run` also warns when a
  live venue timestamp (an advancing quote `exchange_time`, or a quote
  timestamp in the local future, or a pushed execution fill) is more than 5 s
  ahead of or behind local receipt time (the fill poll and the daily-loss
  count reach 30 s before startup, `Runner::kFillStartLead`, for the run's
  own orders' fills a venue whose clock is behind ours stamps early, and
  ignore other fills there; a local clock further ahead than that makes them
  miss such a fill; initial resting quote snapshots are ignored unless in the
  local future), logs
  an error when no quote has come for any symbol for 5 minutes of regular open
  market time (`stream` does too) or when a daily (or longer) bar is 30
  minutes late, and logs when each returns; see
  [configuration.md](configuration.md#alerts). With `[alerts] heartbeat_slug`
  and `heartbeat_ping_key` configured, `run` (and `stream --store`) also pings
  the dead-man's-switch heartbeat while its loop keeps turning; check Discord
  and the heartbeat beforehand with `kestrel_app -c config/kestrel.toml alert`
  and `kestrel_app -c config/kestrel.toml alert --heartbeat`. Every stream
  pings its WebSocket every 20 s and reconnects one whose reply does not come
  back by the next ping; Kraken's quote, bar and executions streams and
  Schwab's streamer also reconnect a connection that has sent nothing, not even
  a heartbeat, for 60 s. `run` logs stream reconnects as they happen and logs
  a stop summary of reconnects, conflated quotes and dropped bars (counting a
  shared `SchwabStreamer` connection once across its quote, bar and execution
  subscriptions), followed by any `dust: ...` holdings left on its symbols;
  `stream` and `stream-bars` log their reconnect count when
  they stop.

The strategies, with their parameters, are described in
[strategies/](strategies/README.md), and the risk limits in
[configuration.md](configuration.md#risk). To write your own strategy, see
[writing-strategies.md](writing-strategies.md).

### Several strategies at once

With [`[[strategies]]`](configuration.md#strategies-several-strategies-in-one-process)
in the config, `backtest` and `run` take no strategy name and run every
slot in one process, over one data source, venue and risk gate:

```sh
./build/kestrel_app -c config/two.toml backtest --from 2026-01-01 --to 2026-11-01
./build/kestrel_app -c config/two.toml run
```

- **Refused, with exit code 2:** a strategy name beside `[[strategies]]`, no
  name without it, and `--sweep`, `--walk-forward` or `--random-entries`
  with `[[strategies]]`.
- **What each slot sees.** Each symbol and timeframe is subscribed to once,
  and each slot gets only its own: the bars of its symbols (its warmup's
  worth), their quotes if it takes quotes, and its own timer. Events with
  the same time reach the slots in the order declared. A slot's venue shows
  and cancels only its own symbols' open orders, and passes it only their
  fills and order updates; with `[recording]`, its client order IDs carry
  its own `run_id`. Its cash is shared with the slots on the same quote
  asset (see [Sharing the
  cash](configuration.md#strategies-several-strategies-in-one-process)).
- **`run`** takes the live run lock (see [One trader per
  account](#one-trader-per-account)), and cancels open orders at startup,
  on every slot's symbols. On stop, each slot's entries are cancelled and
  its exits kept, as for one strategy. With `[recording]`, each slot is a
  run of its own in `runs` (its label as the strategy, its own symbols), so
  the [daily report](#the-daily-pl-report) has a line per slot, and the
  account's fills are synced once for them all. Alerts and the start and
  stop messages name the slots by their labels, joined by commas.
- **`backtest`** needs each slot's symbols to share one quote asset. It
  prints the fills, tagged with their slot (`2026-10-12T00:00:00.000Z
  [trend] BTC/USDT buy ...`), then the account's positions, balances and
  summary as for one strategy (`--equity-csv` writes the account's curve),
  and then a section per slot, in the order declared:

  ```
  slot zec_bo (breakout, USDT, allocation 5000)
    realized       -1063.70709774
    unrealized     -21.74436
    net pnl        -1085.45145774 (-21.71% on allocation)
    fills          749 (375 buy, 374 sell; 0 maker, 749 taker)
    volume         699068.02649
    fees           139.81360774
    closing fills  374, 178 won (47%)
    markouts       against the mid, fees not included
    ...
    ZEC/USDT  ...
  ```

  A slot's figures are those of its own fills and symbols, read as in the
  account's summary; `net pnl` is realized plus unrealized, the latter
  marked from each position's average cost, so the slots' net P&L can
  differ from the account's return in the last decimal places. With no
  `allocation` the section has no return on it. When the slots' quote
  assets differ, the account's summary prints as unavailable, with the
  reason, and each slot's section still prints.

## Paper runs that survive a restart

```toml
[paper]
account = "btc-breakout"
```

With `[paper] account`, a paper `run` keeps its account in the `[database]`
(`paper_accounts`): balances, positions with their cost and realized P&L, and
an open short's collateral and borrow fee. A name not used before opens a new
account from `initial_balances`; one that exists is taken up where it stood,
however the last run ended (`kill -9` and a power cut included). `run` says
which at its start, and posts it to the alerts when it resumed.

- **What is kept.** Every fill is saved, in one transaction with its `fills`
  row (when `[recording]` is on), before the strategy hears of it, so none is lost or counted twice. If
  the database cannot be reached the run trades on and tries again every 5
  seconds, with an alert: a restart before it succeeds undoes the trades
  since.
- **Orders are not kept.** As on a live venue, a run starts with none open,
  and the strategy places its stop (or its stop and target) again.
- **A stop passed while nothing ran** fills at the first quote, as after a
  gap, at a worse price than the stop. If the price has come back by then the
  trade goes on, except that `breakout` sells if the last bar missed closed
  past its stop or target. A resting target the price is still past sells at
  the first quote too, or at the open if the run started while the market was
  closed and a quote from the last minute says so.
- **Strategies** that carry on: `noise_breakout`, `breakout`,
  `trend_ensemble` and `momentum_rotation`. The others are refused with
  `account`. Bars that closed meanwhile count as held and move the trail. A
  rebalance `trend_ensemble` missed waits for the next bar, and
  `momentum_rotation` starts its `rebalance_bars` count again, so it
  rebalances at the next bar. An entry signal missed is not taken late:
  `breakout` drops a setup whose entry price was passed. `noise_breakout` does
  not know of a futures roll that happened while it was down, so it does not
  skip the two sessions after it.
- **`[risk]` counters** go on too: the day's loss and orders, the losing
  streaks, the peak equity, and a halt (`max_drawdown_close`), which for an
  account lasts until another account name is used. They are saved every 5
  seconds: after a crash the fills since are counted from the account, but
  up to 5 seconds of order counts and peak equity are lost.
- **Cash only.** `initial_balances` cannot hold a coin or share the run
  trades: `run` refuses it with `account`.
- **Refused**, rather than started afresh: an account that cannot be read, one
  another process is running, one opened with a different provider, strategy
  (or slot labels), `initial_balances`, `default_quote_asset` or
  `allow_short`, and one holding a symbol the run does not trade. Fees,
  slippage and the strategy's own settings may change between runs. A strategy
  that finds a position its saved trade does not explain logs an error and
  does not trade. A run that fails before it is ready to trade leaves the
  account as it was, and is not one of its runs in `report`.
- **One process at a time.** After the database restarts, a run takes its hold
  on the account back within a minute. If another process took it before
  that, the first run finds out then, or at its next fill: it raises an alert,
  trades no more and saves nothing more. Until then both save the strategies'
  notes and the `[risk]` counters, so do not start a second run on an account
  in use.
- **Recording.** Each start is a `runs` row of its own, linked by
  `paper_account_id`. Its P&L counts from when the account was opened, and
  `report` shows the runs as one.
- **Changing the symbols.** One that is flat can be taken out of a run; what
  it realized then no longer counts in a strategy's `allocation`, or in the
  recorded P&L of its `[[strategies]]` slot.

To start over, use another name.

## The daily P&L report

`report` reads the recorded runs from the `[database]`, not from the
processes, so a process that died still shows, and ten runs make one message,
not ten. It covers the 24 hours up to the moment it runs. Only runs recorded
with `[recording] enabled = true` are in the database, and a run must write a
P&L snapshot at least hourly (`pnl_interval_ms`, by default every minute; not
0) or it is reported as stale.

```sh
./build/kestrel_app -c config/kestrel.toml report          # print it
./build/kestrel_app -c config/kestrel.toml report --post   # post it to Discord
```

Any config with the `[database]` and the secrets file will do: `report` never
contacts the venue, so the provider, mode and symbols do not matter. `--post`
needs `[alerts] report_webhook_url` (see
[configuration.md](configuration.md#alerts)), a webhook of its own so the
reports do not bury the error alerts. Each message is headed with `[alerts]
name` (the config file's name by default), so name the machine or database
there. With `[alerts] enabled = false`, `--post` prints the report instead.
`report` opens the database as every other command does, applying any
pending migrations first, so the role it connects as needs the same rights as
`run` and `init-db`; a read-only role fails.

```text
kestrel: daily P&L report
24 h to 2026-12-04 00:00Z: 2 going (1 live, 1 paper), 1 stale
#44 market_maker ZEC/USDT (binanceus live): day -0.42 (r +1.10 u -1.52), start +3.05 (r +6.20 u -3.15), 212 fills (105 buy 107 sell), pos 1.8
#41 trend_ensemble BTC/USD (binanceus paper): day +15.76 (r +12.50 u +3.26), start +30.76 (r +22.50 u +8.26), 3 fills (2 buy 1 sell), pos 0.015, held day +5.00% start +25.00%
#40 breakout ETH/USD (kraken paper): STALE, replaced by #45, no P&L snapshot since 2026-12-03 14:02Z (10 h ago), start +3.10 then
r realized, u unrealized, in the quote currency; held: the pair's own price change (paper runs)
```

- **Venue.** A live run's venue, or for a `paper` run the provider whose
  data it trades on (`binanceus paper`, `kraken paper`). Paper runs recorded
  before Dec 6 2026 show `paper paper`: they recorded the paper venue's own
  name. A stale one of those is still matched with its restart (`replaced
  by`) on any provider.
- **Which runs.** Every run whose `runs.ended_at` is NULL, and every run that
  ended in the 24 hours (`, ended <time>` after its name), so a run's last day
  is still reported. Going runs come first, then the ended ones, then the
  stale ones; within each section, `live` runs come ahead of `paper` runs and
  then by run ID, and any section mixing modes splits its count (`2 going (1
  live, 1 paper)`).
- **Stale.** A crashed run leaves `ended_at` NULL too, so a run with no
  `pnl_snapshots` row in the last hour (or, before its first snapshot, started
  over an hour ago) is listed as stale instead, with its last snapshot and its
  P&L then. The threshold is fixed: `runs` does not record the run's
  `pnl_interval_ms`. A crashed run stays stale beside its restart for 7
  days, so when a later run of the same strategy, venue, mode and symbols
  started after it went silent, the stale line names it (`replaced by #45`).
  The symbols are those in each run's newest snapshot, which lists only
  symbols with a position or a mark, so a restart of a multi-symbol run is
  matched only once it has priced all of them; a run with no snapshot at
  all has no known symbols and is never matched. A
  run silent for over 7 days is only counted, in one line with the run IDs,
  and nothing more of it is read, so old crashes do not fill every report.
- **Continued paper runs.** Runs on one saved paper account (`[paper]
  account`) are one line, the newest run's, marked `continues #44`: its P&L,
  marks and fills are of them all, `start` counting from when the account was
  opened.
- **P&L**, grouped by quote currency from `pnl_snapshots` (bare equity tickers
  default to `USD`), rounded to 2 decimals for fiat and USD-pegged quote
  assets (`USD`, `USDT`, `USDC`, ...) and 2–8 decimals for non-fiat quote
  assets (`BTC`, `ETH`, ...): `day` is the change since the newest snapshot at
  or before the 24 hours began (or `start` when the run has no snapshot from
  before then), and `start` is the change since the run began. On a `paper`
  run, `start` is measured from `0` realized and `0` unrealized at `t = 0`
  (paper carries no external inventory), so fills before the first snapshot
  are included in full. On a `live` run, `start` is the change in both
  realized (`r`, net of fees) and unrealized (`u`) P&L since the run's first
  snapshot (`latest - first`), conserving `r + u` so earlier gains or losses
  on carried-in account positions are excluded even when sold before the first
  snapshot (and any trades before that first snapshot fall before the
  baseline). A symbol with no mark at a snapshot has `0` unrealized P&L
  there, so a position unmarked at the baseline puts its whole unrealized P&L
  into the change once marked.
- **Fills**: the run's fills in the 24 hours. **Position** (`pos`): the
  quantity held at the last snapshot, per symbol when there are several, or
  `flat`; for an ended run, `pos at end` or `flat at end`, since what the
  account did after the run stopped (a closing order placed by hand, say) is
  not the run's. On a `live` run, what remains of what the account already held
  when the run started is noted, as in
  `pos at end 0.00026985 (0.0000199 carried in)`: an earlier run's fee dust, or
  coins bought by hand. It is the quantity at the run's first snapshot (an
  interval after the start) less the run's own fills up to then (net of
  positive fees taken in the coin itself), capped by the lowest quantity across
  the run's snapshots up to the report (so closing or reducing a carried-in
  position clears or lowers the note even when the run buys again later).
  Because `fills.fill_time` comes from the venue's clock and `snapshot_time`
  from the local clock, a fill right around the first snapshot can fall on the
  other side of that boundary in either direction: a late poll or lagging venue
  clock can subtract a buy not yet in the snapshot (clamped at zero) or miss a
  sell's reduction, while a leading venue clock can leave an early buy
  unsubtracted (false-positive `carried in` until the position dips or closes)
  or an early sell uncredited.
- **Held**, for paper runs: the pair's own price change over the day and since
  the run's first mark, to compare the strategy with holding the pair. The
  marks are the run's own (`pnl_snapshots.mark_price`). The day runs from the
  mark at the day's baseline snapshot, or from the first mark when the run has
  no snapshot from before the day began; with neither it shows `?`.
- The report shows P&L, never the account's size: no equity or balances.
  Like the alerts, it is masked before it is printed or posted (see
  [configuration.md](configuration.md#alerts)).
- Discord takes 2,000 characters a message, so a long report goes as several
  messages, `part 1 of 3` and so on, a second apart, never splitting a line.
  A failed post is retried three times (a rate limit or an outage), then
  `report` exits with 1. The parts already posted stay posted, so running it
  again repeats them.

### Running it daily

`report --post` is meant for a timer on the machine with the database. With
systemd, a service and a timer (the user, paths and config are examples):

```ini
# /etc/systemd/system/kestrel-report.service
[Unit]
Description=Kestrel daily P&L report
Wants=network-online.target
After=network-online.target postgresql.service

[Service]
Type=oneshot
User=kestrel
WorkingDirectory=/home/kestrel/kestrel
ExecStart=/home/kestrel/kestrel/build/kestrel_app -c config/kestrel.toml report --post
```

```ini
# /etc/systemd/system/kestrel-report.timer
[Unit]
Description=Kestrel daily P&L report, at midnight UTC

[Timer]
OnCalendar=*-*-* 00:00:00 UTC
# Run at boot if the machine was off at midnight.
Persistent=true

[Install]
WantedBy=timers.target
```

```sh
sudo systemctl daemon-reload
sudo systemctl enable --now kestrel-report.timer
systemctl list-timers kestrel-report.timer   # when it runs next
sudo systemctl start kestrel-report.service  # post one now
journalctl -u kestrel-report.service         # what it logged
```

Each report covers the 24 hours before it runs, so a timer at a fixed time
gives days that follow on from each other; one run late (`Persistent`, after
the machine was off) overlaps the next report's day.

## Live trading on Binance.US

These commands talk to the live account (`mode = "live"`, with the Binance.US
credentials set; see [configuration.md](configuration.md#credentials)). None
of them is needed for paper trading.

### One trader per account

**Kestrel presumes it is in control of the account's orders while `run` is
running.** It cancels whatever is open on its symbols when it starts, and the
strategy, the order tracking and the risk gate only know about the orders the
strategy placed. Any other order on the account can interrupt the strategy:

- it holds funds the strategy expects to use, so the strategy's own orders can
  be refused for an insufficient balance;
- its fills change the balance without the strategy or the risk gate counting
  them, so position limits, inventory and the recorded P&L are wrong;
- a second process placing orders (another Kestrel, another bot, the website,
  `kestrel_app order`) is cancelled the next time `run` starts, and can trade
  against the strategy's own quotes while it runs.

So while `run` is trading live, do not place orders on its symbols by any other
means, including a second `run` on the same symbol or base asset, and use a
separate account (or sub-account) for anything else. On a single host (processes
sharing `$KESTREL_RUN_LOCK_DIR`, `$XDG_RUNTIME_DIR/kestrel`, or
`/tmp/kestrel-locks-<uid>`), `run` in live mode holds an advisory file lock
(`flock`) per `(provider, account, symbol)` and per pair base asset (blocking
shared-base combinations such as `BTC/USDT` and `BTC/USD` on the same account)
before touching the venue. That file lock is host-local: it does not span
separate machines (e.g. WSL vs. `cpp-dev`) or containers without a shared lock
directory. Across hosts, `OwnedOrders` in the runner and risk gate is the guard
for fills—matching live fills to orders placed or adopted by this run and to
client order IDs this process generated (`OwnsClientOrderId()`: the run form
`kst-<run_id>-<tag4>-<n>`, or the random-tag form it falls back to,
`kst<tag5><n>` on Kraken and `kst-<tag8>-<n>` on Binance.US) via a cached
one-shot `GetOrder(symbol, order_id)` lookup, and ignoring foreign fills with a
warning.
However, holdings reconciliation compares account-wide base balances, so two
runs on one account sharing a base asset across hosts (such as `BTC/USDT` and
`BTC/USD`), or manual orders on that coin, will still cause balance-drift
alerts, lock funds, and have open orders on `[general] symbols` cancelled on
the next `run` startup. `breakout`, after an order that got no
answer, adopts or cancels any open order on its symbol that it does not
track. Orders on
symbols not listed in `[general] symbols` are not cancelled, but they still
share the account's balances. The read-only `account` command is safe to use
at any time.

Also mind what was on the account before `run` started. Spot venues report no
positions in `GetPositions`, and the two parts of a run treat the coins the
account already holds differently, by design:

- **The risk gate limits only what the strategy holds.** It counts what fills
  during the run, and the coins the strategy takes over at its start as its
  own (`adopt_holdings` in `trend_ensemble` and `momentum_rotation`, and the
  position `market_maker` carries over in its saved state), but never coins
  the strategy does not claim (`market_maker`'s starting inventory among
  them, which it quotes around but did not buy):
  `max_position_notional`, `max_loss_per_position`, `max_drawdown` and
  `max_drawdown_close` do not see those, so such a holding that is below its
  cost is never closed at market by the gate, and selling it does not count
  towards `max_daily_loss`. A halted gate will not let those coins be sold
  either (`order --no-risk` can). This is a deliberate choice: the gate must
  never trade coins the strategy did not buy or adopt.
- **What the strategy adopts, the gate counts like what it bought.** Once
  `OnStart` has run (or at the strategy's first order in it), the runner gives
  the gate what the strategy reports having adopted beyond the venue's
  positions (a venue that reports positions, Schwab or the paper venue,
  counts those already). Their cost is the one the recorder works out below,
  from `account_fills` (so with a `[database]`, on a live spot venue): a
  restarted run then measures as one that never stopped. Without
  `[recording]`, a gated live spot run with a `[database]` whose strategy can
  adopt holdings (`adopt_holdings`, or `market_maker` keeping state without
  `reset_state`) still connects at startup, applies migrations and syncs
  `account_fills` from the venue for this (if the database cannot be reached,
  it warns and uses the startup price). `max_loss_per_position` and the
  drawdown limits can close them, their sale counts towards `max_daily_loss`
  against that cost, and a halted gate lets the strategy sell them. Taking
  them over is not a fill: it adds nothing to the day's loss or order counts.
  Without that history (no `[database]`, it could not be read, a venue with
  none, or coins `account_fills` does not explain), those coins are counted at
  the startup price, with a warning: a loss on them before the restart is then
  forgiven. The gate's peak equity still restarts at their cost on each start,
  so a gain given back before a restart is not counted by `max_drawdown` or
  `max_drawdown_close`.
- **The P&L recorder uses their real cost basis.** At the start of a live spot
  run with `[recording]`, Kestrel first syncs `account_fills` from the venue
  (as `account --store` does, from 7 days back for a symbol never synced; a
  failed sync is logged and the stored history used), replays it for the run's
  coins, and reconciles each coin against `GetBalances()`. Coins beyond what
  the history explains (transfers in, buys before the first sync, and coins
  bought on a pair not in `[general] symbols`, such as ZEC bought with BTC
  beside a ZEC/USDT run, even ZEC/USD beside ZEC/USDT) are valued at the
  startup market price, or left out of the basis if there is none; pairs
  listed in `[general] symbols` that share the coin share its balance, each
  keeping its own replayed cost;
  coins missing from the wallet are cut from the replayed holding. Each
  mismatch is logged as a warning, or at info for dust worth under 1 of the
  quote currency. Selling a starting holding then records its real profit or
  loss rather than the whole sale price. If the history cannot be read, the
  recorder starts with no holdings (a warning); with no `[database]` at all,
  the wallet is reconciled against an empty history, so every coin starts at
  the startup market price.

Strategies that track only their own orders (`ma_crossover`, `breakout`,
`squeeze_breakout`)
ignore pre-existing coins unless the strategy adopts them (`adopt_holdings`,
`market_maker`): use an empty account or sub-account unless the strategy is
meant to hold them.

If `run` dies without stopping cleanly (a crash, `kill -9`, or a second
Ctrl-C), all its strategy's orders stay open, entries too, until the next
`run` cancels them;
`cancel --all --confirm` clears them by hand.

A cancel clears the order book, not history. An order that filled moments
before the cancel has already moved its fill into history, and the next `run`
starts from its position and balance without an `OnFill`. On a live spot
venue, the startup `account_fills` sync (with `[recording]`, or with `[risk]`
and `[database]` when the strategy can adopt holdings) brings that fill into
the starting cost basis: the P&L recorder counts it when `[recording]` is on,
and the risk gate counts it if the strategy adopts the holding
(`adopt_holdings`, or `market_maker`'s carried-over position), while leaving
it outside the gate for strategies that do not adopt pre-existing coins.
Without automatic sync, `account --store` writes fetched fills into
`account_fills` by hand.

**Check the account** (read-only: nothing is placed or cancelled). This is the
way to check that live credentials work:

```sh
./build/kestrel_app -c live.toml account --days 30
./build/kestrel_app -c live.toml account --order 412845258
./build/kestrel_app -c live.toml account --store            # also sync fills into account_fills
./build/kestrel_app -c live.toml account --backfill-orders  # look up older Binance.US orders once
./build/kestrel_app -c live.toml account --check-run 42      # check run 42's fills (database only)
```

`account --backfill-orders` (Binance.US, live mode, with `[database]`) looks up
each distinct `(symbol, order_id)` in `account_fills` with `NOT order_checked`
and no row yet in `run_orders` (`GET /api/v3/order`, weight 4 each,
idempotent), recording `kst-...` orders in `run_orders` and setting
`account_fills.order_checked = TRUE` (preserving the venue's true
`clientOrderId`, or `''` if empty) so manual orders are never queried again. On
`cpp-dev`, deploy the new build, apply Migration 14 via
`build/kestrel_app -c config/kestrel.toml init-db` (or the next binary start;
zero locks on `bars`/`quotes`), and run
`build/kestrel_app -c config/kestrel.toml account --backfill-orders` (or `-c
live.toml`) once to backfill the ~197 historical orders stored so far; see
[database.md](database.md#telling-kestrels-fills-from-manual-ones-run_orders).

### Checking a run against the account

A recorded live run keeps `account_fills` synced as it goes (every
`[recording] account_sync_interval_ms`, an hour by default, and once more as
it ends; see [database.md](database.md#keeping-it-current-during-a-run)).
Afterwards, `account --check-run <run_id>` sets the run's `fills` against the
venue's fills of the run's orders, to catch fills the runner missed:

```text
run 42: ma_crossover on kraken, 2026-12-01T10:00:00.000Z .. 2026-12-01T18:00:00.000Z
fills recorded by the run: 12; account_fills of its orders: 13
account_fills on BTC/USD synced through 2026-12-01T18:00:01.000Z
matched: 11
mismatched: 1
  fill=TXID1 order=OID1: fee 0.01 (run) vs 0.02 (venue)
missed by the run (on the venue, not in the run's fills): 1
  2026-12-01T17:59:58.000Z BTC/USD sell 0.01 @ 97000 fee=0.25 USD order=OID2 fill=TXID2
not on the venue (in the run's fills, not in account_fills): 0
not synced yet (in the run's fills, after its symbol's last sync): 0
after the run ended (not counted): 0
the run's fills disagree with the venue's
```

It exits 0 when the fills agree (fills after the run ended aside) and
`account_fills` was synced through the run's end on every symbol it configured
or traded, 1 when they disagree, and 3 when they agree only as far as they were
synced: the run died, or its last sync failed or was given up on, or it has
only just ended (a sync marks its symbols 5 minutes before it started, so the
run's own last sync leaves its final minutes unchecked), so a fill made after
the last sync is not there to check. The last line then says which period is not
checked; `account --store` later makes the run verifiable. Alone it reads only
the database: no credentials, and no private call, so it is safe while a
Kraken run holds the key's nonces. Add `--store` (live mode, with the run's
venue and symbols configured) to sync first, or `--backfill-orders` on
Binance.US to look up unchecked orders first; `--store` warns if the
configuration does not cover the run. With `--store` the command also reads
the balances, positions, open orders and fills, and if any of those reads
fails it exits 1 whatever the check found. The matching rules are in
[database.md](database.md#checking-a-run-against-it).

On Kraken, `account` also prints the fees the account pays on each of the
`[general] symbols` (from `TradeVolume`), in percent and in basis points, the
unit of `[paper] maker_fee_bps` and `taker_fee_bps`, with the next volume tier:

```
fee volume: 1234.5600 USD (Kraken's 30-day volume, which sets the tier)
fee BTC/USD: maker=0.25% (25 bps) taker=0.4% (40 bps); next tier at 10000 USD: maker=0.2% (20 bps) taker=0.35% (35 bps)
```

**Check an order without placing it.** `--test` sends it to Binance's test
endpoint, which checks the signature, the key's permissions and the symbol's
filters (price band, minimum value) without placing anything. It does not
check the balance.

```sh
./build/kestrel_app -c live.toml order buy ZEC/USDT 0.002 --limit 700 --test
```

**Place and cancel for real.** `--confirm` is required, so a real order is
never sent by accident:

```sh
./build/kestrel_app -c live.toml order buy ZEC/USDT 0.002 --limit 700 --confirm
./build/kestrel_app -c live.toml cancel 412845258 --confirm
./build/kestrel_app -c live.toml cancel --all --confirm
```

An order without `--limit` or `--stop` is a market order. Orders are rounded to
the symbol's tick and lot and refused before they are sent if they fall under
its minimum size or value. Every order gets a `kst-...` client order ID unless
`--client-id` gives one, and with `--confirm` and a `[database]` the order is
also recorded in `run_orders` (`run_id` NULL; a database hiccup logs a warning
after placement rather than failing the command). A placement that times out is
never sent again: it is looked up by its client order ID instead.

**Risk limits apply to manual orders too.** With `--test` or `--confirm`, the
order goes through the risk gate with the `[risk]` limits one order can trip:
`allowed_symbols`, `max_order_notional`, `max_position_notional`,
`max_total_notional`, `max_symbol_share`, `max_open_orders` and
`max_price_age`. The loss, drawdown, order-count and stale-quote limits are
left out, since a process that places one order would only count them from
its own start. A market order is valued at the newest 1-minute bar's
close, and is refused if there is none in the last 15 minutes and a notional
limit is set. `--no-risk` skips the gate, with a warning: for an exit larger
than `max_order_notional`, say.
