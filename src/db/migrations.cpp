#include "migrations.hpp"

namespace kestrel::db {

const std::vector<Migration>& Migrations() {
    static const std::vector<Migration> kMigrations = {
        {1, "create bars hypertable", R"sql(
CREATE TABLE bars (
    venue     TEXT        NOT NULL,
    symbol    TEXT        NOT NULL,
    timeframe TEXT        NOT NULL,
    open_time TIMESTAMPTZ NOT NULL,
    open      NUMERIC     NOT NULL,
    high      NUMERIC     NOT NULL,
    low       NUMERIC     NOT NULL,
    close     NUMERIC     NOT NULL,
    volume    NUMERIC     NOT NULL,
    PRIMARY KEY (venue, symbol, timeframe, open_time)
);
SELECT create_hypertable('bars', 'open_time',
                         chunk_time_interval => INTERVAL '30 days');
)sql"},
        {2, "create quotes hypertable", R"sql(
CREATE TABLE quotes (
    venue         TEXT        NOT NULL,
    symbol        TEXT        NOT NULL,
    received_time TIMESTAMPTZ NOT NULL,
    exchange_time TIMESTAMPTZ,
    bid           NUMERIC,
    bid_size      NUMERIC,
    ask           NUMERIC,
    ask_size      NUMERIC,
    last          NUMERIC,
    last_size     NUMERIC
);
SELECT create_hypertable('quotes', 'received_time',
                         chunk_time_interval => INTERVAL '1 day');
CREATE INDEX quotes_venue_symbol_time
    ON quotes (venue, symbol, received_time DESC);
)sql"},
        {3, "number quotes per venue and symbol", R"sql(
ALTER TABLE quotes ADD COLUMN seq BIGINT;
UPDATE quotes q SET seq = r.rn
FROM (SELECT tableoid AS t, ctid AS c,
             row_number() OVER (PARTITION BY venue, symbol
                                ORDER BY received_time) AS rn
      FROM quotes) r
WHERE q.tableoid = r.t AND q.ctid = r.c;
ALTER TABLE quotes ALTER COLUMN seq SET NOT NULL;
ALTER TABLE quotes ADD CONSTRAINT quotes_seq_unique
    UNIQUE (venue, symbol, received_time, seq);
CREATE INDEX quotes_venue_symbol_seq
    ON quotes (venue, symbol, seq DESC);
)sql"},
        {4, "create run, fill and P&L tables", R"sql(
CREATE TABLE runs (
    run_id     BIGSERIAL   PRIMARY KEY,
    strategy   TEXT        NOT NULL,
    venue      TEXT        NOT NULL,
    mode       TEXT        NOT NULL,
    started_at TIMESTAMPTZ NOT NULL,
    ended_at   TIMESTAMPTZ
);
CREATE TABLE fills (
    run_id          BIGINT      NOT NULL REFERENCES runs (run_id),
    fill_id         TEXT        NOT NULL,
    order_id        TEXT        NOT NULL,
    client_order_id TEXT        NOT NULL,
    symbol          TEXT        NOT NULL,
    side            TEXT        NOT NULL,
    quantity        NUMERIC     NOT NULL,
    price           NUMERIC     NOT NULL,
    fee             NUMERIC     NOT NULL,
    fee_asset       TEXT        NOT NULL,
    liquidity       TEXT        NOT NULL,
    fill_time       TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (run_id, fill_id)
);
CREATE INDEX fills_run_time ON fills (run_id, fill_time);
CREATE TABLE pnl_snapshots (
    run_id        BIGINT      NOT NULL REFERENCES runs (run_id),
    snapshot_time TIMESTAMPTZ NOT NULL,
    symbol        TEXT        NOT NULL,
    quantity      NUMERIC     NOT NULL,
    average_price NUMERIC     NOT NULL,
    mark_price    NUMERIC,
    realized      NUMERIC     NOT NULL,
    unrealized    NUMERIC,
    PRIMARY KEY (run_id, snapshot_time, symbol)
);
CREATE VIEW pnl_totals AS
SELECT run_id, snapshot_time,
       sum(realized)                       AS realized,
       sum(COALESCE(unrealized, 0))        AS unrealized,
       sum(realized + COALESCE(unrealized, 0)) AS total
FROM pnl_snapshots
GROUP BY run_id, snapshot_time;
)sql"},
        {5, "create venue latency table", R"sql(
CREATE TABLE venue_latency (
    run_id       BIGINT           NOT NULL REFERENCES runs (run_id),
    window_start TIMESTAMPTZ      NOT NULL,
    window_end   TIMESTAMPTZ      NOT NULL,
    endpoint     TEXT             NOT NULL,
    calls        BIGINT           NOT NULL,
    errors       BIGINT           NOT NULL,
    rate_limited BIGINT           NOT NULL,
    min_ms       DOUBLE PRECISION NOT NULL,
    p50_ms       DOUBLE PRECISION NOT NULL,
    p95_ms       DOUBLE PRECISION NOT NULL,
    p99_ms       DOUBLE PRECISION NOT NULL,
    max_ms       DOUBLE PRECISION NOT NULL,
    PRIMARY KEY (run_id, window_start, endpoint)
);
)sql"},
        {6, "create account fill table", R"sql(
CREATE TABLE account_fills (
    venue           TEXT        NOT NULL,
    fill_id         TEXT        NOT NULL,
    order_id        TEXT        NOT NULL,
    client_order_id TEXT        NOT NULL,
    symbol          TEXT        NOT NULL,
    side            TEXT        NOT NULL,
    quantity        NUMERIC     NOT NULL,
    price           NUMERIC     NOT NULL,
    fee             NUMERIC     NOT NULL,
    fee_asset       TEXT        NOT NULL,
    liquidity       TEXT        NOT NULL,
    fill_time       TIMESTAMPTZ NOT NULL,
    synced_at       TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (venue, fill_id)
);
CREATE INDEX account_fills_venue_symbol_time
    ON account_fills (venue, symbol, fill_time);
)sql"},
        {7, "create market trade hypertable", R"sql(
CREATE TABLE market_trades (
    venue      TEXT        NOT NULL,
    symbol     TEXT        NOT NULL,
    trade_id   BIGINT      NOT NULL,
    trade_time TIMESTAMPTZ NOT NULL,
    price      NUMERIC     NOT NULL,
    quantity   NUMERIC     NOT NULL,
    taker_side TEXT        NOT NULL,
    PRIMARY KEY (venue, symbol, trade_id, trade_time)
);
SELECT create_hypertable('market_trades', 'trade_time',
                         chunk_time_interval => INTERVAL '7 days');
CREATE INDEX market_trades_venue_symbol_time
    ON market_trades (venue, symbol, trade_time);
)sql"},
        {8, "record the taker side of the last trade in quotes", R"sql(
ALTER TABLE quotes ADD COLUMN last_taker_side TEXT;
)sql"},
        {9, "create strategy state table", R"sql(
CREATE TABLE strategy_state (
    key      TEXT PRIMARY KEY,
    value    TEXT NOT NULL,
    saved_at TIMESTAMPTZ NOT NULL
);
)sql"},
        // Every quote query names the venue and symbol: quotes_seq_unique
        // (venue, symbol, received_time, seq) serves the time ranges and
        // quotes_venue_symbol_seq the last seq, so these two only took space
        // (over a third of the table's indexes).
        {10, "drop redundant quote indexes", R"sql(
DROP INDEX IF EXISTS quotes_venue_symbol_time;
DROP INDEX IF EXISTS quotes_received_time_idx;
)sql"},
        {11, "create databento import ledger", R"sql(
CREATE TABLE databento_imports (
    venue       TEXT        NOT NULL,
    dataset     TEXT        NOT NULL,
    symbol      TEXT        NOT NULL,
    target      TEXT        NOT NULL,
    slice_start TIMESTAMPTZ NOT NULL,
    slice_end   TIMESTAMPTZ NOT NULL,
    imported_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (venue, dataset, symbol, target, slice_start, slice_end)
);
)sql"},
        // Known bad bars and gaps in `bars`, kept beside them rather than
        // deleted: a flag covers the bars of one series with
        // start_time <= open_time < end_time. "bad" marks bars a backtest
        // drops (a bad print, an impossible shape, a misdated copy);
        // "missing" records a known range with no bars, which nothing drops.
        {12, "create bar flags table", R"sql(
CREATE TABLE bar_flags (
    venue      TEXT        NOT NULL,
    symbol     TEXT        NOT NULL,
    timeframe  TEXT        NOT NULL,
    start_time TIMESTAMPTZ NOT NULL,
    end_time   TIMESTAMPTZ NOT NULL,
    kind       TEXT        NOT NULL CHECK (kind IN ('bad', 'missing')),
    reason     TEXT        NOT NULL,
    flagged_at TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (venue, symbol, timeframe, start_time),
    CHECK (end_time > start_time)
);
)sql"},
        // A wick-only print (high 138,070 on BTC/USDT, Kraken's Feb 22 2021
        // lows) has a valid open and close: "wick" cuts high and low to the
        // body instead of dropping the bar, so close-only strategies keep it.
        {13, "add wick bar flag kind", R"sql(
ALTER TABLE bar_flags
    DROP CONSTRAINT bar_flags_kind_check,
    ADD CONSTRAINT bar_flags_kind_check
        CHECK (kind IN ('bad', 'wick', 'missing'));
)sql"},
        // Every order Kestrel places, keyed by (venue, symbol, order_id)
        // because Binance.US `orderId` is per-symbol, so `account_fills` rows
        // whose venue returns no client order ID on trades (Binance.US
        // myTrades) can still be distinguished from manual or external orders
        // and tied back to the run that placed them. `run_id` is nullable for
        // one-shot `kestrel_app order --confirm` placements and backfilled
        // `kst-...` orders with no local `runs` row. `account_fills` also gets
        // `order_checked` so `account --backfill-orders` remembers looked-up
        // non-Kestrel orders whose venue `clientOrderId` was empty without
        // storing a marker string inside `client_order_id`.
        {14, "create run orders table", R"sql(
CREATE TABLE run_orders (
    venue           TEXT        NOT NULL,
    order_id        TEXT        NOT NULL,
    run_id          BIGINT      REFERENCES runs (run_id),
    client_order_id TEXT        NOT NULL,
    symbol          TEXT        NOT NULL,
    side            TEXT        NOT NULL,
    order_type      TEXT        NOT NULL,
    placed_at       TIMESTAMPTZ NOT NULL,
    PRIMARY KEY (venue, symbol, order_id)
);
CREATE INDEX run_orders_run_id ON run_orders (run_id);
ALTER TABLE account_fills
    ADD COLUMN order_checked BOOLEAN NOT NULL DEFAULT FALSE;
)sql"},
        // Order-side timings beside `venue_latency`: order_ack, cancel_ack,
        // fill_visibility (until an owned fill appears in GetFills) and
        // signed clock_skew (venue timestamp minus local receipt time).
        {15, "create order latency table", R"sql(
CREATE TABLE order_latency (
    run_id       BIGINT           NOT NULL REFERENCES runs (run_id),
    window_start TIMESTAMPTZ      NOT NULL,
    window_end   TIMESTAMPTZ      NOT NULL,
    metric       TEXT             NOT NULL,
    calls        BIGINT           NOT NULL,
    errors       BIGINT           NOT NULL,
    min_ms       DOUBLE PRECISION NOT NULL,
    p50_ms       DOUBLE PRECISION NOT NULL,
    p95_ms       DOUBLE PRECISION NOT NULL,
    p99_ms       DOUBLE PRECISION NOT NULL,
    max_ms       DOUBLE PRECISION NOT NULL,
    PRIMARY KEY (run_id, window_start, metric)
);
)sql"},
        // Through when `account_fills` is known complete for a venue and
        // symbol: 5 minutes before the newest successful sync started
        // fetching (db::kLateFillMargin, for fills the venue shows late). A
        // sync that finds nothing new leaves no row in `account_fills`, so
        // without this a run's check could not tell "no fills" from "not
        // synced", and syncs could not start where the last one left off.
        // `runs.symbols` records the symbols configured for each run so a
        // quiet run can still verify its sync marks.
        {16, "create account fill sync table", R"sql(
ALTER TABLE runs
    ADD COLUMN symbols TEXT[] NOT NULL DEFAULT '{}';
CREATE TABLE account_fill_syncs (
    venue          TEXT        NOT NULL,
    symbol         TEXT        NOT NULL,
    synced_through TIMESTAMPTZ NOT NULL,
    synced_at      TIMESTAMPTZ NOT NULL DEFAULT now(),
    PRIMARY KEY (venue, symbol)
);
)sql"},
        // Stock screens (`kestrel_app screen --store`): when one ran, what it
        // asked for and with which limits, how much of the regular session
        // had gone (NULL before the open), and every symbol it looked at,
        // kept (with its rank) or dropped (with why), with the quote it saw.
        {17, "create screen tables", R"sql(
CREATE TABLE screens (
    screen_id       BIGSERIAL        PRIMARY KEY,
    taken_at        TIMESTAMPTZ      NOT NULL,
    venue           TEXT             NOT NULL,
    request         TEXT             NOT NULL,
    filters         TEXT             NOT NULL,
    session_elapsed DOUBLE PRECISION
);
CREATE INDEX screens_taken_at ON screens (taken_at);
CREATE TABLE screen_rows (
    screen_id       BIGINT           NOT NULL
                    REFERENCES screens (screen_id) ON DELETE CASCADE,
    symbol          TEXT             NOT NULL,
    kept            BOOLEAN          NOT NULL,
    rank            INTEGER,
    reason          TEXT,
    quote_time      TIMESTAMPTZ,
    last            NUMERIC,
    bid             NUMERIC,
    ask             NUMERIC,
    previous_close  NUMERIC,
    open            NUMERIC,
    high_52w        NUMERIC,
    volume          DOUBLE PRECISION,
    avg_volume_10d  DOUBLE PRECISION,
    change_pct      DOUBLE PRECISION,
    gap_pct         DOUBLE PRECISION,
    below_high_pct  DOUBLE PRECISION,
    spread_bps      DOUBLE PRECISION,
    relative_volume DOUBLE PRECISION,
    pace            DOUBLE PRECISION,
    dollar_volume   DOUBLE PRECISION,
    PRIMARY KEY (screen_id, symbol),
    CHECK (rank > 0),
    CHECK (kept = (rank IS NOT NULL)),
    CHECK (kept = (reason IS NULL))
);
-- What became of a stock across screens.
CREATE INDEX screen_rows_symbol ON screen_rows (symbol);
)sql"},
        // Paper accounts that outlive their process ([paper] account): the
        // settings it was opened with, the account itself (NULL until its
        // first save), both JSON, and a token of the process trading it. The
        // runs that traded one account are one record, which `report` reads
        // as such.
        {18, "create paper_accounts", R"sql(
CREATE TABLE paper_accounts (
    account_id  BIGSERIAL   PRIMARY KEY,
    name        TEXT        NOT NULL UNIQUE,
    terms       TEXT        NOT NULL,
    state       TEXT,
    owner       TEXT,
    created_at  TIMESTAMPTZ NOT NULL DEFAULT now(),
    saved_at    TIMESTAMPTZ
);
ALTER TABLE runs ADD COLUMN paper_account_id BIGINT
    REFERENCES paper_accounts (account_id) ON DELETE SET NULL;
CREATE INDEX runs_paper_account ON runs (paper_account_id)
    WHERE paper_account_id IS NOT NULL;
)sql"},
    };
    return kMigrations;
}

const std::vector<Compression>& Compressions() {
    static const std::vector<Compression> kCompressions = {
        {"quotes", "venue, symbol", "received_time, seq", "2 days"},
        {"market_trades", "venue, symbol", "trade_time, trade_id", "14 days"},
        {"bars", "venue, symbol, timeframe", "open_time", "7 days"},
    };
    return kCompressions;
}

}  // namespace kestrel::db
