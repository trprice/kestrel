#!/usr/bin/env bash
# Scans `bars` for impossible OHLC shapes, weekend Schwab daily bars, >2x open/
# close/wick outliers (including a series' first bar judged on its own body, run
# in two passes so a dropped bar's bad close cannot mask the bar after it, plus
# finer sub-bars carrying a flagged coarser bar's extreme), and missing Schwab
# daily bars on trading days SPY has one.
#
# Read-only: changes nothing. Connection settings come from the usual PG*
# variables (PGHOST, PGPORT, PGUSER, PGPASSWORD, PGDATABASE).
#
#   scripts/scan_bad_bars.sh [-d CONN] [--all]
#     -d, --dbname CONN  database name or conninfo string (default: PGDATABASE)
#     (default)          print only anomalies and gaps not yet in `bar_flags`
#     --all              print every detected anomaly and gap, flagged or not
set -euo pipefail

mode=unflagged
db_args=()
while [[ $# -gt 0 ]]; do
    case $1 in
        -d|--dbname) db_args=(-d "$2"); shift 2 ;;
        --all) mode=all; shift ;;
        -h|--help) sed -n '2,/^set -e/p' "$0" | sed '$d;s/^# \{0,1\}//'; exit 0 ;;
        *) echo "unknown option: $1" >&2; exit 2 ;;
    esac
done

psql -X -v ON_ERROR_STOP=1 "${db_args[@]}" -v mode="$mode" -P pager=off <<'SQL'
SET default_transaction_read_only = on;
SET TIME ZONE 'UTC';

WITH
-- Documented real-market events that cross the 2x threshold (see bar_flags.sql):
-- Zcash's genesis launch day, Oct 10 2025's market-wide liquidation crash on
-- DOGE/USD, and DKI's Oct 7 2026 multi-hour short squeeze.
real_events(venue, symbol, day_utc) AS (
    VALUES
        ('kraken', 'ZEC/USD', DATE '2016-10-29'),
        ('kraken', 'DOGE/USD', DATE '2025-10-10'),
        ('schwab', 'DKI', DATE '2026-10-07')
),
tf_dur(timeframe, dur) AS (
    VALUES
        ('1d', INTERVAL '1 day'),
        ('4h', INTERVAL '4 hours'),
        ('1h', INTERVAL '1 hour'),
        ('30m', INTERVAL '30 minutes'),
        ('15m', INTERVAL '15 minutes'),
        ('5m', INTERVAL '5 minutes'),
        ('1m', INTERVAL '1 minute')
),
-- Pass 1: scan every bar against its immediate neighbors (and each series'
-- first bar against its own open/close body).
seq1 AS (
    SELECT b.*,
           LAG(b.close) OVER (
               PARTITION BY b.venue, b.symbol, b.timeframe ORDER BY b.open_time
           ) AS prev_close,
           LEAD(b.open) OVER (
               PARTITION BY b.venue, b.symbol, b.timeframe ORDER BY b.open_time
           ) AS next_open
    FROM bars b
),
pass1 AS (
    SELECT venue, symbol, timeframe, open_time,
           CASE
               WHEN low > LEAST(open, close) OR high < GREATEST(open, close)
                    OR open <= 0 OR high <= 0 OR low <= 0 OR close <= 0
                    OR volume < 0
               THEN 'bad'
               WHEN venue = 'schwab' AND timeframe = '1d'
                    AND EXTRACT(DOW FROM open_time AT TIME ZONE 'UTC') IN (0, 6)
               THEN 'bad'
               WHEN prev_close IS NOT NULL AND (
                    (open > 2 * prev_close AND open > 2 * close)
                    OR (open < 0.5 * prev_close AND open < 0.5 * close)
                    OR (next_open IS NOT NULL AND (
                        (close > 2 * prev_close AND close > 2 * next_open)
                        OR (close < 0.5 * prev_close AND close < 0.5 * next_open)
                    ))
               )
               THEN 'bad'
               WHEN prev_close IS NULL AND (
                    high > 2 * GREATEST(open, close)
                    OR low < 0.5 * LEAST(open, close)
               )
               THEN 'wick'
               WHEN prev_close IS NOT NULL AND (
                    high > 2 * GREATEST(open, close, prev_close)
                    OR low < 0.5 * LEAST(open, close, prev_close)
               )
               THEN 'wick'
           END AS kind,
           open, high, low, close, prev_close, next_open
    FROM seq1 s
    WHERE NOT EXISTS (
        SELECT 1 FROM real_events r
        WHERE r.venue = s.venue AND r.symbol = s.symbol
          AND (s.open_time AT TIME ZONE 'UTC')::date = r.day_utc
    )
),
flagged1 AS (
    SELECT * FROM pass1 WHERE kind IS NOT NULL
),
-- Pass 2: drop Pass-1 'bad' bars (whose bogus closes can shield the next bar,
-- e.g. ZEC/USDT 1m 2025-11-07 10:22 and Kraken LTC/USD 1d 2015-04-30; pass 2
-- reaches a fixed point on all stored series) and scan the surviving bars.
seq2 AS (
    SELECT b.*,
           LAG(b.close) OVER (
               PARTITION BY b.venue, b.symbol, b.timeframe ORDER BY b.open_time
           ) AS prev_close,
           LEAD(b.open) OVER (
               PARTITION BY b.venue, b.symbol, b.timeframe ORDER BY b.open_time
           ) AS next_open
    FROM bars b
    WHERE NOT EXISTS (
        SELECT 1 FROM flagged1 f
        WHERE f.venue = b.venue AND f.symbol = b.symbol
          AND f.timeframe = b.timeframe AND f.open_time = b.open_time
          AND f.kind = 'bad'
    )
),
pass2 AS (
    SELECT venue, symbol, timeframe, open_time,
           CASE
               WHEN prev_close IS NOT NULL AND (
                    (open > 2 * prev_close AND open > 2 * close)
                    OR (open < 0.5 * prev_close AND open < 0.5 * close)
                    OR (next_open IS NOT NULL AND (
                        (close > 2 * prev_close AND close > 2 * next_open)
                        OR (close < 0.5 * prev_close AND close < 0.5 * next_open)
                    ))
               )
               THEN 'bad'
               WHEN prev_close IS NULL AND (
                    high > 2 * GREATEST(open, close)
                    OR low < 0.5 * LEAST(open, close)
               )
               THEN 'wick'
               WHEN prev_close IS NOT NULL AND (
                    high > 2 * GREATEST(open, close, prev_close)
                    OR low < 0.5 * LEAST(open, close, prev_close)
               )
               THEN 'wick'
           END AS kind,
           open, high, low, close, prev_close, next_open
    FROM seq2 s
    WHERE NOT EXISTS (
        SELECT 1 FROM flagged1 f
        WHERE f.venue = s.venue AND f.symbol = s.symbol
          AND f.timeframe = s.timeframe AND f.open_time = s.open_time
    )
      AND NOT EXISTS (
        SELECT 1 FROM real_events r
        WHERE r.venue = s.venue AND r.symbol = s.symbol
          AND (s.open_time AT TIME ZONE 'UTC')::date = r.day_utc
    )
),
bar_anomalies AS (
    SELECT venue, symbol, timeframe, open_time, kind,
           open, high, low, close, prev_close
    FROM flagged1
    UNION ALL
    SELECT venue, symbol, timeframe, open_time, kind,
           open, high, low, close, prev_close
    FROM pass2
    WHERE kind IS NOT NULL
),
-- Cross-timeframe check across all coarser parents (1d, 4h, 1h, 30m, 15m, 5m):
-- finer sub-bars carrying a flagged parent's >2x / <0.5x extreme (e.g. XRP/USDT
-- 30m 2023-07-14 13:00 high 2.00 where a mid-hour 1.35 close masked high/close).
sub_bar_leaks AS (
    SELECT DISTINCT ON (b.venue, b.symbol, b.timeframe, b.open_time)
           b.venue, b.symbol, b.timeframe, b.open_time,
           'wick'::text AS kind, b.open, b.high, b.low, b.close
    FROM bar_anomalies a
    JOIN tf_dur da ON da.timeframe = a.timeframe
    JOIN bars b ON b.venue = a.venue AND b.symbol = a.symbol
    JOIN tf_dur db ON db.timeframe = b.timeframe AND db.dur < da.dur
    WHERE b.open_time >= a.open_time
      AND b.open_time < a.open_time + da.dur
      AND ((a.high > 2 * GREATEST(a.open, a.close, COALESCE(a.prev_close, a.open))
            AND b.high = a.high)
           OR (a.low < 0.5 * LEAST(a.open, a.close, COALESCE(a.prev_close, a.open))
               AND b.low = a.low))
      AND NOT EXISTS (
          SELECT 1 FROM bar_anomalies x
          WHERE x.venue = b.venue AND x.symbol = b.symbol
            AND x.timeframe = b.timeframe AND x.open_time = b.open_time
      )
    ORDER BY b.venue, b.symbol, b.timeframe, b.open_time
),
-- Missing Schwab daily bars on trading days where clean SPY 1d has a bar.
sym_bounds AS (
    SELECT symbol, MIN(open_time) AS first_bar, MAX(open_time) AS last_bar
    FROM bars
    WHERE venue = 'schwab' AND timeframe = '1d' AND symbol <> 'SPY'
    GROUP BY symbol
),
spy_days AS (
    SELECT b.open_time
    FROM bars b
    WHERE b.venue = 'schwab' AND b.symbol = 'SPY' AND b.timeframe = '1d'
      AND EXTRACT(DOW FROM b.open_time AT TIME ZONE 'UTC') NOT IN (0, 6)
),
missing_days AS (
    SELECT 'schwab'::text AS venue, sb.symbol, '1d'::text AS timeframe,
           sd.open_time, 'missing'::text AS kind,
           NULL::numeric AS open, NULL::numeric AS high,
           NULL::numeric AS low, NULL::numeric AS close
    FROM sym_bounds sb
    JOIN spy_days sd
      ON sd.open_time > sb.first_bar AND sd.open_time < sb.last_bar
    LEFT JOIN bars b
      ON b.venue = 'schwab' AND b.symbol = sb.symbol
     AND b.timeframe = '1d' AND b.open_time = sd.open_time
    WHERE b.open_time IS NULL
),
all_findings AS (
    SELECT venue, symbol, timeframe, open_time, kind, open, high, low, close
    FROM bar_anomalies
    UNION ALL
    SELECT venue, symbol, timeframe, open_time, kind, open, high, low, close
    FROM sub_bar_leaks
    UNION ALL
    SELECT venue, symbol, timeframe, open_time, kind, open, high, low, close
    FROM missing_days
)
SELECT f.venue, f.symbol, f.timeframe, f.open_time, f.kind,
       f.open, f.high, f.low, f.close
FROM all_findings f
WHERE :'mode' = 'all'
   OR NOT EXISTS (
       SELECT 1 FROM bar_flags bf
       WHERE bf.venue = f.venue AND bf.symbol = f.symbol
         AND bf.timeframe = f.timeframe
         AND bf.start_time <= f.open_time AND f.open_time < bf.end_time
         AND ((f.kind = 'missing' AND bf.kind = 'missing')
              OR (f.kind IN ('bad', 'wick') AND bf.kind IN ('bad', 'wick')))
   )
ORDER BY f.venue, f.symbol, f.timeframe, f.open_time;
SQL
