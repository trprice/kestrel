# Database

Kestrel stores market data, recorded runs and the account's trade history in
PostgreSQL with the TimescaleDB extension. Prices and quantities are exact
`NUMERIC`. The database is optional: only `init-db`, `--store`, `backtest`
over stored data and `[recording]` need it.

## Setting it up

Needs `libpq-dev` to build and a server with
`shared_preload_libraries = 'timescaledb'`.

```sh
scripts/setup_database.sh --config config/kestrel.toml
```

The script (idempotent; `--help` lists options) creates the `kestrel` role and
database, enables the timescaledb extension, and creates the tables through
`kestrel_app init-db`. It runs `psql` as the `postgres` OS user via sudo, or
as whatever `--admin-cmd` / `KESTREL_ADMIN_PSQL` says for a remote server. A
password is generated for a new role and printed once (or set
`KESTREL_DATABASE_PASSWORD` beforehand).

Then add a `[database]` section to the config; see
[configuration.md](configuration.md#database). Schema migrations are applied
automatically on startup (`src/db/migrations.cpp`, append-only).

### Compression

Recorded quotes are the bulk of the database: about 320 MB a session for 33
Schwab symbols uncompressed. Where TimescaleDB offers compression, each
migration run turns it on (once) for three hypertables, with a background
policy that compresses each chunk once its whole range is old enough:

| Table | Compressed after | Segments | Ordered by |
|---|---|---|---|
| `quotes` | 2 days (1-day chunks) | venue, symbol | received time, seq |
| `market_trades` | 14 days (7-day chunks) | venue, symbol | trade time, trade ID |
| `bars` | 7 days (30-day chunks) | venue, symbol, timeframe | open time |

Compressed chunks still take inserts and upserts (a backfill, or `bars
--store` re-pulling a range), only more slowly, and read as before; rows
written into a compressed chunk stay uncompressed until the background policy
recompresses the chunk.

If compression cannot be turned on for a table, the migration run logs a
warning and goes on: the table works the same uncompressed. A connection
lost during this step does fail the command, although the migrations are
already applied and recorded; the next run turns compression on.

Compression requires TimescaleDB 2.11 or newer in the community edition.
Debian's and Ubuntu's `postgresql-NN-timescaledb` package is the Apache-only
build (`SHOW timescaledb.license` says `apache`), which has none; there (and on
builds older than 2.11) the tables stay uncompressed and Kestrel works the
same. To get it, swap in Timescale's own package once packagecloud publishes a
version for your Ubuntu codename at least as new as the `extversion` already in
the database (PostgreSQL 18 shown; TimescaleDB cannot downgrade an existing
extension, and this stops the database briefly):

```sh
sudo -u postgres psql -X -d kestrel -c 'SELECT extversion FROM pg_extension WHERE extname = '\''timescaledb'\'';'
sudo mkdir -p /etc/apt/keyrings
wget -qO- https://packagecloud.io/timescale/timescaledb/gpgkey |
    sudo gpg --dearmor -o /etc/apt/keyrings/timescaledb.gpg
echo "deb [signed-by=/etc/apt/keyrings/timescaledb.gpg] https://packagecloud.io/timescale/timescaledb/ubuntu/ $(lsb_release -cs) main" |
    sudo tee /etc/apt/sources.list.d/timescaledb.list
sudo apt update
apt-cache policy timescaledb-2-postgresql-18   # check Candidate >= extversion above
sudo systemctl stop postgresql
sudo apt remove postgresql-18-timescaledb   # the files only; the data stays
sudo apt install timescaledb-2-postgresql-18
sudo systemctl start postgresql
# Each database with the extension, first thing after the restart:
sudo -u postgres psql -X -d kestrel -c 'ALTER EXTENSION timescaledb UPDATE;'
```

Then `SHOW timescaledb.license` says `timescale`, and the next command that
opens the database logs `database: compressing quotes chunks older than 2
days` (and the same for the other two). The policy compresses the existing
old chunks at its first run; to do it at once:

```sql
SELECT compress_chunk(c, if_not_compressed => true)
FROM show_chunks('quotes', older_than => INTERVAL '2 days') c;
```

## Tables

| Table / view | Written by | Contents |
|---|---|---|
| `bars` | `bars --store`, `stream-bars --store`, `databento --store` (OHLCV schemas and rollups), and `backtest` (the bars it had to fetch) | hypertable keyed by venue, symbol, timeframe, open_time |
| `bar_flags` | `scripts/bar_flags.sql`, by hand (checked by `scripts/scan_bad_bars.sh`) | known bad bars, wick spikes and gaps in `bars`, kept beside them: one row per range of one series (venue, symbol, timeframe, start and end), `bad`, `wick` or `missing`, with the reason; see [Bad bars](#bad-bars) |
| `quotes` | `stream --store`, `databento --store` (`bbo-1s`, `bbo-1m`, `tbbo`, `mbp-1`) | hypertable chunked per day: one row per delivered quote |
| `runs`, `run_orders`, `fills`, `pnl_snapshots`, `pnl_totals`, `venue_latency`, `order_latency` | `run` with `[recording]` (and `order --confirm`, `account --backfill-orders` for `run_orders`) | one run's record, and every order Kestrel placed; see below |
| `account_fills` | `account --store`, `account --backfill-orders`, and live `run` with `[recording]` (on spot, synced and then read at startup; every `account_sync_interval_ms` and as it ends, synced) | the account's whole trade history; see below |
| `account_fill_syncs` | every sync of `account_fills` | per venue and symbol, through when `account_fills` is known complete (`synced_through`, 5 minutes before the newest successful sync started fetching) and when that sync ran; see below |
| `strategy_state` | `run`, for a strategy that keeps state | one row per key (provider, mode, strategy and symbol, e.g. `binanceus/live/market_maker/ZEC/USDT`; a `[[strategies]]` slot's has `slot/<label>/` after the mode, e.g. `binanceus/live/slot/mm/market_maker/ZEC/USDT`): the strategy's saved state as JSON, and when it was saved. `DELETE` a row, or set the strategy's `reset_state`, to start it afresh |
| `market_trades` | `trades --store`, `databento --store` (`trades`) | hypertable chunked per week: every public trade on the venue, keyed by venue, symbol, trade ID; see below |
| `databento_imports` | `databento --store` over HTTP | the import ledger: one row per finished slice, keyed by venue, dataset, symbol, target (the schema, or `rollup:` and a timeframe) and the slice's start and end; a resumed import skips what it records. Delete its rows along with the bars, quotes or trades they cover, or the import will not fetch them again (see [venues/databento.md](venues/databento.md)) |
| `screens`, `screen_rows` | `screen --store` | one row per stock screen (when it ran, what it asked for, the limits, the share of the regular session gone, `NULL` before the open), and one per symbol it looked at: kept with its `rank`, or dropped with its `reason`, and the quote and figures it saw, indexed by symbol to follow a stock across screens (see [running.md](running.md#a-stock-screen-schwab)). Deleting a screen deletes its rows |
| `schema_migrations` | every command that opens the database | which migrations have been applied |

## Market data

```sh
./build/kestrel_app -c config/kestrel.toml bars 1h 500 --store          # pull and store
./build/kestrel_app -c config/kestrel.toml stream-bars 1m 3600 --store  # stream closed bars into the DB
./build/kestrel_app -c config/kestrel.toml stream 3600 --store          # stream quotes into the DB
```

Saving bars is an upsert, so re-pulling a range is harmless. `stream-bars`
(`DataSource::StreamBars`, implemented for Binance.US klines, Kraken `ohlc`
and Schwab's 1-minute chart stream and daily poller) emits each bar once, when
it closes. Bars closed while the socket was down are not replayed; backfill
with `bars --store`.

`stream <seconds> --store` writes every streamed quote to the `quotes`
hypertable, with the merged bid/ask/last and, from Binance.US, the side that
took liquidity in the last trade (`last_taker_side`, `buy` or `sell`; NULL
from Kraken, whose ticker does not say). Quotes stored before that column
existed can take it from the trade history, by the last trade's time and
price, once `trades --store` covers their range:

```sql
UPDATE quotes q SET last_taker_side = t.side
FROM (SELECT venue, symbol, trade_time, price, min(taker_side) AS side
      FROM market_trades GROUP BY 1, 2, 3, 4
      HAVING count(DISTINCT taker_side) = 1) t
WHERE q.last_taker_side IS NULL AND q.venue = t.venue AND q.symbol = t.symbol
  AND q.exchange_time = t.trade_time AND q.last = t.price;
```

`QuoteWriter` buffers on the WebSocket thread without touching the database,
and a background thread flushes batches every 500 ms through
`QuoteStore::Append`; a failed batch is retried, with at most 100,000 quotes
buffered. At each flush, `QuoteStore::Append` takes a transaction-level
advisory lock (`pg_advisory_xact_lock`), looks up each `(venue, symbol)`'s
highest stored `seq` via `QuoteStore::LastSeq` (over the newest stored chunk's
24–48 h UTC-midnight window inside `compress_after = 2 days`, with an
in-process floor if retention dropped all rows, so steady-state flushes prune
compressed chunks), and numbers the rows monotonically before committing. Two
recorders of the same symbol therefore serialize per flush instead of
interleaving `seq` values, and arrival order survives quotes that share a
millisecond; reads (`QuoteStore::Load`) are ordered by `seq` (`QuoteStore::Save`
keeps caller-supplied `seq` values as given for deterministic imports such as
`databento --store`). `bookTicker` updates are frequent: expect many rows per
symbol per minute. Quotes are the one table that grows fast (about 10 MB a
session per stock symbol uncompressed, more on busy crypto pairs); see
[#13](https://github.com/trprice/kestrel/issues/13), quote retention by venue.

### Bad bars

Bars are stored as the venue sent them, bad prints included: a high of
138,070 on BTC/USDT (Binance.US, Jun 21 2023), Kraken's opens of 0.01 on
Jan 13 2018, Schwab daily bars whose open is above their high, or dated on
a Saturday. Rather than delete or edit them, `bar_flags` marks them, one
row per range of one series (`venue`, `symbol`, `timeframe`,
`start_time <= open_time < end_time`):

- `bad`: `backtest` leaves these bars out altogether, from the database and
  from the provider alike (impossible OHLC shapes, weekend stock bars, and
  bogus opens or closes), so the strategy sees no bar for that slot.
- `wick`: `backtest` keeps the bar, its `open`, `close` and `volume`, and
  cuts `high` to `max(open, close)` and `low` to `min(open, close)`. That
  strips fake high/low spikes while keeping valid closes intact; any genuine
  wick on the other side of the same bar is cut to the body too.
- `missing`: a known range with no bars (XLE, May 1–12 2008). Logged when a
  backtest's window covers it; nothing is dropped or filled.

`backtest` logs every flag its window covers, with the reason.
`--keep-flagged-bars` leaves both `bad` and `wick` bars untouched (to
reproduce an earlier unfiltered run, or to check a live or paper `run`
against a `backtest`, since `run` takes its warm-up and live bars straight
from the venue without reading `bar_flags`). Flags are keyed per
`(venue, symbol, timeframe)`: a flag on `1d` does not filter `1h` or `1m`
`--fill-timeframe` bars, which carry their own rows.

`scripts/bar_flags.sql` holds the flags found so far, with the rules and
real-event exceptions in its header, and `scripts/scan_bad_bars.sh` runs
the same read-only scan over `bars` (`./scripts/scan_bad_bars.sh` lists
unflagged hits; `--all` lists every hit, flagged or not). Load the file
after `init-db` has applied migrations 12 and 13:

```sh
psql -X -v ON_ERROR_STOP=1 -h localhost -U kestrel -d kestrel -f scripts/bar_flags.sql
```

Loading it uses `ON CONFLICT (venue, symbol, timeframe, start_time) DO
UPDATE` when `end_time`, `kind` or `reason` changed, so re-running updates
changed flags in place without churning `flagged_at`. It is additive:
removing a flag from the file or changing its `start_time` needs an
explicit `DELETE` in SQL. Neither migrations 12–13 nor `bar_flags.sql`
locks `bars`, `quotes` or `runs`, so both can be applied on a host (such as
`cpp-dev`) while `kestrel_app run` processes are live.

New imports (`BarStore::Save`, used by `bars --store`, `stream-bars --store`,
`databento --store`, and `backtest` bar caching) run the same two-pass check
(`db::ScanBars` and `db::ScanSubBarLeaks`) across the saved bars and their
clean stored neighbors, recording single-bar `bad` and `wick` flags beside the
raw `bars`. A single-bar flag in the scanner's words is cleared only when
the check no longer raises it and the save changed a bar near it: a stored
bar whose values differ, or a new bar with stored bars after it (a backfill
or a filled gap). Near is within two bars along the stored series, not
counting bars flagged bad, so a weekend or a night between them does not
matter. A sub-bar leak on a finer timeframe is cleared only when the coarser
bar it names changed. Saving bars identical to those stored, or adding the
next bar of a stream, never clears a flag, and `missing` and hand-curated
ranges are never touched. If the comparison fails, `Save` logs a warning and
clears nothing; if the check fails after the bars are written, it logs a
warning and still reports the bars saved, though the flags may be left
partly updated (`scripts/scan_bad_bars.sh` lists what the check would
flag).

### Trade history, for backtests without recorded quotes

Venues keep no history of their quotes, but Binance.US keeps every public
trade, back to each symbol's listing (ZEC/USDT: 2022-01-13), each with the
side that took liquidity. `trades` fetches them for the `[general] symbols`
a day at a time; no credentials are needed:

```sh
./build/kestrel_app -c config/kestrel.toml trades --from 2026-09-29 --to 2026-10-30 --store
./build/kestrel_app -c config/kestrel.toml backtest market_maker \
    --from 2026-10-01 --to 2026-10-08 --quotes-from-trades
```

Each request covers at most an hour or 1000 trades, so a day of ZEC/USDT is
about 20-40 requests, held to the data source's 10 requests a second. With
`--store`, each day starts from its newest stored trade and a trade already
stored is skipped, so an interrupted backfill can simply be run again.

`backtest --quotes-from-trades` replays quotes rebuilt from the stored trades
(`backtest::QuotesFromTrades`) instead of recorded ones: one quote per trade,
with the trade as the last trade, and a seller taking liquidity setting the
bid (a buyer, the ask). It is an approximation:

- the book changes between trades are not seen, so quotes are stale until
  the next trade and a strategy requotes less often than it would live;
- the size at the touch is unknown, so under `limit_fill_model =
  "conservative"` a resting order at the touch fills only when a trade goes
  through its price, never at it (pessimistic);
- a side is missing until it has traded once, and a trade through the other
  side moves that side to one tick away.

Compare a trade-based backtest with a quote-based one over a range that has
both before relying on it.

## Recording a run

With `[recording] enabled = true` (and a `[database]`), `run` writes what it
does to the database as it goes, so a long run can be watched from `psql` and
studied afterwards:

| Table / view | Contents |
|---|---|
| `runs` | one row per run (per slot with `[[strategies]]`, the label as its strategy): strategy, venue (on a paper run, the provider whose data it trades on; `paper` on paper runs recorded before Dec 6 2026, and always `paper` in `run_orders.venue`, so join a paper run's orders by `run_id`, not venue), mode, `symbols`, `started_at`, `ended_at` (NULL until a clean stop, so NULL on an old run means the process died), `paper_account_id` (the saved account a paper run traded, else NULL) |
| `paper_accounts` | one row per `[paper] account` (written with or without `[recording]`): `name`, `terms` (the settings it was opened with) and `state` (the account itself), both JSON, `owner` (a token of the process that has it, set by its first save) and `saved_at`. What its strategies and risk limits keep is in `strategy_state` under `account/<account_id>/` |
| `run_orders` | every acknowledged order Kestrel placed, keyed by `(venue, symbol, order_id)`: `run_id` (NULL for one-shot `order --confirm` and unmatched historical backfills), `client_order_id` (`kst-<run_id>-<tag4>-<n>` on recorded Binance.US and Kraken runs), symbol, side, `order_type` (`market`, `limit`, `stop`) and `placed_at` |
| `fills` | every fill of the run, with fee, fee asset and maker/taker |
| `pnl_snapshots` | every `pnl_interval_ms` (default 60 s) and at the end: per symbol, the position, average price, mark price, realized and unrealized P&L |
| `pnl_totals` | view summing the snapshots over symbols (only meaningful when they share a quote asset) |
| `venue_latency` | every `latency_interval_ms` (default 60 s) and at the end: per endpoint, the calls, errors, rate-limited calls (HTTP 429/418) and min / p50 / p95 / p99 / max response time in ms |
| `order_latency` | every `latency_interval_ms` and at the end (live venue only): per metric (`order_ack`, `cancel_ack`, `fill_visibility`, `clock_skew`), the samples, errors and min / p50 / p95 / p99 / max in ms |

```sql
SELECT * FROM pnl_totals WHERE run_id = (SELECT max(run_id) FROM runs)
ORDER BY snapshot_time DESC LIMIT 10;
```

The runs of one paper account are one record: add up their `fills`, and read
their `pnl_snapshots` as one series, since each run's P&L counts from when the
account was opened.

`kestrel_app report` reads these tables for the daily P&L report, one line
per run (the runs of one paper account together); see [running.md](running.md#the-daily-pl-report).

P&L is the same average-cost figure the risk gate uses, realized net of fees,
starting from the positions the venue reported at startup (or, on a live spot
venue, from `account_fills`, synced from the venue first, replayed for the
run's coins and reconciled against the wallet's balances: unexplained excess
coins are valued at the startup market price, or left out of the basis without
one, and deficits are clamped to the wallet balance). The risk gate limits
what fills during the run, and uses this basis only for the coins the strategy
adopts at its start (see [running.md](running.md)); when the strategy can
adopt holdings, a live spot `run` with `[risk]` and a `[database]` connects,
applies the migrations and syncs `account_fills` at startup even without
`[recording]` (an unreachable database then only warns). The mark is the last
quote mid or bar close (`run` streams quotes for the marks even when the
strategy takes only bars). A failed write is logged and retried, never fatal
to the run; if the database cannot be reached at startup, `run` refuses to
start.

### Response times

Response times come from the timing wrapper around every HTTP client the
factory builds (`TimedHttpClient`). Each call is timed for one attempt (a
retry is another sample) and filed under "METHOD url" without the query, so
signatures and parameters never reach the log or the table. `run` also logs the
whole-run figures per endpoint when it stops, and warns about any call at least
`[http] slow_request_ms` (default 2000) slow. `[recording] latency = false`
leaves the table empty; `latency_interval_ms` sets the window. Percentiles are
worked out from the last 4096 calls of each endpoint in the window (the counts,
min and max cover all of them), and a window that cannot be written is lost
rather than retried.

```sql
SELECT window_start, calls, errors, p50_ms, p99_ms, max_ms FROM venue_latency
WHERE run_id = 4 AND endpoint = 'GET https://api.binance.us/api/v3/exchangeInfo'
ORDER BY window_start;
```

`venue_latency` times the HTTP round trip only. On a live venue, `Runner` also
records order-side figures into `order_latency` on the same schedule (and logs
the whole-run summary when `run` stops):

- `order_ack`: wall-clock ms of `PlaceOrder` and `PlaceOco` (both successes and
  venue errors; local risk and session refusals are excluded)
- `cancel_ack`: wall-clock ms of `CancelOrder` and `CancelAll` (including any
  pending-cancel or unknown-order confirmation)
- `fill_visibility`: ms from an owned fill's venue timestamp until `GetFills`
  first returns it (`poll_time - fill.time`, signed so small clock differences
  are not clamped)
- `clock_skew`: signed ms (`venue_time - local_time`, negative when the venue's
  clock is behind ours), sampled from live venue server timestamps on order
  acknowledgements, execution updates and advancing quote timestamps

```sql
SELECT window_start, metric, calls, errors, min_ms, p50_ms, p99_ms, max_ms
FROM order_latency WHERE run_id = 4 ORDER BY window_start, metric;
```

## The account's trade history

`kestrel_app account --store` (live mode) copies the account's fills into
`account_fills`, keyed by venue and fill ID: every fill on the account,
whatever placed the order, where `fills` holds only what a run saw. The first
sync of a symbol reaches back `--days` (default 7, at most 90); later ones
carry on from an hour before its last sync's `synced_through` mark (or before
its newest stored fill, once, if synced only before `account_fill_syncs`
existed), as a venue can report a fill late, so running it again only tops up,
and a fill stored twice is kept once. The listing and the sync share one fetch.

On Binance.US the fills are fetched per configured symbol, in 24 hour windows
of weight 20 each, so a first sync costs 20 × days × symbols: 1800 for 90 days
of one symbol, 5400 for three. Kestrel keeps itself under 2400 weight a minute
by waiting (Binance.US allows 6000), so that is about a minute per 2400
weight, less the first 100, which go at once: a 90 day sync of one symbol
goes through in under a minute. Binance's `myTrades` endpoint carries no client
order ID, so `account_fills.client_order_id` is empty on newly synced rows.

### Telling Kestrel's fills from manual ones (`run_orders`)

Every order Kestrel places whose acknowledgement—or immediate post-timeout
recovery lookup—succeeds is recorded in `run_orders` under `(venue, symbol,
order_id)` (Binance.US `orderId` is per-symbol): strategy orders (`PlaceOrder`
and both legs of `PlaceOco`), the risk gate's own market closes, and one-shot
`kestrel_app order --confirm` orders when a `[database]` is configured (`run_id`
NULL). An order whose send timed out (or returned an unreadable response) *and*
whose immediate lookup also failed is absent from `run_orders` until a later
`account --backfill-orders` catches it via its `kst-` client order ID prefix.
Recorded runs on Binance.US and Kraken set generated client order IDs to
`kst-<run_id>-<tag4>-<n>`, where `<tag4>` is a 4-character per-process random
tag so two databases (such as a workstation's dev database and `cpp-dev`'s, or
a restored backup) handing out the same `run_id` on one account never collide
on `origClientOrderId` (`kst-999-a1b2-99999` is 18 characters, fitting Kraken's
18-character `cl_ord_id` limit and Binance.US's 36-character limit; if a huge
`run_id` or `n` ever exceeds the venue's limit, the venue warns once and falls
back to its random-tag form). Recorded paper runs scope `order_id` to
`PAPER-<run_id>-O000001`; unrecorded runs and `order` keep a random per-process
tag (`kst-<tag8>-<n>` on Binance.US, `kst<tag5><n>` on Kraken).

`AccountFillStore::Load`, `LoadUpTo` and `LoadWithRuns` join `account_fills`
against `run_orders` (`LEFT JOIN run_orders USING (venue, symbol, order_id)`),
filling in `client_order_id` when `account_fills.client_order_id` is empty and
reporting whether Kestrel placed the order and which `run_id` owned it. From
`psql`, the same join separates Kestrel's fills (and their run) from manual or
other programs' trades:

```sql
SELECT af.fill_time, af.symbol, af.side, af.quantity, af.price,
       ro.run_id,
       COALESCE(NULLIF(af.client_order_id, ''),
                ro.client_order_id) AS client_order_id,
       (ro.order_id IS NOT NULL
        OR af.client_order_id LIKE 'kst-%') AS kestrel
FROM account_fills af
LEFT JOIN run_orders ro USING (venue, symbol, order_id)
WHERE af.venue = 'binanceus'
ORDER BY af.fill_time DESC;
```

```sql
SELECT symbol, side, sum(quantity), round(sum(quantity * price) / sum(quantity), 2)
FROM account_fills WHERE venue = 'binanceus' GROUP BY 1, 2;
```

For Binance.US fills stored before `run_orders` existed (or after an
unacknowledged timeout whose order filled later), run the backfill:

```sh
./build/kestrel_app -c config/kestrel.toml account --backfill-orders
```

It first copies any `client_order_id` already present in `run_orders` locally
and marks those rows `order_checked = TRUE`, then looks up each remaining
distinct `(symbol, order_id)` with `NOT order_checked` via `GET /api/v3/order`
(weight 4 each, paced by `BinanceUSApi`'s rate limiter; ~800 weight for 197
orders). Kestrel orders (`kst-...`) are inserted into `run_orders` (matched to
a local live `runs.run_id` when `venue` and timestamp plausibility
`started_at - 5m` .. `ended_at + 24h` match, or to a unique live `fills.run_id`
for older random-tag orders, else `run_id` NULL so orders placed from another
machine's database never mis-link to an unrelated local run) and copied onto
`account_fills.client_order_id` with `order_checked = TRUE`; non-Kestrel orders
keep the venue's true `clientOrderId` (remaining `''` when the venue order had
none) with `order_checked = TRUE`, so re-running `--backfill-orders` is
idempotent and never re-queries manual orders.

### Keeping it current during a run

A live `run` with `[recording]` on Binance.US, Kraken or Schwab also syncs
`account_fills` while it goes on: every `[recording] account_sync_interval_ms`
(default an hour) and once more as it ends, after its last fill poll, so a
finished run's fills are all in the table. Each sync is the same incremental
one `account --store` makes, through the run's own venue (one Kraken key's
nonces stay in order, and the venue's rate limits count it), on a thread of
its own, so the strategy never waits for it. A failed sync is logged as a
warning and tried again an interval later; it never stops the run. The run
waits 60 seconds, in all, for the last sync (and one still running) before
it gives up on it with a warning to run `account --store`. It then asks the
sync to stop, which it does between pages and batches without writing a sync
mark, and joins the thread before releasing the live run lock or exiting. So
the run ends within 60 seconds, but the process can take longer to exit: as
long as the request or statement under way takes to finish or time out (an
HTTP request 15 seconds, with the venue's retries and rate-limit waits; a
database statement up to `statement_timeout_ms`, default 5 minutes). A
process killed then (systemd's stop timeout) loses nothing: fills are stored
idempotently and the mark is written only after them. Paper runs have no
account to sync.

Every successful sync (at a run's start, during it, at its end, or `account
--store`) records in `account_fill_syncs`, per venue and symbol, through when
`account_fills` holds every fill on that symbol (`synced_through`, which never
moves back): 5 minutes before the sync started fetching, since a venue can
show a fill in its trade history a little after the fill's time (Kraken's
lag, Schwab's transactions) or stamp it by a clock a little off ours. A fill
shown later than that is still missed until the next sync. A sync starts an
hour before a symbol's `synced_through` (the earliest over the `[general]
symbols`), so a symbol that rarely trades no longer pulls every sync back to
its last fill, or 7 days back when it has none. A symbol synced only before
`account_fill_syncs` existed starts, once, an hour before its newest stored
fill instead. That fallback misses older fills a partly failed earlier sync
lost (fills are saved in batches), which the mark avoids: it is written only
once a whole sync is saved.

Because of the 5 minutes, a run checked straight after its final sync is not
yet verifiable (exit 3): its symbols are synced to 5 minutes before its end.
The next sync, during a later run or by `account --store`, makes it so.

```sql
SELECT * FROM account_fill_syncs ORDER BY venue, symbol;
```

### Checking a run against it

`kestrel_app account --check-run <run_id>` checks a live run's `fills` against
`account_fills` (on the run's venue). Alone it reads only the database; with
`--store` it syncs first (live mode, with the run's venue and symbols
configured), and with `--backfill-orders` on Binance.US it looks up unchecked
orders first. It exits 0 when the fills agree and every symbol the run
configured or traded was synced through the run's end, 1 when they disagree,
and 3 when they agree as far as they were synced but not through the end, or
the run has no end (running, or died): a fill the venue made after the last
sync, and the run missed, would not be in `account_fills` to find. A script
can sync and check again on 3. See
[running.md](running.md#checking-a-run-against-the-account) for what it
prints.

The venue fills it checks are those of the run's orders: orders in
`run_orders` under its `run_id`; orders of its own `fills` (same symbol and
order ID), whose fills count from 5 minutes before the run started, or from
the start for an order recorded under another run (one the run adopted), so
the earlier run's fills of it are left out; and orders with no `run_id` whose
client order ID is `kst-<run_id>-...`, placed
(by `run_orders.placed_at`, or failing a row, by the fill's time) from 5
minutes before the run started to a day after it ended, the window `account
--backfill-orders` uses, so another database's run of the same number is left
out. An order the run adopted but recorded no fill of is not among them, as
`run_orders` keeps the run that placed it: if the run missed every fill of
such an order, the check cannot tell. On Binance.US, whose `myTrades` has no client
order ID, that last way finds an order only once `account --backfill-orders`
has looked it up. A fill the run recorded is also looked up by fill ID,
whatever its order. Then:

- Fills are paired by fill ID, which keys both tables. A pair is matched when
  the symbol, order ID, side, quantity, price, fee and fee asset agree
  (numbers by value: `1.50` is `1.5`), and mismatched otherwise. Fill times,
  maker/taker and the client order ID are not compared: a pushed fill and the
  venue's trade history may stamp or label the same trade differently.
- A venue fill with no pair was **missed by the run** if it filled before the
  run ended (or the run has no end), and is listed as **after the run ended**,
  not counted, otherwise: an order left open as the run stopped, such as a
  protective stop, can fill later.
- A run fill with no pair is **not on the venue** if its symbol was synced
  past it, and **not synced yet** otherwise (which makes the check
  incomplete, exit 3, rather than failed).

```sql
-- One run's fills next to the venue's, by fill ID
SELECT f.fill_id, f.quantity, af.quantity, f.price, af.price, f.fee, af.fee
FROM fills f
JOIN runs r USING (run_id)
LEFT JOIN account_fills af ON af.venue = r.venue AND af.fill_id = f.fill_id
WHERE f.run_id = 42 ORDER BY f.fill_time;
```

### Rolling out Migration 14 on `cpp-dev`

Migration 14 creates `run_orders` and runs `ALTER TABLE account_fills ADD
COLUMN order_checked BOOLEAN NOT NULL DEFAULT FALSE;` (a metadata-only column
add on a small plain table, with zero locks on the `bars`, `quotes` or
`market_trades` hypertables):

1. Build or deploy the updated `kestrel_app` binary on `cpp-dev`.
2. Run `build/kestrel_app -c config/kestrel.toml init-db` (or let the next
   database-opening command apply Migration 14 automatically), and optionally
   verify version 14 in `schema_migrations`.
3. Restart running `kestrel_app run` processes on the updated binary so new
   orders record into `run_orders` and carry `kst-<run_id>-<tag4>-<n>`.
4. Run `build/kestrel_app -c config/kestrel.toml account --backfill-orders`
   (with live `binanceus` mode/credentials, e.g. `live.toml`) once to look up
   and classify the ~197 historical Binance.US orders already in
   `account_fills`.

## Upgrading an existing database

After updating Kestrel, bring an existing database up to the new schema with:

```sh
build/kestrel_app --config config/kestrel.toml init-db
```

Any command that opens the database also migrates first, but running `init-db`
yourself lets you choose when it happens. Migrations are tracked by version
and name in the `schema_migrations` table: those it does not record are
applied in order, each one is logged (`database: applying migration N
(...)`), and a database that is already current is left untouched. A lock
keeps two processes from migrating at once: the second waits for the first
(up to the statement timeout, 5 minutes by default) and then finds nothing
to do.

Each migration runs in one transaction together with its `schema_migrations`
row, so it is applied whole or not at all; those before a failed one stay
applied. Each statement in it has the connection's statement timeout, so a
migration that deletes or rewrites a lot starts with its own `SET LOCAL
statement_timeout`. Its SQL must not end the transaction itself (`COMMIT`,
`ROLLBACK`, `END`) or use a statement that cannot run in one (`VACUUM`,
`CREATE INDEX CONCURRENTLY`, a continuous aggregate created `WITH DATA`).
Migrating checks this only by the transaction state the SQL leaves, without
parsing it: SQL that ends the transaction and leaves none open is reported
and not recorded, but SQL that ends it and opens another (`COMMIT; BEGIN;
...`) goes unnoticed, so it is recorded as applied, or its failure reported
as an ordinary one while what came before the `COMMIT` stays applied.

Migrating refuses, applying nothing, a database whose `schema_migrations`
disagrees with the build: a version recorded under another name, a recorded
version the build does not have, or one of the build's missing below a
recorded one. Another build (a branch, or one with renumbered migrations)
migrated it; compare `schema_migrations` with `src/db/migrations.cpp` and
fix it by hand. A development or test database migrated by another branch's
build is better dropped (`DROP DATABASE`) and set up again with
`scripts/setup_database.sh` or `scripts/setup_test_database.sh` than edited
by hand. A database a newer build migrated only gets a warning, so an older
build still runs after a rollback, though it may not match the schema.

Before upgrading a database that holds data you care about:

1. Back it up (`pg_dump`).
2. Stop any running `kestrel_app` that writes to it, and restart the new build
   after the migration. An older binary may not match the new schema.
3. Check the release's commits and `src/db/migrations.cpp` for what each new
   migration does. Some rewrite whole tables, which takes time, disk space and
   locks; migrations that only create or metadata-alter a standalone table
   unused by `bars` and `quotes` (such as migrations 12–13 for `bar_flags` and
   migration 14 for `run_orders` and `account_fills.order_checked`) take no
   locks on the hypertables.
4. Run `init-db`, then confirm with
   `SELECT * FROM schema_migrations ORDER BY version;`.

If a migration fails, the error names its version and name, and nothing of it
is applied: fix the cause and re-run. The exception is a migration whose SQL
ends its own transaction (see above): part of it may be applied, so compare
the schema against the migration's SQL, or restore the backup.

## Testing against a database

See [testing.md](testing.md#database-integration-tests).
