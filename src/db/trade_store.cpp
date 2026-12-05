#include "kestrel/db/trade_store.hpp"

#include <algorithm>
#include <map>
#include <tuple>
#include <utility>

#include "sql_rows.hpp"

namespace kestrel::db {

using types::Result;

namespace {

using sql::kMillis;
using sql::kRowsPerInsert;
using sql::ParseDecimal;
using sql::ParseOptional;
using sql::Text;
using sql::Values;

constexpr std::size_t kFillColumns = 1 + sql::kFillColumns;  // run_id first
constexpr std::size_t kOrderColumns = 8;
constexpr std::size_t kPnlColumns = 8;
constexpr std::size_t kLatencyColumns = 12;
constexpr std::size_t kOrderLatencyColumns = 11;

std::string RunOrderSelect() {
    return std::string(
               "venue, order_id, run_id, client_order_id, symbol, side, "
               "order_type, ") +
           kMillis + "placed_at) * 1000)::bigint";
}

Result<types::RecordedOrder> ParseRecordedOrder(const Database::Row& row) {
    const auto bad = [](const std::string& why) {
        return types::MakeError(types::ErrorCategory::kParse,
                                "run_orders: " + why);
    };
    if (row.size() < kOrderColumns) {
        return bad("malformed row");
    }
    for (std::size_t i : {0u, 1u, 3u, 4u, 5u, 6u, 7u}) {
        if (!row[i]) {
            return bad("column " + std::to_string(i) + " is NULL");
        }
    }
    types::RecordedOrder o;
    o.venue = *row[0];
    o.order_id = *row[1];
    if (row[2]) {
        auto run_id = sql::ParseInt(row[2], "run_orders: run_id");
        if (!run_id) {
            return std::unexpected(run_id.error());
        }
        o.run_id = *run_id;
    }
    o.client_order_id = *row[3];
    o.symbol = *row[4];
    if (*row[5] == "buy") {
        o.side = types::Side::kBuy;
    } else if (*row[5] == "sell") {
        o.side = types::Side::kSell;
    } else {
        return bad("unknown side '" + *row[5] + "' for " + o.order_id);
    }
    if (*row[6] == "market") {
        o.type = types::OrderType::kMarket;
    } else if (*row[6] == "limit") {
        o.type = types::OrderType::kLimit;
    } else if (*row[6] == "stop") {
        o.type = types::OrderType::kStop;
    } else {
        return bad("unknown order_type '" + *row[6] + "' for " + o.order_id);
    }
    auto placed = sql::ParseMillis(row[7], "run_orders: placed_at");
    if (!placed) {
        return std::unexpected(placed.error());
    }
    o.placed_at = *placed;
    return o;
}

Result<std::vector<types::RecordedOrder>> ParseRecordedOrders(
    const std::vector<Database::Row>& rows) {
    std::vector<types::RecordedOrder> out;
    out.reserve(rows.size());
    for (const auto& row : rows) {
        auto parsed = ParseRecordedOrder(row);
        if (!parsed) {
            return std::unexpected(parsed.error());
        }
        out.push_back(std::move(*parsed));
    }
    return out;
}

}  // namespace

Result<void> SaveRunOrders(Database& database,
                           std::span<const types::RecordedOrder> orders) {
    for (const auto& o : orders) {
        if (o.venue.empty() || o.symbol.empty() || o.order_id.empty()) {
            return types::MakeError(
                types::ErrorCategory::kInvalidArgument,
                "run_orders: venue, symbol and order_id must be non-empty");
        }
    }
    for (std::size_t done = 0; done < orders.size();) {
        const auto slice = orders.subspan(
            done, std::min(kRowsPerInsert, orders.size() - done));
        // PostgreSQL refuses two rows with the same conflict key in one
        // ON CONFLICT DO UPDATE statement; merge duplicates in order using the
        // same COALESCE / non-empty preservation rules as the SQL upsert.
        std::vector<types::RecordedOrder> batch;
        batch.reserve(slice.size());
        using Key =
            std::tuple<std::string_view, std::string_view, std::string_view>;
        std::map<Key, std::size_t> seen;
        for (const auto& o : slice) {
            const Key key{o.venue, o.symbol, o.order_id};
            if (const auto it = seen.find(key); it != seen.end()) {
                types::RecordedOrder& prev = batch[it->second];
                if (o.run_id) {
                    prev.run_id = o.run_id;
                }
                if (!o.client_order_id.empty()) {
                    prev.client_order_id = o.client_order_id;
                }
                prev.side = o.side;
                prev.type = o.type;
                prev.placed_at = o.placed_at;
            } else {
                seen.emplace(key, batch.size());
                batch.push_back(o);
            }
        }
        std::vector<std::optional<std::string>> params;
        params.reserve(batch.size() * kOrderColumns);
        for (const types::RecordedOrder& o : batch) {
            params.emplace_back(o.venue);
            params.emplace_back(o.order_id);
            params.emplace_back(
                o.run_id ? std::optional<std::string>(std::to_string(*o.run_id))
                         : std::nullopt);
            params.emplace_back(o.client_order_id);
            params.emplace_back(o.symbol);
            params.emplace_back(std::string(types::ToString(o.side)));
            params.emplace_back(std::string(types::ToString(o.type)));
            params.emplace_back(types::FormatIso8601(o.placed_at));
        }
        auto result = database.Query(
            "INSERT INTO run_orders (venue, order_id, run_id, "
            "client_order_id, symbol, side, order_type, placed_at) VALUES " +
                Values(batch.size(), kOrderColumns) +
                " ON CONFLICT (venue, symbol, order_id) DO UPDATE SET "
                "run_id = COALESCE(EXCLUDED.run_id, run_orders.run_id), "
                "client_order_id = CASE WHEN EXCLUDED.client_order_id <> '' "
                "THEN EXCLUDED.client_order_id ELSE run_orders.client_order_id "
                "END, "
                "side = EXCLUDED.side, "
                "order_type = EXCLUDED.order_type, "
                "placed_at = EXCLUDED.placed_at "
                "WHERE (run_orders.run_id, run_orders.client_order_id, "
                "run_orders.side, run_orders.order_type, "
                "run_orders.placed_at) IS DISTINCT FROM ("
                "COALESCE(EXCLUDED.run_id, run_orders.run_id), "
                "CASE WHEN EXCLUDED.client_order_id <> '' "
                "THEN EXCLUDED.client_order_id ELSE run_orders.client_order_id "
                "END, "
                "EXCLUDED.side, EXCLUDED.order_type, EXCLUDED.placed_at)",
            params);
        if (!result) {
            return std::unexpected(result.error());
        }
        done += slice.size();
    }
    return {};
}

Result<void> RecordPlacedOrder(Database& database, std::string_view venue,
                               const types::OrderRequest& request,
                               const types::OrderAcknowledgement& ack,
                               std::optional<std::int64_t> run_id) {
    types::RecordedOrder recorded;
    recorded.venue = std::string(venue);
    recorded.order_id = ack.order_id;
    recorded.run_id = run_id;
    recorded.client_order_id = ack.client_order_id;
    recorded.symbol =
        types::NormalizeSymbol(request.symbol).value_or(request.symbol);
    recorded.side = request.side;
    recorded.type = request.type;
    recorded.placed_at =
        ack.time != types::Timestamp{} ? ack.time : types::Now();
    return SaveRunOrders(database,
                         std::span<const types::RecordedOrder>(&recorded, 1));
}

Result<std::vector<types::RecordedOrder>> LoadRunOrders(
    Database& database, const std::string& venue) {
    auto rows = database.Query(
        "SELECT " + RunOrderSelect() +
            " FROM run_orders WHERE venue = $1 "
            "ORDER BY placed_at, symbol, order_id",
        {venue});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    return ParseRecordedOrders(*rows);
}

Result<std::unique_ptr<TradeStore>> TradeStore::StartRun(
    std::shared_ptr<Database> database, const RunInfo& info) {
    std::vector<std::optional<std::string>> params = {
        info.strategy, info.venue, info.mode,
        types::FormatIso8601(info.started)};
    std::string symbols_sql = "'{}'::text[]";
    std::vector<types::Symbol> normalized;
    for (const auto& raw : info.symbols) {
        if (raw.empty()) {
            continue;
        }
        types::Symbol sym = types::NormalizeSymbol(raw).value_or(raw);
        if (std::ranges::find(normalized, sym) == normalized.end()) {
            normalized.push_back(std::move(sym));
        }
    }
    if (!normalized.empty()) {
        symbols_sql = "ARRAY[";
        for (std::size_t i = 0; i < normalized.size(); ++i) {
            if (i > 0) {
                symbols_sql += ", ";
            }
            symbols_sql += "$" + std::to_string(params.size() + 1);
            params.emplace_back(normalized[i]);
        }
        symbols_sql += "]";
    }
    auto rows = database->Query(
        "INSERT INTO runs (strategy, venue, mode, started_at, symbols) "
        "VALUES ($1, $2, $3, $4, " +
            symbols_sql + ") RETURNING run_id",
        params);
    if (!rows) {
        return std::unexpected(rows.error());
    }
    if (rows->empty() || (*rows)[0].empty()) {
        return types::MakeError(types::ErrorCategory::kParse,
                                "runs: INSERT RETURNING produced no run_id");
    }
    auto run_id = sql::ParseInt((*rows)[0][0], "runs: run_id");
    if (!run_id) {
        return std::unexpected(run_id.error());
    }
    return std::unique_ptr<TradeStore>(
        new TradeStore(std::move(database), *run_id));
}

Result<void> TradeStore::WriteFills(std::span<const types::Fill> fills) {
    for (std::size_t done = 0; done < fills.size();) {
        const auto batch =
            fills.subspan(done, std::min(kRowsPerInsert, fills.size() - done));
        std::vector<std::optional<std::string>> params;
        params.reserve(batch.size() * kFillColumns);
        for (const auto& f : batch) {
            params.emplace_back(std::to_string(mRunId));
            sql::AppendFill(params, f);
        }
        auto result = mDatabase->Query(
            std::string("INSERT INTO fills (run_id, ") + sql::kFillColumnNames +
                ") VALUES " + Values(batch.size(), kFillColumns) +
                " ON CONFLICT (run_id, fill_id) DO NOTHING",
            params);
        if (!result) {
            return std::unexpected(result.error());
        }
        done += batch.size();
    }
    return {};
}

Result<void> TradeStore::WriteOrders(
    std::span<const types::RecordedOrder> orders) {
    std::vector<types::RecordedOrder> stamped;
    stamped.reserve(orders.size());
    for (const auto& o : orders) {
        types::RecordedOrder copy = o;
        if (!copy.run_id) {
            copy.run_id = mRunId;
        }
        stamped.push_back(std::move(copy));
    }
    return SaveRunOrders(*mDatabase, stamped);
}

Result<void> TradeStore::WritePnl(types::Timestamp time,
                                  std::span<const trading::PnlRow> rows) {
    for (std::size_t done = 0; done < rows.size();) {
        const auto batch =
            rows.subspan(done, std::min(kRowsPerInsert, rows.size() - done));
        std::vector<std::optional<std::string>> params;
        params.reserve(batch.size() * kPnlColumns);
        for (const auto& r : batch) {
            params.emplace_back(std::to_string(mRunId));
            params.emplace_back(types::FormatIso8601(time));
            params.emplace_back(r.symbol);
            params.emplace_back(r.quantity.ToString());
            params.emplace_back(r.average_price.ToString());
            params.emplace_back(Text(r.mark_price));
            params.emplace_back(r.realized.ToString());
            params.emplace_back(Text(r.unrealized));
        }
        auto result = mDatabase->Query(
            "INSERT INTO pnl_snapshots (run_id, snapshot_time, symbol, "
            "quantity, average_price, mark_price, realized, unrealized) "
            "VALUES " +
                Values(batch.size(), kPnlColumns) +
                " ON CONFLICT (run_id, snapshot_time, symbol) DO NOTHING",
            params);
        if (!result) {
            return std::unexpected(result.error());
        }
        done += batch.size();
    }
    return {};
}

Result<void> TradeStore::WriteLatency(
    types::Timestamp start, types::Timestamp end,
    std::span<const types::EndpointLatency> rows) {
    for (std::size_t done = 0; done < rows.size();) {
        const auto batch =
            rows.subspan(done, std::min(kRowsPerInsert, rows.size() - done));
        std::vector<std::optional<std::string>> params;
        params.reserve(batch.size() * kLatencyColumns);
        for (const auto& r : batch) {
            params.emplace_back(std::to_string(mRunId));
            params.emplace_back(types::FormatIso8601(start));
            params.emplace_back(types::FormatIso8601(end));
            params.emplace_back(r.endpoint);
            params.emplace_back(std::to_string(r.count));
            params.emplace_back(std::to_string(r.errors));
            params.emplace_back(std::to_string(r.rate_limited));
            params.emplace_back(std::to_string(r.min_ms));
            params.emplace_back(std::to_string(r.p50_ms));
            params.emplace_back(std::to_string(r.p95_ms));
            params.emplace_back(std::to_string(r.p99_ms));
            params.emplace_back(std::to_string(r.max_ms));
        }
        auto result = mDatabase->Query(
            "INSERT INTO venue_latency (run_id, window_start, window_end, "
            "endpoint, calls, errors, rate_limited, min_ms, p50_ms, p95_ms, "
            "p99_ms, max_ms) VALUES " +
                Values(batch.size(), kLatencyColumns) +
                " ON CONFLICT (run_id, window_start, endpoint) DO NOTHING",
            params);
        if (!result) {
            return std::unexpected(result.error());
        }
        done += batch.size();
    }
    return {};
}

Result<void> TradeStore::WriteOrderLatency(
    types::Timestamp start, types::Timestamp end,
    std::span<const types::OrderLatency> rows) {
    for (std::size_t done = 0; done < rows.size();) {
        const auto batch =
            rows.subspan(done, std::min(kRowsPerInsert, rows.size() - done));
        std::vector<std::optional<std::string>> params;
        params.reserve(batch.size() * kOrderLatencyColumns);
        for (const auto& r : batch) {
            params.emplace_back(std::to_string(mRunId));
            params.emplace_back(types::FormatIso8601(start));
            params.emplace_back(types::FormatIso8601(end));
            params.emplace_back(r.metric);
            params.emplace_back(std::to_string(r.count));
            params.emplace_back(std::to_string(r.errors));
            params.emplace_back(std::to_string(r.min_ms));
            params.emplace_back(std::to_string(r.p50_ms));
            params.emplace_back(std::to_string(r.p95_ms));
            params.emplace_back(std::to_string(r.p99_ms));
            params.emplace_back(std::to_string(r.max_ms));
        }
        auto result = mDatabase->Query(
            "INSERT INTO order_latency (run_id, window_start, window_end, "
            "metric, calls, errors, min_ms, p50_ms, p95_ms, p99_ms, max_ms) "
            "VALUES " +
                Values(batch.size(), kOrderLatencyColumns) +
                " ON CONFLICT (run_id, window_start, metric) DO NOTHING",
            params);
        if (!result) {
            return std::unexpected(result.error());
        }
        done += batch.size();
    }
    return {};
}

Result<void> TradeStore::Finish(types::Timestamp time) {
    auto result =
        mDatabase->Query("UPDATE runs SET ended_at = $2 WHERE run_id = $1",
                         {std::to_string(mRunId), types::FormatIso8601(time)});
    if (!result) {
        return std::unexpected(result.error());
    }
    return {};
}

Result<std::vector<types::Fill>> TradeStore::LoadFills() const {
    auto rows = mDatabase->Query(
        "SELECT " + sql::FillSelect() +
            " FROM fills WHERE run_id = $1 ORDER BY fill_time, fill_id",
        {std::to_string(mRunId)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<types::Fill> fills;
    for (const auto& row : *rows) {
        auto fill = sql::ParseFill(row);
        if (!fill) {
            return std::unexpected(fill.error());
        }
        fills.push_back(std::move(*fill));
    }
    return fills;
}

Result<std::vector<types::RecordedOrder>> TradeStore::LoadOrders() const {
    auto rows = mDatabase->Query(
        "SELECT " + RunOrderSelect() +
            " FROM run_orders WHERE run_id = $1 "
            "ORDER BY placed_at, symbol, order_id",
        {std::to_string(mRunId)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    return ParseRecordedOrders(*rows);
}

Result<std::vector<TradeStore::StoredPnl>> TradeStore::LoadPnl() const {
    auto rows = mDatabase->Query(
        std::string("SELECT ") + kMillis +
            "snapshot_time) * 1000)::bigint, symbol, quantity, average_price, "
            "mark_price, realized, unrealized FROM pnl_snapshots "
            "WHERE run_id = $1 ORDER BY snapshot_time, symbol",
        {std::to_string(mRunId)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<StoredPnl> out;
    for (const auto& row : *rows) {
        if (row.size() < 7 || !row[1]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "pnl_snapshots: malformed row");
        }
        StoredPnl s;
        auto time = sql::ParseMillis(row[0], "pnl_snapshots: time");
        if (!time) {
            return std::unexpected(time.error());
        }
        s.time = *time;
        s.row.symbol = *row[1];
        auto qty = ParseDecimal(row[2], "pnl_snapshots: quantity");
        auto avg = ParseDecimal(row[3], "pnl_snapshots: average_price");
        auto mark = ParseOptional(row[4], "pnl_snapshots: mark_price");
        auto realized = ParseDecimal(row[5], "pnl_snapshots: realized");
        auto unrealized = ParseOptional(row[6], "pnl_snapshots: unrealized");
        if (!qty) return std::unexpected(qty.error());
        if (!avg) return std::unexpected(avg.error());
        if (!mark) return std::unexpected(mark.error());
        if (!realized) return std::unexpected(realized.error());
        if (!unrealized) return std::unexpected(unrealized.error());
        s.row.quantity = *qty;
        s.row.average_price = *avg;
        s.row.mark_price = *mark;
        s.row.realized = *realized;
        s.row.unrealized = *unrealized;
        out.push_back(std::move(s));
    }
    return out;
}

Result<std::vector<TradeStore::StoredLatency>> TradeStore::LoadLatency() const {
    auto rows = mDatabase->Query(
        std::string("SELECT ") + kMillis + "window_start) * 1000)::bigint, " +
            kMillis +
            "window_end) * 1000)::bigint, endpoint, calls, errors, "
            "rate_limited, min_ms, p50_ms, p95_ms, p99_ms, max_ms "
            "FROM venue_latency WHERE run_id = $1 "
            "ORDER BY window_start, endpoint",
        {std::to_string(mRunId)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<StoredLatency> out;
    for (const auto& row : *rows) {
        if (row.size() < 11) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "venue_latency: malformed row");
        }
        StoredLatency s;
        auto start = sql::ParseMillis(row[0], "venue_latency: window_start");
        auto end = sql::ParseMillis(row[1], "venue_latency: window_end");
        if (!start || !end) {
            return std::unexpected(!start ? start.error() : end.error());
        }
        s.start = *start;
        s.end = *end;
        s.row.endpoint = row[2].value_or("");
        std::uint64_t* const counts[] = {&s.row.count, &s.row.errors,
                                         &s.row.rate_limited};
        for (std::size_t i = 0; i < 3; ++i) {
            auto n = sql::ParseNumber<std::uint64_t>(row[3 + i],
                                                     "venue_latency: counts");
            if (!n) {
                return std::unexpected(n.error());
            }
            *counts[i] = *n;
        }
        double* const times[] = {&s.row.min_ms, &s.row.p50_ms, &s.row.p95_ms,
                                 &s.row.p99_ms, &s.row.max_ms};
        for (std::size_t i = 0; i < 5; ++i) {
            auto ms =
                sql::ParseNumber<double>(row[6 + i], "venue_latency: times");
            if (!ms) {
                return std::unexpected(ms.error());
            }
            *times[i] = *ms;
        }
        out.push_back(std::move(s));
    }
    return out;
}

Result<std::vector<TradeStore::StoredOrderLatency>>
TradeStore::LoadOrderLatency() const {
    auto rows = mDatabase->Query(
        std::string("SELECT ") + kMillis + "window_start) * 1000)::bigint, " +
            kMillis +
            "window_end) * 1000)::bigint, metric, calls, errors, min_ms, "
            "p50_ms, p95_ms, p99_ms, max_ms "
            "FROM order_latency WHERE run_id = $1 "
            "ORDER BY window_start, metric",
        {std::to_string(mRunId)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<StoredOrderLatency> out;
    for (const auto& row : *rows) {
        if (row.size() < 10 || !row[2]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "order_latency: malformed row");
        }
        StoredOrderLatency s;
        auto start = sql::ParseMillis(row[0], "order_latency: window_start");
        auto end = sql::ParseMillis(row[1], "order_latency: window_end");
        if (!start || !end) {
            return std::unexpected(!start ? start.error() : end.error());
        }
        s.start = *start;
        s.end = *end;
        s.row.metric = *row[2];
        std::uint64_t* const counts[] = {&s.row.count, &s.row.errors};
        for (std::size_t i = 0; i < 2; ++i) {
            auto n = sql::ParseNumber<std::uint64_t>(row[3 + i],
                                                     "order_latency: counts");
            if (!n) {
                return std::unexpected(n.error());
            }
            *counts[i] = *n;
        }
        double* const times[] = {&s.row.min_ms, &s.row.p50_ms, &s.row.p95_ms,
                                 &s.row.p99_ms, &s.row.max_ms};
        for (std::size_t i = 0; i < 5; ++i) {
            auto ms =
                sql::ParseNumber<double>(row[5 + i], "order_latency: times");
            if (!ms) {
                return std::unexpected(ms.error());
            }
            *times[i] = *ms;
        }
        out.push_back(std::move(s));
    }
    return out;
}

}  // namespace kestrel::db
