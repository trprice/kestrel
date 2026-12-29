#include "kestrel/db/run_report.hpp"

#include <algorithm>
#include <map>
#include <span>
#include <utility>
#include <vector>

#include "sql_rows.hpp"

namespace kestrel::db {

using types::Decimal;
using types::Result;
using types::Timestamp;

namespace {

// `run` and those it continues, as a bigint[] parameter.
std::string RunIds(const ReportedRun& run) {
    std::string text = "{";
    for (const auto id : run.continues) {
        text += std::to_string(id) + ",";
    }
    return text + std::to_string(run.run_id) + "}";
}

// The run ids of a bigint[] column.
Result<std::vector<std::int64_t>> ParseRunIds(
    const std::optional<std::string>& text) {
    std::vector<std::int64_t> ids;
    std::string_view rest = text ? std::string_view(*text) : "";
    if (rest.size() < 2 || rest.front() != '{' || rest.back() != '}') {
        return types::MakeError(types::ErrorCategory::kParse,
                                "runs: malformed run ids");
    }
    rest = rest.substr(1, rest.size() - 2);
    while (!rest.empty()) {
        const auto comma = std::min(rest.find(','), rest.size());
        auto id =
            sql::ParseInt(std::string(rest.substr(0, comma)), "runs: run_id");
        if (!id) {
            return std::unexpected(id.error());
        }
        ids.push_back(*id);
        rest.remove_prefix(std::min(comma + 1, rest.size()));
    }
    return ids;
}

std::string Millis(const char* column) {
    return std::string(sql::kMillis) + column + ") * 1000)::bigint";
}

Result<std::optional<Timestamp>> OptionalMillis(
    const std::optional<std::string>& text, std::string_view what) {
    if (!text) {
        return std::optional<Timestamp>{};
    }
    auto time = sql::ParseMillis(text, what);
    if (!time) {
        return std::unexpected(time.error());
    }
    return std::optional<Timestamp>(*time);
}

// Populates `symbol.carried_in` on a live run for symbols present in
// `first_snapshot`: caps by `min(quantity)` across snapshots up to
// `last_text` (so carried-in holdings closed or reduced mid-run stay cleared
// or reduced even if the run re-enters later), and nets out the run's own
// fills up to `first_text` using PnlTracker's rules. `fills.fill_time` uses
// the venue clock while `snapshot_time` uses the local clock, so clock skew
// or poll delay right around `first_snapshot` can shift a fill across that
// boundary in either direction.
Result<void> LoadCarriedIn(
    Database& database, ReportedRun& run,
    const std::map<types::Symbol, Decimal>& first_quantities,
    const std::string& first_text, const std::string& last_text) {
    bool any_positive = false;
    for (ReportedSymbol& symbol : run.symbols) {
        const auto it = first_quantities.find(symbol.symbol);
        if (it == first_quantities.end()) {
            continue;
        }
        symbol.carried_in = Decimal{};
        if (it->second.Sign() > 0) {
            any_positive = true;
        }
    }
    if (!any_positive) {
        return {};
    }

    std::map<types::Symbol, Decimal> min_quantities = first_quantities;
    if (first_text != last_text) {
        auto mins = database.Query(
            "SELECT symbol, min(quantity) FROM pnl_snapshots "
            "WHERE run_id = $1 AND snapshot_time <= $2::timestamptz "
            "GROUP BY symbol",
            {std::to_string(run.run_id), last_text});
        if (!mins) {
            return std::unexpected(mins.error());
        }
        for (const auto& row : *mins) {
            if (row.size() < 2 || !row[0]) {
                return types::MakeError(
                    types::ErrorCategory::kParse,
                    "pnl_snapshots: malformed min quantity");
            }
            auto qty =
                sql::ParseDecimal(row[1], "pnl_snapshots: min quantity");
            if (!qty) {
                return std::unexpected(qty.error());
            }
            min_quantities[*row[0]] = *qty;
        }
        any_positive = false;
        for (const ReportedSymbol& symbol : run.symbols) {
            if (!symbol.carried_in) {
                continue;
            }
            const auto min_it = min_quantities.find(symbol.symbol);
            if (min_it != min_quantities.end() && min_it->second.Sign() > 0 &&
                first_quantities.find(symbol.symbol)->second.Sign() > 0) {
                any_positive = true;
            }
        }
        if (!any_positive) {
            return {};
        }
    }

    auto rows = database.Query(
        "SELECT symbol, side, quantity, fee, fee_asset FROM fills "
        "WHERE run_id = $1 AND fill_time <= $2::timestamptz "
        "ORDER BY fill_time, length(fill_id), fill_id",
        {std::to_string(run.run_id), first_text});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::map<types::Symbol, std::vector<types::Fill>> early_fills;
    for (const auto& row : *rows) {
        if (row.size() < 5 || !row[0] || !row[1] || !row[4]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "fills: malformed row");
        }
        types::Fill fill;
        fill.symbol = *row[0];
        if (*row[1] == "buy") {
            fill.side = types::Side::kBuy;
        } else if (*row[1] == "sell") {
            fill.side = types::Side::kSell;
        } else {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "fills: unknown side '" + *row[1] + "'");
        }
        auto quantity = sql::ParseDecimal(row[2], "fills: quantity");
        auto fee = sql::ParseDecimal(row[3], "fills: fee");
        if (!quantity || !fee) {
            return std::unexpected(!quantity ? quantity.error() : fee.error());
        }
        fill.quantity = *quantity;
        fill.fee = *fee;
        fill.fee_asset = *row[4];
        early_fills[fill.symbol].push_back(std::move(fill));
    }

    for (ReportedSymbol& symbol : run.symbols) {
        const auto first_it = first_quantities.find(symbol.symbol);
        if (first_it == first_quantities.end()) {
            continue;
        }
        const auto min_it = min_quantities.find(symbol.symbol);
        const Decimal& min_qty =
            min_it != min_quantities.end() ? min_it->second : first_it->second;
        const auto fills_it = early_fills.find(symbol.symbol);
        const std::span<const types::Fill> fills =
            fills_it != early_fills.end()
                ? std::span<const types::Fill>(fills_it->second)
                : std::span<const types::Fill>{};
        symbol.carried_in =
            CarriedInQuantity(first_it->second, min_qty, fills);
    }
    return {};
}

// Loads per-symbol rows at the run's first, newest, and (for non-stale runs)
// day-start snapshots in one indexed query using the exact TIMESTAMPTZ text
// returned by PostgreSQL, avoiding millisecond round-tripping. Sums P&L per
// quote currency and populates `run.symbols` at `last_text`.
Result<void> LoadSnapshots(Database& database, ReportedRun& run,
                           const std::optional<std::string>& first_text,
                           const std::string& last_text,
                           const std::optional<std::string>& day_text,
                           bool load_first_marks, bool load_carried_in) {
    auto rows = database.Query(
        "SELECT snapshot_time = $2::timestamptz, "
        "snapshot_time = $3::timestamptz, "
        "snapshot_time = $4::timestamptz, "
        "symbol, quantity, mark_price, realized, COALESCE(unrealized, 0) "
        "FROM pnl_snapshots "
        "WHERE run_id = ANY($1::bigint[]) "
        "AND snapshot_time IN ($2::timestamptz, $3::timestamptz, "
        "$4::timestamptz) "
        "ORDER BY symbol",
        {RunIds(run), first_text, last_text, day_text});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::map<types::Symbol, std::optional<Decimal>> day_start_marks;
    std::map<types::Symbol, Decimal> first_marks;
    std::map<types::Symbol, Decimal> first_quantities;
    if (first_text) {
        run.first.emplace();
    }
    run.latest.emplace();
    if (day_text) {
        run.day_start.emplace();
    }
    for (const auto& row : *rows) {
        if (row.size() < 8 || !row[3]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "pnl_snapshots: malformed row");
        }
        const bool is_first = row[0] == "t";
        const bool is_last = row[1] == "t";
        const bool is_day = row[2] == "t";
        const types::Symbol& symbol = *row[3];
        auto quantity = sql::ParseDecimal(row[4], "pnl_snapshots: quantity");
        auto mark = sql::ParseOptional(row[5], "pnl_snapshots: mark_price");
        auto realized = sql::ParseDecimal(row[6], "pnl_snapshots: realized");
        auto unrealized =
            sql::ParseDecimal(row[7], "pnl_snapshots: unrealized");
        if (!quantity || !mark || !realized || !unrealized) {
            return std::unexpected(!quantity   ? quantity.error()
                                   : !mark     ? mark.error()
                                   : !realized ? realized.error()
                                               : unrealized.error());
        }
        const std::string quote = QuoteCurrency(symbol);
        const auto add = [&](PnlByQuote& totals) {
            PnlTotals& slot = totals[quote];
            slot.realized += *realized;
            slot.unrealized += *unrealized;
        };
        if (is_first && run.first) {
            add(*run.first);
            first_quantities[symbol] = *quantity;
            if (*mark) {
                first_marks[symbol] = **mark;
            }
        }
        if (is_last && run.latest) {
            add(*run.latest);
            run.symbols.push_back({symbol, *quantity, *mark, {}, {}, {}});
        }
        if (is_day && run.day_start) {
            add(*run.day_start);
            day_start_marks[symbol] = *mark;
        }
    }
    for (ReportedSymbol& symbol : run.symbols) {
        if (const auto it = day_start_marks.find(symbol.symbol);
            it != day_start_marks.end()) {
            symbol.day_start_mark = it->second;
        }
        if (!load_first_marks) {
            continue;
        }
        if (const auto it = first_marks.find(symbol.symbol);
            it != first_marks.end()) {
            symbol.first_mark = it->second;
            continue;
        }
        // Symbol gained its first mark after `first_snapshot`: walk forward
        // along the primary key from the run's start.
        auto first = database.Query(
            "SELECT mark_price FROM pnl_snapshots "
            "WHERE run_id = ANY($1::bigint[]) AND symbol = $2 AND mark_price "
            "IS NOT NULL "
            "AND snapshot_time <= $3::timestamptz "
            "ORDER BY snapshot_time LIMIT 1",
            {RunIds(run), symbol.symbol, last_text});
        if (!first) {
            return std::unexpected(first.error());
        }
        if (!first->empty() && !(*first)[0].empty()) {
            auto mark =
                sql::ParseOptional((*first)[0][0], "pnl_snapshots: mark_price");
            if (!mark) {
                return std::unexpected(mark.error());
            }
            symbol.first_mark = *mark;
        }
    }
    if (load_carried_in && first_text && !first_quantities.empty()) {
        if (auto loaded = LoadCarriedIn(database, run, first_quantities,
                                        *first_text, last_text);
            !loaded) {
            return loaded;
        }
    }
    return {};
}

Result<void> LoadFillCounts(Database& database, ReportedRun& run,
                            Timestamp day_start, Timestamp now) {
    auto rows = database.Query(
        "SELECT side, count(*) FROM fills WHERE run_id = ANY($1::bigint[]) "
        "AND fill_time > $2 AND fill_time <= $3 GROUP BY side",
        {RunIds(run), types::FormatIso8601(day_start),
         types::FormatIso8601(now)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    for (const auto& row : *rows) {
        if (row.size() < 2 || !row[0]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "fills: malformed count");
        }
        auto count = sql::ParseInt(row[1], "fills: count");
        if (!count) {
            return std::unexpected(count.error());
        }
        if (*row[0] == "buy") {
            run.buys = static_cast<std::size_t>(*count);
        } else if (*row[0] == "sell") {
            run.sells = static_cast<std::size_t>(*count);
        }
    }
    return {};
}

}  // namespace

Timestamp LastSeen(const ReportedRun& run) {
    // A run that continues another starts with the other's snapshots.
    return std::max(run.last_snapshot.value_or(run.started), run.started);
}

RunState ClassifyRun(const ReportedRun& run, const ReportOptions& options) {
    if (run.ended) {
        return RunState::kEnded;
    }
    const auto silent = options.now - LastSeen(run);
    if (silent <= options.stale_after) {
        return RunState::kGoing;
    }
    return silent > options.forget_after ? RunState::kForgotten
                                         : RunState::kStale;
}

std::string QuoteCurrency(std::string_view symbol) {
    const types::Symbol norm =
        types::NormalizeSymbol(symbol).value_or(std::string(symbol));
    if (const auto parts = types::SplitSymbol(norm)) {
        return parts->quote.value_or("USD");
    }
    const auto slash = norm.find('/');
    if (slash != std::string::npos && slash + 1 < norm.size()) {
        return norm.substr(slash + 1);
    }
    return "USD";
}

Decimal CarriedInQuantity(const Decimal& first_quantity,
                          const Decimal& min_quantity,
                          std::span<const types::Fill> early_fills) {
    const Decimal cap = std::max(min_quantity, Decimal{});
    if (first_quantity.Sign() <= 0 || cap.IsZero()) {
        return Decimal{};
    }
    Decimal own;
    for (const types::Fill& fill : early_fills) {
        const types::Symbol norm =
            types::NormalizeSymbol(fill.symbol).value_or(fill.symbol);
        const auto parts = types::SplitSymbol(norm);
        // PnlTracker::Apply's own test, so the netting removes exactly what
        // the tracker added to the first snapshot's quantity.
        const bool base_fee = parts && !fill.fee_asset.empty() &&
                              fill.fee_asset == parts->base &&
                              fill.fee.Sign() > 0;
        if (fill.side == types::Side::kBuy) {
            own += base_fee ? std::max(fill.quantity - fill.fee, Decimal{})
                            : fill.quantity;
        } else {
            const Decimal taken =
                base_fee ? fill.quantity + fill.fee : fill.quantity;
            own = std::max(own - taken, Decimal{});
        }
    }
    return std::min(std::max(first_quantity - own, Decimal{}), cap);
}

Result<std::vector<ReportedRun>> LoadReportedRuns(
    Database& database, const ReportOptions& options) {
    const Timestamp now = options.now;
    const Timestamp day_start = now - options.day;
    // A run that ended after `now` is reported as it stood at `now`.
    // Select both epoch milliseconds (for Timestamp fields) and raw text (so
    // detail queries bind exact microsecond TIMESTAMPTZ values).
    auto rows = database.Query(
        "SELECT r.run_id, r.strategy, r.venue, r.mode, " +
            Millis("r.started_at") + ", " + "CASE WHEN r.ended_at <= $2 THEN " +
            Millis("r.ended_at") + " END, " + Millis("s.first_time") + ", " +
            Millis("s.last_time") +
            ", s.first_time::text, s.last_time::text, d.day_time::text, "
            "a.earlier "
            "FROM runs r "
            // The runs on the same paper account this one continues.
            "CROSS JOIN LATERAL (SELECT ARRAY(SELECT e.run_id FROM runs e "
            "WHERE e.paper_account_id = r.paper_account_id "
            "AND e.strategy = r.strategy AND e.run_id < r.run_id "
            "ORDER BY e.run_id) AS earlier) a "
            "LEFT JOIN LATERAL (SELECT min(b.first_time) AS first_time, "
            "max(b.last_time) AS last_time "
            "FROM unnest(a.earlier || r.run_id) AS i(run_id) "
            "CROSS JOIN LATERAL (SELECT min(snapshot_time) AS first_time, "
            "max(snapshot_time) AS last_time FROM pnl_snapshots p "
            "WHERE p.run_id = i.run_id AND p.snapshot_time <= $2) b) s ON true "
            "LEFT JOIN LATERAL (SELECT max(b.day_time) AS day_time "
            "FROM unnest(a.earlier || r.run_id) AS i(run_id) "
            "CROSS JOIN LATERAL (SELECT max(snapshot_time) AS day_time "
            "FROM pnl_snapshots p WHERE p.run_id = i.run_id "
            "AND p.snapshot_time <= $1) b) d ON true "
            "WHERE r.started_at <= $2 "
            "AND (r.ended_at IS NULL OR r.ended_at > $1) "
            // One that was continued is part of the run that did.
            "AND NOT EXISTS (SELECT FROM runs n "
            "WHERE n.paper_account_id = r.paper_account_id "
            "AND n.strategy = r.strategy AND n.run_id > r.run_id "
            "AND n.started_at <= $2) "
            "ORDER BY r.run_id",
        {types::FormatIso8601(day_start), types::FormatIso8601(now)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<ReportedRun> runs;
    runs.reserve(rows->size());
    for (const auto& row : *rows) {
        if (row.size() < 12 || !row[1] || !row[2] || !row[3]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "runs: malformed row");
        }
        ReportedRun run;
        auto run_id = sql::ParseInt(row[0], "runs: run_id");
        auto started = sql::ParseMillis(row[4], "runs: started_at");
        auto ended = OptionalMillis(row[5], "runs: ended_at");
        auto first = OptionalMillis(row[6], "pnl_snapshots: snapshot_time");
        auto last = OptionalMillis(row[7], "pnl_snapshots: snapshot_time");
        if (!run_id || !started || !ended || !first || !last) {
            return std::unexpected(!run_id    ? run_id.error()
                                   : !started ? started.error()
                                   : !ended   ? ended.error()
                                   : !first   ? first.error()
                                              : last.error());
        }
        run.run_id = *run_id;
        auto earlier = ParseRunIds(row[11]);
        if (!earlier) {
            return std::unexpected(earlier.error());
        }
        run.continues = std::move(*earlier);
        run.strategy = *row[1];
        run.venue = *row[2];
        run.mode = *row[3];
        run.started = *started;
        run.ended = *ended;
        run.first_snapshot = *first;
        run.last_snapshot = *last;
        const RunState state = ClassifyRun(run, options);
        // Only counted in the report: a crash long ago costs no more queries
        // than this one, however long the run had been going.
        if (state == RunState::kForgotten) {
            runs.push_back(std::move(run));
            continue;
        }
        const bool stale = state == RunState::kStale;
        if (run.last_snapshot && row[9]) {
            const bool load_first_marks = !stale && run.mode == "paper";
            const bool load_carried_in = !stale && run.mode == "live";
            const std::optional<std::string>& day_text =
                stale ? std::nullopt : row[10];
            if (auto loaded =
                    LoadSnapshots(database, run, row[8], *row[9], day_text,
                                  load_first_marks, load_carried_in);
                !loaded) {
                return std::unexpected(loaded.error());
            }
        }
        if (!stale) {
            if (auto loaded = LoadFillCounts(database, run, day_start, now);
                !loaded) {
                return std::unexpected(loaded.error());
            }
        }
        runs.push_back(std::move(run));
    }
    return runs;
}

}  // namespace kestrel::db
