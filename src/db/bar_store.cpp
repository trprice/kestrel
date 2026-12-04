#include "kestrel/db/bar_store.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <format>
#include <functional>
#include <iterator>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "sql_rows.hpp"

namespace kestrel::db {

using types::Result;

namespace {

__extension__ using i128 = __int128;

constexpr std::size_t kColumns = 9;
// PostgreSQL allows 65535 bind parameters per statement.
constexpr std::size_t kRowsPerInsert = 1000;

i128 Pow10(int exp) {
    i128 v = 1;
    for (int i = 0; i < exp; ++i) {
        v *= 10;
    }
    return v;
}

// Exact `a > 2 * b` at full Decimal precision without rounding or int64
// overflow. Note `x < 0.5 * y` is algebraically `2 * x < y`, i.e.
// `IsOverTwice(y, x)`.
bool IsOverTwice(const types::Decimal& a, const types::Decimal& b) {
    const int scale = std::max(a.Scale(), b.Scale());
    const i128 lhs =
        static_cast<i128>(a.Mantissa()) * Pow10(scale - a.Scale());
    const i128 rhs =
        2 * static_cast<i128>(b.Mantissa()) * Pow10(scale - b.Scale());
    return lhs > rhs;
}

std::string Fmt(const types::Decimal& d) {
    return d.Normalized().ToString();
}

// Documented real-market moves that cross the 2x rule (scripts/bar_flags.sql,
// scripts/scan_bad_bars.sh): Zcash's Oct 29 2016 launch on Kraken, Oct 10
// 2025's market-wide liquidation low on Kraken DOGE/USD, and DKI's Oct 7 2026
// multi-hour short squeeze on Schwab.
bool IsRealEvent(std::string_view venue, std::string_view symbol,
                 types::Timestamp open_time) {
    using namespace std::chrono;
    const year_month_day day{floor<days>(open_time)};
    if (venue == "kraken") {
        return (symbol == "ZEC/USD" && day == 2016y / October / 29d) ||
               (symbol == "DOGE/USD" && day == 2025y / October / 10d);
    }
    if (venue == "schwab") {
        return symbol == "DKI" && day == 2026y / October / 7d;
    }
    return false;
}

// Whether `reason` matches a single-bar diagnostic produced by ScanBars,
// ScanSubBarLeaks, or scripts/bar_flags.sql's automated scan. Hand-written
// notes (even on a single bar) return false and are preserved across re-saves.
bool IsScannerReason(std::string_view reason) {
    if (reason == "dated on a Saturday, when the market was closed" ||
        reason == "dated on a Sunday, when the market was closed") {
        return true;
    }
    const bool known_prefix = reason.starts_with("open ") ||
                              reason.starts_with("high ") ||
                              reason.starts_with("low ") ||
                              reason.starts_with("close ") ||
                              reason.starts_with("volume ");
    if (!known_prefix) {
        return false;
    }
    if (reason.starts_with("open ") &&
        reason.find(" and ") < reason.find(',')) {
        // E.g. "open 1889.99 and high 2000, over 2x from 10:19's close ..."
        return false;
    }
    if (reason.starts_with("high ") &&
        reason.find(" and ") < reason.find(',')) {
        // E.g. "high 2 and 13:00 close 1.35 on the series' first hour..."
        return false;
    }
    return reason.find(" at or under zero") != std::string_view::npos ||
           reason.find(" under zero") != std::string_view::npos ||
           reason.find(" under the open ") != std::string_view::npos ||
           reason.find(" under the close ") != std::string_view::npos ||
           reason.find(" above the open ") != std::string_view::npos ||
           reason.find(" above the close ") != std::string_view::npos ||
           reason.find(", over 2x from the previous close ") !=
               std::string_view::npos ||
           reason.find(
               ", over twice the open, close and previous close (at most ") !=
               std::string_view::npos ||
           reason.find(", over twice the open and close (at most ") !=
               std::string_view::npos ||
           reason.find(
               ", under half the open, close and previous close (at least ") !=
               std::string_view::npos ||
           reason.find(", under half the open and close (at least ") !=
               std::string_view::npos ||
           reason.find(", matching flagged ") != std::string_view::npos;
}

bool IsAutoFlag(const BarFlag& flag, std::chrono::seconds step) {
    return flag.kind != BarFlag::Kind::kMissing &&
           (flag.end - flag.start) == step && IsScannerReason(flag.reason);
}

bool HasExtremeWick(const types::Bar& bar,
                    const std::optional<types::Decimal>& prev_close) {
    const auto ref_high =
        prev_close ? std::max({bar.open, bar.close, *prev_close})
                   : std::max(bar.open, bar.close);
    const auto ref_low =
        prev_close ? std::min({bar.open, bar.close, *prev_close})
                   : std::min(bar.open, bar.close);
    return IsOverTwice(bar.high, ref_high) || IsOverTwice(ref_low, bar.low);
}

struct EvaluatedFlag {
    BarFlag::Kind kind = BarFlag::Kind::kBad;
    std::string reason;
};

std::optional<EvaluatedFlag> EvaluateBar(
    std::string_view venue, types::Timeframe timeframe, const types::Bar& bar,
    const std::optional<types::Decimal>& prev_close,
    const std::optional<types::Decimal>& next_open, bool pass_one) {
    if (pass_one) {
        if (bar.open.Sign() <= 0) {
            return EvaluatedFlag{
                BarFlag::Kind::kBad,
                std::format("open {} at or under zero", Fmt(bar.open))};
        }
        if (bar.high.Sign() <= 0) {
            return EvaluatedFlag{
                BarFlag::Kind::kBad,
                std::format("high {} at or under zero", Fmt(bar.high))};
        }
        if (bar.low.Sign() <= 0) {
            return EvaluatedFlag{
                BarFlag::Kind::kBad,
                std::format("low {} at or under zero", Fmt(bar.low))};
        }
        if (bar.close.Sign() <= 0) {
            return EvaluatedFlag{
                BarFlag::Kind::kBad,
                std::format("close {} at or under zero", Fmt(bar.close))};
        }
        if (bar.volume.IsNegative()) {
            return EvaluatedFlag{
                BarFlag::Kind::kBad,
                std::format("volume {} under zero", Fmt(bar.volume))};
        }
        const auto body_max = std::max(bar.open, bar.close);
        if (bar.high < body_max) {
            const bool vs_open = bar.open >= bar.close;
            return EvaluatedFlag{
                BarFlag::Kind::kBad,
                std::format("high {} under the {} {}", Fmt(bar.high),
                            vs_open ? "open" : "close",
                            Fmt(vs_open ? bar.open : bar.close))};
        }
        const auto body_min = std::min(bar.open, bar.close);
        if (bar.low > body_min) {
            const bool vs_open = bar.open <= bar.close;
            return EvaluatedFlag{
                BarFlag::Kind::kBad,
                std::format("low {} above the {} {}", Fmt(bar.low),
                            vs_open ? "open" : "close",
                            Fmt(vs_open ? bar.open : bar.close))};
        }
        if (venue == "schwab" && timeframe == types::Timeframe::kD1) {
            const std::chrono::weekday wd{
                std::chrono::floor<std::chrono::days>(bar.open_time)};
            if (wd == std::chrono::Saturday) {
                return EvaluatedFlag{
                    BarFlag::Kind::kBad,
                    "dated on a Saturday, when the market was closed"};
            }
            if (wd == std::chrono::Sunday) {
                return EvaluatedFlag{
                    BarFlag::Kind::kBad,
                    "dated on a Sunday, when the market was closed"};
            }
        }
    }

    if (prev_close) {
        const bool bad_open =
            (IsOverTwice(bar.open, *prev_close) &&
             IsOverTwice(bar.open, bar.close)) ||
            (IsOverTwice(*prev_close, bar.open) &&
             IsOverTwice(bar.close, bar.open));
        if (bad_open) {
            return EvaluatedFlag{
                BarFlag::Kind::kBad,
                std::format(
                    "open {}, over 2x from the previous close {} and its "
                    "close {}",
                    Fmt(bar.open), Fmt(*prev_close), Fmt(bar.close))};
        }
        if (next_open) {
            const bool bad_close =
                (IsOverTwice(bar.close, *prev_close) &&
                 IsOverTwice(bar.close, *next_open)) ||
                (IsOverTwice(*prev_close, bar.close) &&
                 IsOverTwice(*next_open, bar.close));
            if (bad_close) {
                return EvaluatedFlag{
                    BarFlag::Kind::kBad,
                    std::format(
                        "close {}, over 2x from the previous close {} and the "
                        "next open {}",
                        Fmt(bar.close), Fmt(*prev_close), Fmt(*next_open))};
            }
        }
        const auto ref_high = std::max({bar.open, bar.close, *prev_close});
        const auto ref_low = std::min({bar.open, bar.close, *prev_close});
        const bool high_wick = IsOverTwice(bar.high, ref_high);
        const bool low_wick = IsOverTwice(ref_low, bar.low);
        if (high_wick || low_wick) {
            std::string reason;
            if (high_wick) {
                reason = std::format(
                    "high {}, over twice the open, close and previous close "
                    "(at most {})",
                    Fmt(bar.high), Fmt(ref_high));
            }
            if (low_wick) {
                const std::string low_part = std::format(
                    "low {}, under half the open, close and previous close "
                    "(at least {})",
                    Fmt(bar.low), Fmt(ref_low));
                reason = reason.empty()
                             ? low_part
                             : std::format("{}; {}", reason, low_part);
            }
            return EvaluatedFlag{BarFlag::Kind::kWick, std::move(reason)};
        }
        return std::nullopt;
    }

    const auto ref_high = std::max(bar.open, bar.close);
    const auto ref_low = std::min(bar.open, bar.close);
    const bool high_wick = IsOverTwice(bar.high, ref_high);
    const bool low_wick = IsOverTwice(ref_low, bar.low);
    if (high_wick || low_wick) {
        std::string reason;
        if (high_wick) {
            reason = std::format(
                "high {}, over twice the open and close (at most {})",
                Fmt(bar.high), Fmt(ref_high));
        }
        if (low_wick) {
            const std::string low_part = std::format(
                "low {}, under half the open and close (at least {})",
                Fmt(bar.low), Fmt(ref_low));
            reason = reason.empty() ? low_part
                                    : std::format("{}; {}", reason, low_part);
        }
        return EvaluatedFlag{
            BarFlag::Kind::kWick,
            std::format("{}; the series' first bar", reason)};
    }
    return std::nullopt;
}

struct DetectedAnomaly {
    BarFlag flag;
    types::Bar bar;
    std::optional<types::Decimal> prev_close;
};

bool IsStrictlyOrdered(std::span<const types::Bar> bars) {
    return std::ranges::adjacent_find(
               bars, [](const types::Bar& a, const types::Bar& b) {
                   return a.open_time >= b.open_time;
               }) == bars.end();
}

std::vector<types::Bar> SortAndDeduplicate(std::span<const types::Bar> bars) {
    std::vector<types::Bar> copy(bars.begin(), bars.end());
    std::ranges::stable_sort(copy, {}, &types::Bar::open_time);
    std::vector<types::Bar> deduped;
    deduped.reserve(copy.size());
    for (const auto& b : copy) {
        if (!deduped.empty() && deduped.back().open_time == b.open_time) {
            deduped.back() = b;
        } else {
            deduped.push_back(b);
        }
    }
    return deduped;
}

std::vector<DetectedAnomaly> ScanSeriesAnomalies(
    std::string_view venue, const types::Symbol& symbol,
    types::Timeframe timeframe, std::span<const types::Bar> bars,
    const BarScanContext& context) {
    const auto step = types::FixedDuration(timeframe);
    if (!step || bars.empty()) {
        return {};
    }
    std::vector<types::Bar> sorted_storage;
    if (!IsStrictlyOrdered(bars)) {
        sorted_storage = SortAndDeduplicate(bars);
        bars = sorted_storage;
    }
    const std::span<const types::Bar> ordered = bars;

    const auto is_prior_bad = [&](types::Timestamp t) {
        return std::ranges::any_of(
            context.prior_bad_flags, [&](const BarFlag& f) {
                return f.kind == BarFlag::Kind::kBad && f.start <= t &&
                       t < f.end;
            });
    };
    std::vector<std::size_t> seq1;
    seq1.reserve(ordered.size());
    for (std::size_t i = 0; i < ordered.size(); ++i) {
        if (!is_prior_bad(ordered[i].open_time)) {
            seq1.push_back(i);
        }
    }
    if (seq1.empty()) {
        return {};
    }

    std::vector<std::optional<DetectedAnomaly>> pass1(seq1.size());
    for (std::size_t pos = 0; pos < seq1.size(); ++pos) {
        const types::Bar& bar = ordered[seq1[pos]];
        if (IsRealEvent(venue, symbol, bar.open_time)) {
            continue;
        }
        const std::optional<types::Decimal> prev_close =
            pos == 0 ? context.prev_close
                     : std::optional(ordered[seq1[pos - 1]].close);
        const std::optional<types::Decimal> next_open =
            pos + 1 < seq1.size()
                ? std::optional(ordered[seq1[pos + 1]].open)
                : context.next_open;
        if (auto hit = EvaluateBar(venue, timeframe, bar, prev_close,
                                   next_open, true)) {
            pass1[pos] = DetectedAnomaly{
                BarFlag{bar.open_time, bar.open_time + *step, hit->kind,
                        std::move(hit->reason)},
                bar, prev_close};
        }
    }

    std::vector<std::size_t> seq2;
    seq2.reserve(seq1.size());
    for (std::size_t pos = 0; pos < seq1.size(); ++pos) {
        if (!pass1[pos] || pass1[pos]->flag.kind != BarFlag::Kind::kBad) {
            seq2.push_back(pos);
        }
    }

    std::vector<std::optional<DetectedAnomaly>> pass2(seq1.size());
    for (std::size_t k = 0; k < seq2.size(); ++k) {
        const std::size_t pos = seq2[k];
        if (pass1[pos]) {
            continue;
        }
        const types::Bar& bar = ordered[seq1[pos]];
        if (IsRealEvent(venue, symbol, bar.open_time)) {
            continue;
        }
        const std::optional<types::Decimal> prev_close =
            k == 0 ? context.prev_close
                   : std::optional(ordered[seq1[seq2[k - 1]]].close);
        const std::optional<types::Decimal> next_open =
            k + 1 < seq2.size()
                ? std::optional(ordered[seq1[seq2[k + 1]]].open)
                : context.next_open;
        if (auto hit = EvaluateBar(venue, timeframe, bar, prev_close,
                                   next_open, false)) {
            pass2[pos] = DetectedAnomaly{
                BarFlag{bar.open_time, bar.open_time + *step, hit->kind,
                        std::move(hit->reason)},
                bar, prev_close};
        }
    }

    std::vector<DetectedAnomaly> out;
    out.reserve(seq1.size());
    for (std::size_t pos = 0; pos < seq1.size(); ++pos) {
        if (pass1[pos]) {
            out.push_back(std::move(*pass1[pos]));
        } else if (pass2[pos]) {
            out.push_back(std::move(*pass2[pos]));
        }
    }
    return out;
}

using TimeSpan = std::pair<types::Timestamp, types::Timestamp>;

std::vector<TimeSpan> CoalesceClosedRanges(std::vector<TimeSpan> ranges,
                                           std::chrono::milliseconds gap) {
    if (ranges.empty()) {
        return {};
    }
    std::ranges::sort(ranges);
    std::vector<TimeSpan> merged;
    merged.reserve(ranges.size());
    for (const auto& r : ranges) {
        if (!merged.empty() && r.first <= merged.back().second + gap) {
            merged.back().second = std::max(merged.back().second, r.second);
        } else {
            merged.push_back(r);
        }
    }
    return merged;
}

// Collects extreme-wick coarser anomalies symmetrically for both import
// directions: includes detected ScanSeriesAnomalies hits plus any curated
// kBad bars (`prior_bad_flags`) that themselves carry a >2x / <0.5x extreme.
std::vector<CoarserBarAnomaly> CollectExtremeCoarserAnomalies(
    std::string_view venue, const types::Symbol& symbol,
    types::Timeframe timeframe, std::span<const types::Bar> bars,
    const std::optional<types::Decimal>& prev_close,
    std::span<const BarFlag> prior_bad_flags,
    std::span<const DetectedAnomaly> anomalies) {
    std::vector<CoarserBarAnomaly> out;
    for (const auto& a : anomalies) {
        if (HasExtremeWick(a.bar, a.prev_close)) {
            out.push_back(CoarserBarAnomaly{timeframe, a.bar, a.prev_close});
        }
    }
    if (prior_bad_flags.empty() || bars.empty()) {
        return out;
    }

    const auto is_prior_bad = [&](types::Timestamp t) {
        return std::ranges::any_of(prior_bad_flags, [&](const BarFlag& f) {
            return f.kind == BarFlag::Kind::kBad && f.start <= t && t < f.end;
        });
    };
    const auto is_detected_bad = [&](types::Timestamp t) {
        const auto it = std::ranges::lower_bound(
            anomalies, t, {},
            [](const DetectedAnomaly& a) { return a.bar.open_time; });
        return it != anomalies.end() && it->bar.open_time == t &&
               it->flag.kind == BarFlag::Kind::kBad;
    };

    std::optional<types::Decimal> clean_close = prev_close;
    for (const types::Bar& b : bars) {
        if (is_prior_bad(b.open_time)) {
            if (!IsRealEvent(venue, symbol, b.open_time) &&
                HasExtremeWick(b, clean_close)) {
                out.push_back(CoarserBarAnomaly{timeframe, b, clean_close});
            }
            continue;
        }
        if (is_detected_bad(b.open_time)) {
            continue;
        }
        clean_close = b.close;
    }
    std::ranges::sort(
        out, {}, [](const CoarserBarAnomaly& a) { return a.bar.open_time; });
    return out;
}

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

Result<std::vector<types::Bar>> ParseBarRows(
    std::span<const Database::Row> rows) {
    std::vector<types::Bar> bars;
    bars.reserve(rows.size());
    for (const auto& row : rows) {
        if (row.size() < 6) {
            return types::MakeError(types::ErrorCategory::kParse,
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
                return types::MakeError(types::ErrorCategory::kParse,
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

Result<std::vector<BarFlag>> ParseFlagRows(
    std::span<const Database::Row> rows) {
    std::vector<BarFlag> flags;
    flags.reserve(rows.size());
    for (const auto& row : rows) {
        if (row.size() < 4 || !row[2] || !row[3]) {
            return types::MakeError(types::ErrorCategory::kParse,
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
            return types::MakeError(types::ErrorCategory::kParse,
                                    "bar_flags: unknown kind " + *row[2]);
        }
        flag.reason = *row[3];
        flags.push_back(std::move(flag));
    }
    return flags;
}

struct LocalWindow {
    std::vector<types::Bar> bars;
    std::optional<types::Timestamp> prev_anchor_time;
    std::optional<types::Decimal> prev_close;
    std::optional<types::Timestamp> next_anchor_time;
    std::optional<types::Decimal> next_open;
};

Result<LocalWindow> LoadLocalWindow(Database& database,
                                    const std::string& venue,
                                    const types::Symbol& symbol,
                                    const std::string& tf,
                                    types::Timestamp min_time,
                                    types::Timestamp max_time) {
    LocalWindow win;
    auto prev_rows = database.Query(
        "SELECT (extract(epoch FROM b.open_time) * 1000)::bigint, b.close "
        "FROM bars b WHERE b.venue = $1 AND b.symbol = $2 AND "
        "b.timeframe = $3 AND b.open_time < $4 AND NOT EXISTS ("
        "SELECT 1 FROM bar_flags bf WHERE bf.venue = b.venue AND "
        "bf.symbol = b.symbol AND bf.timeframe = b.timeframe AND "
        "bf.kind = 'bad' AND bf.start_time <= b.open_time AND "
        "b.open_time < bf.end_time) ORDER BY b.open_time DESC LIMIT 3",
        {venue, symbol, tf, types::FormatIso8601(min_time)});
    if (!prev_rows) {
        return std::unexpected(prev_rows.error());
    }
    if (prev_rows->size() == 3) {
        const auto& anchor = (*prev_rows)[2];
        if (anchor.size() < 2) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "bars: short anchor row");
        }
        auto t = sql::ParseMillis(anchor[0], "bars: anchor open_time");
        auto c = sql::ParseDecimal(anchor[1], "bars: anchor close");
        if (!t) {
            return std::unexpected(t.error());
        }
        if (!c) {
            return std::unexpected(c.error());
        }
        win.prev_anchor_time = *t;
        win.prev_close = *c;
    }

    auto next_rows = database.Query(
        "SELECT (extract(epoch FROM b.open_time) * 1000)::bigint, b.open "
        "FROM bars b WHERE b.venue = $1 AND b.symbol = $2 AND "
        "b.timeframe = $3 AND b.open_time > $4 AND NOT EXISTS ("
        "SELECT 1 FROM bar_flags bf WHERE bf.venue = b.venue AND "
        "bf.symbol = b.symbol AND bf.timeframe = b.timeframe AND "
        "bf.kind = 'bad' AND bf.start_time <= b.open_time AND "
        "b.open_time < bf.end_time) ORDER BY b.open_time ASC LIMIT 3",
        {venue, symbol, tf, types::FormatIso8601(max_time)});
    if (!next_rows) {
        return std::unexpected(next_rows.error());
    }
    if (next_rows->size() == 3) {
        const auto& anchor = (*next_rows)[2];
        if (anchor.size() < 2) {
            return types::MakeError(types::ErrorCategory::kParse,
                                    "bars: short anchor row");
        }
        auto t = sql::ParseMillis(anchor[0], "bars: anchor open_time");
        auto o = sql::ParseDecimal(anchor[1], "bars: anchor open");
        if (!t) {
            return std::unexpected(t.error());
        }
        if (!o) {
            return std::unexpected(o.error());
        }
        win.next_anchor_time = *t;
        win.next_open = *o;
    }

    const std::string select_prefix =
        "SELECT (extract(epoch FROM open_time) * 1000)::bigint, open, high, "
        "low, close, volume FROM bars WHERE venue = $1 AND symbol = $2 AND "
        "timeframe = $3";
    Result<std::vector<Database::Row>> bar_rows;
    if (win.prev_anchor_time && win.next_anchor_time) {
        bar_rows = database.Query(
            select_prefix +
                " AND open_time > $4 AND open_time < $5 ORDER BY open_time",
            {venue, symbol, tf, types::FormatIso8601(*win.prev_anchor_time),
             types::FormatIso8601(*win.next_anchor_time)});
    } else if (win.prev_anchor_time) {
        bar_rows = database.Query(
            select_prefix + " AND open_time > $4 ORDER BY open_time",
            {venue, symbol, tf, types::FormatIso8601(*win.prev_anchor_time)});
    } else if (win.next_anchor_time) {
        bar_rows = database.Query(
            select_prefix + " AND open_time < $4 ORDER BY open_time",
            {venue, symbol, tf, types::FormatIso8601(*win.next_anchor_time)});
    } else {
        bar_rows = database.Query(select_prefix + " ORDER BY open_time",
                                  {venue, symbol, tf});
    }
    if (!bar_rows) {
        return std::unexpected(bar_rows.error());
    }
    auto parsed = ParseBarRows(*bar_rows);
    if (!parsed) {
        return std::unexpected(parsed.error());
    }
    win.bars = std::move(*parsed);
    return win;
}

Result<std::vector<BarFlag>> LoadWindowFlags(
    Database& database, const std::string& venue, const types::Symbol& symbol,
    const std::string& tf, const std::optional<types::Timestamp>& lower,
    const std::optional<types::Timestamp>& upper) {
    const std::string prefix =
        "SELECT (extract(epoch FROM start_time) * 1000)::bigint, "
        "(extract(epoch FROM end_time) * 1000)::bigint, kind, reason "
        "FROM bar_flags WHERE venue = $1 AND symbol = $2 AND timeframe = $3";
    Result<std::vector<Database::Row>> rows;
    if (lower && upper) {
        rows = database.Query(
            prefix +
                " AND start_time < $5 AND end_time > $4 ORDER BY start_time",
            {venue, symbol, tf, types::FormatIso8601(*lower),
             types::FormatIso8601(*upper)});
    } else if (lower) {
        rows = database.Query(
            prefix + " AND end_time > $4 ORDER BY start_time",
            {venue, symbol, tf, types::FormatIso8601(*lower)});
    } else if (upper) {
        rows = database.Query(
            prefix + " AND start_time < $4 ORDER BY start_time",
            {venue, symbol, tf, types::FormatIso8601(*upper)});
    } else {
        rows = database.Query(prefix + " ORDER BY start_time",
                              {venue, symbol, tf});
    }
    if (!rows) {
        return std::unexpected(rows.error());
    }
    return ParseFlagRows(*rows);
}

void LogNewFlagsSummary(const std::string& venue, const types::Symbol& symbol,
                        std::string_view tf,
                        std::span<const BarFlag> existing_flags,
                        std::chrono::seconds step,
                        std::span<const BarFlag> upserts) {
    std::size_t bad_count = 0;
    std::size_t wick_count = 0;
    const BarFlag* first = nullptr;
    for (const auto& next : upserts) {
        const auto old_it = std::ranges::find_if(
            existing_flags, [&](const BarFlag& f) {
                return IsAutoFlag(f, step) && f.start == next.start;
            });
        if (old_it != existing_flags.end() && old_it->kind == next.kind) {
            continue;
        }
        if (!first) {
            first = &next;
        }
        if (next.kind == BarFlag::Kind::kBad) {
            ++bad_count;
        } else if (next.kind == BarFlag::Kind::kWick) {
            ++wick_count;
        }
    }
    if (!first) {
        return;
    }
    const std::size_t total = bad_count + wick_count;
    if (total == 1) {
        spdlog::warn("{} {} {}: flagged 1 {} bar ({}: {})", venue, symbol, tf,
                     first->kind == BarFlag::Kind::kBad ? "bad" : "wick",
                     types::FormatIso8601(first->start), first->reason);
        return;
    }
    std::string counts;
    if (bad_count > 0 && wick_count > 0) {
        counts = std::format("{} bad, {} wick bars", bad_count, wick_count);
    } else if (bad_count > 0) {
        counts = std::format("{} bad bars", bad_count);
    } else {
        counts = std::format("{} wick bars", wick_count);
    }
    spdlog::warn("{} {} {}: flagged {} (first at {}: {})", venue, symbol, tf,
                 counts, types::FormatIso8601(first->start), first->reason);
}

}  // namespace

std::vector<BarFlag> ScanBars(std::string_view venue,
                              const types::Symbol& symbol,
                              types::Timeframe timeframe,
                              std::span<const types::Bar> bars,
                              const BarScanContext& context) {
    auto detected =
        ScanSeriesAnomalies(venue, symbol, timeframe, bars, context);
    std::vector<BarFlag> flags;
    flags.reserve(detected.size());
    for (auto& entry : detected) {
        flags.push_back(std::move(entry.flag));
    }
    return flags;
}

std::vector<BarFlag> ScanSubBarLeaks(
    std::string_view venue, const types::Symbol& symbol,
    types::Timeframe timeframe, std::span<const types::Bar> bars,
    std::span<const BarFlag> already_flagged,
    std::span<const CoarserBarAnomaly> coarser_anomalies) {
    const auto fine_step = types::FixedDuration(timeframe);
    if (!fine_step || bars.empty() || coarser_anomalies.empty()) {
        return {};
    }
    std::vector<types::Bar> sorted_storage;
    if (!IsStrictlyOrdered(bars)) {
        sorted_storage = SortAndDeduplicate(bars);
        bars = sorted_storage;
    }
    const std::span<const types::Bar> ordered = bars;

    std::vector<TimeSpan> raw_covered;
    raw_covered.reserve(already_flagged.size());
    for (const BarFlag& f : already_flagged) {
        if (f.kind != BarFlag::Kind::kMissing && f.end > f.start) {
            raw_covered.emplace_back(f.start, f.end);
        }
    }
    const auto covered = CoalesceClosedRanges(
        std::move(raw_covered), std::chrono::milliseconds(0));
    const auto is_flagged = [&](types::Timestamp t) {
        const auto it =
            std::ranges::upper_bound(covered, t, {}, &TimeSpan::first);
        return it != covered.begin() && std::prev(it)->second > t;
    };

    struct PreparedParent {
        const CoarserBarAnomaly* anomaly = nullptr;
        std::chrono::seconds step{0};
        bool high_extreme = false;
        bool low_extreme = false;
    };
    std::vector<PreparedParent> parents;
    parents.reserve(coarser_anomalies.size());
    for (const CoarserBarAnomaly& a : coarser_anomalies) {
        if (IsRealEvent(venue, symbol, a.bar.open_time)) {
            continue;
        }
        const auto coarse_step = types::FixedDuration(a.timeframe);
        if (!coarse_step || *coarse_step <= *fine_step) {
            continue;
        }
        const auto ref_high =
            a.prev_close ? std::max({a.bar.open, a.bar.close, *a.prev_close})
                         : std::max(a.bar.open, a.bar.close);
        const auto ref_low =
            a.prev_close ? std::min({a.bar.open, a.bar.close, *a.prev_close})
                         : std::min(a.bar.open, a.bar.close);
        const bool high_ext = IsOverTwice(a.bar.high, ref_high);
        const bool low_ext = IsOverTwice(ref_low, a.bar.low);
        if (high_ext || low_ext) {
            parents.push_back(
                PreparedParent{&a, *coarse_step, high_ext, low_ext});
        }
    }
    if (parents.empty()) {
        return {};
    }
    // Deterministic coarsest-first precedence when multiple parents overlap.
    std::ranges::sort(
        parents, [](const PreparedParent& lhs, const PreparedParent& rhs) {
            if (lhs.step != rhs.step) {
                return lhs.step > rhs.step;
            }
            if (lhs.anomaly->timeframe != rhs.anomaly->timeframe) {
                return lhs.anomaly->timeframe < rhs.anomaly->timeframe;
            }
            return lhs.anomaly->bar.open_time < rhs.anomaly->bar.open_time;
        });

    std::vector<bool> settled(ordered.size(), false);
    std::vector<BarFlag> out;
    for (const PreparedParent& p : parents) {
        const CoarserBarAnomaly& a = *p.anomaly;
        const auto window_end = a.bar.open_time + p.step;
        auto it = std::ranges::lower_bound(ordered, a.bar.open_time, {},
                                           &types::Bar::open_time);
        for (; it != ordered.end() && it->open_time < window_end; ++it) {
            const auto idx = static_cast<std::size_t>(it - ordered.begin());
            if (settled[idx]) {
                continue;
            }
            if (IsRealEvent(venue, symbol, it->open_time) ||
                is_flagged(it->open_time)) {
                settled[idx] = true;
                continue;
            }
            const bool leak_high = p.high_extreme && it->high == a.bar.high;
            const bool leak_low = p.low_extreme && it->low == a.bar.low;
            if (!leak_high && !leak_low) {
                continue;
            }
            settled[idx] = true;
            std::string reason;
            if (leak_high) {
                reason = std::format(
                    "high {}, matching flagged {} bar at {}", Fmt(it->high),
                    types::ToString(a.timeframe),
                    types::FormatIso8601(a.bar.open_time));
            }
            if (leak_low) {
                const std::string low_part = std::format(
                    "low {}, matching flagged {} bar at {}", Fmt(it->low),
                    types::ToString(a.timeframe),
                    types::FormatIso8601(a.bar.open_time));
                reason = reason.empty()
                             ? low_part
                             : std::format("{}; {}", reason, low_part);
            }
            out.push_back(BarFlag{it->open_time, it->open_time + *fine_step,
                                  BarFlag::Kind::kWick, std::move(reason)});
        }
    }
    std::ranges::sort(out, {}, &BarFlag::start);
    return out;
}

BarFlagReconciliation ReconcileBarFlags(
    std::chrono::seconds step, types::Timestamp reconcile_start,
    types::Timestamp reconcile_end, std::span<const BarFlag> existing_flags,
    std::span<const BarFlag> desired_auto_flags,
    const std::function<bool(const BarFlag&)>& may_clear) {
    BarFlagReconciliation out;
    if (reconcile_end <= reconcile_start) {
        return out;
    }

    std::vector<const BarFlag*> protected_flags;
    std::map<types::Timestamp, const BarFlag*> existing_auto;
    for (const BarFlag& f : existing_flags) {
        if (IsAutoFlag(f, step) && f.start >= reconcile_start &&
            f.start < reconcile_end) {
            existing_auto[f.start] = &f;
        } else {
            protected_flags.push_back(&f);
        }
    }

    const auto blocked_by_protected = [&](const BarFlag& d) {
        return std::ranges::any_of(protected_flags, [&](const BarFlag* p) {
            if (p->start == d.start) {
                return true;  // never overwrite a protected primary key
            }
            return p->kind != BarFlag::Kind::kMissing && p->start <= d.start &&
                   d.start < p->end;
        });
    };

    std::map<types::Timestamp, const BarFlag*> kept_desired;
    for (const BarFlag& d : desired_auto_flags) {
        if (d.start < reconcile_start || d.start >= reconcile_end ||
            blocked_by_protected(d)) {
            continue;
        }
        kept_desired[d.start] = &d;
    }

    for (const auto& [start, desired] : kept_desired) {
        const auto it = existing_auto.find(start);
        if (it == existing_auto.end()) {
            out.upsert.push_back(*desired);
            ++out.newly_flagged;
        } else {
            const BarFlag& old = *it->second;
            if (old.end != desired->end || old.kind != desired->kind ||
                old.reason != desired->reason) {
                out.upsert.push_back(*desired);
                if (old.kind != desired->kind) {
                    ++out.newly_flagged;
                }
            }
        }
    }

    for (const auto& [start, flag] : existing_auto) {
        if (!kept_desired.contains(start) && may_clear && may_clear(*flag)) {
            out.remove_starts.push_back(start);
        }
    }
    return out;
}

Result<std::size_t> BarStore::Save(const std::string& venue,
                                   const types::Symbol& symbol,
                                   types::Timeframe timeframe,
                                   std::span<const types::Bar> bars) {
    if (bars.empty()) {
        return 0U;
    }
    const std::string tf(types::ToString(timeframe));
    types::Timestamp min_time = bars.front().open_time;
    types::Timestamp max_time = bars.front().open_time;
    for (const auto& b : bars) {
        min_time = std::min(min_time, b.open_time);
        max_time = std::max(max_time, b.open_time);
    }
    // Before the bars are written: what they change decides which flags
    // may be cleared.
    const std::vector<types::Timestamp> changed =
        ChangedBars(venue, symbol, timeframe, bars);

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

    if (auto checked = RefreshFlagsInRange(venue, symbol, timeframe, min_time,
                                           max_time, changed, nullptr);
        !checked) {
        // The bars are written, and failing the save would only fetch them
        // again. The flags may be partly updated; scripts/scan_bad_bars.sh
        // lists what the check would flag.
        spdlog::warn("{} {} {}: saved {} bars but did not finish updating "
                     "bar_flags: {}",
                     venue, symbol, tf, written, checked.error().ToString());
    }
    return written;
}

std::vector<types::Timestamp> BarStore::ChangedBars(
    const std::string& venue, const types::Symbol& symbol,
    types::Timeframe timeframe, std::span<const types::Bar> bars) {
    if (!types::FixedDuration(timeframe)) {
        return {};  // not checked (RefreshFlagsInRange)
    }
    const std::string tf(types::ToString(timeframe));
    // Failing to read is no reason to fail the save: nothing is cleared.
    const auto unknown = [&](const types::Error& error) {
        spdlog::warn("{} {} {}: could not compare the bars with those stored, "
                     "so no bar flag will be cleared: {}",
                     venue, symbol, tf, error.ToString());
        return std::vector<types::Timestamp>{};
    };
    // The stored bars at the times being saved, and nothing between them.
    std::map<types::Timestamp, types::Bar> stored;
    for (std::size_t done = 0; done < bars.size();) {
        const auto batch =
            bars.subspan(done, std::min(kRowsPerInsert, bars.size() - done));
        std::string times = "{";
        for (const auto& b : batch) {
            times += (times.size() > 1 ? ",\"" : "\"") +
                     types::FormatIso8601(b.open_time) + "\"";
        }
        times += "}";
        auto rows = mDatabase->Query(
            "SELECT (extract(epoch FROM open_time) * 1000)::bigint, open, "
            "high, low, close, volume FROM bars WHERE venue = $1 AND "
            "symbol = $2 AND timeframe = $3 AND "
            "open_time = ANY($4::timestamptz[])",
            {venue, symbol, tf, times});
        if (!rows) {
            return unknown(rows.error());
        }
        auto parsed = ParseBarRows(*rows);
        if (!parsed) {
            return unknown(parsed.error());
        }
        for (const auto& b : *parsed) {
            stored.emplace(b.open_time, b);
        }
        done += batch.size();
    }
    // A new bar changes its neighbors' context unless it extends the series:
    // a stream's next bar adds to what is known, where a backfill or a
    // filled gap changes what a flagged bar was judged against.
    std::optional<types::Timestamp> last;
    const bool any_new =
        std::ranges::any_of(bars, [&](const types::Bar& b) {
            return !stored.contains(b.open_time);
        });
    if (any_new) {
        auto rows = mDatabase->Query(
            "SELECT (extract(epoch FROM max(open_time)) * 1000)::bigint "
            "FROM bars WHERE venue = $1 AND symbol = $2 AND timeframe = $3",
            {venue, symbol, tf});
        if (!rows) {
            return unknown(rows.error());
        }
        if (!rows->empty() && !rows->front().empty() && rows->front()[0]) {
            auto t = sql::ParseMillis(rows->front()[0], "bars: last open_time");
            if (!t) {
                return unknown(t.error());
            }
            last = *t;
        }
    }
    std::vector<types::Timestamp> changed;
    for (const auto& b : bars) {
        const auto it = stored.find(b.open_time);
        const bool differs =
            it == stored.end()
                ? last && b.open_time < *last
                : it->second.open != b.open || it->second.high != b.high ||
                      it->second.low != b.low || it->second.close != b.close ||
                      it->second.volume != b.volume;
        if (differs) {
            changed.push_back(b.open_time);
        }
    }
    std::ranges::sort(changed);
    const auto dupes = std::ranges::unique(changed);
    changed.erase(dupes.begin(), dupes.end());
    return changed;
}

Result<void> BarStore::RefreshFlagsInRange(
    const std::string& venue, const types::Symbol& symbol,
    types::Timeframe timeframe, types::Timestamp min_time,
    types::Timestamp max_time, std::span<const types::Timestamp> changed,
    const ChangedParent* parent) {
    const bool cascade_to_finer = parent == nullptr;
    const auto step = types::FixedDuration(timeframe);
    if (!step) {
        return {};
    }
    const std::string tf(types::ToString(timeframe));

    auto win =
        LoadLocalWindow(*mDatabase, venue, symbol, tf, min_time, max_time);
    if (!win) {
        return std::unexpected(win.error());
    }

    const std::optional<types::Timestamp> lower =
        win->prev_anchor_time
            ? std::optional(*win->prev_anchor_time +
                            std::chrono::milliseconds(1))
            : std::nullopt;
    const std::optional<types::Timestamp> upper = win->next_anchor_time;
    auto existing_flags =
        LoadWindowFlags(*mDatabase, venue, symbol, tf, lower, upper);
    if (!existing_flags) {
        return std::unexpected(existing_flags.error());
    }

    types::Timestamp reconcile_start = min_time;
    if (lower) {
        reconcile_start = *lower;
    } else {
        if (!win->bars.empty()) {
            reconcile_start =
                std::min(reconcile_start, win->bars.front().open_time);
        }
        if (!existing_flags->empty()) {
            reconcile_start =
                std::min(reconcile_start, existing_flags->front().start);
        }
    }
    types::Timestamp reconcile_end = max_time + *step;
    if (upper) {
        reconcile_end = *upper;
    } else {
        if (!win->bars.empty()) {
            reconcile_end =
                std::max(reconcile_end, win->bars.back().open_time + *step);
        }
        if (!existing_flags->empty()) {
            reconcile_end =
                std::max(reconcile_end, existing_flags->back().end);
        }
    }

    std::vector<BarFlag> prior_bad_flags;
    for (const BarFlag& f : *existing_flags) {
        if (f.kind == BarFlag::Kind::kBad && !IsAutoFlag(f, *step)) {
            prior_bad_flags.push_back(f);
        }
    }

    const auto anomalies = ScanSeriesAnomalies(
        venue, symbol, timeframe, win->bars,
        {.prev_close = win->prev_close,
         .next_open = win->next_open,
         .prior_bad_flags = prior_bad_flags});

    std::vector<BarFlag> desired_auto_flags;
    desired_auto_flags.reserve(anomalies.size());
    for (const auto& a : anomalies) {
        desired_auto_flags.push_back(a.flag);
    }

    if (!win->bars.empty()) {
        const auto win_start = win->bars.front().open_time;
        const auto win_end = win->bars.back().open_time + *step;
        auto parent_rows = mDatabase->Query(
            "SELECT timeframe, "
            "(extract(epoch FROM start_time) * 1000)::bigint, "
            "(extract(epoch FROM end_time) * 1000)::bigint "
            "FROM bar_flags WHERE venue = $1 AND symbol = $2 AND "
            "timeframe <> $3 AND kind IN ('bad', 'wick') AND "
            "start_time < $5 AND end_time > $4 ORDER BY timeframe, start_time",
            {venue, symbol, tf, types::FormatIso8601(win_start),
             types::FormatIso8601(win_end)});
        if (!parent_rows) {
            return std::unexpected(parent_rows.error());
        }

        std::map<types::Timeframe, std::vector<TimeSpan>> parent_ranges;
        for (const auto& row : *parent_rows) {
            if (row.size() < 3 || !row[0]) {
                return types::MakeError(
                    types::ErrorCategory::kParse,
                    "bar_flags: short or NULL parent flag row");
            }
            auto p_min = sql::ParseMillis(row[1], "bar_flags: start_time");
            if (!p_min) {
                return std::unexpected(p_min.error());
            }
            auto p_max = sql::ParseMillis(row[2], "bar_flags: end_time");
            if (!p_max) {
                return std::unexpected(p_max.error());
            }
            auto parent_tf = types::ParseTimeframe(*row[0]);
            if (!parent_tf) {
                continue;
            }
            const auto parent_step = types::FixedDuration(*parent_tf);
            if (!parent_step || *parent_step <= *step) {
                continue;
            }
            const auto clipped_min =
                std::max(*p_min, win_start - *parent_step);
            const auto clipped_max = std::min(*p_max, win_end);
            const auto last_open = clipped_max > clipped_min + *parent_step
                                       ? clipped_max - *parent_step
                                       : clipped_min;
            parent_ranges[*parent_tf].emplace_back(clipped_min, last_open);
        }

        std::map<std::pair<types::Timeframe, types::Timestamp>,
                 CoarserBarAnomaly>
            unique_coarser;
        for (auto& [parent_tf, raw_ranges] : parent_ranges) {
            const auto parent_step = *types::FixedDuration(parent_tf);
            const std::string parent_tf_str(types::ToString(parent_tf));
            for (const auto& [seg_min, seg_max] :
                 CoalesceClosedRanges(std::move(raw_ranges), 6 * parent_step)) {
                auto parent_win = LoadLocalWindow(
                    *mDatabase, venue, symbol, parent_tf_str, seg_min, seg_max);
                if (!parent_win) {
                    return std::unexpected(parent_win.error());
                }
                const std::optional<types::Timestamp> p_lower =
                    parent_win->prev_anchor_time
                        ? std::optional(*parent_win->prev_anchor_time +
                                        std::chrono::milliseconds(1))
                        : std::nullopt;
                auto parent_flags = LoadWindowFlags(
                    *mDatabase, venue, symbol, parent_tf_str, p_lower,
                    parent_win->next_anchor_time);
                if (!parent_flags) {
                    return std::unexpected(parent_flags.error());
                }
                std::vector<BarFlag> parent_prior_bad;
                for (const BarFlag& pf : *parent_flags) {
                    if (pf.kind == BarFlag::Kind::kBad &&
                        !IsAutoFlag(pf, parent_step)) {
                        parent_prior_bad.push_back(pf);
                    }
                }
                const auto parent_hits = ScanSeriesAnomalies(
                    venue, symbol, parent_tf, parent_win->bars,
                    {.prev_close = parent_win->prev_close,
                     .next_open = parent_win->next_open,
                     .prior_bad_flags = parent_prior_bad});
                const auto extremes = CollectExtremeCoarserAnomalies(
                    venue, symbol, parent_tf, parent_win->bars,
                    parent_win->prev_close, parent_prior_bad, parent_hits);
                for (const auto& ext : extremes) {
                    unique_coarser.emplace(
                        std::pair{parent_tf, ext.bar.open_time}, ext);
                }
            }
        }

        if (!unique_coarser.empty()) {
            std::vector<CoarserBarAnomaly> coarser_anomalies;
            coarser_anomalies.reserve(unique_coarser.size());
            for (const auto& [_, ext] : unique_coarser) {
                coarser_anomalies.push_back(ext);
            }
            std::vector<BarFlag> already_flagged = desired_auto_flags;
            for (const BarFlag& f : *existing_flags) {
                if (f.kind != BarFlag::Kind::kMissing &&
                    !IsAutoFlag(f, *step)) {
                    already_flagged.push_back(f);
                }
            }
            auto leaks = ScanSubBarLeaks(venue, symbol, timeframe, win->bars,
                                         already_flagged, coarser_anomalies);
            for (auto& leak : leaks) {
                desired_auto_flags.push_back(std::move(leak));
            }
            std::ranges::sort(desired_auto_flags, {}, &BarFlag::start);
        }
    }

    // Where a flag may be cleared: near a changed bar, counting along the
    // stored series (not the calendar, which has weekends and nights) the
    // bars the check judges by, those not flagged bad.
    std::vector<TimeSpan> clearable;
    std::string leak_reason;
    if (parent) {
        clearable = parent->spans;
        leak_reason = std::format(", matching flagged {} bar at ",
                                  types::ToString(parent->timeframe));
    } else {
        const auto& series = win->bars;
        std::vector<TimeSpan> raw_bad;
        for (const auto* flags : {&*existing_flags, &desired_auto_flags}) {
            for (const BarFlag& f : *flags) {
                if (f.kind == BarFlag::Kind::kBad && f.end > f.start) {
                    raw_bad.emplace_back(f.start, f.end);
                }
            }
        }
        // Coalesced, so a large backfill's many changed bars each look a
        // flag up in log time.
        const auto bad = CoalesceClosedRanges(std::move(raw_bad),
                                              std::chrono::milliseconds(0));
        const auto is_bad = [&](types::Timestamp t) {
            const auto it =
                std::ranges::upper_bound(bad, t, {}, &TimeSpan::first);
            return it != bad.begin() && t < std::prev(it)->second;
        };
        constexpr int kReach = 2;
        for (const types::Timestamp t : changed) {
            const auto at = std::ranges::lower_bound(series, t, {},
                                                     &types::Bar::open_time);
            const auto index = at - series.begin();
            types::Timestamp from = reconcile_start;
            for (auto j = index - 1, clean = std::ptrdiff_t{0}; j >= 0; --j) {
                const auto& b = series[static_cast<std::size_t>(j)];
                if (!is_bad(b.open_time) && ++clean == kReach) {
                    from = b.open_time;
                    break;
                }
            }
            types::Timestamp to = reconcile_end;
            const auto after =
                at != series.end() && at->open_time == t ? index + 1 : index;
            for (auto j = after, clean = std::ptrdiff_t{0};
                 j < std::ssize(series); ++j) {
                const auto& b = series[static_cast<std::size_t>(j)];
                if (!is_bad(b.open_time) && ++clean == kReach) {
                    to = b.open_time + *step;
                    break;
                }
            }
            clearable.emplace_back(std::min(from, t), std::max(to, t + *step));
        }
        clearable = CoalesceClosedRanges(std::move(clearable),
                                         std::chrono::milliseconds(0));
    }
    const auto may_clear = [&](const BarFlag& flag) {
        if (parent && flag.reason.find(leak_reason) == std::string::npos) {
            return false;  // a finer bar, itself unchanged
        }
        const auto next = std::ranges::upper_bound(clearable, flag.start, {},
                                                   &TimeSpan::first);
        return next != clearable.begin() &&
               flag.start < std::prev(next)->second;
    };
    auto changes = ReconcileBarFlags(*step, reconcile_start, reconcile_end,
                                     *existing_flags, desired_auto_flags,
                                     may_clear);
    if (!changes.remove_starts.empty()) {
        if (auto deleted =
                DeleteFlags(venue, symbol, timeframe, changes.remove_starts);
            !deleted) {
            return deleted;
        }
        spdlog::info("{} {} {}: cleared {} resolved bar flag{}", venue, symbol,
                     tf, changes.remove_starts.size(),
                     changes.remove_starts.size() == 1 ? "" : "s");
    }
    for (const BarFlag& flag : changes.upsert) {
        if (auto saved = SaveFlag(venue, symbol, timeframe, flag); !saved) {
            return saved;
        }
    }
    if (changes.newly_flagged > 0) {
        LogNewFlagsSummary(venue, symbol, tf, *existing_flags, *step,
                           changes.upsert);
    }

    if (!cascade_to_finer) {
        return {};
    }

    std::map<types::Timeframe, std::vector<TimeSpan>> finer_ranges;
    const auto extreme_parents = CollectExtremeCoarserAnomalies(
        venue, symbol, timeframe, win->bars, win->prev_close, prior_bad_flags,
        anomalies);
    std::vector<TimeSpan> extreme_spans;
    extreme_spans.reserve(extreme_parents.size());
    for (const auto& ep : extreme_parents) {
        extreme_spans.emplace_back(ep.bar.open_time, ep.bar.open_time + *step);
    }
    for (const auto& [span_start, span_end] : CoalesceClosedRanges(
             std::move(extreme_spans), std::chrono::milliseconds(0))) {
        auto finer_bar_rows = mDatabase->Query(
            "SELECT timeframe, "
            "(extract(epoch FROM MIN(open_time)) * 1000)::bigint, "
            "(extract(epoch FROM MAX(open_time)) * 1000)::bigint "
            "FROM bars WHERE venue = $1 AND symbol = $2 AND timeframe <> $3 "
            "AND open_time >= $4 AND open_time < $5 GROUP BY timeframe",
            {venue, symbol, tf, types::FormatIso8601(span_start),
             types::FormatIso8601(span_end)});
        if (!finer_bar_rows) {
            return std::unexpected(finer_bar_rows.error());
        }
        for (const auto& row : *finer_bar_rows) {
            if (row.size() < 3 || !row[0]) {
                return types::MakeError(types::ErrorCategory::kParse,
                                        "bars: short or NULL finer range row");
            }
            auto f_min = sql::ParseMillis(row[1], "bars: finer min open_time");
            if (!f_min) {
                return std::unexpected(f_min.error());
            }
            auto f_max = sql::ParseMillis(row[2], "bars: finer max open_time");
            if (!f_max) {
                return std::unexpected(f_max.error());
            }
            auto fine_tf = types::ParseTimeframe(*row[0]);
            if (!fine_tf) {
                continue;
            }
            const auto fine_step = types::FixedDuration(*fine_tf);
            if (!fine_step || *fine_step >= *step) {
                continue;
            }
            finer_ranges[*fine_tf].emplace_back(*f_min, *f_max);
        }
    }

    // Check existing finer sub-bar leaks unconditionally across the reconciled
    // window so a coarser kBad bar whose high/low changed without changing its
    // own kind or reason still clears stale finer leaks.
    auto stale_leak_rows = mDatabase->Query(
        "SELECT timeframe, "
        "(extract(epoch FROM start_time) * 1000)::bigint "
        "FROM bar_flags WHERE venue = $1 AND symbol = $2 AND "
        "timeframe <> $3 AND kind = 'wick' AND start_time >= $4 AND "
        "start_time < $5 AND reason LIKE $6 ORDER BY timeframe, start_time",
        {venue, symbol, tf, types::FormatIso8601(reconcile_start),
         types::FormatIso8601(reconcile_end),
         std::format("%matching flagged {} bar at %", tf)});
    if (!stale_leak_rows) {
        return std::unexpected(stale_leak_rows.error());
    }
    for (const auto& row : *stale_leak_rows) {
        if (row.size() < 2 || !row[0]) {
            return types::MakeError(
                types::ErrorCategory::kParse,
                "bar_flags: short or NULL finer leak row");
        }
        auto f_start = sql::ParseMillis(row[1], "bar_flags: finer start_time");
        if (!f_start) {
            return std::unexpected(f_start.error());
        }
        auto fine_tf = types::ParseTimeframe(*row[0]);
        if (!fine_tf) {
            continue;
        }
        const auto fine_step = types::FixedDuration(*fine_tf);
        if (!fine_step || *fine_step >= *step) {
            continue;
        }
        finer_ranges[*fine_tf].emplace_back(*f_start, *f_start);
    }

    const ChangedParent changed_parent{timeframe, std::move(clearable)};
    for (auto& [fine_tf, raw_ranges] : finer_ranges) {
        const auto fine_step = *types::FixedDuration(fine_tf);
        for (const auto& [seg_min, seg_max] :
             CoalesceClosedRanges(std::move(raw_ranges), 6 * fine_step)) {
            if (auto ok = RefreshFlagsInRange(venue, symbol, fine_tf, seg_min,
                                              seg_max, {}, &changed_parent);
                !ok) {
                return ok;
            }
        }
    }
    return {};
}

Result<void> BarStore::DeleteFlags(const std::string& venue,
                                   const types::Symbol& symbol,
                                   types::Timeframe timeframe,
                                   std::span<const types::Timestamp> starts) {
    const std::string tf(types::ToString(timeframe));
    std::size_t done = 0;
    while (done < starts.size()) {
        const auto batch = starts.subspan(
            done, std::min(kRowsPerInsert, starts.size() - done));
        std::string sql =
            "DELETE FROM bar_flags WHERE venue = $1 AND symbol = $2 AND "
            "timeframe = $3 AND start_time IN (";
        std::vector<std::optional<std::string>> params;
        params.reserve(3 + batch.size());
        params.emplace_back(venue);
        params.emplace_back(symbol);
        params.emplace_back(tf);
        for (std::size_t i = 0; i < batch.size(); ++i) {
            sql += (i ? ", $" : "$") + std::to_string(i + 4);
            params.emplace_back(types::FormatIso8601(batch[i]));
        }
        sql += ")";
        auto result = mDatabase->Query(sql, params);
        if (!result) {
            return std::unexpected(result.error());
        }
        done += batch.size();
    }
    return {};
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
    return ParseBarRows(*rows);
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
        return types::MakeError(types::ErrorCategory::kInvalidArgument,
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
    return ParseFlagRows(*rows);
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
