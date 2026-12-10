#include "kestrel/backtest/backtest.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <array>
#include <map>
#include <set>
#include <utility>
#include <vector>

#include "kestrel/strategy/runner.hpp"
#include "kestrel/types/market_hours.hpp"

namespace kestrel::backtest {

using types::Decimal;
using types::ErrorCategory;
using types::MakeError;

namespace {

// One thing to replay: a closed bar, or (when `is_quote`) a stored quote. It
// points at the symbol and quote rather than holding them, since a timeline of
// tens of thousands of these is sorted and every move would copy their
// strings.
struct Replayed {
    types::Timestamp time;  // when the bar closed / the quote arrived
    bool is_quote = false;
    // A bar of BacktestOptions::fill_timeframe: for the venue only.
    bool fill_only = false;
    std::size_t symbol_index = 0;
    const types::Symbol* symbol = nullptr;
    types::Timeframe timeframe{};
    types::Bar bar;
    const types::Quote* quote = nullptr;  // in the ReplayDataSource
};

struct SymbolReplaySpec {
    types::Symbol symbol;
    types::Symbol norm_symbol;
    std::vector<types::Timeframe> bar_timeframes;
    bool uses_quotes = false;
    bool has_fill_bars = false;
    std::size_t slot_index = 0;  // the owning [[strategies]] slot; 0 alone
};

bool HasAnyRiskLimit(const trading::RiskLimits& r) {
    return r.max_order_notional || r.max_position_notional ||
           r.max_total_notional || r.max_symbol_share || r.max_open_orders ||
           r.max_orders_per_minute || r.max_daily_loss ||
           r.max_orders_per_day || r.max_consecutive_losses || r.max_drawdown ||
           r.max_drawdown_close || r.max_loss_per_position ||
           !r.allowed_symbols.empty() || r.max_price_age || r.max_quote_age;
}

// Whether `bars` (oldest first) reaches from `first` to the end of the window
// [first, to), give or take a bar at each end. On a market that closes, the
// ends are those of the window's first and last sessions, so intraday bars
// of a window that starts or ends while it is closed can cover it.
bool Covers(const std::vector<types::Bar>& bars, types::Timestamp first,
            types::Timestamp to, std::chrono::seconds length,
            const types::MarketHours* hours) {
    if (bars.empty()) {
        return false;
    }
    if (hours && !hours->IsAlwaysOpen()) {
        auto session = hours->CurrentOrNext(first);
        if (session && session->start < to) {
            first = std::max(first, session->start);
            types::Timestamp last_end = first;
            while (session && session->start < to) {
                last_end = std::min(session->end, to);
                session = hours->CurrentOrNext(session->end);
            }
            to = last_end;
        }
    }
    // Only the ends: a gap inside is the venue's (an outage leaves no bars),
    // and fetching again would find the same gap.
    return bars.front().open_time <= first + length &&
           bars.back().open_time >= to - length * 2;
}

// Where to start loading so that `warmup` bars of `length` close before
// `from`. On a market that closes, they are counted in its sessions (a stock
// market has about 252 daily bars a year, not 365), back to the first one
// needed: a daily bar from its day's start (UTC), as it is stamped at
// midnight. Elsewhere, for bars longer than a day, or with sessions not
// found within a reasonable span, `warmup` + 1 lengths back (a bar more, as
// the newest slot may have none yet).
types::Timestamp WarmupStart(types::Timestamp from, std::chrono::seconds length,
                             std::size_t warmup,
                             const types::MarketHours* hours) {
    const auto calendar = from - length * static_cast<std::int64_t>(warmup + 1);
    constexpr auto kDay = std::chrono::days(1);
    if (!hours || hours->IsAlwaysOpen() || length > kDay || warmup == 0) {
        return calendar;
    }
    // A day at a time, newest first, over the sessions that open in it. A
    // stock market needs about 1.45 days a daily bar.
    std::size_t counted = 0;
    auto t = from;
    const auto max_days = static_cast<std::int64_t>(warmup) * 2 + 30;
    std::vector<types::MarketHours::Session> sessions;
    for (std::int64_t d = 0; d < max_days; ++d) {
        const auto start = t - kDay;
        sessions.clear();
        for (auto s = hours->CurrentOrNext(start); s && s->start < t;
             s = hours->CurrentOrNext(s->end)) {
            if (s->start >= start) {  // one that opened earlier counts there
                sessions.push_back(*s);
            }
        }
        for (auto it = sessions.rbegin(); it != sessions.rend(); ++it) {
            // Its bars a run can see at `from`: one is seen once its whole
            // length has passed (ReplayDataSource), so a daily bar, stamped
            // at its day's midnight (UTC), at the next midnight, not at the
            // close, and a session's short last bar a full length after it
            // opens.
            const auto day = std::chrono::floor<std::chrono::days>(it->start);
            std::size_t n = 0;
            if (length >= kDay) {
                n = day + kDay <= from ? 1 : 0;
            } else if (from > it->start) {
                const auto open = std::chrono::ceil<std::chrono::seconds>(
                    it->end - it->start);
                const auto bars = (open + length - std::chrono::seconds(1)) /
                                  length;  // the last may be short
                const auto passed =
                    std::chrono::floor<std::chrono::seconds>(from - it->start) /
                    length;
                n = static_cast<std::size_t>(std::min(bars, passed));
            }
            if (counted + n >= warmup) {
                if (length >= kDay) {
                    return day;
                }
                // From the start of the bar's slot on the epoch's grid too,
                // in case the bars are stamped on whole hours (as
                // Databento's are) rather than at the session's open.
                const auto older =
                    static_cast<std::int64_t>(counted + n - warmup);
                const auto slot = it->start + length * older;
                return slot - slot.time_since_epoch() % length;
            }
            counted += n;
        }
        t = start;
    }
    return calendar;
}

}  // namespace

FlagCounts ApplyFlags(std::vector<types::Bar>& bars,
                      std::span<const db::BarFlag> flags) {
    FlagCounts counts;
    std::size_t out = 0;
    for (std::size_t i = 0; i < bars.size(); ++i) {
        types::Bar& bar = bars[i];
        bool bad = false;
        bool wick = false;
        for (const db::BarFlag& flag : flags) {
            if (flag.start <= bar.open_time && bar.open_time < flag.end) {
                bad = bad || flag.kind == db::BarFlag::Kind::kBad;
                wick = wick || flag.kind == db::BarFlag::Kind::kWick;
            }
        }
        if (bad) {
            ++counts.dropped;
            continue;
        }
        if (wick) {
            bar.high = std::max(bar.open, bar.close);
            bar.low = std::min(bar.open, bar.close);
            ++counts.clamped;
        }
        if (out != i) {
            bars[out] = std::move(bar);
        }
        ++out;
    }
    bars.resize(out);
    return counts;
}

types::Result<std::shared_ptr<ReplayDataSource>> LoadReplayData(
    data::DataSource& source, const strategy::Requirements& needs,
    types::Timestamp from, types::Timestamp to, StoredData stored) {
    return LoadReplayData(source, std::span(&needs, 1), from, to, stored);
}

types::Result<std::shared_ptr<ReplayDataSource>> LoadReplayData(
    data::DataSource& source,
    std::span<const strategy::Requirements> slot_needs, types::Timestamp from,
    types::Timestamp to, StoredData stored,
    std::optional<types::Timeframe> fill_timeframe) {
    if (to <= from) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "the end of a backtest must be after its start");
    }
    if (fill_timeframe && !types::FixedDuration(*fill_timeframe)) {
        return MakeError(ErrorCategory::kUnsupported,
                         "backtests cannot replay calendar timeframe " +
                             std::string(types::ToString(*fill_timeframe)));
    }
    for (const strategy::Requirements& needs : slot_needs) {
        for (const types::Timeframe timeframe : needs.bar_timeframes) {
            if (!types::FixedDuration(timeframe)) {
                return MakeError(ErrorCategory::kUnsupported,
                                 "backtests cannot replay calendar timeframe " +
                                     std::string(types::ToString(timeframe)));
            }
        }
    }
    if (stored.bars_only && !stored.bars) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "bars only from the database need a database");
    }

    struct SymbolPlan {
        types::Symbol symbol;
        types::Symbol norm_symbol;
        std::vector<std::pair<types::Timeframe, std::size_t>> timeframes;
        bool quotes = false;
    };
    std::vector<SymbolPlan> plans;
    const auto find_or_add_plan = [&](const types::Symbol& sym) -> SymbolPlan& {
        const types::Symbol norm = types::NormalizeSymbol(sym).value_or(sym);
        for (SymbolPlan& p : plans) {
            if (p.norm_symbol == norm) {
                return p;
            }
        }
        plans.push_back(SymbolPlan{sym, norm, {}, false});
        return plans.back();
    };
    const auto add_plan_tf = [](SymbolPlan& plan, types::Timeframe tf,
                                std::size_t warmup) {
        for (auto& [existing_tf, existing_warmup] : plan.timeframes) {
            if (existing_tf == tf) {
                existing_warmup = std::max(existing_warmup, warmup);
                return;
            }
        }
        plan.timeframes.emplace_back(tf, warmup);
    };
    for (const strategy::Requirements& needs : slot_needs) {
        for (const types::Symbol& symbol : needs.symbols) {
            SymbolPlan& plan = find_or_add_plan(symbol);
            plan.quotes = plan.quotes || needs.quotes;
            for (const types::Timeframe tf : needs.bar_timeframes) {
                add_plan_tf(plan, tf, needs.warmup_bars);
            }
            if (fill_timeframe && !needs.quotes) {
                add_plan_tf(plan, *fill_timeframe, 0);
            }
        }
    }

    auto replay = std::make_shared<ReplayDataSource>();
    replay->SetHours(source.Hours());
    // Logs a series' flags in the window, drops its bad bars and cuts its bad
    // wicks to the body, unless told to keep them. When filtering is active,
    // a flag table that cannot be read is an error rather than a silent
    // unfiltered replay; with keep_flagged_bars it only warns.
    const auto apply_flags =
        [&](const types::Symbol& symbol, types::Timeframe timeframe,
            types::Timestamp first,
            std::vector<types::Bar>& bars) -> types::Result<void> {
        if (!stored.bars) {
            return {};
        }
        const std::string name(types::ToString(timeframe));
        auto flags = stored.bars->LoadFlags(std::string(source.Name()), symbol,
                                            timeframe, first, to);
        if (!flags) {
            if (!stored.keep_flagged_bars) {
                return std::unexpected(flags.error());
            }
            spdlog::warn("{} {}: bar flags could not be read ({}); every bar "
                         "is replayed",
                         symbol, name, flags.error().ToString());
            return {};
        }
        for (const db::BarFlag& flag : *flags) {
            if (flag.kind == db::BarFlag::Kind::kMissing) {
                spdlog::info("{} {}: no bars from {} to {}, a known gap: {}",
                             symbol, name, types::FormatIso8601(flag.start),
                             types::FormatIso8601(flag.end), flag.reason);
            } else if (flag.kind == db::BarFlag::Kind::kWick) {
                spdlog::warn(
                    "{} {}: bars from {} to {} flagged wick: {}; {}", symbol,
                    name, types::FormatIso8601(flag.start),
                    types::FormatIso8601(flag.end), flag.reason,
                    stored.keep_flagged_bars ? "kept"
                                             : "wicks cut to the body");
            } else {
                spdlog::warn("{} {}: bars from {} to {} flagged bad: {}; {}",
                             symbol, name, types::FormatIso8601(flag.start),
                             types::FormatIso8601(flag.end), flag.reason,
                             stored.keep_flagged_bars ? "kept" : "left out");
            }
        }
        if (!stored.keep_flagged_bars) {
            const auto [dropped, clamped] = ApplyFlags(bars, *flags);
            if (dropped || clamped) {
                spdlog::info("{} {}: {} left out, {} wick{} cut to the body",
                             symbol, name, dropped, clamped,
                             clamped == 1 ? "" : "s");
            }
        }
        return {};
    };

    for (const SymbolPlan& plan : plans) {
        const types::Symbol& symbol = plan.symbol;
        auto info = source.GetSymbolInfo(symbol);
        // A pair the venue says it does not know, in its own answer (a
        // delisted one, not a 404 or an odd response), is replayed from the
        // database with FallbackSymbolInfo, but only if the database has bars
        // for it, at any time (a window before its listing has none): else
        // it is a mistyped symbol, and the venue's error.
        const bool unknown =
            !info && stored.bars_only &&
            info.error().category == ErrorCategory::kNotFound &&
            info.error().provider_code.has_value();
        if (!info && !unknown) {
            return std::unexpected(info.error());
        }
        bool stored_any = false;  // under bars_only, in the window
        for (const auto& [timeframe, warmup] : plan.timeframes) {
            const auto length = types::FixedDuration(timeframe);
            const auto first =
                WarmupStart(from, *length, warmup, replay->Hours().get());
            const std::string name(types::ToString(timeframe));
            if (stored.bars_only) {
                auto saved = stored.bars->Load(std::string(source.Name()),
                                               symbol, timeframe, first, to);
                if (!saved) {
                    return std::unexpected(saved.error());
                }
                if (saved->empty()) {
                    spdlog::warn("{} {}: no bars in the database for the range",
                                 symbol, name);
                } else {
                    stored_any = true;
                    spdlog::info(
                        "{} {}: {} bars loaded from the database, {} to {}",
                        symbol, name, saved->size(),
                        types::FormatIso8601(saved->front().open_time),
                        types::FormatIso8601(saved->back().open_time));
                }
                if (auto ok = apply_flags(symbol, timeframe, first, *saved);
                    !ok) {
                    return std::unexpected(ok.error());
                }
                replay->AddBars(symbol, timeframe, std::move(*saved));
                continue;
            }
            if (stored.bars) {
                auto saved = stored.bars->Load(std::string(source.Name()),
                                               symbol, timeframe, first, to);
                if (!saved) {
                    spdlog::warn("{} {}: database read failed ({}); using {}",
                                 symbol, name, saved.error().ToString(),
                                 source.Name());
                } else if (Covers(*saved, first, to, *length,
                                  replay->Hours().get())) {
                    spdlog::info("{} {}: {} bars loaded from the database",
                                 symbol, name, saved->size());
                    if (auto ok =
                            apply_flags(symbol, timeframe, first, *saved);
                        !ok) {
                        return std::unexpected(ok.error());
                    }
                    replay->AddBars(symbol, timeframe, std::move(*saved));
                    continue;
                } else {
                    spdlog::info(
                        "{} {}: database has {} bars, not enough for the "
                        "range; using {}",
                        symbol, name, saved->size(), source.Name());
                }
            }
            auto bars = source.GetBars(symbol, timeframe, first, to);
            if (!bars) {
                return std::unexpected(bars.error());
            }
            spdlog::info("{} {}: {} bars loaded from {}", symbol, name,
                         bars->size(), source.Name());
            if (stored.bars && !bars->empty()) {
                // Saving is idempotent, so overlap with what is stored is fine.
                if (auto saved = stored.bars->Save(std::string(source.Name()),
                                                   symbol, timeframe, *bars);
                    !saved) {
                    spdlog::warn(
                        "{} {}: could not save bars to the database: {}",
                        symbol, name, saved.error().ToString());
                }
            }
            if (auto ok = apply_flags(symbol, timeframe, first, *bars); !ok) {
                return std::unexpected(ok.error());
            }
            replay->AddBars(symbol, timeframe, std::move(*bars));
        }
        if (unknown) {
            bool stored_ever = stored_any;
            for (std::size_t i = 0;
                 !stored_ever && i < plan.timeframes.size(); ++i) {
                auto any = stored.bars->Any(std::string(source.Name()), symbol,
                                            plan.timeframes[i].first);
                if (!any) {
                    return std::unexpected(any.error());
                }
                stored_ever = *any;
            }
            if (!stored_ever) {
                return std::unexpected(info.error());
            }
            spdlog::warn(
                "{}: {} does not know it ({}); replayed from the database "
                "with 1e-8 lots and ticks, no minimum",
                symbol, source.Name(), info.error().ToString());
            info = FallbackSymbolInfo(symbol);
        }
        replay->SetSymbolInfo(*info);
        if (plan.quotes && stored.quotes_from_trades) {
            if (!stored.trades) {
                return MakeError(ErrorCategory::kNotFound,
                                 "quotes from trades need the database's "
                                 "market_trades");
            }
            auto trades = stored.trades->Load(std::string(source.Name()),
                                              symbol, from, to);
            if (!trades) {
                return std::unexpected(trades.error());
            }
            if (trades->empty()) {
                return MakeError(ErrorCategory::kNotFound,
                                 "no stored trades for " + symbol + " from " +
                                     std::string(source.Name()) +
                                     " in the range; fetch them with "
                                     "`trades --store`");
            }
            auto quotes = QuotesFromTrades(symbol, std::string(source.Name()),
                                           *trades, info->tick_size);
            spdlog::info("{}: {} quotes built from {} stored trades", symbol,
                         quotes.size(), trades->size());
            replay->AddQuotes(symbol, std::move(quotes));
        } else if (plan.quotes) {
            if (!stored.quotes) {
                return MakeError(ErrorCategory::kNotFound,
                                 "the strategy needs quotes, which are only "
                                 "available from the database");
            }
            auto quotes = stored.quotes->Load(std::string(source.Name()),
                                              symbol, from, to);
            if (!quotes) {
                return std::unexpected(quotes.error());
            }
            if (quotes->empty()) {
                return MakeError(ErrorCategory::kNotFound,
                                 "no stored quotes for " + symbol + " from " +
                                     std::string(source.Name()) +
                                     " in the range");
            }
            spdlog::info("{}: {} quotes loaded from the database", symbol,
                         quotes->size());
            replay->AddQuotes(symbol, std::move(*quotes));
        }
    }
    return replay;
}

types::SymbolInfo FallbackSymbolInfo(const types::Symbol& symbol) {
    const Decimal tiny(1, 8);  // 1e-8
    return {symbol, tiny, tiny, Decimal(), Decimal()};
}

std::vector<types::Quote> QuotesFromTrades(
    const types::Symbol& symbol, const std::string& venue,
    std::span<const types::MarketTrade> trades, const types::Decimal& tick) {
    std::vector<types::Quote> quotes;
    quotes.reserve(trades.size());
    std::optional<Decimal> bid;
    std::optional<Decimal> ask;
    for (const types::MarketTrade& trade : trades) {
        if (trade.taker_side == types::Side::kSell) {
            bid = trade.price;  // the seller hit the bid
            if (ask && *ask <= *bid) {
                ask = *bid + tick;
            }
        } else {
            ask = trade.price;  // the buyer took the ask
            if (bid && *bid >= *ask) {
                bid = *ask - tick;
            }
        }
        types::Quote q;
        q.symbol = symbol;
        q.venue = venue;
        q.seq = static_cast<std::int64_t>(quotes.size()) + 1;
        q.exchange_time = trade.time;
        q.received_time = trade.time;
        q.bid = bid;
        q.ask = ask;
        q.last = trade.price;
        q.last_size = trade.quantity;
        q.last_taker_side = trade.taker_side;
        quotes.push_back(std::move(q));
    }
    return quotes;
}

types::Result<void> CheckFillTimeframe(
    const strategy::Requirements& needs,
    std::optional<types::Timeframe> fill_timeframe) {
    if (!fill_timeframe) {
        return {};
    }
    const auto length = types::FixedDuration(*fill_timeframe);
    if (!length) {
        return MakeError(ErrorCategory::kUnsupported,
                         "backtests cannot replay calendar timeframe " +
                             std::string(types::ToString(*fill_timeframe)));
    }
    if (needs.quotes) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "a strategy that takes quotes fills on them, "
                         "not on bars of a fill timeframe");
    }
    for (types::Timeframe timeframe : needs.bar_timeframes) {
        const auto own = types::FixedDuration(timeframe);
        if (own && *own < *length) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "the fill timeframe " +
                                 std::string(types::ToString(*fill_timeframe)) +
                                 " is coarser than the strategy's " +
                                 std::string(types::ToString(timeframe)));
        }
    }
    return {};
}

types::Result<void> CheckFillOptions(
    const strategy::Requirements& needs,
    std::optional<types::Timeframe> fill_timeframe,
    std::chrono::milliseconds fill_delay, bool fill_at_close,
    const types::MarketHours* hours) {
    if (auto checked = CheckFillTimeframe(needs, fill_timeframe); !checked) {
        return checked;
    }
    if (fill_delay.count() < 0) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "a fill delay cannot be negative");
    }
    if (fill_delay.count() == 0) {
        return {};
    }
    if (!fill_timeframe) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "a fill delay needs a fill timeframe");
    }
    if (fill_at_close) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "a fill delay and filling at the close "
                         "contradict each other");
    }
    const auto length = *types::FixedDuration(*fill_timeframe);
    if (fill_delay % length != std::chrono::milliseconds::zero()) {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "a fill delay must be a whole number of " +
                std::string(types::ToString(*fill_timeframe)) + " bars");
    }
    for (types::Timeframe timeframe : needs.bar_timeframes) {
        const auto own = types::FixedDuration(timeframe);
        if (!own) {
            return MakeError(ErrorCategory::kUnsupported,
                             "backtests cannot replay calendar timeframe " +
                                 std::string(types::ToString(timeframe)));
        }
        if (fill_delay >= *own) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "a fill delay must be shorter than the strategy's " +
                    std::string(types::ToString(timeframe)) + " bars");
        }
    }
    if (hours && !hours->IsAlwaysOpen() && !needs.bar_timeframes.empty() &&
        std::ranges::all_of(needs.bar_timeframes, [](types::Timeframe tf) {
            const auto own = types::FixedDuration(tf);
            return own && *own >= std::chrono::hours(24);
        })) {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "a fill delay has no effect when the strategy's bars are daily "
            "or longer on a market that closes (orders are placed at the "
            "next open)");
    }
    return {};
}

namespace {

struct Timeline {
    std::vector<Replayed> events;
    std::size_t bar_count = 0;
    std::size_t fill_bar_count = 0;
};

// Every bar and quote to replay in [options.start, options.end), ordered by
// when it closes / arrived; ties put quotes first, then fill-timeframe bars
// (so the venue has walked up to a strategy bar's close before the strategy
// sees it), then the strategy's bars, finer timeframes first (the finest is
// the one walked, so a coarser bar is seen once the venue has walked up to its
// close), each timeframe's in the order of `specs`. Each item's `symbol`
// points into `specs` and `quote` into `data`.
types::Result<Timeline> BuildTimeline(
    const ReplayDataSource& data,
    std::span<const SymbolReplaySpec> specs,
    const BacktestOptions& options) {
    Timeline out;
    std::vector<types::Timeframe> timeframes;
    for (const SymbolReplaySpec& spec : specs) {
        for (types::Timeframe tf : spec.bar_timeframes) {
            if (std::ranges::find(timeframes, tf) == timeframes.end()) {
                timeframes.push_back(tf);
            }
        }
    }
    for (types::Timeframe timeframe : timeframes) {
        const auto step = types::FixedDuration(timeframe);
        if (!step) {
            return MakeError(ErrorCategory::kUnsupported,
                             "backtests cannot replay calendar timeframe " +
                                 std::string(types::ToString(timeframe)));
        }
        for (std::size_t idx = 0; idx < specs.size(); ++idx) {
            const SymbolReplaySpec& spec = specs[idx];
            if (std::ranges::find(spec.bar_timeframes, timeframe) ==
                spec.bar_timeframes.end()) {
                continue;
            }
            for (const types::Bar& bar : data.Series(spec.symbol, timeframe)) {
                if (bar.open_time >= options.start &&
                    bar.open_time < options.end) {
                    Replayed item;
                    item.time = bar.open_time + *step;
                    item.symbol_index = idx;
                    item.symbol = &spec.symbol;
                    item.timeframe = timeframe;
                    item.bar = bar;
                    out.events.push_back(item);
                }
            }
        }
    }
    out.bar_count = out.events.size();

    if (options.fill_timeframe) {
        const auto step = *types::FixedDuration(*options.fill_timeframe);
        for (std::size_t idx = 0; idx < specs.size(); ++idx) {
            const SymbolReplaySpec& spec = specs[idx];
            if (!spec.has_fill_bars) {
                continue;
            }
            for (const types::Bar& bar :
                 data.Series(spec.symbol, *options.fill_timeframe)) {
                if (bar.open_time >= options.start &&
                    bar.open_time < options.end) {
                    Replayed item;
                    item.time = bar.open_time + step;
                    item.fill_only = true;
                    item.symbol_index = idx;
                    item.symbol = &spec.symbol;
                    item.timeframe = *options.fill_timeframe;
                    item.bar = bar;
                    out.events.push_back(item);
                }
            }
        }
    }
    out.fill_bar_count = out.events.size() - out.bar_count;

    for (std::size_t idx = 0; idx < specs.size(); ++idx) {
        const SymbolReplaySpec& spec = specs[idx];
        if (!spec.uses_quotes) {
            continue;
        }
        for (const types::Quote& quote : data.QuotesFor(spec.symbol)) {
            if (quote.received_time >= options.start &&
                quote.received_time < options.end) {
                Replayed item;
                item.time = quote.received_time;
                item.is_quote = true;
                item.symbol_index = idx;
                item.symbol = &spec.symbol;
                item.quote = &quote;
                out.events.push_back(item);
            }
        }
    }

    std::stable_sort(out.events.begin(), out.events.end(),
                     [&specs](const Replayed& a, const Replayed& b) {
                         const auto rank = [](const Replayed& r) {
                             return r.is_quote ? 0 : r.fill_only ? 1 : 2;
                         };
                         if (a.time != b.time) {
                             return a.time < b.time;
                         }
                         const int ra = rank(a);
                         const int rb = rank(b);
                         if (ra != rb) {
                             return ra < rb;
                         }
                         if (ra == 1) {
                             return a.symbol_index < b.symbol_index;
                         }
                         if (ra == 2) {
                             // Strategy bars closing together: slot by slot
                             // in declaration order (the venue has walked
                             // every symbol up to now already), then within
                             // a slot the finer timeframe first, as it is the
                             // one walked.
                             const std::size_t sa =
                                 specs[a.symbol_index].slot_index;
                             const std::size_t sb =
                                 specs[b.symbol_index].slot_index;
                             if (sa != sb) {
                                 return sa < sb;
                             }
                             const auto da = *types::FixedDuration(a.timeframe);
                             const auto db = *types::FixedDuration(b.timeframe);
                             if (da != db) {
                                 return da < db;
                             }
                             return a.symbol_index < b.symbol_index;
                         }
                         return false;
                     });
    return out;
}

strategy::RunnerOptions MakeRunnerOptions(const BacktestOptions& options,
                                          bool any_slot_risk) {
    strategy::RunnerOptions runner_options;
    runner_options.fail_on_hook_exception = true;
    runner_options.default_quote_asset = options.paper.default_quote_asset;
    runner_options.risk = options.risk;
    if (!runner_options.risk && any_slot_risk) {
        runner_options.risk = trading::RiskLimits{};
    }
    if (runner_options.risk) {
        runner_options.risk->shorts = options.paper.allow_short;
        runner_options.risk->default_quote_asset =
            options.paper.default_quote_asset;
    }
    // Backtests have no live streams to go stale or fall behind.
    runner_options.stale_quote_warning = std::chrono::milliseconds::zero();
    runner_options.quote_stream_down = std::chrono::milliseconds::zero();
    runner_options.late_bar_error = std::chrono::milliseconds::zero();
    runner_options.clock_skew_warning = std::chrono::milliseconds::zero();
    runner_options.max_queued_bars = 0;  // each bar is drained as it is emitted
    return runner_options;
}

types::Result<BacktestResult> RunReplayCore(
    const std::shared_ptr<ReplayDataSource>& data,
    const std::shared_ptr<trading::PaperTradingVenue>& venue,
    strategy::Runner& runner, types::Timestamp& now,
    std::span<const SymbolReplaySpec> specs, const Timeline& built_timeline,
    const BacktestOptions& options,
    std::vector<SlotSummaryBuilder>& slot_summaries,
    std::map<types::Symbol, std::string> symbol_labels) {
    const auto& [timeline, bar_count, fill_bar_count] = built_timeline;

    if (auto begun = runner.Begin(); !begun) {
        return std::unexpected(begun.error());
    }

    std::vector<types::Symbol> all_symbols;
    all_symbols.reserve(specs.size());
    for (const SymbolReplaySpec& spec : specs) {
        all_symbols.push_back(spec.symbol);
    }
    auto summary = SummaryBuilder::Create(
        all_symbols, options.paper.default_quote_asset,
        options.paper.initial_balances, options.start, options.equity_interval);
    const bool any_summary = summary.has_value() || !slot_summaries.empty();

    std::unique_ptr<data::Subscription> summary_fills;
    if (any_summary) {
        if (auto sub = venue->StreamExecutions(
                [&summary, &slot_summaries](
                    const trading::ExecutionUpdate& update) {
                    if (update.fill) {
                        if (summary) {
                            summary->NoteFill(*update.fill);
                        }
                        for (auto& sb : slot_summaries) {
                            sb.NoteFill(*update.fill);
                        }
                    }
                })) {
            summary_fills = std::move(*sub);
        }
    }

    const auto fail_hook = [&]() -> std::unexpected<types::Error> {
        venue->SetDeferMatching(false);
        if (summary_fills) {
            summary_fills->Stop();
        }
        runner.End();
        return std::unexpected(*runner.HookError());
    };

    types::Timestamp summary_fill_cursor = options.start;
    types::Timestamp next_summary_fill_sync =
        options.start + std::chrono::minutes(1);
    const auto sync_delayed_fills = [&] {
        if (!any_summary ||
            options.paper.report_latency <= std::chrono::milliseconds::zero() ||
            now < next_summary_fill_sync) {
            return;
        }
        if (auto fills = venue->GetFills(summary_fill_cursor)) {
            for (const types::Fill& fill : *fills) {
                if (summary) {
                    summary->NoteFill(fill);
                }
                for (auto& sb : slot_summaries) {
                    sb.NoteFill(fill);
                }
                if (fill.time > summary_fill_cursor) {
                    summary_fill_cursor = fill.time;
                }
            }
        }
        next_summary_fill_sync = now + std::chrono::minutes(1);
    };

    struct Fed {
        std::optional<Decimal> price;
        bool fresh = false;
    };
    std::vector<Fed> fed(specs.size());
    const auto symbol_index =
        [&](const types::Symbol& symbol) -> std::optional<std::size_t> {
        const types::Symbol norm =
            types::NormalizeSymbol(symbol).value_or(symbol);
        for (std::size_t k = 0; k < specs.size(); ++k) {
            if (specs[k].symbol == symbol || specs[k].norm_symbol == norm) {
                return k;
            }
        }
        return std::nullopt;
    };

    // Called after each event or simultaneous bar-close batch, once the
    // strategy and the venue have seen it.
    auto observe_batch =
        [&](std::vector<std::pair<types::Symbol, Decimal>>& marks) {
            if (!any_summary) {
                return;
            }
            for (const auto& [symbol, mark] : marks) {
                if (const auto idx = symbol_index(symbol)) {
                    fed[*idx] = {mark, false};
                }
            }
            // A symbol walking a coarser bar may have traded mid-bar with no
            // bar closing here; include the latest price fed to it so a new
            // balance is not valued against a stale mark.
            for (std::size_t k = 0; k < specs.size(); ++k) {
                if (!specs[k].uses_quotes && fed[k].fresh && fed[k].price) {
                    marks.emplace_back(specs[k].symbol, *fed[k].price);
                    fed[k].fresh = false;
                }
            }
            sync_delayed_fills();
            if (summary) {
                if (auto balances = venue->GetBalances()) {
                    summary->Observe(now, marks, *balances);
                }
            }
            for (auto& sb : slot_summaries) {
                sb.Observe(now, marks);
            }
        };
    std::vector<std::pair<types::Symbol, Decimal>> batch_marks;
    auto observe = [&](const types::Symbol& symbol,
                       std::optional<Decimal> mark) {
        if (!any_summary) {
            return;
        }
        batch_marks.clear();
        if (mark) {
            batch_marks.emplace_back(symbol, *mark);
        }
        observe_batch(batch_marks);
    };

    // Session hooks and timer ticks due before `until` run at their own
    // times.
    const auto run_sessions = [&](types::Timestamp until) {
        while (true) {
            auto due = runner.NextSessionEvent();
            if (const auto timer = runner.NextTimer()) {
                due = due ? std::min(*due, *timer) : *timer;
            }
            if (!due || *due >= until) {
                break;
            }
            now = std::max(now, *due);
            data->SetTime(now);
            runner.Drain();
            if (runner.HookError()) {
                return false;
            }
        }
        return true;
    };

    // Without recorded quotes the venue trades on the bars of each symbol's
    // finest series that has any (a coarser one would replay prices it has
    // already seen), so a symbol missing the finer data still trades.
    std::vector<std::optional<types::Timeframe>> driving(specs.size());
    for (const Replayed& item : timeline) {
        if (item.is_quote || item.fill_only) {
            continue;
        }
        auto& finest = driving[item.symbol_index];
        if (!finest || *types::FixedDuration(item.timeframe) <
                           *types::FixedDuration(*finest)) {
            finest = item.timeframe;
        }
    }

    // A quote at `price` for the venue at `t`; the strategy has not run yet.
    const auto feed = [&](const types::Symbol& symbol, const Decimal& price,
                          types::Timestamp t) {
        if (!run_sessions(t)) {
            return false;
        }
        now = std::max(now, t);
        data->SetTime(now);
        if (const auto idx = symbol_index(symbol)) {
            fed[*idx] = {price, true};
        }
        types::Quote quote;
        quote.symbol = symbol;
        quote.venue = std::string(data->Name());
        quote.received_time = now;
        quote.bid = quote.ask = quote.last = price;
        venue->OnQuote(quote);
        return !runner.HookError();
    };
    // The same, then the strategy runs.
    const auto quote_at = [&](const types::Symbol& symbol, const Decimal& price,
                              types::Timestamp t) {
        if (!feed(symbol, price, t)) {
            return false;
        }
        runner.Drain();
        return !runner.HookError();
    };

    const auto hours = data->Hours();
    struct Walk {
        const types::Symbol* symbol = nullptr;
        std::array<Decimal, 4> points;
    };
    struct Step {
        types::Timestamp time;
        std::size_t walk = 0;
        // 0: open + leg 0; 1: point 1 + leg 1; 2: point 2 + leg 2;
        // 3: close; 4: close alone (points[3], no leg).
        int stage = 0;
    };
    std::vector<Walk> all_walks;
    std::vector<Step> steps;
    const auto add_walk = [&](const types::Symbol& symbol,
                              const types::Bar& bar, types::Timestamp close) {
        types::Timestamp open = bar.open_time;
        if (hours && !hours->IsAlwaysOpen()) {
            if (const auto session = hours->CurrentOrNext(open);
                session && session->start < close) {
                open = std::max(open, session->start);
                close = std::min(close, session->end);
            }
        }
        const bool high_first = bar.high - bar.open <= bar.open - bar.low;
        const std::size_t id = all_walks.size();
        all_walks.push_back(
            Walk{&symbol,
                 {bar.open, high_first ? bar.high : bar.low,
                  high_first ? bar.low : bar.high, bar.close}});
        const auto leg = (close - open) / 3;
        const auto t1 =
            leg > types::Timestamp::duration::zero() ? open + leg : close;
        const auto t2 =
            leg > types::Timestamp::duration::zero() ? open + leg * 2 : close;
        steps.push_back({open, id, 0});
        steps.push_back({t1, id, 1});
        steps.push_back({t2, id, 2});
        steps.push_back({close, id, 3});
    };
    const auto add_close = [&](const types::Symbol& symbol,
                               const Decimal& price, types::Timestamp close) {
        const std::size_t id = all_walks.size();
        all_walks.push_back(Walk{&symbol, {price, price, price, price}});
        steps.push_back({close, id, 4});
    };

    // With fill-timeframe bars, the open of the last one walked for each
    // symbol: a strategy bar none of them opened inside is walked itself.
    std::vector<std::optional<types::Timestamp>> last_fill(specs.size());
    std::vector<std::optional<types::Timestamp>> last_fill_end(specs.size());
    std::size_t walked_without = 0;
    for (const Replayed& item : timeline) {
        if (item.is_quote) {
            continue;
        }
        const std::size_t index = item.symbol_index;
        const SymbolReplaySpec& spec = specs[index];
        if (item.fill_only) {
            add_walk(*item.symbol, item.bar, item.time);
            last_fill[index] = item.bar.open_time;
            last_fill_end[index] = item.time;
        } else if (!spec.uses_quotes && item.timeframe == driving[index]) {
            if (!spec.has_fill_bars) {
                add_walk(*item.symbol, item.bar, item.time);
            } else if (!last_fill[index] ||
                       *last_fill[index] < item.bar.open_time) {
                add_walk(*item.symbol, item.bar, item.time);
                ++walked_without;
            } else if (!last_fill_end[index] ||
                       *last_fill_end[index] < item.time) {
                add_close(*item.symbol, item.bar.close, item.time);
            }
        }
    }
    std::stable_sort(steps.begin(), steps.end(),
                     [](const Step& a, const Step& b) {
                         if (a.time != b.time) {
                             return a.time < b.time;
                         }
                         // Steps inside or ending an open bar (1..4) run
                         // before a new bar opens at the same instant (0),
                         // with strategy closes delivered in between; a
                         // zero-length bar orders stages 1, 2, 3 across walks.
                         const auto rank = [](int stage) {
                             return stage == 0 ? 4 : std::min(stage, 3);
                         };
                         return rank(a.stage) < rank(b.stage);
                     });

    std::vector<Decimal> leg_at;
    const auto run_steps = [&](std::size_t from, std::size_t until,
                               types::Timestamp t) {
        if (from == until) {
            return true;
        }
        for (std::size_t k = from; k < until; ++k) {
            const Step& step = steps[k];
            const Walk& w = all_walks[step.walk];
            const int point = step.stage == 4 ? 3 : step.stage;
            if (!feed(*w.symbol, w.points[static_cast<std::size_t>(point)],
                      t)) {
                return false;
            }
        }
        runner.Drain();
        if (runner.HookError()) {
            return false;
        }
        leg_at.resize(until - from);
        for (std::size_t k = from; k < until; ++k) {
            if (steps[k].stage < 3) {
                leg_at[k - from] =
                    all_walks[steps[k].walk]
                        .points[static_cast<std::size_t>(steps[k].stage)];
            }
        }
        // Re-scan every leg in the group after each resting fill so an order
        // placed on an earlier walk by a later walk's fill triggers on the
        // same leg too.
        for (bool progressed = true; progressed;) {
            progressed = false;
            for (std::size_t k = from; k < until; ++k) {
                const Step& step = steps[k];
                if (step.stage >= 3) {
                    continue;
                }
                const Walk& w = all_walks[step.walk];
                const Decimal& start =
                    w.points[static_cast<std::size_t>(step.stage)];
                const Decimal& goal =
                    w.points[static_cast<std::size_t>(step.stage + 1)];
                const bool up = start < goal;
                Decimal& at = leg_at[k - from];
                std::optional<Decimal> next;
                for (const Decimal& price : venue->RestingPrices(*w.symbol)) {
                    const bool ahead = up ? at < price && price < goal
                                          : goal < price && price < at;
                    if (ahead &&
                        (!next || (up ? price < *next : *next < price))) {
                        next = price;
                    }
                }
                if (next) {
                    at = *next;
                    if (!quote_at(*w.symbol, at, t)) {
                        return false;
                    }
                    progressed = true;
                }
            }
        }
        return true;
    };

    std::vector<std::size_t> walk_group(all_walks.size(), 0);
    std::size_t next_group = 0;
    const auto next_step_batch = [&](std::size_t from, types::Timestamp t,
                                     bool opening) {
        const std::size_t stamp = ++next_group;
        std::size_t end = from;
        while (end < steps.size() && steps[end].time == t &&
               (steps[end].stage == 0) == opening &&
               walk_group[steps[end].walk] != stamp) {
            walk_group[steps[end].walk] = stamp;
            ++end;
        }
        return end;
    };

    for (std::size_t s = 0, i = 0; s < steps.size() || i < timeline.size();) {
        types::Timestamp t = s < steps.size() ? steps[s].time
                                              : timeline[i].time;
        if (i < timeline.size() && timeline[i].time < t) {
            t = timeline[i].time;
        }
        while (i < timeline.size() && timeline[i].time == t &&
               timeline[i].is_quote) {
            const Replayed& item = timeline[i++];
            if (!run_sessions(item.time)) {
                return fail_hook();
            }
            now = std::max(now, item.time);
            data->SetTime(now);
            data->EmitQuote(*item.quote);
            runner.Drain();
            if (runner.HookError()) {
                return fail_hook();
            }
            observe(*item.symbol, SummaryBuilder::MarkOf(*item.quote));
        }
        // Stop before repeating a walk so zero-length bars step stage by stage.
        while (s < steps.size() && steps[s].time == t && steps[s].stage > 0) {
            const std::size_t s_end = next_step_batch(s, t, /*opening=*/false);
            if (!run_steps(s, s_end, t)) {
                return fail_hook();
            }
            s = s_end;
        }
        while (i < timeline.size() && timeline[i].time == t) {
            const Replayed& first = timeline[i];
            std::size_t end = i + 1;
            while (end < timeline.size() && !timeline[end].is_quote &&
                   timeline[end].time == t &&
                   timeline[end].fill_only == first.fill_only &&
                   timeline[end].timeframe == first.timeframe) {
                ++end;
            }
            if (!run_sessions(t)) {
                return fail_hook();
            }
            now = std::max(now, t);
            data->SetTime(now);
            batch_marks.clear();
            if (first.fill_only) {
                for (std::size_t k = i; k < end; ++k) {
                    batch_marks.emplace_back(*timeline[k].symbol,
                                             timeline[k].bar.close);
                }
                observe_batch(batch_marks);
                i = end;
                continue;
            }
            for (std::size_t k = i; k < end; ++k) {
                const Replayed& item = timeline[k];
                // What the close calls for trades at the next price, not this
                // one.
                venue->SetDeferMatching(!options.fill_at_close);
                data->Emit(*item.symbol, item.timeframe, item.bar);
                runner.Drain();
                venue->SetDeferMatching(false);
                if (runner.HookError()) {
                    return fail_hook();
                }
                // With quotes the venue trades on them, so they alone set the
                // marks.
                if (!specs[item.symbol_index].uses_quotes) {
                    batch_marks.emplace_back(*item.symbol, item.bar.close);
                }
            }
            observe_batch(batch_marks);
            i = end;
        }
        while (s < steps.size() && steps[s].time == t && steps[s].stage == 0) {
            const std::size_t s_end = next_step_batch(s, t, /*opening=*/true);
            if (!run_steps(s, s_end, t)) {
                return fail_hook();
            }
            s = s_end;
        }
    }
    // And those after the last event, up to the end.
    if (!run_sessions(options.end)) {
        return fail_hook();
    }
    runner.End();
    if (summary_fills) {
        summary_fills->Stop();
    }
    if (runner.HookError()) {
        return std::unexpected(*runner.HookError());
    }

    BacktestResult result;
    result.bars_replayed = bar_count;
    result.fill_bars_replayed = fill_bar_count;
    result.quotes_replayed = timeline.size() - bar_count - fill_bar_count;
    result.bars_walked_without_fill_bars = walked_without;
    if (walked_without > 0) {
        spdlog::warn(
            "backtest: {} strategy bars had no {} bars inside them and were "
            "walked as a whole",
            walked_without, types::ToString(*options.fill_timeframe));
    }
    auto fills = venue->GetFills(options.start);
    auto positions = venue->GetPositions();
    auto balances = venue->GetBalances();
    if (!fills || !positions || !balances) {
        return MakeError(ErrorCategory::kInternal,
                         "could not read the paper venue's results");
    }
    result.fills = std::move(*fills);
    result.positions = std::move(*positions);
    result.balances = std::move(*balances);
    result.summary = summary ? summary->Finish(options.end, result.fills)
                             : std::unexpected(summary.error());
    if (!result.summary) {
        spdlog::warn("backtest: no summary: {}",
                     result.summary.error().ToString());
    }
    result.slots.reserve(slot_summaries.size());
    for (auto& sb : slot_summaries) {
        result.slots.push_back(sb.Finish(options.end, result.fills));
    }
    result.symbol_labels = std::move(symbol_labels);
    return result;
}

}  // namespace

types::Result<BacktestResult> RunBacktest(
    const std::shared_ptr<ReplayDataSource>& data,
    std::unique_ptr<strategy::Strategy> strategy,
    const BacktestOptions& options) {
    if (!data) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "backtest data source is null");
    }
    if (!strategy) {
        return MakeError(ErrorCategory::kInvalidArgument, "strategy is null");
    }
    if (options.end <= options.start) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "the end of a backtest must be after its start");
    }
    const strategy::Requirements needs = strategy->Needs();
    if (auto checked = CheckFillOptions(
            needs, options.fill_timeframe, options.fill_delay,
            options.fill_at_close, data->Hours().get());
        !checked) {
        return std::unexpected(checked.error());
    }

    const bool has_fill_bars =
        options.fill_timeframe && !needs.quotes &&
        std::ranges::find(needs.bar_timeframes, *options.fill_timeframe) ==
            needs.bar_timeframes.end();
    std::vector<SymbolReplaySpec> specs;
    specs.reserve(needs.symbols.size());
    std::set<types::Symbol> seen_norm;
    for (const types::Symbol& symbol : needs.symbols) {
        const types::Symbol norm =
            types::NormalizeSymbol(symbol).value_or(symbol);
        if (seen_norm.insert(norm).second) {
            specs.push_back(SymbolReplaySpec{
                symbol, norm, needs.bar_timeframes, needs.quotes,
                has_fill_bars});
        }
    }
    auto built_timeline = BuildTimeline(*data, specs, options);
    if (!built_timeline) {
        return std::unexpected(built_timeline.error());
    }

    types::Timestamp now = options.start;
    data->SetTime(now);
    auto clock = [&now] { return now; };
    trading::PaperOptions paper = options.paper;
    paper.deferred_fill_delay = options.fill_delay;
    auto venue =
        std::make_shared<trading::PaperTradingVenue>(data, paper, clock);

    const strategy::RunnerOptions runner_options =
        MakeRunnerOptions(options, /*any_slot_risk=*/false);
    strategy::Runner runner(data, venue, std::move(strategy), runner_options,
                            clock);
    std::vector<SlotSummaryBuilder> slot_summaries;
    return RunReplayCore(data, venue, runner, now, specs, *built_timeline,
                         options, slot_summaries, {});
}

types::Result<BacktestResult> RunBacktest(
    const std::shared_ptr<ReplayDataSource>& data,
    std::vector<BacktestSlot> slots, const BacktestOptions& options) {
    if (!data) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "backtest data source is null");
    }
    if (options.end <= options.start) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "the end of a backtest must be after its start");
    }
    if (slots.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "at least one strategy slot is required");
    }

    struct PreparedSlot {
        std::string label;
        std::string strategy_name;
        std::vector<types::Symbol> norm_symbols;
        Decimal allocation;
    };

    std::set<std::string> seen_labels;
    std::map<types::Symbol, std::size_t> symbol_owner;
    std::map<std::string, std::size_t> base_owner;
    std::set<std::string> session_quote_assets;
    std::map<types::Symbol, std::string> symbol_labels;
    std::vector<SymbolReplaySpec> specs;
    std::vector<PreparedSlot> prepared;
    prepared.reserve(slots.size());
    bool any_slot_risk = false;

    for (std::size_t i = 0; i < slots.size(); ++i) {
        BacktestSlot& slot = slots[i];
        if (!slot.strategy) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "strategy slot '" + slot.label +
                                 "' has a null strategy");
        }
        const std::string strategy_name =
            !slot.strategy_name.empty()
                ? slot.strategy_name
                : std::string(slot.strategy->Name());
        if (slot.label.empty()) {
            slot.label = strategy_name;
        }
        if (slot.label.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "strategy slot has an empty label");
        }
        if (!seen_labels.insert(slot.label).second) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "duplicate strategy slot label '" + slot.label +
                                 "'");
        }
        if (slot.allocation.IsNegative()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "slot '" + slot.label +
                                 "' allocation cannot be negative");
        }

        const strategy::Requirements needs = slot.strategy->Needs();
        if (needs.symbols.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "strategy slot '" + slot.label +
                                 "' needs no symbols");
        }
        if (!needs.quotes && needs.bar_timeframes.empty()) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "strategy slot '" + slot.label +
                    "' subscribes to neither quotes nor bars");
        }
        if (auto checked = CheckFillOptions(
                needs, options.fill_timeframe, options.fill_delay,
                options.fill_at_close, data->Hours().get());
            !checked) {
            return std::unexpected(checked.error());
        }

        const bool has_fill_bars =
            options.fill_timeframe && !needs.quotes &&
            std::ranges::find(needs.bar_timeframes, *options.fill_timeframe) ==
                needs.bar_timeframes.end();
        std::set<types::Symbol> slot_seen_norm;
        std::vector<types::Symbol> slot_norm_symbols;
        std::string slot_quote;
        for (const types::Symbol& raw_sym : needs.symbols) {
            auto norm = types::NormalizeSymbol(raw_sym);
            if (!norm) {
                return std::unexpected(norm.error());
            }
            auto parts = types::SplitSymbol(*norm);
            if (!parts) {
                return std::unexpected(parts.error());
            }
            const std::string quote =
                parts->quote.value_or(options.paper.default_quote_asset);
            if (slot_quote.empty()) {
                slot_quote = quote;
            } else if (quote != slot_quote) {
                std::string msg = "slot '";
                msg += slot.label;
                msg += "' symbols do not share a quote asset (";
                msg += slot_quote;
                msg += " and ";
                msg += quote;
                msg += ")";
                return MakeError(ErrorCategory::kInvalidArgument,
                                 std::move(msg));
            }
            if (const auto [it, inserted] =
                    symbol_owner.try_emplace(*norm, i);
                !inserted && it->second != i) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "symbol " + *norm +
                                     " is shared by strategy slots '" +
                                     slots[it->second].label + "' and '" +
                                     slot.label + "'");
            }
            if (const auto [bit, binserted] =
                    base_owner.try_emplace(parts->base, i);
                !binserted && bit->second != i) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "base asset " + parts->base +
                                     " is shared by strategy slots '" +
                                     slots[bit->second].label + "' and '" +
                                     slot.label + "'");
            }
            if (slot_seen_norm.insert(*norm).second) {
                slot_norm_symbols.push_back(*norm);
                symbol_labels[*norm] = slot.label;
                specs.push_back(SymbolReplaySpec{raw_sym, *norm,
                                                 needs.bar_timeframes,
                                                 needs.quotes, has_fill_bars,
                                                 i});
            }
        }
        session_quote_assets.insert(slot_quote);
        any_slot_risk = any_slot_risk || HasAnyRiskLimit(slot.risk_overrides);
        prepared.push_back(PreparedSlot{slot.label, strategy_name,
                                        std::move(slot_norm_symbols),
                                        slot.allocation});
    }

    // One slot's quote asset may not be another's base (ETH/BTC beside
    // BTC/USD): that asset would be one slot's cash and the other's position.
    for (std::size_t i = 0; i < prepared.size(); ++i) {
        for (const types::Symbol& norm : prepared[i].norm_symbols) {
            const auto parts = types::SplitSymbol(norm);
            if (!parts) {
                continue;
            }
            const std::string quote =
                parts->quote.value_or(options.paper.default_quote_asset);
            if (const auto it = base_owner.find(quote);
                it != base_owner.end() && it->second != i) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "slot '" + prepared[i].label +
                                     "' quotes in " + quote + ", which slot '" +
                                     prepared[it->second].label +
                                     "' trades as a base asset");
            }
        }
    }

    auto built_timeline = BuildTimeline(*data, specs, options);
    if (!built_timeline) {
        return std::unexpected(built_timeline.error());
    }

    std::vector<SlotSummaryBuilder> slot_summaries;
    slot_summaries.reserve(prepared.size());
    for (const PreparedSlot& p : prepared) {
        auto sb = SlotSummaryBuilder::Create(
            p.label, p.strategy_name, p.norm_symbols,
            options.paper.default_quote_asset, p.allocation,
            options.paper.initial_balances, session_quote_assets);
        if (!sb) {
            return std::unexpected(sb.error());
        }
        slot_summaries.push_back(std::move(*sb));
    }

    types::Timestamp now = options.start;
    data->SetTime(now);
    auto clock = [&now] { return now; };
    trading::PaperOptions paper = options.paper;
    paper.deferred_fill_delay = options.fill_delay;
    auto venue =
        std::make_shared<trading::PaperTradingVenue>(data, paper, clock);

    std::vector<strategy::RunnerSlot> runner_slots;
    runner_slots.reserve(slots.size());
    for (BacktestSlot& slot : slots) {
        runner_slots.push_back(strategy::RunnerSlot{
            std::move(slot.label), std::move(slot.strategy),
            std::move(slot.risk_overrides), nullptr});
    }
    const strategy::RunnerOptions runner_options =
        MakeRunnerOptions(options, any_slot_risk);
    strategy::Runner runner(data, venue, std::move(runner_slots),
                            runner_options, clock);
    return RunReplayCore(data, venue, runner, now, specs, *built_timeline,
                         options, slot_summaries, std::move(symbol_labels));
}

}  // namespace kestrel::backtest
