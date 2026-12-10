#include "kestrel/backtest/summary.hpp"

#include <algorithm>

#include "kestrel/trading/pnl_tracker.hpp"

namespace kestrel::backtest {

using types::Decimal;
using types::ErrorCategory;
using types::MakeError;
using types::Rounding;

namespace {

constexpr int kScale = 8;

Decimal Round(const Decimal& d) {
    return d.Rescale(kScale, Rounding::kNearest);
}

Decimal Fraction(const Decimal& part, const Decimal& whole) {
    return whole.Sign() > 0
               ? Decimal::Divide(part, whole, kScale, Rounding::kNearest)
               : Decimal();
}

// The fee in the quote asset, as PnlTracker values it.
Decimal FeeInQuote(const types::Fill& fill, const std::string& base) {
    return fill.fee_asset == base ? Round(fill.fee * fill.price) : fill.fee;
}

Decimal HeldOf(const std::map<std::string, Decimal>& balances,
               const std::string& asset) {
    auto it = balances.find(asset);
    return it == balances.end() ? Decimal() : it->second;
}

using MarkSeq = std::deque<std::pair<types::Timestamp, Decimal>>;

// The last mark at or before `time` (strictly before, if `before`).
std::optional<Decimal> MarkAt(const MarkSeq& history, types::Timestamp time,
                              bool before) {
    const auto it =
        before ? std::ranges::lower_bound(history, time, {},
                                          &MarkSeq::value_type::first)
               : std::ranges::upper_bound(history, time, {},
                                          &MarkSeq::value_type::first);
    if (it == history.begin()) {
        return std::nullopt;
    }
    return std::prev(it)->second;
}

void RecordMarkout(Markout& m, types::Side side, const Decimal& price,
                   const Decimal& quantity, const Decimal& notional,
                   const Decimal& mid) {
    const Decimal edge = side == types::Side::kBuy ? mid - price : price - mid;
    ++m.fills;
    m.pnl += Round(edge * quantity);
    m.volume += notional;
}

}  // namespace

namespace detail {

void MarkoutTracker::Init(
    std::size_t symbol_count,
    std::span<const std::chrono::milliseconds> horizons) {
    mHorizons.assign(horizons.begin(), horizons.end());
    mMaxHorizon = std::chrono::milliseconds(0);
    for (const auto h : mHorizons) {
        if (h > mMaxHorizon) {
            mMaxHorizon = h;
        }
    }
    mMarkHistory.assign(symbol_count, {});
    mMarkouts.assign(mHorizons.size() + 2, {});
    mMarkouts.front().horizon = std::chrono::milliseconds(0);
    for (std::size_t i = 0; i < mHorizons.size(); ++i) {
        mMarkouts[i + 1].horizon = mHorizons[i];
    }  // the last one's horizon stays none: the end
    mLatestObservedTime.reset();
    mPendingFills.clear();
    mEndFills.clear();
    mNotedFillIds.clear();
    mNotedAnonymousFills.clear();
}

void MarkoutTracker::RecordMark(std::size_t symbol_index, types::Timestamp time,
                                const Decimal& rounded_mark) {
    mMarkHistory[symbol_index].emplace_back(time, rounded_mark);
}

void MarkoutTracker::OnObservedTime(types::Timestamp time) {
    mLatestObservedTime =
        mLatestObservedTime ? std::max(*mLatestObservedTime, time) : time;
    Advance(*mLatestObservedTime, /*final_pass=*/false);
    Prune(*mLatestObservedTime);
}

void MarkoutTracker::NoteFill(const types::Fill& fill,
                              std::span<const SymbolSummary> symbols) {
    const types::Symbol norm =
        types::NormalizeSymbol(fill.symbol).value_or(fill.symbol);
    if (std::ranges::find(symbols, norm, &SymbolSummary::symbol) ==
        symbols.end()) {
        return;
    }
    if (!fill.fill_id.empty()) {
        if (!mNotedFillIds.insert(fill.fill_id).second) {
            return;
        }
    } else {
        ++mNotedAnonymousFills[AnonymousFillKey{
            norm, fill.time, fill.side, fill.quantity, fill.price}];
    }
    types::Fill norm_fill = fill;
    norm_fill.symbol = norm;
    NoteFillImpl(norm_fill, symbols);
    if (mLatestObservedTime) {
        Advance(*mLatestObservedTime, /*final_pass=*/false);
    }
}

std::size_t MarkoutTracker::RetainedMarks() const {
    std::size_t total = 0;
    for (const MarkHistory& history : mMarkHistory) {
        total += history.size();
    }
    return total;
}

void MarkoutTracker::NoteFillImpl(const types::Fill& fill,
                                  std::span<const SymbolSummary> symbols) {
    const auto it =
        std::ranges::find(symbols, fill.symbol, &SymbolSummary::symbol);
    if (it == symbols.end()) {
        return;
    }
    PendingFill pf;
    pf.symbol_index = static_cast<std::size_t>(it - symbols.begin());
    pf.side = fill.side;
    pf.time = fill.time;
    pf.price = fill.price;
    pf.quantity = fill.quantity;
    pf.notional = Round(fill.price * fill.quantity);
    pf.done.assign(mHorizons.size(), false);
    mPendingFills.push_back(std::move(pf));
}

void MarkoutTracker::Advance(types::Timestamp current_time, bool final_pass) {
    for (auto it = mPendingFills.begin(); it != mPendingFills.end();) {
        PendingFill& pf = *it;
        const MarkHistory& history = mMarkHistory[pf.symbol_index];
        if (!pf.pre_checked) {
            if (!final_pass && current_time < pf.time) {
                ++it;
                continue;
            }
            // The mid the order was resting against: strictly before the fill's
            // time, so the quote that filled it is not counted as before it.
            const auto pre_mid = MarkAt(history, pf.time, /*before=*/true);
            if (!pre_mid) {
                it = mPendingFills.erase(it);
                continue;
            }
            RecordMarkout(mMarkouts.front(), pf.side, pf.price, pf.quantity,
                          pf.notional, *pre_mid);
            mEndFills.push_back(EndFill{pf.symbol_index, pf.side, pf.price,
                                        pf.quantity, pf.notional});
            pf.pre_checked = true;
        }
        bool all_done = true;
        for (std::size_t k = 0; k < mHorizons.size(); ++k) {
            if (pf.done[k]) {
                continue;
            }
            const types::Timestamp target = pf.time + mHorizons[k];
            // Online, wait until `current_time` has moved strictly past
            // `target` so later marks sharing `target`'s millisecond still win.
            if (final_pass ? target <= current_time : current_time > target) {
                if (const auto mid =
                        MarkAt(history, target, /*before=*/false)) {
                    RecordMarkout(mMarkouts[k + 1], pf.side, pf.price,
                                  pf.quantity, pf.notional, *mid);
                }
                pf.done[k] = true;
            } else {
                all_done = false;
            }
        }
        if (final_pass || all_done) {
            it = mPendingFills.erase(it);
        } else {
            ++it;
        }
    }
}

void MarkoutTracker::Prune(types::Timestamp current_time) {
    const types::Timestamp window_cutoff =
        current_time > types::Timestamp::min() + mMaxHorizon
            ? current_time - mMaxHorizon
            : types::Timestamp::min();
    for (std::size_t i = 0; i < mMarkHistory.size(); ++i) {
        types::Timestamp cutoff = window_cutoff;
        for (const PendingFill& pf : mPendingFills) {
            if (pf.symbol_index != i) {
                continue;
            }
            if (!pf.pre_checked) {
                cutoff = pf.time > types::Timestamp::min()
                             ? std::min(cutoff,
                                        pf.time - std::chrono::milliseconds(1))
                             : types::Timestamp::min();
                continue;
            }
            for (std::size_t k = 0; k < mHorizons.size(); ++k) {
                if (!pf.done[k]) {
                    cutoff = std::min(cutoff, pf.time + mHorizons[k]);
                    break;
                }
            }
        }
        // Keep at least the latest mark at or before `cutoff` so a symbol that
        // was quiet for longer than the horizon still has its resting mark.
        MarkHistory& history = mMarkHistory[i];
        while (history.size() >= 2 && history[1].first <= cutoff) {
            history.pop_front();
        }
    }
}

std::vector<Markout> MarkoutTracker::Finalize(
    types::Timestamp end, std::span<const types::Fill> fills,
    std::span<const SymbolSummary> symbols) {
    auto remaining_anon = mNotedAnonymousFills;
    for (const types::Fill& raw_fill : fills) {
        const types::Symbol norm =
            types::NormalizeSymbol(raw_fill.symbol).value_or(raw_fill.symbol);
        if (std::ranges::find(symbols, norm, &SymbolSummary::symbol) ==
            symbols.end()) {
            continue;
        }
        if (!raw_fill.fill_id.empty()) {
            if (!mNotedFillIds.insert(raw_fill.fill_id).second) {
                continue;
            }
        } else {
            const AnonymousFillKey key{norm, raw_fill.time, raw_fill.side,
                                       raw_fill.quantity, raw_fill.price};
            if (auto it = remaining_anon.find(key);
                it != remaining_anon.end() && it->second > 0) {
                --it->second;
                continue;
            }
        }
        types::Fill norm_fill = raw_fill;
        norm_fill.symbol = norm;
        NoteFillImpl(norm_fill, symbols);
    }
    Advance(end, /*final_pass=*/true);

    Markout& end_markout = mMarkouts.back();
    std::vector<std::optional<Decimal>> end_mids(mMarkHistory.size());
    for (std::size_t i = 0; i < mMarkHistory.size(); ++i) {
        end_mids[i] = MarkAt(mMarkHistory[i], end, /*before=*/false);
    }
    for (const EndFill& ef : mEndFills) {
        if (const auto& mid = end_mids[ef.symbol_index]) {
            RecordMarkout(end_markout, ef.side, ef.price, ef.quantity,
                          ef.notional, *mid);
        }
    }
    for (Markout& m : mMarkouts) {
        m.bps = Fraction(m.pnl * Decimal::FromInt(10000), m.volume)
                    .Rescale(2, Rounding::kNearest);
    }
    return mMarkouts;
}

}  // namespace detail

types::Result<SummaryBuilder> SummaryBuilder::Create(
    const std::vector<types::Symbol>& symbols,
    const std::string& default_quote_asset,
    const std::map<std::string, Decimal>& start_balances,
    types::Timestamp start, std::chrono::milliseconds sample_interval) {
    SummaryBuilder builder;
    std::set<types::Symbol> seen;
    for (const types::Symbol& raw_symbol : symbols) {
        auto norm = types::NormalizeSymbol(raw_symbol);
        if (!norm) {
            return std::unexpected(norm.error());
        }
        auto parts = types::SplitSymbol(*norm);
        if (!parts) {
            return std::unexpected(parts.error());
        }
        const std::string quote = parts->quote.value_or(default_quote_asset);
        if (builder.mSummary.quote_asset.empty()) {
            builder.mSummary.quote_asset = quote;
        } else if (quote != builder.mSummary.quote_asset) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "the symbols do not share a quote asset (" +
                                 builder.mSummary.quote_asset + " and " +
                                 quote + "), so their equity cannot be added");
        }
        if (!seen.insert(*norm).second) {
            continue;
        }
        SymbolSummary s;
        s.symbol = *norm;
        s.base = parts->base;
        s.start_held = HeldOf(start_balances, s.base);
        s.min_held = s.max_held = s.end_held = s.start_held;
        builder.mSummary.symbols.push_back(std::move(s));
    }
    if (builder.mSummary.symbols.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "a summary needs at least one symbol");
    }
    for (const auto& [asset, total] : start_balances) {
        const bool known =
            asset == builder.mSummary.quote_asset ||
            std::ranges::any_of(builder.mSummary.symbols,
                                [&](const auto& s) { return s.base == asset; });
        if (!known && !total.IsZero()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "the starting balance of " + asset +
                                 " has no price in this backtest");
        }
    }
    builder.mStartBalances = start_balances;
    builder.mBalances = start_balances;
    builder.mMarks.resize(builder.mSummary.symbols.size());
    builder.mMarkouts.Init(builder.mSummary.symbols.size(), kMarkoutHorizons);
    builder.mStart = start;
    builder.mInterval = std::max(sample_interval, std::chrono::milliseconds(0));
    return builder;
}

std::optional<Decimal> SummaryBuilder::MarkOf(const types::Quote& quote) {
    if (quote.bid && quote.ask) {
        return Round((*quote.bid + *quote.ask) * Decimal(5, 1));
    }
    return quote.last;
}

std::optional<Decimal> SummaryBuilder::Value(
    const std::map<std::string, Decimal>& balances) const {
    Decimal sum;
    for (const auto& [asset, total] : balances) {
        if (total.IsZero()) {
            continue;
        }
        if (asset == mSummary.quote_asset) {
            sum += total;
            continue;
        }
        bool valued = false;
        for (std::size_t i = 0; i < mSummary.symbols.size(); ++i) {
            if (mSummary.symbols[i].base == asset) {
                if (!mMarks[i]) {
                    return std::nullopt;
                }
                sum += Round(total * *mMarks[i]);
                valued = true;
                break;
            }
        }
        if (!valued) {
            return std::nullopt;
        }
    }
    return sum;
}

EquityPoint SummaryBuilder::Point(types::Timestamp time) const {
    EquityPoint point;
    point.time = time;
    point.equity = mEquity;
    point.hold_equity = Value(mStartBalances).value_or(Decimal());
    for (std::size_t i = 0; i < mSummary.symbols.size(); ++i) {
        point.marks.push_back(mMarks[i].value_or(Decimal()));
        point.held.push_back(HeldOf(mBalances, mSummary.symbols[i].base));
    }
    return point;
}

void SummaryBuilder::Observe(types::Timestamp time, const types::Symbol& symbol,
                             std::optional<Decimal> mark,
                             const std::vector<types::Balance>& balances) {
    if (mark) {
        const std::pair<types::Symbol, Decimal> one{symbol, *mark};
        Observe(time, std::span(&one, 1), balances);
        return;
    }
    Observe(time, std::span<const std::pair<types::Symbol, Decimal>>{},
            balances);
}

void SummaryBuilder::Observe(
    types::Timestamp time,
    std::span<const std::pair<types::Symbol, Decimal>> marks,
    const std::vector<types::Balance>& balances) {
    if (mValued && mInterval.count() > 0) {
        while (mNextSample < time) {
            mSummary.curve.push_back(Point(mNextSample));
            mNextSample += mInterval;
        }
    }

    for (const auto& [raw_symbol, mark] : marks) {
        const types::Symbol symbol =
            types::NormalizeSymbol(raw_symbol).value_or(raw_symbol);
        for (std::size_t i = 0; i < mSummary.symbols.size(); ++i) {
            SymbolSummary& s = mSummary.symbols[i];
            if (s.symbol == symbol) {
                const Decimal rounded = Round(mark);
                if (!mMarks[i]) {
                    s.first_mark = rounded;
                }
                mMarks[i] = rounded;
                mMarkouts.RecordMark(i, time, rounded);
                break;
            }
        }
    }
    mMarkouts.OnObservedTime(time);

    mBalances.clear();
    for (const types::Balance& balance : balances) {
        mBalances[balance.asset] = balance.total;
    }
    for (SymbolSummary& s : mSummary.symbols) {
        const Decimal held = HeldOf(mBalances, s.base);
        s.min_held = std::min(s.min_held, held);
        s.max_held = std::max(s.max_held, held);
    }

    const auto equity = Value(mBalances);
    if (!equity) {
        return;
    }
    mEquity = *equity;
    if (!mValued) {
        const auto start = Value(mStartBalances);
        if (!start) {
            return;
        }
        mValued = true;
        mSummary.start_time = time;
        mSummary.start_equity = *start;
        mPeak = mEquity;
        mPeakTime = time;
        mSummary.drawdown_peak_time = mSummary.drawdown_trough_time = time;
        mSummary.curve.push_back(Point(time));
        mNextSample = mStart;
        while (mInterval.count() > 0 && mNextSample <= time) {
            mNextSample += mInterval;
        }
        return;
    }
    if (mEquity > mPeak) {
        mPeak = mEquity;
        mPeakTime = time;
    } else if (const Decimal fall = mPeak - mEquity;
               fall > mSummary.max_drawdown) {
        mSummary.max_drawdown = fall;
        mSummary.max_drawdown_fraction = Fraction(fall, mPeak);
        mSummary.drawdown_peak_time = mPeakTime;
        mSummary.drawdown_trough_time = time;
    }
    if (mInterval.count() > 0) {
        if (mNextSample == time) {
            mSummary.curve.push_back(Point(mNextSample));
            mNextSample += mInterval;
        } else if (!mSummary.curve.empty() &&
                   mSummary.curve.back().time == time) {
            mSummary.curve.back() = Point(time);
        }
    }
}

void SummaryBuilder::NoteFill(const types::Fill& fill) {
    mMarkouts.NoteFill(fill, mSummary.symbols);
}

std::size_t SummaryBuilder::RetainedMarks() const {
    return mMarkouts.RetainedMarks();
}

types::Result<BacktestSummary> SummaryBuilder::Finish(
    types::Timestamp end, const std::vector<types::Fill>& fills) {
    if (!mValued) {
        return MakeError(ErrorCategory::kNotFound,
                         "no price was replayed for every balance held, so "
                         "the equity was never known");
    }
    while (mInterval.count() > 0 && mNextSample < end) {
        mSummary.curve.push_back(Point(mNextSample));
        mNextSample += mInterval;
    }
    // A sample due at `end` was taken before anything that happened at it
    // (a bar closing at the end, say); the last point is the final state.
    if (!mSummary.curve.empty() && mSummary.curve.back().time == end) {
        mSummary.curve.pop_back();
    }
    mSummary.curve.push_back(Point(end));

    BacktestSummary& s = mSummary;
    s.end_time = end;
    s.end_equity = mEquity;
    // Known to value: mValued (checked above) is set only once it has.
    s.hold_equity = *Value(mStartBalances);
    s.return_fraction = Fraction(s.end_equity - s.start_equity, s.start_equity);
    for (std::size_t i = 0; i < s.symbols.size(); ++i) {
        s.symbols[i].last_mark = mMarks[i].value_or(s.symbols[i].first_mark);
        s.symbols[i].end_held = HeldOf(mBalances, s.symbols[i].base);
    }

    // The starting holding is given its symbol's first mark as cost basis,
    // so selling it realizes the move since then rather than the whole sale.
    trading::PnlTracker pnl(/*shorts=*/true, s.quote_asset);
    std::vector<types::Position> held;
    for (const SymbolSummary& symbol : s.symbols) {
        if (!symbol.start_held.IsZero()) {
            held.push_back(
                {symbol.symbol, symbol.start_held, symbol.first_mark, {}});
        }
    }
    pnl.Reset(held);
    for (const types::Fill& raw_fill : fills) {
        types::Fill fill = raw_fill;
        fill.symbol =
            types::NormalizeSymbol(raw_fill.symbol).value_or(raw_fill.symbol);
        const auto it =
            std::ranges::find(s.symbols, fill.symbol, &SymbolSummary::symbol);
        const std::string base = it == s.symbols.end() ? "" : it->base;
        ++s.fills;
        ++(fill.side == types::Side::kBuy ? s.buys : s.sells);
        ++(fill.liquidity == types::Liquidity::kMaker ? s.maker_fills
                                                      : s.taker_fills);
        s.volume += Round(fill.price * fill.quantity);
        s.fees += FeeInQuote(fill, base);

        const Decimal held_before = pnl.Held(fill.symbol);
        const Decimal before = pnl.Realized(fill.symbol);
        pnl.Apply(fill);
        if (fill.side == types::Side::kSell ? held_before.Sign() > 0
                                            : held_before.IsNegative()) {
            ++s.closing_fills;
            if ((pnl.Realized(fill.symbol) - before).Sign() > 0) {
                ++s.winning_fills;
            }
        }
    }
    s.markouts = mMarkouts.Finalize(end, fills, s.symbols);
    s.realized = pnl.Realized();
    s.unrealized = s.end_equity - s.start_equity - s.realized;
    return s;
}

types::Result<SlotSummaryBuilder> SlotSummaryBuilder::Create(
    std::string label, std::string strategy,
    const std::vector<types::Symbol>& symbols,
    const std::string& default_quote_asset, const Decimal& allocation,
    const std::map<std::string, Decimal>& start_balances,
    const std::set<std::string>& session_quote_assets) {
    if (allocation.IsNegative()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "slot '" + label + "' allocation cannot be negative");
    }
    SlotSummaryBuilder builder;
    builder.mDefaultQuoteAsset = default_quote_asset;
    builder.mSummary.label = std::move(label);
    builder.mSummary.strategy = std::move(strategy);
    builder.mSummary.allocation = allocation;

    std::set<types::Symbol> seen;
    for (const types::Symbol& raw_symbol : symbols) {
        auto norm = types::NormalizeSymbol(raw_symbol);
        if (!norm) {
            return std::unexpected(norm.error());
        }
        auto parts = types::SplitSymbol(*norm);
        if (!parts) {
            return std::unexpected(parts.error());
        }
        const std::string quote = parts->quote.value_or(default_quote_asset);
        if (builder.mSummary.quote_asset.empty()) {
            builder.mSummary.quote_asset = quote;
        } else if (quote != builder.mSummary.quote_asset) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "slot '" + builder.mSummary.label +
                                 "' symbols do not share a quote asset (" +
                                 builder.mSummary.quote_asset + " and " +
                                 quote + ")");
        }
        if (!seen.insert(*norm).second) {
            continue;
        }
        SymbolSummary s;
        s.symbol = *norm;
        s.base = parts->base;
        s.start_held = session_quote_assets.contains(s.base)
                           ? Decimal()
                           : HeldOf(start_balances, s.base);
        s.min_held = s.max_held = s.end_held = s.start_held;
        builder.mSummary.symbols.push_back(std::move(s));
    }
    if (builder.mSummary.symbols.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "a slot summary needs at least one symbol");
    }
    builder.mMarks.resize(builder.mSummary.symbols.size());
    builder.mMarkouts.Init(builder.mSummary.symbols.size(),
                           SummaryBuilder::kMarkoutHorizons);
    return builder;
}

void SlotSummaryBuilder::Observe(types::Timestamp time,
                                 const types::Symbol& symbol,
                                 std::optional<Decimal> mark) {
    if (mark) {
        const std::pair<types::Symbol, Decimal> one{symbol, *mark};
        Observe(time, std::span(&one, 1));
        return;
    }
    Observe(time, std::span<const std::pair<types::Symbol, Decimal>>{});
}

void SlotSummaryBuilder::Observe(
    types::Timestamp time,
    std::span<const std::pair<types::Symbol, Decimal>> marks) {
    for (const auto& [raw_symbol, mark] : marks) {
        const types::Symbol symbol =
            types::NormalizeSymbol(raw_symbol).value_or(raw_symbol);
        for (std::size_t i = 0; i < mSummary.symbols.size(); ++i) {
            SymbolSummary& s = mSummary.symbols[i];
            if (s.symbol == symbol) {
                const Decimal rounded = Round(mark);
                if (!mMarks[i]) {
                    s.first_mark = rounded;
                }
                mMarks[i] = rounded;
                mMarkouts.RecordMark(i, time, rounded);
                break;
            }
        }
    }
    mMarkouts.OnObservedTime(time);
}

void SlotSummaryBuilder::NoteFill(const types::Fill& fill) {
    mMarkouts.NoteFill(fill, mSummary.symbols);
}

std::size_t SlotSummaryBuilder::RetainedMarks() const {
    return mMarkouts.RetainedMarks();
}

SlotBacktestSummary SlotSummaryBuilder::Finish(
    types::Timestamp end, const std::vector<types::Fill>& all_fills) {
    SlotBacktestSummary& s = mSummary;
    for (std::size_t i = 0; i < s.symbols.size(); ++i) {
        s.symbols[i].last_mark = mMarks[i].value_or(s.symbols[i].first_mark);
    }

    std::vector<types::Fill> slot_fills;
    for (const types::Fill& raw_fill : all_fills) {
        const types::Symbol norm =
            types::NormalizeSymbol(raw_fill.symbol).value_or(raw_fill.symbol);
        if (std::ranges::find(s.symbols, norm, &SymbolSummary::symbol) ==
            s.symbols.end()) {
            continue;
        }
        types::Fill fill = raw_fill;
        fill.symbol = norm;
        slot_fills.push_back(std::move(fill));
    }

    trading::PnlTracker pnl(/*shorts=*/true, mDefaultQuoteAsset);
    std::vector<types::Position> held;
    for (const SymbolSummary& sym : s.symbols) {
        if (!sym.start_held.IsZero()) {
            held.push_back({sym.symbol, sym.start_held, sym.first_mark, {}});
        }
    }
    pnl.Reset(held);

    for (const types::Fill& fill : slot_fills) {
        const auto it =
            std::ranges::find(s.symbols, fill.symbol, &SymbolSummary::symbol);
        const std::string base = it == s.symbols.end() ? "" : it->base;
        ++s.fills;
        ++(fill.side == types::Side::kBuy ? s.buys : s.sells);
        ++(fill.liquidity == types::Liquidity::kMaker ? s.maker_fills
                                                      : s.taker_fills);
        s.volume += Round(fill.price * fill.quantity);
        s.fees += FeeInQuote(fill, base);

        const Decimal held_before = pnl.Held(fill.symbol);
        const Decimal before = pnl.Realized(fill.symbol);
        pnl.Apply(fill);
        if (it != s.symbols.end()) {
            const Decimal held_now = pnl.Held(fill.symbol);
            it->min_held = std::min(it->min_held, held_now);
            it->max_held = std::max(it->max_held, held_now);
        }
        if (fill.side == types::Side::kSell ? held_before.Sign() > 0
                                            : held_before.IsNegative()) {
            ++s.closing_fills;
            if ((pnl.Realized(fill.symbol) - before).Sign() > 0) {
                ++s.winning_fills;
            }
        }
    }

    for (SymbolSummary& sym : s.symbols) {
        sym.end_held = pnl.Held(sym.symbol);
    }
    s.markouts = mMarkouts.Finalize(end, slot_fills, s.symbols);
    s.realized = pnl.Realized();
    Decimal unrealized;
    for (const types::Position& pos : pnl.Positions()) {
        if (pos.quantity.IsZero()) {
            continue;
        }
        const auto it =
            std::ranges::find(s.symbols, pos.symbol, &SymbolSummary::symbol);
        if (it != s.symbols.end()) {
            unrealized +=
                Round(pos.quantity * (it->last_mark - pos.average_price));
        }
    }
    s.unrealized = unrealized;
    s.net_pnl = s.realized + s.unrealized;
    if (s.allocation.Sign() > 0) {
        s.return_on_allocation = Fraction(s.net_pnl, s.allocation);
    }
    return s;
}

}  // namespace kestrel::backtest
