#include "kestrel/db/bar_store.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>

#include "sql_rows.hpp"

namespace kestrel::db {

using types::Result;

namespace {

constexpr std::size_t kColumns = 9;
// PostgreSQL allows 65535 bind parameters per statement.
constexpr std::size_t kRowsPerInsert = 1000;

std::string InsertSql(std::size_t rows) {
    std::string sql =
        "INSERT INTO bars (venue, symbol, timeframe, open_time, open, high, "
        "low, close, volume) VALUES ";
    for (std::size_t r = 0; r < rows; ++r) {
        sql += r ? ", (" : "(";
        for (std::size_t c = 0; c < kColumns; ++c) {
            sql += (c ? ", $" : "$") + std::to_string(r * kColumns + c + 1);
        }
        sql += ")";
    }
    sql +=
        " ON CONFLICT (venue, symbol, timeframe, open_time) DO UPDATE SET "
        "open = EXCLUDED.open, high = EXCLUDED.high, low = EXCLUDED.low, "
        "close = EXCLUDED.close, volume = EXCLUDED.volume";
    return sql;
}

}  // namespace

Result<std::size_t> BarStore::Save(const std::string& venue,
                                   const types::Symbol& symbol,
                                   types::Timeframe timeframe,
                                   std::span<const types::Bar> bars) {
    const std::string tf(types::ToString(timeframe));
    std::size_t written = 0;
    while (written < bars.size()) {
        const auto batch = bars.subspan(
            written, std::min(kRowsPerInsert, bars.size() - written));
        std::vector<std::optional<std::string>> params;
        params.reserve(batch.size() * kColumns);
        for (const auto& b : batch) {
            params.emplace_back(venue);
            params.emplace_back(symbol);
            params.emplace_back(tf);
            params.emplace_back(types::FormatIso8601(b.open_time));
            params.emplace_back(b.open.ToString());
            params.emplace_back(b.high.ToString());
            params.emplace_back(b.low.ToString());
            params.emplace_back(b.close.ToString());
            params.emplace_back(b.volume.ToString());
        }
        auto result = mDatabase->Query(InsertSql(batch.size()), params);
        if (!result) {
            return std::unexpected(result.error());
        }
        written += batch.size();
    }
    return written;
}

Result<std::vector<types::Bar>> BarStore::Load(const std::string& venue,
                                               const types::Symbol& symbol,
                                               types::Timeframe timeframe,
                                               types::Timestamp start,
                                               types::Timestamp end) {
    auto rows = mDatabase->Query(
        "SELECT (extract(epoch FROM open_time) * 1000)::bigint, open, high, "
        "low, close, volume FROM bars WHERE venue = $1 AND symbol = $2 AND "
        "timeframe = $3 AND open_time >= $4 AND open_time < $5 "
        "ORDER BY open_time",
        {venue, symbol, std::string(types::ToString(timeframe)),
         types::FormatIso8601(start), types::FormatIso8601(end)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<types::Bar> bars;
    bars.reserve(rows->size());
    for (const auto& row : *rows) {
        if (row.size() < 6) {
            return MakeError(types::ErrorCategory::kParse,
                             "bars: row has fewer than 6 columns");
        }
        types::Bar bar;
        auto open_time = sql::ParseMillis(row[0], "bars: open_time");
        if (!open_time) {
            return std::unexpected(open_time.error());
        }
        bar.open_time = *open_time;
        types::Decimal* fields[] = {&bar.open, &bar.high, &bar.low, &bar.close,
                                    &bar.volume};
        for (std::size_t i = 0; i < 5; ++i) {
            if (!row[i + 1]) {
                return MakeError(types::ErrorCategory::kParse,
                                 "bars: NULL numeric column");
            }
            auto d = types::Decimal::Parse(*row[i + 1]);
            if (!d) {
                return std::unexpected(d.error());
            }
            *fields[i] = *d;
        }
        bars.push_back(bar);
    }
    return bars;
}

Result<bool> BarStore::Any(const std::string& venue,
                           const types::Symbol& symbol,
                           types::Timeframe timeframe) {
    auto rows = mDatabase->Query(
        "SELECT 1 FROM bars WHERE venue = $1 AND symbol = $2 AND "
        "timeframe = $3 LIMIT 1",
        {venue, symbol, std::string(types::ToString(timeframe))});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    return !rows->empty();
}

Result<void> BarStore::SaveFlag(const std::string& venue,
                                const types::Symbol& symbol,
                                types::Timeframe timeframe,
                                const BarFlag& flag) {
    if (flag.end <= flag.start) {
        return MakeError(types::ErrorCategory::kInvalidArgument,
                         "bar flag: end must be after start");
    }
    const char* kind = "missing";
    if (flag.kind == BarFlag::Kind::kBad) {
        kind = "bad";
    } else if (flag.kind == BarFlag::Kind::kWick) {
        kind = "wick";
    }
    auto result = mDatabase->Query(
        "INSERT INTO bar_flags (venue, symbol, timeframe, start_time, "
        "end_time, kind, reason) VALUES ($1, $2, $3, $4, $5, $6, $7) "
        "ON CONFLICT (venue, symbol, timeframe, start_time) DO UPDATE SET "
        "end_time = EXCLUDED.end_time, kind = EXCLUDED.kind, "
        "reason = EXCLUDED.reason, flagged_at = now() "
        "WHERE (bar_flags.end_time, bar_flags.kind, bar_flags.reason) "
        "IS DISTINCT FROM (EXCLUDED.end_time, EXCLUDED.kind, EXCLUDED.reason)",
        {venue, symbol, std::string(types::ToString(timeframe)),
         types::FormatIso8601(flag.start), types::FormatIso8601(flag.end),
         std::string(kind), flag.reason});
    if (!result) {
        return std::unexpected(result.error());
    }
    return {};
}

Result<std::vector<BarFlag>> BarStore::LoadFlags(const std::string& venue,
                                                 const types::Symbol& symbol,
                                                 types::Timeframe timeframe,
                                                 types::Timestamp start,
                                                 types::Timestamp end) {
    auto rows = mDatabase->Query(
        "SELECT (extract(epoch FROM start_time) * 1000)::bigint, "
        "(extract(epoch FROM end_time) * 1000)::bigint, kind, reason "
        "FROM bar_flags WHERE venue = $1 AND symbol = $2 AND timeframe = $3 "
        "AND start_time < $5 AND end_time > $4 ORDER BY start_time",
        {venue, symbol, std::string(types::ToString(timeframe)),
         types::FormatIso8601(start), types::FormatIso8601(end)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<BarFlag> flags;
    flags.reserve(rows->size());
    for (const auto& row : *rows) {
        if (row.size() < 4 || !row[2] || !row[3]) {
            return MakeError(types::ErrorCategory::kParse,
                             "bar_flags: short row or NULL column");
        }
        BarFlag flag;
        auto first = sql::ParseMillis(row[0], "bar_flags: start_time");
        if (!first) {
            return std::unexpected(first.error());
        }
        auto last = sql::ParseMillis(row[1], "bar_flags: end_time");
        if (!last) {
            return std::unexpected(last.error());
        }
        flag.start = *first;
        flag.end = *last;
        if (*row[2] == "bad") {
            flag.kind = BarFlag::Kind::kBad;
        } else if (*row[2] == "wick") {
            flag.kind = BarFlag::Kind::kWick;
        } else if (*row[2] == "missing") {
            flag.kind = BarFlag::Kind::kMissing;
        } else {
            return MakeError(types::ErrorCategory::kParse,
                             "bar_flags: unknown kind " + *row[2]);
        }
        flag.reason = *row[3];
        flags.push_back(std::move(flag));
    }
    return flags;
}

data::BarCallback BarStore::MakeStreamSink(std::string venue) {
    return [this, venue = std::move(venue)](const types::Symbol& symbol,
                                            types::Timeframe timeframe,
                                            const types::Bar& bar) {
        try {
            auto saved = Save(venue, symbol, timeframe, std::span(&bar, 1));
            if (!saved) {
                spdlog::error("store {} {} {}: {}", venue, symbol,
                              types::ToString(timeframe),
                              saved.error().ToString());
            }
        } catch (const std::exception& e) {
            spdlog::error("store {} {}: {}", venue, symbol, e.what());
        }
    };
}

}  // namespace kestrel::db
