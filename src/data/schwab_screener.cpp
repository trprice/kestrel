#include "kestrel/data/schwab_screener.hpp"

#include <algorithm>
#include <array>
#include <cctype>
#include <chrono>
#include <cmath>
#include <exception>
#include <iterator>
#include <map>
#include <string>
#include <utility>

#include "kestrel/util/json.hpp"

namespace kestrel::data {

using types::ErrorCategory;
using types::MakeError;

namespace {

struct IndexName {
    MoversIndex index;
    std::string_view id;
};
constexpr std::array<IndexName, 8> kIndexes{{
    {MoversIndex::kDji, "$DJI"},
    {MoversIndex::kCompx, "$COMPX"},
    {MoversIndex::kSpx, "$SPX"},
    {MoversIndex::kNyse, "NYSE"},
    {MoversIndex::kNasdaq, "NASDAQ"},
    {MoversIndex::kOtcbb, "OTCBB"},
    {MoversIndex::kIndexAll, "INDEX_ALL"},
    {MoversIndex::kEquityAll, "EQUITY_ALL"},
}};

struct SortName {
    MoversSort sort;
    std::string_view id;
    std::string_view short_name;
};
constexpr std::array<SortName, 4> kSorts{{
    {MoversSort::kVolume, "VOLUME", "volume"},
    {MoversSort::kTrades, "TRADES", "trades"},
    {MoversSort::kPercentChangeUp, "PERCENT_CHANGE_UP", "up"},
    {MoversSort::kPercentChangeDown, "PERCENT_CHANGE_DOWN", "down"},
}};

std::string Upper(std::string_view text) {
    std::string out(text);
    std::ranges::transform(out, out.begin(), [](unsigned char c) {
        return static_cast<char>(std::toupper(c));
    });
    return out;
}

// The "$" of an index id, percent-encoded for the path.
std::string PathSegment(std::string_view id) {
    std::string out;
    for (const char c : id) {
        if (c == '$') {
            out += "%24";
        } else {
            out += c;
        }
    }
    return out;
}

// Exact to a double's precision, which is all the screen's ratios need.
double ToDouble(const types::Decimal& d) {
    return static_cast<double>(d.Mantissa()) / std::pow(10.0, d.Scale());
}

// A member read as a Decimal: empty when absent or null, kParse when it is
// there but not a number.
types::Result<std::optional<types::Decimal>> DecimalField(
    const nlohmann::json& object, const char* key) {
    const auto it = object.find(key);
    if (it == object.end() || it->is_null()) {
        return std::optional<types::Decimal>();
    }
    auto d = util::JsonDecimal(*it);
    if (!d) {
        return MakeError(ErrorCategory::kParse,
                         std::string("'") + key + "' is not a number");
    }
    return std::optional<types::Decimal>(*d);
}

types::Result<std::optional<double>> DoubleField(const nlohmann::json& object,
                                                 const char* key) {
    auto d = DecimalField(object, key);
    if (!d) {
        return std::unexpected(d.error());
    }
    if (!*d) {
        return std::optional<double>();
    }
    return std::optional<double>(ToDouble(**d));
}

std::string StringField(const nlohmann::json& object, const char* key) {
    const auto it = object.find(key);
    return it != object.end() && it->is_string() ? it->get<std::string>()
                                                 : std::string();
}

// A member the screen does not filter on: empty when absent, null or
// malformed, so an odd value in it never fails the answer.
std::optional<types::Decimal> LenientDecimal(const nlohmann::json& object,
                                             const char* key) {
    auto d = DecimalField(object, key);
    return d ? *d : std::nullopt;
}

std::optional<std::int64_t> LenientInt(const nlohmann::json& object,
                                       const char* key) {
    const auto d = LenientDecimal(object, key);
    if (!d) {
        return std::nullopt;
    }
    try {
        return d->Rescale(0, types::Rounding::kNearest).Mantissa();
    } catch (const std::exception&) {
        return std::nullopt;
    }
}

}  // namespace

std::string_view ToSchwabId(MoversIndex index) {
    for (const auto& n : kIndexes) {
        if (n.index == index) {
            return n.id;
        }
    }
    return "EQUITY_ALL";
}

std::string_view ToSchwabId(MoversSort sort) {
    for (const auto& n : kSorts) {
        if (n.sort == sort) {
            return n.id;
        }
    }
    return "VOLUME";
}

types::Result<MoversIndex> ParseMoversIndex(std::string_view text) {
    const std::string upper = Upper(text);
    for (const auto& n : kIndexes) {
        const std::string_view bare =
            n.id.starts_with('$') ? n.id.substr(1) : n.id;
        if (upper == n.id || upper == bare) {
            return n.index;
        }
    }
    return MakeError(ErrorCategory::kInvalidArgument,
                     "unknown movers index '" + std::string(text) +
                         "' (DJI, COMPX, SPX, NYSE, NASDAQ, OTCBB, INDEX_ALL "
                         "or EQUITY_ALL)");
}

types::Result<MoversSort> ParseMoversSort(std::string_view text) {
    const std::string upper = Upper(text);
    for (const auto& n : kSorts) {
        if (upper == n.id || upper == Upper(n.short_name)) {
            return n.sort;
        }
    }
    return MakeError(ErrorCategory::kInvalidArgument,
                     "unknown movers sort '" + std::string(text) +
                         "' (volume, trades, up or down)");
}

bool IsMoversFrequency(int frequency) {
    constexpr std::array<int, 6> kAllowed{0, 1, 5, 10, 30, 60};
    return std::ranges::find(kAllowed, frequency) != kAllowed.end();
}

SchwabScreener::SchwabScreener(std::shared_ptr<SchwabApi> api, Options options)
    : mApi(std::move(api)), mOptions(std::move(options)) {
    if (mOptions.quote_batch == 0) {
        mOptions.quote_batch = 1;
    }
}

types::Result<std::string> SchwabScreener::Get(net::HttpRequest request,
                                               const std::string& what) {
    auto response = util::Retry(
        mOptions.retry, [&] { return mApi->Send(request); }, mOptions.sleeper);
    if (!response) {
        auto error = response.error();
        error.message = "schwab " + what + ": " + error.message;
        return std::unexpected(std::move(error));
    }
    return std::move(response->body);
}

types::Result<std::vector<Mover>> SchwabScreener::Movers(MoversIndex index,
                                                         MoversSort sort,
                                                         int frequency) {
    if (!IsMoversFrequency(frequency)) {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "movers frequency must be 0, 1, 5, 10, 30 or 60, not " +
                std::to_string(frequency));
    }
    const std::string id(ToSchwabId(index));
    net::HttpRequest request;
    request.url = mOptions.base_url + "/movers/" + PathSegment(id);
    request.query = {{"sort", std::string(ToSchwabId(sort))},
                     {"frequency", std::to_string(frequency)}};
    auto body = Get(std::move(request), "movers " + id);
    if (!body) {
        return std::unexpected(body.error());
    }
    auto movers = ParseMovers(*body);
    if (!movers) {
        auto error = movers.error();
        error.message = "schwab movers " + id + ": " + error.message;
        return std::unexpected(std::move(error));
    }
    return movers;
}

types::Result<std::vector<ScreenQuote>> SchwabScreener::Quotes(
    const std::vector<std::string>& symbols) {
    std::vector<ScreenQuote> out;
    for (std::size_t i = 0; i < symbols.size(); i += mOptions.quote_batch) {
        const std::size_t end =
            std::min(symbols.size(), i + mOptions.quote_batch);
        std::string list;
        for (std::size_t j = i; j < end; ++j) {
            list += (j > i ? "," : "") + symbols[j];
        }
        net::HttpRequest request;
        request.url = mOptions.base_url + "/quotes";
        request.query = {{"symbols", list},
                         {"fields", "quote,fundamental,reference"}};
        auto body = Get(std::move(request), "quotes");
        if (!body) {
            return std::unexpected(body.error());
        }
        auto quotes = ParseQuotes(*body);
        if (!quotes) {
            auto error = quotes.error();
            error.message = "schwab quotes: " + error.message;
            return std::unexpected(std::move(error));
        }
        // Schwab's object comes back keyed, so in alphabetical order: put
        // the batch back in the order asked (any symbol not asked for, as
        // Schwab spelled it differently, after them).
        std::map<std::string, std::size_t> position;
        for (std::size_t j = i; j < end; ++j) {
            position.emplace(Upper(symbols[j]), j - i);
        }
        const auto rank = [&](const ScreenQuote& q) {
            const auto it = position.find(Upper(q.symbol));
            return it != position.end() ? it->second : end - i;
        };
        std::ranges::stable_sort(*quotes, {}, rank);
        std::ranges::move(*quotes, std::back_inserter(out));
    }
    return out;
}

types::Result<std::vector<Mover>> SchwabScreener::ParseMovers(
    std::string_view body) {
    auto json = util::ParseJson(body);
    if (!json || !json->is_object()) {
        return MakeError(ErrorCategory::kParse, "not an object");
    }
    const auto list = json->find("screeners");
    if (list == json->end() || !list->is_array()) {
        return MakeError(ErrorCategory::kParse, "no 'screeners' array");
    }
    std::vector<Mover> out;
    for (const auto& entry : *list) {
        if (!entry.is_object()) {
            continue;
        }
        Mover m;
        m.symbol = StringField(entry, "symbol");
        if (m.symbol.empty()) {
            continue;
        }
        m.description = StringField(entry, "description");
        // Only the symbol is used (the quotes carry the figures), so these
        // are read leniently.
        m.last = LenientDecimal(entry, "lastPrice");
        if (!m.last) {
            m.last = LenientDecimal(entry, "last");
        }
        m.volume = LenientInt(entry, "volume");
        m.trades = LenientInt(entry, "trades");
        out.push_back(std::move(m));
    }
    return out;
}

types::Result<std::vector<ScreenQuote>> SchwabScreener::ParseQuotes(
    std::string_view body) {
    auto json = util::ParseJson(body);
    if (!json || !json->is_object()) {
        return MakeError(ErrorCategory::kParse, "not an object");
    }
    static const nlohmann::json kEmpty = nlohmann::json::object();
    std::vector<ScreenQuote> out;
    for (const auto& [key, entry] : json->items()) {
        // Unknown symbols are listed under "errors", not as entries.
        if (key == "errors" || !entry.is_object()) {
            continue;
        }
        const auto section =
            [&entry](const char* name) -> const nlohmann::json& {
            const auto it = entry.find(name);
            return it != entry.end() && it->is_object() ? *it : kEmpty;
        };
        const auto& quote = section("quote");
        const auto& fundamental = section("fundamental");
        const auto& reference = section("reference");

        ScreenQuote q;
        q.symbol = StringField(entry, "symbol");
        if (q.symbol.empty()) {
            q.symbol = key;
        }
        q.asset_type = StringField(entry, "assetMainType");
        q.asset_sub_type = StringField(entry, "assetSubType");
        q.description = StringField(reference, "description");

        struct DecimalSlot {
            std::optional<types::Decimal>* slot;
            const char* key;
        };
        // A price Schwab has none of comes as 0 (an open before the
        // session, a side of the book in a halt): left empty, so nothing
        // downstream (filters, output, a saved screen) reads it as $0.
        const auto price = [](std::optional<types::Decimal> d) {
            return d && d->Sign() > 0 ? d : std::nullopt;
        };
        // The prices behind the liquidity and move filters must be numbers
        // if present.
        const std::array<DecimalSlot, 4> decimals{{
            {&q.last, "lastPrice"},
            {&q.bid, "bidPrice"},
            {&q.ask, "askPrice"},
            {&q.previous_close, "closePrice"},
        }};
        for (const auto& [slot, field] : decimals) {
            auto d = DecimalField(quote, field);
            if (!d) {
                return MakeError(ErrorCategory::kParse,
                                 q.symbol + ": " + d.error().message);
            }
            *slot = price(*d);
        }
        auto volume = DoubleField(quote, "totalVolume");
        auto average = DoubleField(fundamental, "avg10DaysVolume");
        if (!volume || !average) {
            return MakeError(
                ErrorCategory::kParse,
                q.symbol + ": " +
                    (!volume ? volume.error() : average.error()).message);
        }
        q.volume = *volume;
        q.avg_volume_10d = *average;
        // The rest are lenient, an odd value left empty: shown, kept, or
        // read only by the gap and 52-week-high filters, which then drop the
        // stock for want of it.
        q.open = price(LenientDecimal(quote, "openPrice"));
        q.high = price(LenientDecimal(quote, "highPrice"));
        q.low = price(LenientDecimal(quote, "lowPrice"));
        q.high_52w = price(LenientDecimal(quote, "52WeekHigh"));
        q.low_52w = price(LenientDecimal(quote, "52WeekLow"));
        if (const auto ms = LenientInt(quote, "quoteTime"); ms && *ms > 0) {
            q.quote_time = types::FromEpochMillis(*ms);
        }
        out.push_back(std::move(q));
    }
    return out;
}

types::Result<ScreenDirection> ParseScreenDirection(std::string_view text) {
    const std::string name = Upper(text);
    if (name == "EITHER") {
        return ScreenDirection::kEither;
    }
    if (name == "UP") {
        return ScreenDirection::kUp;
    }
    if (name == "DOWN") {
        return ScreenDirection::kDown;
    }
    return MakeError(
        ErrorCategory::kInvalidArgument,
        "unknown direction '" + std::string(text) + "' (either, up or down)");
}

namespace {

struct OrderName {
    ScreenOrder order;
    std::string_view name;
};
constexpr std::array<OrderName, 7> kOrderNames{{
    {ScreenOrder::kChange, "change"},
    {ScreenOrder::kRelativeVolume, "rel-volume"},
    {ScreenOrder::kPace, "pace"},
    {ScreenOrder::kVolume, "volume"},
    {ScreenOrder::kDollarVolume, "dollar-volume"},
    {ScreenOrder::kGap, "gap"},
    {ScreenOrder::kSpread, "spread"},
}};

// A positive price, or empty: Schwab sends 0 for one it has none of.
std::optional<double> Positive(const std::optional<types::Decimal>& d) {
    if (!d || d->Sign() <= 0) {
        return std::nullopt;
    }
    return ToDouble(*d);
}

// What `order` ranks a kept row by, larger first (the spread negated, so
// narrower is larger); empty without the figure.
std::optional<double> OrderKey(const ScreenRow& row, ScreenOrder order) {
    const auto magnitude = [](const std::optional<double>& v) {
        return v ? std::optional<double>(std::abs(*v)) : std::nullopt;
    };
    switch (order) {
        case ScreenOrder::kChange:
            return magnitude(row.change_pct);
        case ScreenOrder::kRelativeVolume:
            return row.relative_volume;
        case ScreenOrder::kPace:
            return row.pace;
        case ScreenOrder::kVolume:
            return row.quote.volume;
        case ScreenOrder::kDollarVolume:
            return row.dollar_volume;
        case ScreenOrder::kGap:
            return magnitude(row.gap_pct);
        case ScreenOrder::kSpread:
            return row.spread_bps ? std::optional<double>(-*row.spread_bps)
                                  : std::nullopt;
    }
    return std::nullopt;
}

}  // namespace

types::Result<ScreenOrder> ParseScreenOrder(std::string_view text) {
    std::string name(text);
    for (char& c : name) {
        c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    for (const auto& [order, known] : kOrderNames) {
        if (name == known) {
            return order;
        }
    }
    return MakeError(ErrorCategory::kInvalidArgument,
                     "unknown order '" + std::string(text) +
                         "' (change, rel-volume, pace, volume, dollar-volume, "
                         "gap or spread)");
}

std::string_view ToString(ScreenOrder order) {
    for (const auto& [known, name] : kOrderNames) {
        if (known == order) {
            return name;
        }
    }
    return "change";
}

std::optional<double> SessionElapsed(const types::TradingCalendar& calendar,
                                     types::Timestamp now) {
    const auto day = calendar.On(calendar.DateAt(now));
    if (!day || now >= day->close) {
        return 1.0;
    }
    if (now < day->open) {
        return std::nullopt;
    }
    const auto gone = std::chrono::duration<double>(now - day->open).count();
    const auto whole =
        std::chrono::duration<double>(day->close - day->open).count();
    return whole > 0 ? gone / whole : 1.0;
}

ScreenRow MeasureQuote(const ScreenQuote& q,
                       std::optional<double> session_elapsed) {
    ScreenRow row;
    row.quote = q;
    const auto last = Positive(q.last);
    const auto previous_close = Positive(q.previous_close);
    const auto open = Positive(q.open);
    const auto high_52w = Positive(q.high_52w);
    if (last && previous_close) {
        row.change_pct = (*last / *previous_close - 1.0) * 100.0;
    }
    if (open && previous_close) {
        row.gap_pct = (*open / *previous_close - 1.0) * 100.0;
    }
    if (last && high_52w) {
        // Negative when the last is above it (a new high Schwab's figure has
        // not caught up with).
        row.below_high_pct = (1.0 - *last / *high_52w) * 100.0;
    }
    if (q.bid && q.ask && q.bid->Sign() > 0 && *q.ask >= *q.bid) {
        const double bid = ToDouble(*q.bid);
        const double ask = ToDouble(*q.ask);
        row.spread_bps = (ask - bid) / ((ask + bid) / 2.0) * 1e4;
    }
    if (q.volume && q.avg_volume_10d && *q.avg_volume_10d > 0) {
        row.relative_volume = *q.volume / *q.avg_volume_10d;
        if (session_elapsed && *session_elapsed > 0) {
            row.pace = *row.relative_volume / *session_elapsed;
        }
    }
    if (last && q.avg_volume_10d) {
        row.dollar_volume = *q.avg_volume_10d * *last;
    }
    return row;
}

ScreenResult ApplyScreen(const std::vector<ScreenQuote>& quotes,
                         const ScreenFilters& filters,
                         std::optional<double> session_elapsed) {
    ScreenResult result;
    for (const auto& q : quotes) {
        ScreenRow row = MeasureQuote(q, session_elapsed);
        // Below `limit`, or missing: the filter fails.
        const auto under = [](const std::optional<double>& v, double limit) {
            return limit > 0 && (!v || *v < limit);
        };
        const auto magnitude = [](const std::optional<double>& v) {
            return v ? std::optional<double>(std::abs(*v)) : std::nullopt;
        };

        // Why there is no change: a missing (or zero) last, or previous
        // close.
        const bool has_last = q.last && q.last->Sign() > 0;
        const char* const no_change =
            has_last ? "no previous close" : "no price";
        std::string reason;
        if (filters.equities_only && q.asset_type != "EQUITY") {
            reason = q.asset_type.empty()
                         ? "not a stock or ETF (no type)"
                         : "not a stock or ETF (" + q.asset_type + ")";
        } else if (filters.min_price.Sign() > 0 &&
                   (!has_last || *q.last < filters.min_price)) {
            reason = has_last ? "price under " +
                                    filters.min_price.Normalized().ToString() +
                                    " (" + q.last->Normalized().ToString() + ")"
                              : "no price";
        } else if (under(q.avg_volume_10d, filters.min_avg_volume)) {
            reason = q.avg_volume_10d
                         ? "10-day average volume too low (" +
                               std::to_string(std::llround(*q.avg_volume_10d)) +
                               ")"
                         : "no 10-day average volume";
        } else if (under(row.dollar_volume, filters.min_dollar_volume)) {
            reason = row.dollar_volume ? "average dollar volume too low"
                                       : "no average dollar volume";
        } else if (filters.max_spread_bps > 0 &&
                   (!row.spread_bps ||
                    *row.spread_bps > filters.max_spread_bps)) {
            // Schwab sends 0 for a side it has none of (a halt, after
            // hours): that is a missing side, not a crossed quote.
            const bool both_sides =
                q.bid && q.ask && q.bid->Sign() > 0 && q.ask->Sign() > 0;
            reason = row.spread_bps                  ? "spread too wide"
                     : both_sides && *q.ask < *q.bid ? "crossed quote"
                                                     : "no bid and ask";
        } else if (under(row.relative_volume, filters.min_relative_volume)) {
            reason = row.relative_volume ? "relative volume too low"
                                         : "no relative volume";
        } else if (under(row.pace, filters.min_pace)) {
            reason = row.pace           ? "pace too low"
                     : !session_elapsed ? "no pace before the open"
                                        : "no pace";
        } else if (under(magnitude(row.change_pct),
                         filters.min_abs_change_pct)) {
            reason = row.change_pct ? "move too small" : no_change;
        } else if (filters.direction != ScreenDirection::kEither &&
                   (!row.change_pct ||
                    (filters.direction == ScreenDirection::kUp
                         ? *row.change_pct <= 0
                         : *row.change_pct >= 0))) {
            reason = !row.change_pct                             ? no_change
                     : filters.direction == ScreenDirection::kUp ? "not up"
                                                                 : "not down";
        } else if (under(magnitude(row.gap_pct), filters.min_abs_gap_pct)) {
            reason = row.gap_pct                    ? "gap too small"
                     : q.open && q.open->Sign() > 0 ? "no previous close"
                                                    : "no open";
        } else if (filters.max_below_high_pct > 0 &&
                   (!row.below_high_pct ||
                    *row.below_high_pct > filters.max_below_high_pct)) {
            reason = row.below_high_pct ? "too far under the 52-week high"
                     : has_last         ? "no 52-week high"
                                        : "no price";
        }
        if (!reason.empty()) {
            result.dropped.emplace_back(q.symbol, std::move(reason));
            continue;
        }
        result.kept.push_back(std::move(row));
    }
    std::ranges::stable_sort(
        result.kept, [&filters](const ScreenRow& a, const ScreenRow& b) {
            const auto ka = OrderKey(a, filters.order);
            const auto kb = OrderKey(b, filters.order);
            if (ka.has_value() != kb.has_value()) {
                return ka.has_value();
            }
            if (ka && *ka != *kb) {
                return *ka > *kb;
            }
            return a.quote.symbol < b.quote.symbol;
        });
    return result;
}

}  // namespace kestrel::data
