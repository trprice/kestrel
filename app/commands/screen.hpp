#pragma once

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <format>
#include <functional>
#include <map>
#include <optional>
#include <ostream>
#include <set>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

#include "kestrel/data/schwab_screener.hpp"
#include "kestrel/db/screen_store.hpp"
#include "kestrel/types/market_hours.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::app {

// How the kept stocks are printed: a table for reading, CSV with every
// figure, or their symbols one a line (for a config, --symbol or a script).
enum class ScreenFormat { kTable, kCsv, kSymbols };

struct ScreenOptions {
    std::vector<data::MoversIndex> indexes{data::MoversIndex::kEquityAll};
    std::vector<data::MoversSort> sorts{data::MoversSort::kPercentChangeUp,
                                        data::MoversSort::kPercentChangeDown,
                                        data::MoversSort::kVolume};
    int frequency = 0;
    // Screened as well as the movers (a watchlist), in Schwab's spelling.
    std::vector<std::string> symbols;
    // No movers at all: only `symbols`.
    bool no_movers = false;
    data::ScreenFilters filters;
    bool show_dropped = false;
    ScreenFormat format = ScreenFormat::kTable;
    std::size_t limit = 0;  // the most kept stocks printed; 0 for all
};

// Where the screen gets its data: SchwabScreener's calls, or fakes in tests.
struct ScreenSource {
    std::function<types::Result<std::vector<data::Mover>>(
        data::MoversIndex, data::MoversSort, int)>
        movers;
    std::function<types::Result<std::vector<data::ScreenQuote>>(
        const std::vector<std::string>&)>
        quotes;
    // The time, for the pace and the saved screen; types::Now when unset.
    std::function<types::Timestamp()> now;
    // Saves the screen (db::ScreenStore::Save) and returns its id; unset, it
    // is not saved.
    std::function<types::Result<std::int64_t>(const db::ScreenRecord&)> store;
};

namespace detail {

// 1234 -> "1.2K", 45200000 -> "45.2M"; "-" when absent.
inline std::string Shares(const std::optional<double>& v) {
    if (!v) {
        return "-";
    }
    const double x = *v;
    if (x >= 1e9) {
        return std::format("{:.1f}B", x / 1e9);
    }
    if (x >= 1e6) {
        return std::format("{:.1f}M", x / 1e6);
    }
    if (x >= 1e3) {
        return std::format("{:.1f}K", x / 1e3);
    }
    return std::format("{:.0f}", x);
}

// `precision` decimals then `suffix`, with a sign if `sign`; "-" when absent.
inline std::string Fixed(const std::optional<double>& v, int precision,
                         std::string_view suffix, bool sign = false) {
    if (!v) {
        return "-";
    }
    return sign ? std::format("{:+.{}f}{}", *v, precision, suffix)
                : std::format("{:.{}f}{}", *v, precision, suffix);
}

// The table's columns, padded: symbol, last, change, gap, volume, 10-day
// average, relative volume, pace, spread; then the description.
inline std::string ScreenLine(const std::array<std::string, 9>& cells,
                              std::string_view description) {
    return std::format(
        "{:<8} {:>10} {:>8} {:>7} {:>8} {:>8} {:>7} {:>7} {:>8}  {}", cells[0],
        cells[1], cells[2], cells[3], cells[4], cells[5], cells[6], cells[7],
        cells[8], description);
}

inline std::string Upper(std::string text) {
    for (char& c : text) {
        c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    return text;
}

inline std::string Join(const std::vector<std::string>& parts,
                        std::string_view separator = ", ") {
    std::string out;
    for (std::size_t i = 0; i < parts.size(); ++i) {
        if (i) {
            out += separator;
        }
        out += parts[i];
    }
    return out;
}

// The symbols in a watchlist file: separated by commas, spaces or new lines,
// with anything after a '#' on a line a comment (and a UTF-8 byte-order
// mark skipped); upper-cased, as Schwab
// spells them. Repeats are kept (RunScreen asks for each once).
inline std::vector<std::string> ParseSymbolList(std::string_view text) {
    // The byte-order mark some editors start a UTF-8 file with.
    if (text.starts_with("\xEF\xBB\xBF")) {
        text.remove_prefix(3);
    }
    std::vector<std::string> symbols;
    std::string current;
    bool comment = false;
    const auto flush = [&] {
        if (!current.empty()) {
            symbols.push_back(Upper(std::move(current)));
            current.clear();
        }
    };
    for (const char c : text) {
        if (c == '\n' || c == '\r') {
            flush();
            comment = false;
        } else if (comment) {
            continue;
        } else if (c == '#') {
            flush();
            comment = true;
        } else if (c == ',' || std::isspace(static_cast<unsigned char>(c))) {
            flush();
        } else {
            current += c;
        }
    }
    flush();
    return symbols;
}

// A CSV field: quoted (with quotes doubled) when it holds a comma, a quote or
// a line break.
inline std::string CsvField(std::string_view text) {
    if (text.find_first_of(",\"\r\n") == std::string_view::npos) {
        return std::string(text);
    }
    std::string out = "\"";
    for (const char c : text) {
        out += c;
        if (c == '"') {
            out += '"';
        }
    }
    return out + "\"";
}

inline std::string CsvNumber(const std::optional<double>& v, int precision) {
    return v ? std::format("{:.{}f}", *v, precision) : std::string();
}

inline std::string CsvPrice(const std::optional<types::Decimal>& d) {
    return d ? d->Normalized().ToString() : std::string();
}

inline constexpr std::string_view kCsvHeader =
    "rank,symbol,description,asset_type,asset_sub_type,last,bid,ask,"
    "previous_close,open,high_52w,change_pct,gap_pct,below_high_pct,volume,"
    "avg_volume_10d,dollar_volume,relative_volume,pace,spread_bps,quote_time";

inline std::string CsvLine(std::size_t rank, const data::ScreenRow& row) {
    const auto& q = row.quote;
    const std::array<std::string, 21> fields{
        std::to_string(rank),
        CsvField(q.symbol),
        CsvField(q.description),
        CsvField(q.asset_type),
        CsvField(q.asset_sub_type),
        CsvPrice(q.last),
        CsvPrice(q.bid),
        CsvPrice(q.ask),
        CsvPrice(q.previous_close),
        CsvPrice(q.open),
        CsvPrice(q.high_52w),
        CsvNumber(row.change_pct, 4),
        CsvNumber(row.gap_pct, 4),
        CsvNumber(row.below_high_pct, 4),
        CsvNumber(q.volume, 0),
        CsvNumber(q.avg_volume_10d, 0),
        CsvNumber(row.dollar_volume, 0),
        CsvNumber(row.relative_volume, 4),
        CsvNumber(row.pace, 4),
        CsvNumber(row.spread_bps, 2),
        q.quote_time ? types::FormatIso8601(*q.quote_time) : std::string(),
    };
    return Join(std::vector<std::string>(fields.begin(), fields.end()), ",");
}

// The limits a screen applied, for the saved screen ("min_price=5 ...").
inline std::string FiltersText(const data::ScreenFilters& f) {
    // 1000000 rather than 1e+06.
    const auto n = [](double v) {
        return v == std::floor(v) && std::abs(v) < 1e15
                   ? std::format("{:.0f}", v)
                   : std::format("{}", v);
    };
    const char* direction = f.direction == data::ScreenDirection::kUp ? "up"
                            : f.direction == data::ScreenDirection::kDown
                                ? "down"
                                : "either";
    return std::format(
        "min_price={} min_avg_volume={} min_dollar_volume={} "
        "max_spread_bps={} min_rel_volume={} min_pace={} min_change={} "
        "min_gap={} max_below_high={} direction={} equities_only={} order={}",
        f.min_price.Normalized().ToString(), n(f.min_avg_volume),
        n(f.min_dollar_volume), n(f.max_spread_bps), n(f.min_relative_volume),
        n(f.min_pace), n(f.min_abs_change_pct), n(f.min_abs_gap_pct),
        n(f.max_below_high_pct), direction, f.equities_only,
        data::ToString(f.order));
}

// A row to save: the quote and figures, with how the screen judged it.
inline db::ScreenRecordRow RecordRow(const data::ScreenRow& row) {
    const auto& q = row.quote;
    db::ScreenRecordRow r;
    r.symbol = q.symbol;
    r.quote_time = q.quote_time;
    r.last = q.last;
    r.bid = q.bid;
    r.ask = q.ask;
    r.previous_close = q.previous_close;
    r.open = q.open;
    r.high_52w = q.high_52w;
    r.volume = q.volume;
    r.avg_volume_10d = q.avg_volume_10d;
    r.change_pct = row.change_pct;
    r.gap_pct = row.gap_pct;
    r.below_high_pct = row.below_high_pct;
    r.spread_bps = row.spread_bps;
    r.relative_volume = row.relative_volume;
    r.pace = row.pace;
    r.dollar_volume = row.dollar_volume;
    return r;
}

// What the pace column means at this time of day.
inline std::string PaceNote(std::optional<double> elapsed) {
    if (!elapsed) {
        return "PACE needs the regular session to have opened (09:30 New "
               "York).";
    }
    if (*elapsed >= 1.0) {
        return "PACE equals REL VOL once the regular session has closed.";
    }
    return std::format(
        "PACE is REL VOL over the share of the regular session gone ({:.0f}%), "
        "so 1.00x is an ordinary day's pace; it reads high in the first half "
        "hour, when volume is heaviest.",
        *elapsed * 100.0);
}

}  // namespace detail

// The screen: each index's movers by each sort (and `symbols`), quoted and
// filtered (see data::ApplyScreen), printed in the filters' order, and saved
// if `source.store` is set. The kept stocks go to `out`; with a table
// everything else does too, while with CSV or symbols the header, the dropped
// and the notes go to `notes`, so `out` can be piped. Returns 0, or 1 if a
// request fails (nothing is printed but the error, so a partial list is
// never mistaken for the whole) or the screen cannot be saved (after it is
// printed).
inline int RunScreen(const ScreenOptions& options, const ScreenSource& source,
                     std::ostream& out, std::ostream& notes) {
    std::ostream& info = options.format == ScreenFormat::kTable ? out : notes;
    std::vector<std::string> symbols;
    std::set<std::string> seen;  // upper-cased, as Schwab spells symbols
    const auto add = [&](const std::string& s) {
        if (seen.insert(detail::Upper(s)).second) {
            symbols.push_back(s);
        }
    };
    std::vector<std::string> asked;
    // Each index and sort once, in the order given (--index spx --index
    // '$SPX' is one request, not two).
    const auto unique = [](const auto& items) {
        std::remove_cvref_t<decltype(items)> once;
        for (const auto& item : items) {
            if (std::ranges::find(once, item) == once.end()) {
                once.push_back(item);
            }
        }
        return once;
    };
    const auto indexes_asked = unique(options.indexes);
    const auto sorts_asked = unique(options.sorts);
    if (!options.no_movers) {
        for (const auto index : indexes_asked) {
            for (const auto sort : sorts_asked) {
                auto movers = source.movers(index, sort, options.frequency);
                if (!movers) {
                    spdlog::error("screen: {}", movers.error().ToString());
                    return 1;
                }
                for (const auto& m : *movers) {
                    add(m.symbol);
                }
            }
        }
        std::vector<std::string> indexes;
        std::vector<std::string> sorts;
        indexes.reserve(indexes_asked.size());
        sorts.reserve(sorts_asked.size());
        for (const auto index : indexes_asked) {
            indexes.emplace_back(data::ToSchwabId(index));
        }
        for (const auto sort : sorts_asked) {
            sorts.emplace_back(data::ToSchwabId(sort));
        }
        asked.push_back("movers of " + detail::Join(indexes) + " by " +
                        detail::Join(sorts) + " (frequency " +
                        std::to_string(options.frequency) + ")");
    }
    std::set<std::string> given;  // the watchlist once, whatever the case
    for (const auto& s : options.symbols) {
        add(s);
        given.insert(detail::Upper(s));
    }
    if (!given.empty()) {
        asked.push_back(std::to_string(given.size()) +
                        (given.size() == 1 ? " symbol" : " symbols") +
                        " given");
    }
    const std::string request = detail::Join(asked);
    // Printed only once every request has succeeded.
    const std::string header = "Screen: " + request + ": " +
                               std::to_string(symbols.size()) +
                               (symbols.size() == 1 ? " symbol" : " symbols");
    const types::Timestamp now = source.now ? source.now() : types::Now();
    const types::UsEquityCalendar calendar;
    const auto elapsed = data::SessionElapsed(calendar, now);

    std::vector<data::ScreenQuote> asked_quotes;
    std::set<std::string> quoted;
    if (!symbols.empty()) {
        auto quotes = source.quotes(symbols);
        if (!quotes) {
            spdlog::error("screen: {}", quotes.error().ToString());
            return 1;
        }
        // Only the symbols asked about are screened: a quote for anything
        // else (Schwab answering under another spelling) is left out, so the
        // table never holds a symbol the count does not. Those asked about
        // but not quoted count as dropped.
        for (auto& q : *quotes) {
            const std::string key = detail::Upper(q.symbol);
            if (!seen.contains(key)) {
                spdlog::debug("screen: {} was quoted but not asked for",
                              q.symbol);
                continue;
            }
            if (quoted.insert(key).second) {
                asked_quotes.push_back(std::move(q));
            }
        }
    }
    auto result = data::ApplyScreen(asked_quotes, options.filters, elapsed);
    for (const auto& s : symbols) {
        if (!quoted.contains(detail::Upper(s))) {
            result.dropped.emplace_back(s, "no quote");
        }
    }
    info << header;
    if (!symbols.empty()) {
        info << ", " << result.kept.size() << " kept";
    }
    info << '\n';

    const std::size_t shown = options.limit > 0
                                  ? std::min(options.limit, result.kept.size())
                                  : result.kept.size();
    switch (options.format) {
        case ScreenFormat::kTable:
            if (shown > 0) {
                out << detail::ScreenLine(
                           {"SYMBOL", "LAST", "CHANGE", "GAP", "VOLUME",
                            "AVG 10D", "REL VOL", "PACE", "SPREAD"},
                           "DESCRIPTION")
                    << '\n';
            }
            for (std::size_t i = 0; i < shown; ++i) {
                const auto& row = result.kept[i];
                const auto& q = row.quote;
                out << detail::ScreenLine(
                           {q.symbol,
                            q.last ? q.last->Normalized().ToString() : "-",
                            detail::Fixed(row.change_pct, 2, "%", true),
                            detail::Fixed(row.gap_pct, 2, "%", true),
                            detail::Shares(q.volume),
                            detail::Shares(q.avg_volume_10d),
                            detail::Fixed(row.relative_volume, 2, "x"),
                            detail::Fixed(row.pace, 2, "x"),
                            detail::Fixed(row.spread_bps, 1, "bp")},
                           q.description)
                    << '\n';
            }
            break;
        case ScreenFormat::kCsv:
            out << detail::kCsvHeader << '\n';
            for (std::size_t i = 0; i < shown; ++i) {
                out << detail::CsvLine(i + 1, result.kept[i]) << '\n';
            }
            break;
        case ScreenFormat::kSymbols:
            for (std::size_t i = 0; i < shown; ++i) {
                out << result.kept[i].quote.symbol << '\n';
            }
            break;
    }
    if (shown < result.kept.size()) {
        info << result.kept.size() - shown << " more kept, not shown (--limit "
             << options.limit << ")\n";
    }
    if (!result.dropped.empty()) {
        if (options.show_dropped) {
            info << "Dropped:\n";
            for (const auto& [symbol, reason] : result.dropped) {
                info << "  " << symbol << ": " << reason << '\n';
            }
        } else {
            std::map<std::string, int> counts;
            for (const auto& d : result.dropped) {
                ++counts[d.second.substr(0, d.second.find(" ("))];
            }
            std::vector<std::string> parts;
            parts.reserve(counts.size());
            for (const auto& [reason, n] : counts) {
                parts.push_back(std::to_string(n) + " " + reason);
            }
            info << result.dropped.size() << " dropped (" << detail::Join(parts)
                 << "; --show-dropped lists them)\n";
        }
    }
    if (options.format == ScreenFormat::kTable && shown > 0) {
        info << "REL VOL is today's volume so far over the 10-day average of "
                "whole days. "
             << detail::PaceNote(elapsed) << '\n';
    }

    if (source.store) {
        db::ScreenRecord record;
        record.taken_at = now;
        record.venue = "schwab";
        record.request = request;
        record.filters = detail::FiltersText(options.filters);
        record.session_elapsed = elapsed;
        for (std::size_t i = 0; i < result.kept.size(); ++i) {
            auto row = detail::RecordRow(result.kept[i]);
            row.kept = true;
            row.rank = static_cast<int>(i + 1);
            record.rows.push_back(std::move(row));
        }
        std::map<std::string, const data::ScreenQuote*> by_symbol;
        for (const auto& q : asked_quotes) {
            by_symbol.emplace(detail::Upper(q.symbol), &q);
        }
        for (const auto& [symbol, reason] : result.dropped) {
            const auto it = by_symbol.find(detail::Upper(symbol));
            db::ScreenRecordRow row;
            if (it != by_symbol.end()) {
                row =
                    detail::RecordRow(data::MeasureQuote(*it->second, elapsed));
            } else {
                row.symbol = symbol;
            }
            row.reason = reason;
            record.rows.push_back(std::move(row));
        }
        auto id = source.store(record);
        if (!id) {
            spdlog::error("screen: not saved: {}", id.error().ToString());
            return 1;
        }
        info << "Saved as screen " << *id << '\n';
    }
    return 0;
}

// The screen with everything printed to `out`.
inline int RunScreen(const ScreenOptions& options, const ScreenSource& source,
                     std::ostream& out) {
    return RunScreen(options, source, out, out);
}

}  // namespace kestrel::app
