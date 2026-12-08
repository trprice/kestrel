#include "kestrel/db/databento_import_store.hpp"

#include <algorithm>
#include <optional>

#include "sql_rows.hpp"

namespace kestrel::db {

using types::Result;

namespace {

constexpr std::size_t kColumns = 6;

std::vector<DatabentoImportStore::Interval> CoalesceSlices(
    std::span<const DatabentoImportStore::Interval> slices) {
    std::vector<DatabentoImportStore::Interval> sorted;
    sorted.reserve(slices.size());
    for (const auto& s : slices) {
        if (s.second > s.first) {
            sorted.push_back(s);
        }
    }
    std::ranges::sort(sorted);
    std::vector<DatabentoImportStore::Interval> coalesced;
    coalesced.reserve(sorted.size());
    for (const auto& s : sorted) {
        if (!coalesced.empty() && s.first <= coalesced.back().second) {
            coalesced.back().second =
                std::max(coalesced.back().second, s.second);
        } else {
            coalesced.push_back(s);
        }
    }
    return coalesced;
}

}  // namespace

Result<std::vector<DatabentoImportStore::Interval>> DatabentoImportStore::Load(
    const std::string& venue, const std::string& dataset,
    const types::Symbol& symbol, const std::string& target,
    types::Timestamp from, types::Timestamp to) const {
    auto rows = mDatabase->Query(
        std::string("SELECT ") + sql::kMillis +
            "slice_start) * 1000)::bigint, " + sql::kMillis +
            "slice_end) * 1000)::bigint FROM databento_imports WHERE venue = "
            "$1 AND dataset = $2 AND symbol = $3 AND target = $4 AND "
            "slice_end > $5 AND slice_start < $6 ORDER BY slice_start, "
            "slice_end",
        {venue, dataset, symbol, target, types::FormatIso8601(from),
         types::FormatIso8601(to)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    std::vector<Interval> merged;
    merged.reserve(rows->size());
    for (const auto& row : *rows) {
        if (row.size() < 2) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "databento_imports: incomplete row");
        }
        auto s = sql::ParseMillis(row[0], "databento_imports: slice_start");
        auto e = sql::ParseMillis(row[1], "databento_imports: slice_end");
        if (!s || !e) {
            return std::unexpected(!s ? s.error() : e.error());
        }
        if (*e <= *s) {
            continue;
        }
        if (!merged.empty() && *s <= merged.back().second) {
            merged.back().second = std::max(merged.back().second, *e);
        } else {
            merged.emplace_back(*s, *e);
        }
    }
    return merged;
}

Result<std::optional<DatabentoImportStore::DatasetConflict>>
DatabentoImportStore::FindDatasetConflict(
    const std::string& venue, const std::string& dataset,
    const types::Symbol& symbol, std::span<const std::string> targets,
    std::span<const Interval> slices) const {
    if (targets.empty() || slices.empty()) {
        return std::optional<DatasetConflict>{};
    }
    const std::vector<Interval> coalesced = CoalesceSlices(slices);
    if (coalesced.empty()) {
        return std::optional<DatasetConflict>{};
    }

    std::vector<std::optional<std::string>> params;
    params.reserve(5 + targets.size());
    params.emplace_back(venue);
    params.emplace_back(dataset);
    params.emplace_back(symbol);
    params.emplace_back(types::FormatIso8601(coalesced.front().first));
    params.emplace_back(types::FormatIso8601(coalesced.back().second));
    std::string placeholders;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (i > 0) {
            placeholders += ", ";
        }
        placeholders += "$" + std::to_string(6 + i);
        params.emplace_back(targets[i]);
    }

    auto rows = mDatabase->Query(
        std::string("SELECT dataset, target, ") + sql::kMillis +
            "slice_start) * 1000)::bigint, " + sql::kMillis +
            "slice_end) * 1000)::bigint FROM databento_imports WHERE venue = "
            "$1 AND dataset <> $2 AND symbol = $3 AND slice_end > $4 AND "
            "slice_start < $5 AND target IN (" +
            placeholders +
            ") ORDER BY slice_start, slice_end, dataset, target",
        params);
    if (!rows) {
        return std::unexpected(rows.error());
    }
    for (const auto& row : *rows) {
        if (row.size() < 4 || !row[0] || !row[1]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "databento_imports: incomplete row");
        }
        auto s = sql::ParseMillis(row[2], "databento_imports: slice_start");
        auto e = sql::ParseMillis(row[3], "databento_imports: slice_end");
        if (!s || !e) {
            return std::unexpected(!s ? s.error() : e.error());
        }
        if (*e <= *s) {
            continue;
        }
        const auto it =
            std::ranges::upper_bound(coalesced, *s, {}, &Interval::second);
        if (it != coalesced.end() && it->first < *e) {
            return std::optional<DatasetConflict>(
                DatasetConflict{*row[0], *row[1], Interval{*s, *e}});
        }
    }
    return std::optional<DatasetConflict>{};
}

Result<std::optional<types::Timestamp>> DatabentoImportStore::FindOffGridBar(
    const std::string& venue, const types::Symbol& symbol,
    types::Timeframe timeframe, int anchor_minutes, int length_minutes) const {
    if (length_minutes <= 0) {
        return types::MakeError(types::ErrorCategory::kInvalidArgument,
                                "FindOffGridBar: length must be positive");
    }
    // The minute of the New York day less the anchor, which is on the grid
    // when the length divides it (mod is 0 for a negative multiple too).
    auto rows = mDatabase->Query(
        std::string("SELECT ") + sql::kMillis +
            "open_time) * 1000)::bigint FROM (SELECT open_time, open_time AT "
            "TIME ZONE 'America/New_York' AS ny FROM bars WHERE venue = $1 AND "
            "symbol = $2 AND timeframe = $3) b WHERE mod((extract(hour FROM "
            "ny) * 60 + extract(minute FROM ny))::int - $4::int, $5::int) <> 0 "
            "ORDER BY open_time LIMIT 1",
        {venue, symbol, std::string(types::ToString(timeframe)),
         std::to_string(anchor_minutes), std::to_string(length_minutes)});
    if (!rows) {
        return std::unexpected(rows.error());
    }
    if (rows->empty() || rows->front().empty()) {
        return std::optional<types::Timestamp>{};
    }
    auto t = sql::ParseMillis(rows->front()[0], "bars: open_time");
    if (!t) {
        return std::unexpected(t.error());
    }
    return std::optional<types::Timestamp>(*t);
}

Result<void> DatabentoImportStore::Record(const std::string& venue,
                                          const std::string& dataset,
                                          const types::Symbol& symbol,
                                          std::span<const std::string> targets,
                                          std::span<const Interval> slices) {
    if (targets.empty() || slices.empty()) {
        return {};
    }
    struct Entry {
        const std::string* target;
        Interval slice;
    };
    std::vector<Entry> entries;
    entries.reserve(targets.size() * slices.size());
    for (const std::string& target : targets) {
        for (const Interval& slice : slices) {
            if (slice.second > slice.first) {
                entries.push_back(Entry{&target, slice});
            }
        }
    }
    for (std::size_t done = 0; done < entries.size();) {
        const std::size_t count =
            std::min(sql::kRowsPerInsert, entries.size() - done);
        std::vector<std::optional<std::string>> params;
        params.reserve(count * kColumns);
        for (std::size_t i = 0; i < count; ++i) {
            const Entry& e = entries[done + i];
            params.emplace_back(venue);
            params.emplace_back(dataset);
            params.emplace_back(symbol);
            params.emplace_back(*e.target);
            params.emplace_back(types::FormatIso8601(e.slice.first));
            params.emplace_back(types::FormatIso8601(e.slice.second));
        }
        auto res = mDatabase->Query(
            "INSERT INTO databento_imports (venue, dataset, symbol, target, "
            "slice_start, slice_end) VALUES " +
                sql::Values(count, kColumns) + " ON CONFLICT DO NOTHING",
            params);
        if (!res) {
            return std::unexpected(res.error());
        }
        done += count;
    }
    return {};
}

Result<void> DatabentoImportStore::ClearBars(const std::string& venue,
                                             const types::Symbol& symbol,
                                             types::Timeframe timeframe,
                                             std::span<const Interval> slices) {
    const std::vector<Interval> coalesced = CoalesceSlices(slices);
    if (coalesced.empty()) {
        return {};
    }
    const std::string tf(types::ToString(timeframe));
    for (const auto& [start, end] : coalesced) {
        const std::string s = types::FormatIso8601(start);
        const std::string e = types::FormatIso8601(end);
        auto flags = mDatabase->Query(
            "DELETE FROM bar_flags WHERE venue = $1 AND symbol = $2 AND "
            "timeframe = $3 AND start_time >= $4 AND start_time < $5",
            {venue, symbol, tf, s, e});
        if (!flags) {
            return std::unexpected(flags.error());
        }
        auto bars = mDatabase->Query(
            "DELETE FROM bars WHERE venue = $1 AND symbol = $2 AND "
            "timeframe = $3 AND open_time >= $4 AND open_time < $5",
            {venue, symbol, tf, s, e});
        if (!bars) {
            return std::unexpected(bars.error());
        }
    }
    return {};
}

Result<void> DatabentoImportStore::ClearQuotes(
    const std::string& venue, const types::Symbol& symbol,
    std::span<const Interval> slices) {
    for (const auto& [start, end] : CoalesceSlices(slices)) {
        auto res = mDatabase->Query(
            "DELETE FROM quotes WHERE venue = $1 AND symbol = $2 AND "
            "received_time >= $3 AND received_time < $4",
            {venue, symbol, types::FormatIso8601(start),
             types::FormatIso8601(end)});
        if (!res) {
            return std::unexpected(res.error());
        }
    }
    return {};
}

Result<void> DatabentoImportStore::ClearTrades(
    const std::string& venue, const types::Symbol& symbol,
    std::span<const Interval> slices) {
    for (const auto& [start, end] : CoalesceSlices(slices)) {
        auto res = mDatabase->Query(
            "DELETE FROM market_trades WHERE venue = $1 AND symbol = $2 AND "
            "trade_time >= $3 AND trade_time < $4",
            {venue, symbol, types::FormatIso8601(start),
             types::FormatIso8601(end)});
        if (!res) {
            return std::unexpected(res.error());
        }
    }
    return {};
}

Result<void> DatabentoImportStore::TrimOtherDatasets(
    const std::string& venue, const std::string& dataset,
    const types::Symbol& symbol, std::span<const std::string> targets,
    std::span<const Interval> slices) {
    if (targets.empty() || slices.empty()) {
        return {};
    }
    const std::vector<Interval> cut = CoalesceSlices(slices);
    if (cut.empty()) {
        return {};
    }

    std::vector<std::optional<std::string>> params;
    params.reserve(5 + targets.size());
    params.emplace_back(venue);
    params.emplace_back(dataset);
    params.emplace_back(symbol);
    params.emplace_back(types::FormatIso8601(cut.front().first));
    params.emplace_back(types::FormatIso8601(cut.back().second));
    std::string placeholders;
    for (std::size_t i = 0; i < targets.size(); ++i) {
        if (i > 0) {
            placeholders += ", ";
        }
        placeholders += "$" + std::to_string(6 + i);
        params.emplace_back(targets[i]);
    }

    auto rows = mDatabase->Query(
        std::string("SELECT dataset, target, ") + sql::kMillis +
            "slice_start) * 1000)::bigint, " + sql::kMillis +
            "slice_end) * 1000)::bigint FROM databento_imports WHERE venue = "
            "$1 AND dataset <> $2 AND symbol = $3 AND slice_end > $4 AND "
            "slice_start < $5 AND target IN (" +
            placeholders + ") ORDER BY dataset, target, slice_start, slice_end",
        params);
    if (!rows) {
        return std::unexpected(rows.error());
    }
    if (rows->empty()) {
        return {};
    }

    struct RemainderGroup {
        std::string other_dataset;
        std::string target;
        std::vector<Interval> spans;
    };
    std::vector<RemainderGroup> remainders;
    bool any_overlap = false;

    for (const auto& row : *rows) {
        if (row.size() < 4 || !row[0] || !row[1]) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "databento_imports: incomplete row");
        }
        auto s = sql::ParseMillis(row[2], "databento_imports: slice_start");
        auto e = sql::ParseMillis(row[3], "databento_imports: slice_end");
        if (!s || !e) {
            return std::unexpected(!s ? s.error() : e.error());
        }
        if (*e <= *s) {
            continue;
        }
        const auto first_cut =
            std::ranges::upper_bound(cut, *s, {}, &Interval::second);
        if (first_cut == cut.end() || first_cut->first >= *e) {
            continue;
        }
        any_overlap = true;

        std::vector<Interval> kept;
        types::Timestamp cur = *s;
        for (auto it = first_cut; it != cut.end() && it->first < *e; ++it) {
            if (it->first > cur) {
                kept.emplace_back(cur, it->first);
            }
            cur = std::max(cur, it->second);
            if (cur >= *e) {
                break;
            }
        }
        if (cur < *e) {
            kept.emplace_back(cur, *e);
        }
        if (!kept.empty()) {
            if (!remainders.empty() &&
                remainders.back().other_dataset == *row[0] &&
                remainders.back().target == *row[1]) {
                remainders.back().spans.insert(remainders.back().spans.end(),
                                               kept.begin(), kept.end());
            } else {
                remainders.push_back(
                    RemainderGroup{*row[0], *row[1], std::move(kept)});
            }
        }
    }
    if (!any_overlap) {
        return {};
    }

    for (const auto& [c_start, c_end] : cut) {
        params[3] = types::FormatIso8601(c_start);
        params[4] = types::FormatIso8601(c_end);
        auto del = mDatabase->Query(
            "DELETE FROM databento_imports WHERE venue = $1 AND dataset <> $2 "
            "AND symbol = $3 AND slice_end > $4 AND slice_start < $5 AND "
            "target IN (" +
                placeholders + ")",
            params);
        if (!del) {
            return std::unexpected(del.error());
        }
    }
    for (const RemainderGroup& group : remainders) {
        if (auto ok = Record(venue, group.other_dataset, symbol,
                             std::span<const std::string>(&group.target, 1),
                             group.spans);
            !ok) {
            return ok;
        }
    }
    return {};
}

}  // namespace kestrel::db
