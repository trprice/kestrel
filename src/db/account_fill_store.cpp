#include "kestrel/db/account_fill_store.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>

#include "kestrel/db/trade_store.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "kestrel/trading/client_order_id.hpp"
#include "sql_rows.hpp"

namespace kestrel::db {

using types::Result;

namespace {

constexpr std::size_t kColumns = 1 + sql::kFillColumns;  // venue first

std::string JoinedFillSelect() {
    return std::string(
               "af.fill_id, af.order_id, "
               "CASE WHEN af.client_order_id <> '' THEN af.client_order_id "
               "ELSE COALESCE(ro.client_order_id, '') END, "
               "af.symbol, af.side, af.quantity, af.price, af.fee, "
               "af.fee_asset, af.liquidity, ") +
           sql::kMillis + "af.fill_time) * 1000)::bigint";
}

}  // namespace

Result<std::size_t> AccountFillStore::Save(const std::string& venue,
                                           std::span<const types::Fill> fills) {
    std::size_t stored = 0;
    for (std::size_t done = 0; done < fills.size();) {
        const auto batch = fills.subspan(
            done, std::min(sql::kRowsPerInsert, fills.size() - done));
        std::vector<std::optional<std::string>> params;
        params.reserve(batch.size() * kColumns);
        for (const auto& f : batch) {
            params.emplace_back(venue);
            sql::AppendFill(params, f);
        }
        auto rows = mDatabase->Query(
            std::string("INSERT INTO account_fills (venue, ") +
                sql::kFillColumnNames + ") VALUES " +
                sql::Values(batch.size(), kColumns) +
                " ON CONFLICT (venue, fill_id) DO NOTHING RETURNING 1",
            params);
        if (!rows) {
            return std::unexpected(rows.error());
        }
        stored += rows->size();
        done += batch.size();
    }
    return stored;
}

Result<std::optional<types::Timestamp>> AccountFillStore::Newest(
    const std::string& venue, const types::Symbol& symbol) const {
    auto rows = mDatabase->Query(
        std::string("SELECT ") + sql::kMillis +
            "max(fill_time)) * 1000)::bigint FROM account_fills "
            "WHERE venue = $1 AND symbol = $2",
        {venue, symbol});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    if (rows->empty() || !(*rows)[0][0]) {
        return std::optional<types::Timestamp>{};
    }
    auto newest = sql::ParseMillis((*rows)[0][0], "account_fills: newest");
    if (!newest) {
        return std::unexpected(newest.error());
    }
    return std::optional<types::Timestamp>(*newest);
}

Result<std::vector<types::Fill>> AccountFillStore::Load(
    const std::string& venue, types::Timestamp from, types::Timestamp to,
    const std::optional<types::Symbol>& symbol) const {
    std::vector<std::optional<std::string>> params = {
        venue, types::FormatIso8601(from), types::FormatIso8601(to)};
    std::string where =
        "af.venue = $1 AND af.fill_time >= $2 AND af.fill_time < $3";
    if (symbol) {
        where += " AND af.symbol = $4";
        params.emplace_back(*symbol);
    }
    auto rows = mDatabase->Query(
        "SELECT " + JoinedFillSelect() +
            " FROM account_fills af "
            "LEFT JOIN run_orders ro USING (venue, symbol, order_id) WHERE " +
            where + " ORDER BY af.fill_time, af.fill_id",
        params);
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<types::Fill> fills;
    fills.reserve(rows->size());
    for (const auto& row : *rows) {
        auto fill = sql::ParseFill(row);
        if (!fill) {
            return std::unexpected(fill.error());
        }
        fills.push_back(std::move(*fill));
    }
    return fills;
}

Result<std::vector<AccountFill>> AccountFillStore::LoadWithRuns(
    const std::string& venue, types::Timestamp from, types::Timestamp to,
    const std::optional<types::Symbol>& symbol) const {
    std::vector<std::optional<std::string>> params = {
        venue, types::FormatIso8601(from), types::FormatIso8601(to)};
    std::string where =
        "af.venue = $1 AND af.fill_time >= $2 AND af.fill_time < $3";
    if (symbol) {
        where += " AND af.symbol = $4";
        params.emplace_back(*symbol);
    }
    auto rows = mDatabase->Query(
        "SELECT " + JoinedFillSelect() +
            ", ro.order_id IS NOT NULL, ro.run_id "
            "FROM account_fills af "
            "LEFT JOIN run_orders ro USING (venue, symbol, order_id) WHERE " +
            where + " ORDER BY af.fill_time, af.fill_id",
        params);
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<AccountFill> out;
    out.reserve(rows->size());
    for (const auto& row : *rows) {
        if (row.size() < sql::kFillColumns + 2 || !row[sql::kFillColumns]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "account_fills: malformed joined row");
        }
        auto fill = sql::ParseFill(row);
        if (!fill) {
            return std::unexpected(fill.error());
        }
        const bool in_run_orders = *row[sql::kFillColumns] == "t";
        std::optional<std::int64_t> run_id;
        if (row[sql::kFillColumns + 1]) {
            auto parsed = sql::ParseInt(row[sql::kFillColumns + 1],
                                        "account_fills: run_id");
            if (!parsed) {
                return std::unexpected(parsed.error());
            }
            run_id = *parsed;
        }
        const bool kestrel =
            in_run_orders ||
            trading::IsKestrelClientOrderId(fill->client_order_id);
        out.push_back(AccountFill{std::move(*fill), kestrel, run_id});
    }
    return out;
}

Result<std::vector<types::Fill>> AccountFillStore::LoadUpTo(
    const std::string& venue, types::Timestamp up_to,
    std::span<const std::string> assets) const {
    // `< up_to + 1 ms` includes every row in `up_to`'s millisecond, even one
    // stored with sub-millisecond TIMESTAMPTZ precision.
    const auto cutoff =
        types::FormatIso8601(up_to + std::chrono::milliseconds(1));
    std::vector<std::optional<std::string>> params = {venue, cutoff};
    std::string where = "af.venue = $1 AND af.fill_time < $2";
    if (!assets.empty()) {
        std::string list;
        for (std::size_t i = 0; i < assets.size(); ++i) {
            list += (i ? ", $" : "$") + std::to_string(params.size() + 1);
            params.emplace_back(assets[i]);
        }
        where += " AND (upper(split_part(af.symbol, '/', 1)) IN (" + list +
                 ") OR upper(split_part(af.symbol, '/', 2)) IN (" + list + "))";
    }
    auto rows = mDatabase->Query(
        "SELECT " + JoinedFillSelect() +
            " FROM account_fills af "
            "LEFT JOIN run_orders ro USING (venue, symbol, order_id) WHERE " +
            where + " ORDER BY af.fill_time, length(af.fill_id), af.fill_id",
        params);
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<types::Fill> fills;
    fills.reserve(rows->size());
    for (const auto& row : *rows) {
        auto fill = sql::ParseFill(row);
        if (!fill) {
            return std::unexpected(fill.error());
        }
        fills.push_back(std::move(*fill));
    }
    return fills;
}

// Re-read before the newest stored fill: a venue may report a fill late
// (Schwab's transactions can lag the executions they index), after a newer
// one was stored.
constexpr std::chrono::hours kSyncOverlap{1};

Result<types::Timestamp> SyncStart(const AccountFillStore& store,
                                   const std::string& venue,
                                   const std::vector<types::Symbol>& symbols,
                                   types::Timestamp first_since) {
    if (symbols.empty()) {
        return first_since;
    }
    std::optional<types::Timestamp> start;
    for (const types::Symbol& symbol : symbols) {
        auto newest = store.Newest(venue, symbol);
        if (!newest) {
            return std::unexpected(newest.error());
        }
        const types::Timestamp candidate =
            *newest ? **newest - kSyncOverlap : first_since;
        start = start ? std::min(*start, candidate) : candidate;
    }
    return *start;
}

Result<FillSync> SyncAccountFills(trading::TradingVenue& venue,
                                  AccountFillStore& store,
                                  const std::vector<types::Symbol>& symbols,
                                  types::Timestamp first_since) {
    const std::string name(venue.Name());
    auto start = SyncStart(store, name, symbols, first_since);
    if (!start) {
        return std::unexpected(start.error());
    }
    FillSync sync;
    sync.since = *start;
    auto fills = venue.GetFills(sync.since);
    if (!fills) {
        return std::unexpected(fills.error());
    }
    sync.fetched = fills->size();
    auto stored = store.Save(name, *fills);
    if (!stored) {
        return std::unexpected(stored.error());
    }
    sync.stored = *stored;
    return sync;
}

Result<StartingFills> SyncAndLoadStartingFills(
    trading::TradingVenue& venue, AccountFillStore& store,
    const std::vector<types::Symbol>& symbols,
    std::span<const std::string> assets,
    const std::function<types::Timestamp()>& clock) {
    const types::Timestamp now = clock();
    const auto synced = SyncAccountFills(
        venue, store, symbols, now - std::chrono::days(kFirstSyncDays));
    if (synced) {
        spdlog::info(
            "account_fills: synced {} fills from {} ({} new) before working "
            "out the starting cost basis",
            synced->fetched, types::FormatIso8601(synced->since),
            synced->stored);
    } else {
        spdlog::warn(
            "account_fills: sync before the run failed ({}); working out the "
            "starting cost basis from the fills stored so far, which may miss "
            "trades since the last `account --store`",
            synced.error().ToString());
    }
    const types::Timestamp since = clock();
    auto fills = store.LoadUpTo(std::string(venue.Name()), since, assets);
    if (!fills) {
        return std::unexpected(fills.error());
    }
    return StartingFills{since, std::move(*fills)};
}

namespace {

class DatabaseOrderBackfillStore final : public OrderBackfillStore {
   public:
    explicit DatabaseOrderBackfillStore(Database& database)
        : mDatabase(database) {}

    Result<std::size_t> CopyKnownClientOrderIds(
        const std::string& venue) override {
        auto rows = mDatabase.Query(
            "UPDATE account_fills af "
            "SET client_order_id = CASE WHEN af.client_order_id = '' "
            "THEN ro.client_order_id ELSE af.client_order_id END, "
            "order_checked = TRUE "
            "FROM run_orders ro "
            "WHERE af.venue = $1 AND ro.venue = af.venue "
            "AND ro.symbol = af.symbol AND ro.order_id = af.order_id "
            "AND (NOT af.order_checked "
            "OR (af.client_order_id = '' AND ro.client_order_id <> '')) "
            "RETURNING 1",
            {venue});
        if (!rows) {
            return std::unexpected(rows.error());
        }
        return rows->size();
    }

    Result<std::vector<std::pair<types::Symbol, std::string>>> UncheckedOrders(
        const std::string& venue) override {
        auto rows = mDatabase.Query(
            "SELECT DISTINCT af.symbol, af.order_id "
            "FROM account_fills af "
            "WHERE af.venue = $1 AND NOT af.order_checked "
            "AND NOT EXISTS ("
            "SELECT 1 FROM run_orders ro "
            "WHERE ro.venue = af.venue AND ro.symbol = af.symbol "
            "AND ro.order_id = af.order_id"
            ") ORDER BY af.symbol, af.order_id",
            {venue});
        if (!rows) {
            return std::unexpected(rows.error());
        }
        std::vector<std::pair<types::Symbol, std::string>> out;
        out.reserve(rows->size());
        for (const auto& row : *rows) {
            if (row.size() < 2 || !row[0] || !row[1]) {
                return types::MakeError(
                    types::ErrorCategory::kParse,
                    "account_fills: malformed unchecked order row");
            }
            out.emplace_back(*row[0], *row[1]);
        }
        return out;
    }

    Result<std::optional<std::int64_t>> ResolveRunId(
        const std::string& venue, const types::Symbol& symbol,
        const std::string& order_id, const std::string& client_order_id,
        types::Timestamp placed_at) override {
        if (const auto parsed =
                trading::ParseClientOrderRunId(client_order_id)) {
            if (placed_at != types::Timestamp{}) {
                auto exists = mDatabase.Query(
                    "SELECT 1 FROM runs WHERE run_id = $1 AND venue = $2 "
                    "AND mode = 'live' "
                    "AND $3::timestamptz >= started_at - INTERVAL '5 minutes' "
                    "AND (ended_at IS NULL "
                    "OR $3::timestamptz <= ended_at + INTERVAL '24 hours')",
                    {std::to_string(*parsed), venue,
                     types::FormatIso8601(placed_at)});
                if (!exists) {
                    return std::unexpected(exists.error());
                }
                if (!exists->empty()) {
                    return parsed;
                }
            }
            // A 4-part "kst-<run_id>-<tag4>-<seq>" explicitly names the run
            // that placed it; if that run is missing or implausible in this
            // database (e.g. placed from another machine's DB), keep run_id
            // NULL rather than mis-linking via `fills`.
            if (std::ranges::count(client_order_id, '-') >= 3) {
                return std::optional<std::int64_t>{};
            }
        }
        auto fills_rows = mDatabase.Query(
            "SELECT MIN(f.run_id), COUNT(DISTINCT f.run_id) "
            "FROM fills f JOIN runs r USING (run_id) "
            "WHERE r.venue = $1 AND r.mode = 'live' "
            "AND f.symbol = $2 AND f.order_id = $3",
            {venue, symbol, order_id});
        if (!fills_rows) {
            return std::unexpected(fills_rows.error());
        }
        if (!fills_rows->empty() && (*fills_rows)[0].size() >= 2 &&
            (*fills_rows)[0][0] && (*fills_rows)[0][1]) {
            auto count = sql::ParseInt((*fills_rows)[0][1], "fills: run count");
            if (!count) {
                return std::unexpected(count.error());
            }
            if (*count == 1) {
                auto run_id =
                    sql::ParseInt((*fills_rows)[0][0], "fills: run_id");
                if (!run_id) {
                    return std::unexpected(run_id.error());
                }
                return std::optional<std::int64_t>(*run_id);
            }
        }
        return std::optional<std::int64_t>{};
    }

    Result<void> RecordKestrelOrder(
        const types::RecordedOrder& order) override {
        if (auto saved = SaveRunOrders(
                mDatabase, std::span<const types::RecordedOrder>(&order, 1));
            !saved) {
            return saved;
        }
        auto updated = mDatabase.Query(
            "UPDATE account_fills "
            "SET client_order_id = CASE WHEN client_order_id = '' THEN $4 "
            "ELSE client_order_id END, "
            "order_checked = TRUE "
            "WHERE venue = $1 AND symbol = $2 AND order_id = $3 "
            "AND (NOT order_checked OR (client_order_id = '' AND $4 <> ''))",
            {order.venue, order.symbol, order.order_id, order.client_order_id});
        if (!updated) {
            return std::unexpected(updated.error());
        }
        return {};
    }

    Result<void> MarkExternalOrder(
        const std::string& venue, const types::Symbol& symbol,
        const std::string& order_id,
        const std::string& client_order_id) override {
        auto updated = mDatabase.Query(
            "UPDATE account_fills "
            "SET client_order_id = CASE WHEN client_order_id = '' THEN $4 "
            "ELSE client_order_id END, "
            "order_checked = TRUE "
            "WHERE venue = $1 AND symbol = $2 AND order_id = $3 "
            "AND (NOT order_checked OR (client_order_id = '' AND $4 <> ''))",
            {venue, symbol, order_id, client_order_id});
        if (!updated) {
            return std::unexpected(updated.error());
        }
        return {};
    }

   private:
    Database& mDatabase;
};

}  // namespace

Result<OrderBackfill> BackfillAccountOrders(
    trading::BinanceUSTradingVenue& venue, OrderBackfillStore& store,
    std::string_view venue_name) {
    const std::string target_venue(
        venue_name.empty() ? venue.Name() : venue_name);
    OrderBackfill summary;
    auto copied = store.CopyKnownClientOrderIds(target_venue);
    if (!copied) {
        return std::unexpected(copied.error());
    }
    summary.from_run_orders = *copied;

    auto unchecked = store.UncheckedOrders(target_venue);
    if (!unchecked) {
        return std::unexpected(unchecked.error());
    }
    for (const auto& [symbol, order_id] : *unchecked) {
        auto order = venue.GetOrder(symbol, order_id);
        if (!order) {
            ++summary.failed;
            if (order.error().category == types::ErrorCategory::kNotFound) {
                spdlog::warn(
                    "account_fills backfill: order {} on {} not found on {}: "
                    "{}",
                    order_id, symbol, target_venue, order.error().ToString());
                continue;
            }
            if (order.error().category == types::ErrorCategory::kRateLimit ||
                order.error().category == types::ErrorCategory::kAuth) {
                spdlog::error("account_fills backfill: stopping on {}: {}",
                              order_id, order.error().ToString());
                break;
            }
            spdlog::error(
                "account_fills backfill: could not look up order {} on {}: {}",
                order_id, symbol, order.error().ToString());
            continue;
        }
        const types::Symbol expected_symbol =
            types::NormalizeSymbol(symbol).value_or(symbol);
        const types::Symbol actual_symbol =
            types::NormalizeSymbol(order->symbol).value_or(order->symbol);
        if (actual_symbol.empty() || actual_symbol != expected_symbol ||
            order->order_id != order_id) {
            ++summary.failed;
            spdlog::error(
                "account_fills backfill: {} returned ({}, {}) when asked for "
                "({}, {})",
                target_venue, order->symbol, order->order_id, symbol, order_id);
            continue;
        }
        ++summary.checked;
        if (trading::IsKestrelClientOrderId(order->client_order_id)) {
            const types::Timestamp placed_at =
                order->created_time != types::Timestamp{} ? order->created_time
                                                          : order->updated_time;
            auto run_id =
                store.ResolveRunId(target_venue, expected_symbol, order_id,
                                   order->client_order_id, placed_at);
            if (!run_id) {
                return std::unexpected(run_id.error());
            }
            types::RecordedOrder recorded;
            recorded.venue = target_venue;
            recorded.order_id = order_id;
            recorded.run_id = *run_id;
            recorded.client_order_id = order->client_order_id;
            recorded.symbol = expected_symbol;
            recorded.side = order->side;
            recorded.type = order->type;
            recorded.placed_at = placed_at;
            if (auto saved = store.RecordKestrelOrder(recorded); !saved) {
                return std::unexpected(saved.error());
            }
            ++summary.kestrel;
            if (*run_id) {
                ++summary.matched_runs;
            }
        } else {
            if (auto marked = store.MarkExternalOrder(
                    target_venue, expected_symbol, order_id,
                    order->client_order_id);
                !marked) {
                return std::unexpected(marked.error());
            }
            ++summary.external;
        }
    }
    return summary;
}

Result<OrderBackfill> BackfillAccountOrders(
    trading::BinanceUSTradingVenue& venue, Database& database,
    std::string_view venue_name) {
    DatabaseOrderBackfillStore store(database);
    return BackfillAccountOrders(venue, store, venue_name);
}

}  // namespace kestrel::db
