#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/db/database.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/orders.hpp"
#include "kestrel/types/symbol.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::db {

// Recorded-run persistence for the daily P&L report (`kestrel_app report`):
// what the runs left in PostgreSQL (see TradeStore), loaded without touching
// the processes or venues so a crashed run still shows as stale. Presentation
// and Discord chunking live in kestrel::reporting (kestrel/reporting/
// run_report.hpp).

// P&L in one quote currency, summed over the run's symbols that share it.
struct PnlTotals {
    types::Decimal realized;
    types::Decimal unrealized;
};

// Keyed by normalized quote currency ("USD", "USDT", "BTC", ...; bare equity
// tickers default to "USD").
using PnlByQuote = std::map<std::string, PnlTotals>;

// One symbol of a run at its newest snapshot, with the marks that the
// held-pair comparison needs on paper runs.
struct ReportedSymbol {
    types::Symbol symbol;
    types::Decimal quantity;
    std::optional<types::Decimal> mark;
    // At the newest snapshot at or before the day began; unset when the run
    // has none then.
    std::optional<types::Decimal> day_start_mark;
    // The first mark the run recorded for the symbol (loaded for active/ended
    // paper runs).
    std::optional<types::Decimal> first_mark;
    // Loaded for non-stale live runs: how much of what the account held when
    // the run started is still held through `last_snapshot` (such as an
    // earlier run's fee dust). Inferred from `first_snapshot` less the run's
    // own fills up to it (see CarriedInQuantity) and capped by the minimum
    // quantity across snapshots up to `last_snapshot`; unset when the first
    // snapshot had no such symbol.
    std::optional<types::Decimal> carried_in;
};

// A run the report covers, as recorded in PostgreSQL.
struct ReportedRun {
    std::int64_t run_id = 0;
    // The earlier runs of the same strategy on the same saved paper account
    // ([paper] account), oldest first. The snapshots, marks and fills below
    // are of all of them; `started` and `ended` are the newest's, run_id.
    std::vector<std::int64_t> continues;
    std::string strategy;
    std::string venue;
    std::string mode;  // "paper" | "live"
    types::Timestamp started;
    std::optional<types::Timestamp> ended;
    // The newest snapshot at or before the report's time; unset before the
    // first.
    std::optional<types::Timestamp> last_snapshot;
    std::optional<types::Timestamp> first_snapshot;
    // P&L grouped by quote currency at those snapshots, and at the newest one
    // at or before the day began (unset when the run has none then).
    std::optional<PnlByQuote> latest;
    std::optional<PnlByQuote> first;
    std::optional<PnlByQuote> day_start;
    // The run's fills in the day (loaded for going and ended runs).
    std::size_t buys = 0;
    std::size_t sells = 0;
    // At last_snapshot, by symbol.
    std::vector<ReportedSymbol> symbols;
};

struct ReportOptions {
    // The end of the day the report covers.
    types::Timestamp now;
    std::chrono::hours day{24};
    // A run still going with no snapshot for this long is stale (dead or
    // stuck), and listed as such instead of with its P&L.
    std::chrono::minutes stale_after{60};
    // A stale run silent for longer than this is only counted, so crashed
    // runs from long ago do not fill every report.
    std::chrono::days forget_after{7};
};

enum class RunState { kGoing, kEnded, kStale, kForgotten };

// When the run last showed it was alive: its newest snapshot, or its start.
types::Timestamp LastSeen(const ReportedRun& run);

// Classifies `run` at `options.now` against `stale_after` and `forget_after`.
RunState ClassifyRun(const ReportedRun& run, const ReportOptions& options);

// Quote currency of `symbol` ("USD" for "BTC/USD" or bare equity "AAPL",
// "BTC" for "ETH/BTC").
std::string QuoteCurrency(std::string_view symbol);

// What remains at `last_snapshot` of a live run's starting holding in one
// symbol, from its quantity at `first_snapshot`, the minimum quantity across
// snapshots through `last_snapshot`, and the symbol's own fills up to
// `first_snapshot` (oldest first, netted with PnlTracker's spot rules).
// Clamped at >= 0; zero once the position has gone flat or short.
types::Decimal CarriedInQuantity(const types::Decimal& first_quantity,
                                 const types::Decimal& min_quantity,
                                 std::span<const types::Fill> early_fills);

// The runs still going at `options.now` (runs.ended_at NULL, which a crashed
// run also leaves) and those that ended in the day before it, oldest first,
// with their snapshots and fills up to then. Stale runs skip fill counts and
// first-mark lookups; live runs skip first-mark lookups; runs silent for
// longer than `forget_after` read only their `runs` row and last snapshot
// time.
types::Result<std::vector<ReportedRun>> LoadReportedRuns(
    Database& database, const ReportOptions& options);

}  // namespace kestrel::db
