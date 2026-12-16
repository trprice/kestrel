#include "kestrel/db/screen_store.hpp"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <format>
#include <string_view>
#include <system_error>

#include "sql_rows.hpp"

namespace kestrel::db {

using types::ErrorCategory;
using types::MakeError;
using types::Result;

namespace {

constexpr std::size_t kRowColumns = 21;

// Shortest text that reads back as the same double.
std::optional<std::string> Text(const std::optional<double>& v) {
    return v ? std::optional<std::string>(std::format("{}", *v))
             : std::nullopt;
}

Result<std::optional<double>> ParseDouble(
    const std::optional<std::string>& text, std::string_view what) {
    if (!text) {
        return std::optional<double>{};
    }
    double value = 0;
    const char* const end = text->data() + text->size();
    const auto [ptr, error] = std::from_chars(text->data(), end, value);
    if (error != std::errc() || ptr != end) {
        return MakeError(ErrorCategory::kParse,
                         std::string(what) + ": not a number '" + *text + "'");
    }
    return std::optional<double>(value);
}

void AppendRow(std::vector<std::optional<std::string>>& params,
               const std::string& screen_id, const ScreenRecordRow& row) {
    params.emplace_back(screen_id);
    params.emplace_back(row.symbol);
    params.emplace_back(row.kept ? "true" : "false");
    params.emplace_back(row.rank ? std::optional<std::string>(
                                       std::to_string(*row.rank))
                                 : std::nullopt);
    params.emplace_back(row.reason.empty()
                            ? std::nullopt
                            : std::optional<std::string>(row.reason));
    params.emplace_back(row.quote_time ? std::optional<std::string>(
                                             types::FormatIso8601(
                                                 *row.quote_time))
                                       : std::nullopt);
    params.emplace_back(sql::Text(row.last));
    params.emplace_back(sql::Text(row.bid));
    params.emplace_back(sql::Text(row.ask));
    params.emplace_back(sql::Text(row.previous_close));
    params.emplace_back(sql::Text(row.open));
    params.emplace_back(sql::Text(row.high_52w));
    params.emplace_back(Text(row.volume));
    params.emplace_back(Text(row.avg_volume_10d));
    params.emplace_back(Text(row.change_pct));
    params.emplace_back(Text(row.gap_pct));
    params.emplace_back(Text(row.below_high_pct));
    params.emplace_back(Text(row.spread_bps));
    params.emplace_back(Text(row.relative_volume));
    params.emplace_back(Text(row.pace));
    params.emplace_back(Text(row.dollar_volume));
}

constexpr const char* kRowColumnNames =
    "screen_id, symbol, kept, rank, reason, quote_time, last, bid, ask, "
    "previous_close, open, high_52w, volume, avg_volume_10d, change_pct, "
    "gap_pct, below_high_pct, spread_bps, relative_volume, pace, "
    "dollar_volume";

}  // namespace

Result<std::int64_t> ScreenStore::Save(const ScreenRecord& screen) {
    auto transaction = mDatabase->BeginTransaction();
    if (!transaction) {
        return std::unexpected(transaction.error());
    }
    auto inserted = mDatabase->Query(
        "INSERT INTO screens (taken_at, venue, request, filters, "
        "session_elapsed) VALUES ($1, $2, $3, $4, $5) RETURNING screen_id",
        {types::FormatIso8601(screen.taken_at), screen.venue, screen.request,
         screen.filters, Text(screen.session_elapsed)});
    if (!inserted) {
        return std::unexpected(inserted.error());
    }
    if (inserted->empty() || (*inserted)[0].empty()) {
        return MakeError(ErrorCategory::kParse,
                         "screens: INSERT RETURNING produced no screen_id");
    }
    auto screen_id = sql::ParseInt((*inserted)[0][0], "screens: screen_id");
    if (!screen_id) {
        return std::unexpected(screen_id.error());
    }
    const std::string id = std::to_string(*screen_id);
    for (std::size_t done = 0; done < screen.rows.size();) {
        const std::size_t count =
            std::min(sql::kRowsPerInsert, screen.rows.size() - done);
        std::vector<std::optional<std::string>> params;
        params.reserve(count * kRowColumns);
        for (std::size_t i = 0; i < count; ++i) {
            AppendRow(params, id, screen.rows[done + i]);
        }
        auto res = mDatabase->Query(std::string("INSERT INTO screen_rows (") +
                                        kRowColumnNames + ") VALUES " +
                                        sql::Values(count, kRowColumns),
                                    params);
        if (!res) {
            return std::unexpected(res.error());
        }
        done += count;
    }
    if (auto ok = transaction->Commit(); !ok) {
        return std::unexpected(ok.error());
    }
    return *screen_id;
}

Result<std::optional<ScreenRecord>> ScreenStore::Load(std::int64_t screen_id) {
    const std::string id = std::to_string(screen_id);
    auto screens = mDatabase->Query(
        std::string("SELECT ") + sql::kMillis +
            "taken_at) * 1000)::bigint, venue, request, filters, "
            "session_elapsed FROM screens WHERE screen_id = $1",
        {id});
    if (!screens) {
        return std::unexpected(screens.error());
    }
    if (screens->empty()) {
        return std::optional<ScreenRecord>{};
    }
    const auto& s = (*screens)[0];
    ScreenRecord record;
    record.screen_id = screen_id;
    auto taken_at = sql::ParseMillis(s[0], "screens: taken_at");
    auto elapsed = ParseDouble(s[4], "screens: session_elapsed");
    if (!taken_at || !elapsed) {
        return std::unexpected(!taken_at ? taken_at.error() : elapsed.error());
    }
    record.taken_at = *taken_at;
    record.venue = s[1].value_or("");
    record.request = s[2].value_or("");
    record.filters = s[3].value_or("");
    record.session_elapsed = *elapsed;

    auto rows = mDatabase->Query(
        std::string("SELECT symbol, kept, rank, reason, ") + sql::kMillis +
            "quote_time) * 1000)::bigint, last, bid, ask, previous_close, "
            "open, high_52w, volume, avg_volume_10d, change_pct, gap_pct, "
            "below_high_pct, spread_bps, relative_volume, pace, dollar_volume "
            "FROM screen_rows WHERE screen_id = $1 "
            "ORDER BY kept DESC, rank, symbol",
        {id});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    for (const auto& r : *rows) {
        ScreenRecordRow row;
        row.symbol = r[0].value_or("");
        row.kept = r[1] == std::optional<std::string>("t");
        if (r[2]) {
            auto rank = sql::ParseInt(r[2], "screen_rows: rank");
            if (!rank) {
                return std::unexpected(rank.error());
            }
            row.rank = static_cast<int>(*rank);
        }
        row.reason = r[3].value_or("");
        if (r[4]) {
            auto at = sql::ParseMillis(r[4], "screen_rows: quote_time");
            if (!at) {
                return std::unexpected(at.error());
            }
            row.quote_time = *at;
        }
        std::optional<types::Decimal>* const decimals[] = {
            &row.last,           &row.bid,  &row.ask,
            &row.previous_close, &row.open, &row.high_52w};
        for (std::size_t i = 0; i < std::size(decimals); ++i) {
            auto d = sql::ParseOptional(r[5 + i], "screen_rows: price");
            if (!d) {
                return std::unexpected(d.error());
            }
            *decimals[i] = *d;
        }
        std::optional<double>* const doubles[] = {
            &row.volume,          &row.avg_volume_10d, &row.change_pct,
            &row.gap_pct,         &row.below_high_pct, &row.spread_bps,
            &row.relative_volume, &row.pace,           &row.dollar_volume};
        for (std::size_t i = 0; i < std::size(doubles); ++i) {
            auto v = ParseDouble(r[11 + i], "screen_rows: figure");
            if (!v) {
                return std::unexpected(v.error());
            }
            *doubles[i] = *v;
        }
        record.rows.push_back(std::move(row));
    }
    return std::optional<ScreenRecord>(std::move(record));
}

}  // namespace kestrel::db
