#include "kestrel/strategy/breakout.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "kestrel/strategy/orders.hpp"
#include "kestrel/strategy/patterns.hpp"
#include "kestrel/types/timeframe.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::strategy {

using types::Decimal;
using types::OrderState;
using types::Rounding;
using types::Side;

namespace {
// The oldest quote the open may be judged by: an older one says where the
// price was, and the paper venue would sell there.
constexpr std::chrono::minutes kOpenQuoteAge{1};
}  // namespace

Breakout::Breakout(BreakoutParams params)
    : mParams(std::move(params)),
      mSide(mParams.direction == BreakoutParams::Direction::kShort),
      mEntryQuantity(mParams.quantity),
      mBaseAsset(BaseAsset(mParams.symbol)),
      mQuoteAsset(QuoteAsset(mParams.symbol, mParams.default_quote_asset)) {
    if (mParams.target_vol.IsZero() && mParams.quantity.Sign() <= 0) {
        throw std::invalid_argument("quantity must be positive");
    }
    if (mParams.nr_bars < 2) {
        throw std::invalid_argument("nr_bars must be at least 2");
    }
    if (mParams.range_bars == 0 || mParams.arm_bars == 0 ||
        mParams.confirm_closes == 0 || mParams.throwback_bars == 0) {
        throw std::invalid_argument(
            "range_bars, arm_bars, confirm_closes and throwback_bars must be "
            "positive");
    }
    if (mParams.min_touches == 0 || mParams.decline_bars == 0 ||
        mParams.reclaim_bars == 0 || mParams.swing_bars == 0 ||
        mParams.opening_bars == 0) {
        throw std::invalid_argument(
            "min_touches, decline_bars, reclaim_bars, swing_bars and "
            "opening_bars must be positive");
    }
    if (mParams.setup == BreakoutParams::Setup::kOpeningRange &&
        CarriesOver()) {
        throw std::invalid_argument(
            "the opening_range setup needs intraday bars");
    }
    if (mParams.setup == BreakoutParams::Setup::kTriangle &&
        mParams.min_touches < 2) {
        throw std::invalid_argument(
            "a triangle needs min_touches of 2 or more");
    }
    if (mParams.bottoms != 2 && mParams.bottoms != 3) {
        throw std::invalid_argument("bottoms must be 2 or 3");
    }
    if ((mParams.setup == BreakoutParams::Setup::kMultipleBottom &&
         mParams.range_bars <
             MultipleBottomBars(mParams.bottoms, mParams.swing_bars)) ||
        (mParams.setup == BreakoutParams::Setup::kInverseHeadShoulders &&
         mParams.range_bars < MultipleBottomBars(3, mParams.swing_bars)) ||
        (mParams.setup == BreakoutParams::Setup::kCupHandle &&
         mParams.range_bars < CupHandleBars(mParams.swing_bars)) ||
        (mParams.setup == BreakoutParams::Setup::kTriangle &&
         mParams.range_bars <
             TriangleBars(mParams.min_touches, mParams.swing_bars))) {
        throw std::invalid_argument(
            "range_bars is too few to hold the pattern at this swing_bars");
    }
    const Decimal half(5, 1);  // 0.5
    if (mParams.touch_zone.Sign() <= 0 || mParams.touch_zone >= half) {
        throw std::invalid_argument("touch_zone must be above 0 and below 0.5");
    }
    if (mParams.stop_buffer_bps.IsNegative() ||
        mParams.confirm_percent.IsNegative() ||
        mParams.target_multiple.IsNegative() ||
        mParams.volume_ratio.IsNegative() || mParams.breakeven_r.IsNegative() ||
        mParams.atr_stop.IsNegative() || mParams.trail_atr.IsNegative() ||
        mParams.risk_per_trade.IsNegative() ||
        mParams.risk_fraction.IsNegative() || mParams.target_vol.IsNegative() ||
        mParams.allocation.IsNegative() || mParams.min_gap_bps.IsNegative()) {
        throw std::invalid_argument(
            "stop_buffer_bps, confirm_percent, target_multiple, volume_ratio, "
            "breakeven_r, atr_stop, trail_atr, risk_per_trade, risk_fraction, "
            "target_vol, allocation and min_gap_bps cannot be negative");
    }
    if (mParams.trail_atr.Sign() > 0 && mParams.trail_bars == 0) {
        throw std::invalid_argument("trail_atr requires trail_bars");
    }
    const int dynamic_modes = (mParams.risk_per_trade.Sign() > 0 ? 1 : 0) +
                              (mParams.risk_fraction.Sign() > 0 ? 1 : 0) +
                              (mParams.target_vol.Sign() > 0 ? 1 : 0);
    if (dynamic_modes > 1) {
        throw std::invalid_argument(
            "set at most one of risk_per_trade, risk_fraction and target_vol");
    }
    const Decimal max_risk_fraction(1, 1);  // 0.1
    if (mParams.risk_fraction > max_risk_fraction) {
        throw std::invalid_argument("risk_fraction can be at most 0.1");
    }
    if (mParams.allocation.Sign() > 0 && mParams.risk_fraction.Sign() == 0 &&
        mParams.target_vol.Sign() == 0) {
        throw std::invalid_argument(
            "allocation requires risk_fraction or target_vol");
    }
    if (mParams.risk_fraction.Sign() > 0 && mQuoteAsset.empty()) {
        throw std::invalid_argument("risk_fraction requires a quote asset");
    }
    mVolSizer = VolatilitySizer(
        mParams.symbol, mParams.timeframe, mParams.quantity,
        {mParams.target_vol, mParams.vol_bars, mParams.days_per_year,
         mParams.allocation, mParams.default_quote_asset},
        /*allow_allocation_without_target_vol=*/mParams.risk_fraction.Sign() >
            0);
    if (mParams.volume_bars == 0 || mParams.atr_bars == 0) {
        throw std::invalid_argument(
            "volume_bars and atr_bars must be positive");
    }
    if (mParams.volume_ratio.Sign() > 0 &&
        mParams.confirm != BreakoutParams::Confirm::kCloses &&
        mParams.entry != BreakoutParams::Entry::kThrowback) {
        throw std::invalid_argument(
            "volume_ratio needs confirm = closes or entry = throwback: a "
            "buy-stop fills before its bar's volume is known");
    }
}

LogContext Breakout::Log(Context& context) const {
    return context.Log().WithDefault("symbol", mParams.symbol);
}

Requirements Breakout::Needs() const {
    Requirements needs;
    needs.symbols = {mParams.symbol};
    needs.bar_timeframes = {mParams.timeframe};
    std::size_t setup_bars = 2;
    if (mParams.setup == BreakoutParams::Setup::kNarrowRange) {
        setup_bars = mParams.nr_bars;
    } else if (mParams.setup == BreakoutParams::Setup::kRange ||
               mParams.setup == BreakoutParams::Setup::kRectangle ||
               mParams.setup == BreakoutParams::Setup::kMultipleBottom ||
               mParams.setup == BreakoutParams::Setup::kInverseHeadShoulders ||
               mParams.setup == BreakoutParams::Setup::kTriangle ||
               mParams.setup == BreakoutParams::Setup::kCupHandle) {
        setup_bars = mParams.range_bars;
    } else if (mParams.setup == BreakoutParams::Setup::kPipeBottom) {
        setup_bars = mParams.decline_bars + 2;
    } else if (mParams.setup == BreakoutParams::Setup::kFailedBreakdown) {
        setup_bars = mParams.range_bars + mParams.reclaim_bars + 1;
    } else if (mParams.setup == BreakoutParams::Setup::kOpeningRange) {
        setup_bars = mParams.opening_bars + 1;  // and the bar before the open
    } else if (mParams.setup == BreakoutParams::Setup::kFairValueGap) {
        setup_bars = 3;
    }
    const bool uses_atr =
        mParams.atr_stop.Sign() > 0 || mParams.trail_atr.Sign() > 0;
    needs.warmup_bars =
        std::max({setup_bars, mParams.trend_sma, mParams.trail_bars,
                  mParams.volume_ratio.Sign() > 0 ? mParams.volume_bars + 1
                                                  : std::size_t{0},
                  // Atr is smoothed over the whole window; Wilder's alpha of
                  // 1/n leaves the seed under 1% after six periods.
                  uses_atr ? 6 * mParams.atr_bars + 1 : std::size_t{0},
                  mVolSizer.WarmupBars()});
    return needs;
}

std::optional<Breakout::Levels> Breakout::FindSetup(
    Context& context, std::span<const types::Bar> bars) const {
    std::optional<PriceRange> range;
    std::optional<Decimal> breakout;  // the level to break; else range->high
    std::optional<Decimal> floor;     // the stop's base; else range->low
    switch (mParams.setup) {
        case BreakoutParams::Setup::kNarrowRange:
            if (IsNarrowRange(bars, mParams.nr_bars)) {
                range = PriceRange{bars.back().high, bars.back().low};
            }
            break;
        case BreakoutParams::Setup::kInsideBar:
            if (IsInsideBar(bars)) {
                range = PriceRange{bars.back().high, bars.back().low};
            }
            break;
        case BreakoutParams::Setup::kRange:
            range = RangeOf(bars, mParams.range_bars);
            break;
        case BreakoutParams::Setup::kRectangle:
            if (const auto rect =
                    RectangleOf(bars, mParams.range_bars, mParams.touch_zone);
                rect && rect->top_touches >= mParams.min_touches &&
                rect->bottom_touches >= mParams.min_touches &&
                (!mParams.shortfall || rect->shortfall_up)) {
                range = rect->range;
            }
            break;
        case BreakoutParams::Setup::kPipeBottom:
            if (const auto pipe = PipeBottomOf(bars, mParams.decline_bars)) {
                range = pipe->range;
                breakout = pipe->breakout;
            }
            break;
        case BreakoutParams::Setup::kFailedBreakdown:
            if (const auto failed = FailedBreakdownOf(bars, mParams.range_bars,
                                                      mParams.reclaim_bars)) {
                range = failed->range;
                breakout = failed->reclaim_high;
                floor = failed->false_low;
            }
            break;
        case BreakoutParams::Setup::kMultipleBottom:
            if (const auto bottom =
                    MultipleBottomOf(bars, mParams.range_bars, mParams.bottoms,
                                     mParams.swing_bars, mParams.touch_zone)) {
                range = bottom->range;
            }
            break;
        case BreakoutParams::Setup::kInverseHeadShoulders:
            if (const auto hs = InverseHeadShouldersOf(bars, mParams.range_bars,
                                                       mParams.swing_bars,
                                                       mParams.touch_zone)) {
                range = hs->range;
                breakout = hs->breakout;
            }
            break;
        case BreakoutParams::Setup::kTriangle:
            if (const auto triangle =
                    TriangleOf(bars, mParams.range_bars, mParams.triangle,
                               mParams.min_touches, mParams.swing_bars,
                               mParams.touch_zone)) {
                range = triangle->range;
                breakout = triangle->breakout;
                floor = triangle->last_low;
            }
            break;
        case BreakoutParams::Setup::kCupHandle:
            if (const auto cup =
                    CupHandleOf(bars, mParams.range_bars, mParams.swing_bars,
                                mParams.touch_zone)) {
                range = cup->range;
                floor = cup->handle_low;
            }
            break;
        case BreakoutParams::Setup::kFairValueGap:
            // A gap of a tick or two would put the stop within the noise
            // under the entry: min_gap_bps of the price sets the least.
            if (const auto fvg = FairValueGapOf(
                    bars, bars.empty()
                              ? Decimal()
                              : bars.back().low.Abs() *
                                    types::FromBps(mParams.min_gap_bps))) {
                range = fvg->range;
                breakout = mParams.entry == BreakoutParams::Entry::kThrowback
                               ? fvg->gap.high
                               : bars.back().high;
                floor = fvg->gap.low;
            }
            break;
        case BreakoutParams::Setup::kOpeningRange: {
            // Called only while the market is open (intraday bars), so a
            // session here is the current one.
            const auto session = context.CurrentOrNextSession();
            const types::Timestamp start =
                session ? session->start
                        : std::chrono::floor<std::chrono::days>(
                              bars.back().open_time);
            range = OpeningRangeOf(bars, mParams.opening_bars, start);
            break;
        }
    }
    if (!range || range->Height().Sign() <= 0) {
        return std::nullopt;  // no setup, or a flat one with no height
    }
    if (mParams.trend_sma > 0) {
        const auto average = Sma(bars, mParams.trend_sma);
        if (!average || bars.back().close <= *average) {
            return std::nullopt;
        }
    }
    auto info = context.SymbolInfo(mParams.symbol);
    if (!info) {
        Log(context).Warn("no symbol info: {}", info.error().ToString());
        return std::nullopt;
    }
    const Decimal& tick = info->tick_size;
    Levels levels;
    levels.height = range->Height();
    // On the tick already, except a sloping neckline.
    const Decimal level =
        breakout.value_or(range->high).RoundToIncrement(tick, Rounding::kUp);
    levels.high = level;
    levels.trigger = level + tick;
    if (mParams.confirm == BreakoutParams::Confirm::kPercent) {
        const Decimal raise =
            Decimal::Divide(mParams.confirm_percent, Decimal::FromInt(100), 8,
                            Rounding::kNearest);
        levels.trigger = std::max(levels.trigger,
                                  (level + level.Abs() * raise)
                                      .RoundToIncrement(tick, Rounding::kUp));
    }
    const Decimal buffer = types::FromBps(mParams.stop_buffer_bps);
    const Decimal base = floor.value_or(range->low);
    levels.stop =
        (base - base.Abs() * buffer).RoundToIncrement(tick, Rounding::kDown);
    if (mParams.atr_stop.Sign() > 0) {
        const auto atr = Atr(bars, mParams.atr_bars);
        if (!atr || atr->Sign() <= 0) {
            Log(context).Debug(
                "setup not armed: no average true range over {} bars ({} "
                "loaded)",
                mParams.atr_bars, bars.size());
            return std::nullopt;
        }
        levels.stop = (level - mParams.atr_stop * *atr)
                          .RoundToIncrement(tick, Rounding::kDown);
        if (Mirror(levels.stop).Sign() <= 0) {
            return std::nullopt;  // the ATR is wider than the price
        }
    }
    if (mVolSizer.Enabled() &&
        mParams.confirm != BreakoutParams::Confirm::kCloses &&
        mParams.entry != BreakoutParams::Entry::kThrowback) {
        const auto raw_bars = context.Bars(mParams.symbol, mParams.timeframe);
        if (!mVolSizer.Volatility(raw_bars)) {
            Log(context).Debug(
                "setup not armed: no volatility over {} bars ({} loaded)",
                mParams.vol_bars, raw_bars.size());
            return std::nullopt;
        }
    }
    return levels;
}

// ---------------------------------------------------------------------------
// The hooks
// ---------------------------------------------------------------------------

void Breakout::OnBar(Context& context, const types::Symbol& symbol,
                     types::Timeframe timeframe, const types::Bar& bar) {
    if (!mBlocked) {
        HandleBar(context, symbol, timeframe, bar);
        SaveTrade(context);
    }
}

void Breakout::OnFill(Context& context, const types::Fill& fill) {
    if (!mBlocked) {
        HandleFill(context, fill);
        SaveTrade(context);
    }
}

void Breakout::OnOrderUpdate(Context& context,
                             const types::OrderStatus& status) {
    if (!mBlocked) {
        HandleOrderUpdate(context, status);
        SaveTrade(context);
    }
}

void Breakout::OnSessionOpen(Context& context) {
    if (!mBlocked) {
        HandleSessionOpen(context);
        SaveTrade(context);
    }
}

void Breakout::OnSessionClosing(Context& context, types::Timestamp) {
    if (!mBlocked) {
        HandleSessionClosing(context);
        SaveTrade(context);
    }
}

// ---------------------------------------------------------------------------
// A saved paper account
// ---------------------------------------------------------------------------

struct Breakout::SavedTrade {
    std::string state;
    bool is_short = false;
    bool reversal = false;
    std::optional<Levels> levels;
    Due due = Due::kStop;
    std::size_t bars_left = 0;
    std::size_t closes = 0;
    std::optional<types::Timestamp> last_bar;
    // Holding only.
    std::size_t bars_held = 0;
    types::Timestamp entry_time;
    Decimal entry_price;
    Decimal first_stop;
    Decimal risk;
    std::optional<Decimal> target;
    bool exit_due = false;
    bool flatten = false;
};

std::string Breakout::TradeJson(const char* state, const Levels* levels,
                                Due due) const {
    nlohmann::json json = {
        {"state", state},         {"short", mSide.Short()},
        {"reversal", mReversal},  {"due", static_cast<int>(due)},
        {"bars_left", mBarsLeft}, {"closes", mCloses}};
    if (mLastBar) {
        json["last_bar"] = types::ToEpochMillis(*mLastBar);
    }
    if (levels) {
        json["trigger"] = levels->trigger.ToString();
        json["stop"] = levels->stop.ToString();
        json["height"] = levels->height.ToString();
        json["high"] = levels->high.ToString();
    }
    if (mState == State::kLong || mState == State::kExiting) {
        json["bars_held"] = mBarsHeld;
        json["entry_time"] = types::ToEpochMillis(mEntryTime);
        json["entry_price"] = mEntryPrice.ToString();
        json["first_stop"] = mFirstStop.ToString();
        json["risk"] = mRisk.ToString();
        if (mTarget) {
            json["target"] = mTarget->ToString();
        }
        // What the target has started, the exit finishes.
        json["exit_due"] =
            mExitDue != nullptr || mTargetHit || mState == State::kExiting;
        json["flatten"] = mFlattenTrade;
    }
    return json.dump();
}

Breakout::SavedTrade Breakout::ReadTrade(const std::string& text) {
    const auto json = util::ParseJson(text);
    if (!json) {
        throw std::invalid_argument(json.error().message);
    }
    const auto decimal = [&](const char* key) {
        auto parsed = util::JsonDecimal(json->at(key));
        if (!parsed) {
            throw std::invalid_argument(parsed.error().message);
        }
        return *parsed;
    };
    const auto time = [&](const char* key) {
        return types::FromEpochMillis(json->at(key).get<std::int64_t>());
    };
    SavedTrade saved;
    saved.state = json->at("state").get<std::string>();
    saved.is_short = json->at("short").get<bool>();
    saved.reversal = json->at("reversal").get<bool>();
    const int due = json->at("due").get<int>();
    if (due < 0 || due > static_cast<int>(Due::kThrowback)) {
        throw std::invalid_argument("unknown entry " + std::to_string(due));
    }
    saved.due = static_cast<Due>(due);
    saved.bars_left = json->at("bars_left").get<std::size_t>();
    saved.closes = json->at("closes").get<std::size_t>();
    if (json->contains("last_bar")) {
        saved.last_bar = time("last_bar");
    }
    if (json->contains("trigger")) {
        saved.levels = Levels{decimal("trigger"), decimal("stop"),
                              decimal("height"), decimal("high")};
    }
    if (saved.state == "long" || saved.state == "exiting") {
        saved.bars_held = json->at("bars_held").get<std::size_t>();
        saved.entry_time = time("entry_time");
        saved.entry_price = decimal("entry_price");
        saved.first_stop = decimal("first_stop");
        saved.risk = decimal("risk");
        if (json->contains("target")) {
            saved.target = decimal("target");
        }
        saved.exit_due = json->at("exit_due").get<bool>();
        saved.flatten = json->at("flatten").get<bool>();
    }
    return saved;
}

void Breakout::SaveText(Context& context, std::string text) {
    StateStore* store = context.AccountState();
    if (text == mSavedText) {
        return;
    }
    if (auto saved = store->Save("breakout/" + mParams.symbol, text); !saved) {
        Log(context).Warn("cannot save the trade: {}",
                          saved.error().ToString());
        mSavedText.clear();
        return;  // tried again at the next hook
    }
    mSavedText = std::move(text);
}

void Breakout::SaveTrade(Context& context) {
    if (context.AccountState()) {
        SaveText(context,
                 TradeJson(StateName(), mLevels ? &*mLevels : nullptr, mDue));
    }
}

void Breakout::SaveEntry(Context& context, const Levels& levels, Due due) {
    if (context.AccountState()) {
        SaveText(context, TradeJson("entering", &levels, due));
    }
}

std::size_t Breakout::BarsSince(Context& context, types::Timestamp last) const {
    const auto bars = context.Bars(mParams.symbol, mParams.timeframe);
    const auto newer = static_cast<std::size_t>(std::ranges::count_if(
        bars, [&](const types::Bar& bar) { return bar.open_time > last; }));
    const auto length = types::FixedDuration(mParams.timeframe);
    if (newer < bars.size() || bars.empty() || !length ||
        !context.Hours()->IsAlwaysOpen()) {
        return newer;
    }
    // Longer than the history kept: by the clock.
    return std::max(newer, static_cast<std::size_t>(
                               (bars.back().open_time - last) / *length));
}

void Breakout::OnStart(Context& context) {
    if (!context.ResumedAccount()) {
        return;
    }
    const types::Position position =
        ResumedPosition(context, mParams.symbol).value_or(types::Position{});
    // Spent less got back: what is held at cost, less what was realized.
    mVolSizer.Budget().Resume(position.quantity * position.average_price -
                              position.realized_pnl);
    // Any failure to make out the trade blocks trading only while something
    // is held: a second trade must not open beside it.
    std::string why = "no trade was saved";
    std::optional<SavedTrade> saved;
    StateStore* store = context.AccountState();
    auto text = store ? store->Load("breakout/" + mParams.symbol)
                      : types::Result<std::optional<std::string>>{};
    if (!text) {
        why = text.error().ToString();
    } else if (*text) {
        try {
            saved = ReadTrade(**text);
        } catch (const std::exception& e) {
            why = std::string("the saved trade is not readable: ") + e.what();
        }
    }
    if (saved) {
        mLastBar = saved->last_bar;
    }
    mSide.SetShort(position.quantity.IsNegative());
    mHeld = position.quantity.Abs();
    if (mHeld.IsZero() || IsHeldDust(context)) {
        mHeld = Decimal();
        GoFlat();
        if (saved) {
            ResumeSetup(context, *saved);
        } else if (!text || *text) {
            Log(context).Warn("{}; flat, looking for a setup", why);
        }
    } else if (!saved || !ResumeHeld(context, *saved, position)) {
        Log(context).Error(
            "the saved account holds {} and {}; not trading",
            position.quantity.ToString(),
            saved ? std::string("the saved trade does not explain it") : why);
        mBlocked = true;
        return;
    }
    if (const auto bars = context.Bars(mParams.symbol, mParams.timeframe);
        !bars.empty()) {
        mLastBar = bars.back().open_time;
    }
    SaveTrade(context);
}

bool Breakout::ResumeHeld(Context& context, const SavedTrade& saved,
                          const types::Position& position) {
    const bool was_held = saved.state == "long" || saved.state == "exiting";
    const bool was_entering =
        saved.state == "entering" || saved.state == "armed";
    if (!saved.levels || saved.is_short != mSide.Short() ||
        (!was_held && !was_entering)) {
        return false;
    }
    mLevels = saved.levels;
    mReversal = saved.reversal;
    mEntryFilled = mEntryQuantity = mHeld;
    if (was_held) {
        mState = State::kLong;
        mBarsHeld = saved.bars_held;
        mEntryTime = saved.entry_time;
        mEntryPrice = saved.entry_price;
        mFirstStop = saved.first_stop;
        mRisk = saved.risk;
        mTarget = saved.target;
        mFlattenTrade = saved.flatten;
        if (saved.exit_due) {
            mExitDue = "an exit due before the restart";
        }
        Log(context).Info("took up the {} {} from before the restart, stop {}",
                          mSide.Name(), mHeld.ToString(), Price(mLevels->stop));
    } else {
        // Its entry filled, and the run ended before the trade was saved.
        mState = State::kEntering;
        mEntryPrice = Mirror(position.average_price);
        mEntryTime = context.Now();
        for (const auto& fill : context.ResumedAccount()->recent_fills) {
            if (fill.symbol == position.symbol) {
                mEntryTime = fill.time;  // the newest: the entry's
            }
        }
        GoLong(context, /*protect=*/false);  // below, once it is known where
        if (mState != State::kLong) {
            return true;  // dust
        }
    }
    if (mParams.flatten_at_close) {
        const auto session = context.CurrentOrNextSession();
        if (mFlattenTrade || (session && mEntryTime < session->start)) {
            mFlattenTrade = true;
            mExitDue = "held past the session's close";
        }
    }
    // A target cannot rest where the price already is.
    if (!context.MarketOpen()) {
        mTargetAtOpen = true;
    } else if (!mExitDue && TargetPassed(context)) {
        mExitDue = "the target, passed while down";
    }
    // The bars that closed meanwhile count as held, but for the one the entry
    // filled in; the newest then decides as it would have. Without one, the
    // stop or the due exit goes out now, or at the open (OnSessionOpen).
    const types::Timestamp last = saved.last_bar.value_or(mEntryTime);
    const auto bars = Bars(context);
    if (!bars.empty() && ClosedUnseen(bars.back(), last)) {
        const std::size_t whole =
            BarsSince(context, std::max(mEntryTime, last));
        mBarsHeld += whole > 0 ? whole - 1 : 0;  // LongBar counts the newest
        RaiseMissedBreakeven(context, last);
        const types::Bar newest = bars.back();
        LongBar(context, newest);
    } else if (context.MarketOpen()) {
        if (mExitDue) {
            Exit(context, std::exchange(mExitDue, nullptr));
        } else if (mStopId.empty()) {
            PlaceStop(context);
        }
    }
    if (mState == State::kLong && mParams.max_hold_bars > 0 &&
        mBarsHeld >= mParams.max_hold_bars && !mExitDue) {
        mExitDue = "held long enough";  // refused just now: at the next chance
    }
    return true;
}

bool Breakout::ClosedUnseen(const types::Bar& bar,
                            types::Timestamp last) const {
    const auto length = types::FixedDuration(mParams.timeframe);
    return bar.open_time > last &&
           (!length || bar.open_time + *length > mEntryTime);
}

std::optional<Decimal> Breakout::PaperPrice(Context& context, Side side) const {
    const auto quote = context.PaperQuote(mParams.symbol);
    if (!quote) {
        return std::nullopt;
    }
    const auto& touch =
        mSide.OrderSide(side) == Side::kBuy ? quote->ask : quote->bid;
    const auto& price = touch ? touch : quote->last;
    return price ? std::optional(Mirror(*price)) : std::nullopt;
}

bool Breakout::TargetPassed(Context& context,
                            types::Timestamp::duration max_age) const {
    const auto quote = context.PaperQuote(mParams.symbol);
    if (!mParams.resting_target || !mTarget || !quote ||
        context.Now() - quote->received_time > max_age) {
        return false;
    }
    const auto price = PaperPrice(context, Side::kSell);
    return price && *price >= *mTarget;
}

void Breakout::RaiseMissedBreakeven(Context& context, types::Timestamp last) {
    const auto info = context.SymbolInfo(mParams.symbol);
    if (!info || mParams.breakeven_r.Sign() <= 0 || mRisk.Sign() <= 0) {
        return;
    }
    // The newest bar is LongBar's, and the trail reads its own history.
    const auto bars = Bars(context);
    const bool reached = std::ranges::any_of(
        bars.first(bars.size() - 1), [&](const types::Bar& bar) {
            return ClosedUnseen(bar, last) &&
                   bar.close >= mEntryPrice + mParams.breakeven_r * mRisk;
        });
    const Decimal even =
        mEntryPrice.RoundToIncrement(info->tick_size, Rounding::kDown);
    if (reached && even > mLevels->stop) {
        Log(context).Info("stop moved from {} to {} (breakeven while down)",
                          Price(mLevels->stop), Price(even));
        mLevels->stop = even;
        mStopMoved = true;
    }
}

const char* Breakout::EntryPassed(Context& context, const SavedTrade& saved,
                                  std::size_t missed) {
    const bool open = context.MarketOpen();
    if (saved.due == Due::kMarket) {
        // Only ever waits for an open, which has then come and gone.
        return open || missed > 0 ? "the open it waited for has passed"
                                  : nullptr;
    }
    const auto bars = Bars(context);
    const Levels& levels = *saved.levels;
    for (const auto& bar : bars.last(std::min(missed, bars.size()))) {
        if (saved.due == Due::kStop ? bar.high >= levels.trigger
                                    : bar.low <= levels.high) {
            return "the price reached its entry";
        }
    }
    if (saved.due == Due::kStop && open) {
        // A stop at a price already passed buys at any price, with a size
        // meant for the trigger's.
        const auto price = PaperPrice(context, Side::kBuy);
        if (!price) {
            return "there is no quote to check its entry against";
        }
        if (*price >= levels.trigger) {
            return "the price is past its entry";
        }
    }
    return nullptr;
}

void Breakout::ResumeSetup(Context& context, const SavedTrade& saved) {
    const bool armed = saved.state == "armed" || saved.state == "pending";
    if ((!armed && saved.state != "watching") || !saved.levels) {
        if (saved.state != "flat") {
            Log(context).Info("flat: the trade {} before the restart is over",
                              saved.state);
        }
        return;
    }
    const std::size_t missed =
        saved.last_bar ? BarsSince(context, *saved.last_bar) : 0;
    if (missed >= saved.bars_left || (!armed && missed > 0)) {
        // Too old, or closes it needed to see have passed unseen.
        Log(context).Info(
            "the setup {} before the restart is dropped: {} bar(s) missed",
            saved.state, missed);
        return;
    }
    if (const auto session = context.CurrentOrNextSession();
        session && !CarriesOver() &&
        (!saved.last_bar || *saved.last_bar < session->start)) {
        // As OnSessionClosing would have.
        Log(context).Info(
            "the setup {} before the restart is dropped: its session is over",
            saved.state);
        return;
    }
    mSide.SetShort(saved.is_short);
    if (const char* why =
            armed ? EntryPassed(context, saved, missed) : nullptr) {
        Log(context).Info("the setup {} before the restart is dropped: {}",
                          saved.state, why);
        GoFlat();
        return;
    }
    mReversal = saved.reversal;
    mLevels = saved.levels;
    const std::size_t left = saved.bars_left - missed;
    if (!armed) {
        mState = State::kWatching;
        mCloses = saved.closes;
        mBarsLeft = left;
        return;
    }
    // As an entry waiting for the open.
    Pend(saved.due, left);
    if (context.MarketOpen()) {
        HandleSessionOpen(context);
    }
}

void Breakout::HandleBar(Context& context, const types::Symbol& symbol,
                         types::Timeframe timeframe, const types::Bar& raw) {
    if (symbol != mParams.symbol || timeframe != mParams.timeframe) {
        return;
    }
    mLastBar = raw.open_time;
    RetryStrays(context);
    SettlePartFilledExit(context);
    AwaitUnansweredExitFill(context);
    const types::Bar bar = Mirror(raw);
    // Each state's handler says whether this bar, having ended what that
    // state was waiting for, may also arm a new setup.
    bool look = false;
    switch (mState) {
        case State::kFlat:
            look = true;
            break;
        case State::kArmed:
            look = ArmedBar(context);
            break;
        case State::kWatching:
            look = WatchingBar(context, bar);
            break;
        case State::kPending:
            look = PendingBar();
            break;
        case State::kLong:
            LongBar(context, bar);
            break;
        case State::kEntering:
            if (mFlattenTrade && !mEntryId.empty()) {
                Disarm(context);
                look = mState == State::kFlat;
            }
            break;
        case State::kExiting:
            // Waiting on a market order: its fill or final update moves on.
            // (An exit placed just before a close that has not filled by it
            // waits here unprotected, its stop cancelled, until then.)
            break;
    }
    if (look) {
        LookForSetup(context);
    }
}

bool Breakout::CountDown() {
    if (mBarsLeft > 0) {
        --mBarsLeft;
    }
    return mBarsLeft == 0;
}

bool Breakout::ArmedBar(Context& context) {
    // Zero already: an earlier cancel failed, or the venue said the entry
    // filled and its fill is still on the way. Try again.
    if (!CountDown()) {
        return false;
    }
    Disarm(context);
    // Still armed if it filled (perhaps partly) or could not be cancelled.
    return mState == State::kFlat;
}

bool Breakout::WatchingBar(Context& context, const types::Bar& bar) {
    if (bar.close > mLevels->trigger &&
        (mCloses > 0 || VolumeConfirms(context, bar))) {
        if (++mCloses >= ClosesNeeded()) {
            const bool throwback =
                mParams.entry == BreakoutParams::Entry::kThrowback;
            if ((!context.MarketOpen() || mClosingSession) && CarriesOver()) {
                Pend(throwback ? Due::kThrowback : Due::kMarket,
                     throwback ? mParams.throwback_bars : 1);
                return false;
            }
            if (!context.MarketOpen() || mClosingSession) {
                mState = State::kFlat;
                mLevels.reset();
                return false;
            }
            if (throwback) {
                ArmThrowback(context);
            } else {
                EnterAtMarket(context);
            }
            if (mState != State::kWatching) {
                // Entered, or the throwback was refused: not a new setup on
                // the bar that confirmed this one.
                return false;
            }
        }
    } else {
        mCloses = 0;
    }
    if (!CountDown()) {
        return false;
    }
    mState = State::kFlat;
    mLevels.reset();
    return true;
}

bool Breakout::PendingBar() {
    // Normally placed at the open before another bar closes.
    if (!CountDown()) {
        return false;
    }
    GoFlat();
    return true;
}

void Breakout::LongBar(Context& context, const types::Bar& bar) {
    // Whole bars only: not the one the entry filled inside, even when a
    // backtest fills it at that bar's open time (a gap through the stop, or
    // the stop crossed on the way to the high): a live fill comes after it.
    if (bar.open_time > mEntryTime) {
        ++mBarsHeld;
    }
    const auto reconcile = ReconcileUnansweredClosers(context);
    if (mState != State::kLong) {
        return;  // an unanswered exit was adopted or already filled into
                 // kExiting
    }
    const char* due = mExitDue;
    if (!due) {
        if (mTarget && mTargetId.empty() && bar.close >= *mTarget) {
            due = "target";  // not resting at the venue
        } else if (mParams.max_hold_bars > 0 &&
                   mBarsHeld >= mParams.max_hold_bars) {
            due = "held long enough";
        } else if (reconcile == ReconcileOutcome::kClear && mStopId.empty() &&
                   bar.close <= mLevels->stop) {
            // An earlier attempt failed, and a (raised) stop the price has
            // already fallen through would be refused or sell at once.
            due = "closed through its stop";
        }
    }
    if (!due) {
        RaiseStop(context, bar);
    }
    // Orders are refused while closed: the resting stop protects until the
    // next open, where a due exit sells (or a moved stop is placed).
    if (!context.MarketOpen()) {
        if (due) {
            mExitDue = due;
        }
        return;
    }
    if (reconcile != ReconcileOutcome::kClear) {
        if (due) {
            mExitDue = due;
        }
        return;
    }
    if (mStopId.empty() && !due) {
        PlaceStop(context);
    } else if (mStopMoved && !due) {
        MoveStop(context);
    }
    if (due) {
        mExitDue = nullptr;
        Exit(context, due);
    }
}

void Breakout::LookForSetup(Context& context) {
    // Not on intraday bars while the market is closed or flattening for the
    // close: an order while closed is refused, and an entry must not rest
    // into the next open. Daily bars always close after it: the entry waits
    // for the open.
    const bool open = context.MarketOpen() && !mClosingSession;
    if (!open && !CarriesOver()) {
        return;
    }
    const auto bars = Bars(context);
    const auto levels = FindSetup(context, bars);
    if (!levels) {
        return;
    }
    if (mParams.confirm == BreakoutParams::Confirm::kCloses ||
        mParams.entry == BreakoutParams::Entry::kThrowback) {
        mLevels = levels;
        mState = State::kWatching;
        mCloses = 0;
        // The closes must start within arm_bars bars.
        mBarsLeft = mParams.arm_bars + ClosesNeeded() - 1;
        if (mParams.setup == BreakoutParams::Setup::kFairValueGap &&
            mParams.entry == BreakoutParams::Entry::kThrowback) {
            // The third bar's close may already be the first close above the
            // trigger: count it now, without spending one of the arm_bars.
            ++mBarsLeft;
            const types::Bar newest = bars.back();
            WatchingBar(context, newest);
        }
        return;
    }
    if (open) {
        Arm(context, *levels);
    } else {
        mLevels = levels;
        Pend(Due::kStop, mParams.arm_bars);
    }
}

void Breakout::Pend(Due due, std::size_t bars) {
    mDue = due;
    mState = State::kPending;
    mBarsLeft = bars;
}

bool Breakout::CarriesOver() const {
    const auto bar = types::FixedDuration(mParams.timeframe);
    return !bar || *bar >= std::chrono::hours(24);
}

std::optional<Breakout::SizingBudget> Breakout::EntryBudget(
    Context& context) const {
    if (mParams.risk_per_trade.Sign() > 0) {
        return SizingBudget{mParams.risk_per_trade, std::nullopt};
    }
    const auto capital =
        mVolSizer.Budget().AvailableCapital(context, Log(context));
    if (!capital) {
        return std::nullopt;
    }
    return SizingBudget{(*capital * mParams.risk_fraction).Normalized(),
                        (*capital * kMaxCapitalNotionalShare).Normalized()};
}

void Breakout::NoteQuoteFill(const types::Fill& raw) {
    mVolSizer.Budget().NoteFill(raw);
}

std::optional<Decimal> Breakout::EntrySize(Context& context,
                                           const Decimal& entry,
                                           const Decimal& stop) const {
    if (mVolSizer.Enabled()) {
        return mVolSizer.EntryQuantity(
            context, context.Bars(mParams.symbol, mParams.timeframe),
            entry.Abs(), mParams.quantity, Log(context));
    }
    if (mParams.risk_per_trade.Sign() == 0 &&
        mParams.risk_fraction.Sign() == 0) {
        return mParams.quantity;
    }
    const Decimal distance = entry - stop;  // in long terms, so above zero
    if (distance.Sign() <= 0) {
        Log(context).Warn("stop {} is not below the entry {}; no entry",
                          Price(stop), Price(entry));
        return std::nullopt;
    }
    auto info = context.SymbolInfo(mParams.symbol);
    if (!info) {
        Log(context).Warn("cannot size the entry: {}", info.error().ToString());
        return std::nullopt;
    }
    const auto budget = EntryBudget(context);
    if (!budget) {
        return std::nullopt;
    }
    // quantity caps the size; below it, divide only to the lot's places, so
    // the quotient stays small enough to hold. With risk_fraction, also cap
    // the position's notional at 99% of the available / allocated quote
    // balance (kNotionalShare).
    Decimal size = mParams.quantity;
    const Decimal notional_price = entry.Abs();
    const bool capped_by_budget =
        budget->risk < mParams.quantity * distance ||
        (budget->max_notional &&
         *budget->max_notional < mParams.quantity * notional_price);
    if (capped_by_budget) {
        const int places =
            info->lot_size.Sign() > 0 ? info->lot_size.Normalized().Scale() : 8;
        if (budget->risk < size * distance) {
            size = Decimal::Divide(budget->risk, distance, places,
                                   Rounding::kDown);
        }
        if (budget->max_notional && notional_price.Sign() > 0 &&
            *budget->max_notional < size * notional_price) {
            size = Decimal::Divide(*budget->max_notional, notional_price,
                                   places, Rounding::kDown);
        }
        if (info->lot_size.Sign() > 0) {
            size = size.RoundToIncrement(info->lot_size, Rounding::kDown);
        }
    }
    size = size.Normalized();
    if (size.Sign() <= 0 || size < info->min_order_size ||
        (info->min_notional.Sign() > 0 &&
         size * notional_price < info->min_notional)) {
        Log(context).Info(
            "entry of {} to risk {} with the stop {} away is under the venue's "
            "minimum; no entry",
            size.ToString(), budget->risk.ToString(), distance.ToString());
        return std::nullopt;
    }
    return size;
}

void Breakout::Arm(Context& context, const Levels& levels) {
    const auto size = EntrySize(context, levels.trigger, levels.stop);
    if (!size) {
        return;
    }
    types::OrderRequest request;
    request.symbol = mParams.symbol;
    request.side = Side::kBuy;
    request.type = types::OrderType::kStop;
    request.quantity = *size;
    request.stop_price = levels.trigger;
    const auto sub =
        PlaceEntry(context, request, "entry stop", levels, Due::kStop);
    if (sub.outcome == SubmitOutcome::kRefused) {
        return;
    }
    mLateEntry.reset();
    mDisarmOnAdopt = false;
    mEntryQuantity = *size;
    mDue = Due::kStop;
    mLevels = levels;
    mState = State::kArmed;
    mBarsLeft = mParams.arm_bars;
    if (sub.outcome == SubmitOutcome::kUnanswered) {
        mEntryId.clear();
        mUnansweredEntry =
            UnansweredEntry{levels,     *size,
                            Due::kStop, mSide.Short(),
                            mReversal,  sub.client_order_id,
                            mTrade,     mClosingSession || mFlattenTrade};
        Log(context).Warn(
            "entry stop got no answer; waiting for the venue before arming "
            "another");
        return;
    }
    mUnansweredEntry.reset();
    mEntryId = sub.ack->order_id;
    Log(context).Info(
        "armed: {} {} on a stop at {} (order {}); stop {}, "
        "for {} bar{}",
        mSide.Name(), size->ToString(), Price(levels.trigger), mEntryId,
        Price(levels.stop), mParams.arm_bars, mParams.arm_bars == 1 ? "" : "s");
}

std::size_t Breakout::ClosesNeeded() const {
    return mParams.confirm == BreakoutParams::Confirm::kCloses
               ? mParams.confirm_closes
               : 1;
}

void Breakout::ArmThrowback(Context& context) {
    const auto size = EntrySize(context, mLevels->high, mLevels->stop);
    if (!size) {
        mLevels.reset();
        mState = State::kFlat;
        return;
    }
    types::OrderRequest request;
    request.symbol = mParams.symbol;
    request.side = Side::kBuy;
    request.type = types::OrderType::kLimit;
    request.quantity = *size;
    request.limit_price = mLevels->high;
    // Only ever a maker: if the price is already back at the level, the
    // venue refuses it rather than buying at market (Kraken usually accepts it
    // and reports it refused at the next poll), and the setup is dropped (the
    // throwback came and went; on daily bars, an open below the level), where a
    // buy-stop would be placed again.
    request.post_only = true;
    const auto sub = PlaceEntry(context, request, "throwback limit", *mLevels,
                                Due::kThrowback);
    if (sub.outcome == SubmitOutcome::kRefused) {
        mLevels.reset();
        mState = State::kFlat;
        return;
    }
    mLateEntry.reset();
    mDisarmOnAdopt = false;
    mDue = Due::kThrowback;
    mEntryQuantity = *size;
    mState = State::kArmed;
    mBarsLeft = mParams.throwback_bars;
    if (sub.outcome == SubmitOutcome::kUnanswered) {
        mEntryId.clear();
        mUnansweredEntry =
            UnansweredEntry{*mLevels,        *size,
                            Due::kThrowback, mSide.Short(),
                            mReversal,       sub.client_order_id,
                            mTrade,          mClosingSession || mFlattenTrade};
        Log(context).Warn(
            "throwback limit got no answer; waiting for the venue");
        return;
    }
    mUnansweredEntry.reset();
    mEntryId = sub.ack->order_id;
    Log(context).Info("throwback limit at {}", Price(mLevels->high));
}

void Breakout::EnterAtMarket(Context& context,
                             std::optional<Decimal> reference_price) {
    // Sized from `reference_price` (on a reversal, the stop fill that just
    // traded), or else the last close, the nearest price to the fill there is.
    const auto bars = Bars(context);
    const Decimal price = reference_price ? *reference_price
                          : bars.empty()  ? mLevels->trigger
                                          : bars.back().close;
    const auto size = EntrySize(context, price, mLevels->stop);
    if (!size) {
        return;
    }
    types::OrderRequest request;
    request.symbol = mParams.symbol;
    request.side = Side::kBuy;
    request.type = types::OrderType::kMarket;
    request.quantity = *size;
    const auto sub =
        PlaceEntry(context, request, "entry", *mLevels, Due::kMarket);
    if (sub.outcome == SubmitOutcome::kRefused) {
        return;
    }
    mLateEntry.reset();
    mDisarmOnAdopt = false;
    mEntryQuantity = *size;
    mState = State::kEntering;
    if (sub.outcome == SubmitOutcome::kUnanswered) {
        mEntryId.clear();
        mUnansweredEntry =
            UnansweredEntry{*mLevels,     *size,
                            Due::kMarket, mSide.Short(),
                            mReversal,    sub.client_order_id,
                            mTrade,       mClosingSession || mFlattenTrade};
        Log(context).Warn("market entry got no answer; waiting for the venue");
        return;
    }
    mUnansweredEntry.reset();
    mEntryId = sub.ack->order_id;
}

void Breakout::GoLong(Context& context, bool protect) {
    if (DropDustToFlat(context)) {
        return;
    }
    if (mClosingSession) {
        mFlattenTrade = true;
    }
    mState = State::kLong;
    mExitDue = mFlattenTrade ? "session closing" : nullptr;
    mBarsHeld = 0;
    mEntryId.clear();
    mUnansweredEntry.reset();
    mLateEntry.reset();
    mDisarmOnAdopt = false;
    mTarget.reset();
    mRisk = mEntryPrice - mLevels->stop;
    mFirstStop = mLevels->stop;
    mStopMoved = false;
    mTargetHit = false;
    mTargetRefused = false;
    if (mParams.target_multiple.Sign() > 0) {
        mTarget = mEntryPrice + mParams.target_multiple * mLevels->height;
    }
    Log(context).Info("{} {} at {}; stop {}, target {}", mSide.Name(),
                      mHeld.ToString(), Price(mEntryPrice),
                      Price(mLevels->stop),
                      mTarget ? Price(*mTarget) : std::string("none"));
    if (!protect) {
        return;
    }
    if (mFlattenTrade && context.MarketOpen()) {
        Exit(context, std::exchange(mExitDue, nullptr));
        return;
    }
    PlaceStop(context);
}

void Breakout::GoFlat() {
    ++mTrade;
    mState = State::kFlat;
    mSide.SetShort(mParams.direction == BreakoutParams::Direction::kShort);
    mReversal = false;
    mFlattenTrade = false;
    mStopMoved = false;
    mExitDue = nullptr;
    mLevels.reset();
    mTarget.reset();
    mEntryFilled = Decimal();
    mBaseFeePaid = false;
    mEntryId.clear();
    mStopId.clear();
    mExitId.clear();
    mExitRemaining = Decimal();
    mTargetId.clear();
    mClosers.clear();
    mUnansweredEntry.reset();
    mDisarmOnAdopt = false;
    mUnansweredCloser = UnansweredCloser::kNone;
    mUnansweredExit = false;
    mReconcileFailures = 0;
    mTargetHit = false;
    mTargetRefused = false;
    mTargetAtOpen = false;
    mExitPartFilled = false;
    mExitClosedInPlace.reset();
    mUnansweredExitBars = 0;
}

void Breakout::CancelOther(Context& context, std::string& id,
                           const char* what) {
    if (id.empty()) {
        return;
    }
    const auto cancelled = context.Venue().CancelOrder(id);
    if (!cancelled) {
        // Still live, perhaps: kept, so its cancel is retried and its fill
        // recognised.
        Log(context).Error("cannot cancel the {} {}: {}; trying again each bar",
                           what, id, cancelled.error().ToString());
        AddStray(id);
    } else if (*cancelled == trading::CancelOutcome::kAlreadyFilled) {
        Log(context).Error("the {} {} filled too: sold more than was held",
                           what, id);
        AddStray(id);  // its fill is still on the way
    }
    id.clear();
}

void Breakout::AddStray(const std::string& id) {
    if (!id.empty() &&
        std::ranges::find(mStrays, id, &Stray::id) == mStrays.end()) {
        mStrays.push_back({id, mTrade});
    }
}

void Breakout::RetryStrays(Context& context) {
    // A day of hourly bars: an error that lasts longer will not clear.
    constexpr std::size_t kMaxTries = 24;
    std::erase_if(mStrays, [&](Stray& stray) {
        if (stray.answered) {
            return true;  // a bar has passed for its fill to arrive
        }
        const auto cancelled = context.Venue().CancelOrder(stray.id);
        if (cancelled ||
            cancelled.error().category == types::ErrorCategory::kNotFound) {
            stray.answered = true;
            return false;
        }
        if (++stray.tries >= kMaxTries) {
            Log(context).Error("giving up cancelling {} after {} tries: {}",
                               stray.id, stray.tries,
                               cancelled.error().ToString());
            return true;
        }
        Log(context).Warn("still cannot cancel {}: {}", stray.id,
                          cancelled.error().ToString());
        return false;
    });
}

Breakout::ReconcileOutcome Breakout::ReconcileUnansweredClosers(
    Context& context, bool for_stop, bool known_held) {
    if (mUnansweredCloser == UnansweredCloser::kNone && !mUnansweredExit) {
        return ReconcileOutcome::kClear;
    }
    if (context.Venue().ClosingPosition(mParams.symbol)) {
        // The risk gate's own close is among the open orders, and would be
        // taken for the unanswered one and adopted or cancelled: the open
        // orders are looked at once its close is over.
        return ReconcileOutcome::kDeferred;
    }
    auto open = context.Venue().GetOpenOrders();
    if (!open) {
        // Never fall back to placing blindly: on a margin or paper-short venue
        // a live unanswered closer would create a double sell / cover.
        Log(context).Error(
            "cannot read open orders after an unanswered closing order "
            "(attempt {}): {}; still unprotected",
            ++mReconcileFailures, open.error().ToString());
        return ReconcileOutcome::kDeferred;
    }
    mReconcileFailures = 0;

    // Kestrel owns all orders on its configured symbols (docs/running.md), so
    // any active closing-side order on mParams.symbol that is not already
    // tracked here came from the unanswered call (or an external intervention)
    // and is adopted if it matches, or cancelled before placing another.
    const Side close_side = mSide.OrderSide(Side::kSell);
    std::vector<const types::OrderStatus*> untracked;
    for (const auto& order : *open) {
        if (order.symbol != mParams.symbol || !types::IsActive(order.state) ||
            order.side != close_side) {
            continue;
        }
        if (order.order_id == mEntryId || order.order_id == mStopId ||
            order.order_id == mTargetId || order.order_id == mExitId ||
            std::ranges::find(mStrays, order.order_id, &Stray::id) !=
                mStrays.end()) {
            continue;
        }
        untracked.push_back(&order);
    }

    std::optional<Holding> cached_holding;
    const auto get_holding = [&]() {
        if (!cached_holding) {
            cached_holding = known_held ? Holding::kHeld : StillHeld(context);
        }
        return *cached_holding;
    };

    const auto settle_unanswered_exit = [&]() -> ReconcileOutcome {
        if (!mUnansweredExit) {
            return ReconcileOutcome::kClear;
        }
        const Holding holding = get_holding();
        if (holding == Holding::kSold) {
            CancelOther(context, mStopId, "protective stop");
            CancelOther(context, mTargetId, "target");
            mExitId.clear();
            mExitRemaining = Decimal();
            mExitPartFilled = false;
            mUnansweredExitBars = 0;
            mState = State::kExiting;
            mUnansweredCloser = UnansweredCloser::kNone;
            mUnansweredExit = false;
            Log(context).Warn(
                "unanswered exit already filled on the venue; waiting for its "
                "fill");
            return ReconcileOutcome::kDeferred;
        }
        if (for_stop) {
            // Putting a stop back while an unanswered exit is still pending
            // (from Exit, OnOrderUpdate, MoveStop or a late entry fill): keep
            // mUnansweredExit set for the exit's retry, and never rest a stop
            // on a short, past the stop, or when the holding is unknown.
            const auto bars = Bars(context);
            const bool through =
                !bars.empty() && bars.back().close <= mLevels->stop;
            if (mSide.Short() || through || holding != Holding::kHeld) {
                return ReconcileOutcome::kDeferred;
            }
            return ReconcileOutcome::kClear;
        }
        if (!context.MarketOpen()) {
            return ReconcileOutcome::kDeferred;
        }
        mUnansweredExit = false;
        return ReconcileOutcome::kClear;
    };

    if (untracked.empty()) {
        mUnansweredCloser = UnansweredCloser::kNone;
        return settle_unanswered_exit();
    }

    Decimal expected_quantity = RoundDownToLot(context, mParams.symbol, mHeld);
    if (expected_quantity.Sign() <= 0) {
        expected_quantity = mHeld;
    }
    const auto matches_held = [&](const types::OrderStatus& order) {
        return order.quantity == expected_quantity ||
               order.quantity - order.filled_quantity == expected_quantity;
    };

    // An unanswered market exit still working (e.g. queued on the venue) moves
    // us into kExiting without sending a second sell.
    if (mUnansweredExit) {
        const types::OrderStatus* exit = nullptr;
        bool other_market = false;
        for (const auto* order : untracked) {
            if (order->type == types::OrderType::kMarket) {
                if (!exit && matches_held(*order)) {
                    exit = order;
                } else {
                    other_market = true;
                }
            }
        }
        if (exit && !other_market) {
            // A stop put back while the exit was unanswered must not sell too.
            CancelOther(context, mStopId, "protective stop");
            CancelOther(context, mTargetId, "target");
            for (const auto* order : untracked) {
                if (order != exit) {
                    std::string id = order->order_id;
                    CancelOther(context, id,
                                order->type == types::OrderType::kLimit
                                    ? "target"
                                    : "protective stop");
                }
            }
            context.TrackOrder(*exit);
            mExitId = exit->order_id;
            mExitRemaining = expected_quantity;
            mExitPartFilled = false;
            mClosers[mExitId] = "the exit";
            mExitDue = nullptr;
            mState = State::kExiting;
            mUnansweredCloser = UnansweredCloser::kNone;
            mUnansweredExit = false;
            Log(context).Warn("adopted unanswered exit {}", mExitId);
            return ReconcileOutcome::kDeferred;
        }
    }

    // A lone matching stop leg (from a plain stop, or an OCO whose target leg
    // did not rest) already protects the position: adopt it rather than cancel
    // a working stop, unless an unanswered exit already sold the position.
    if (mUnansweredCloser != UnansweredCloser::kNone && untracked.size() == 1 &&
        untracked[0]->type == types::OrderType::kStop &&
        matches_held(*untracked[0]) &&
        (!mUnansweredExit || get_holding() != Holding::kSold)) {
        const auto& stop = *untracked[0];
        context.TrackOrder(stop);
        mStopId = stop.order_id;
        mClosers[mStopId] = "the protective stop";
        if (mLevels &&
            (!stop.stop_price || *stop.stop_price != Mirror(mLevels->stop))) {
            mStopMoved = true;
        }
        if (mUnansweredCloser == UnansweredCloser::kOco) {
            mTargetRefused = true;
        }
        mUnansweredCloser = UnansweredCloser::kNone;
        Log(context).Warn("adopted unanswered protective stop {}", mStopId);
        return settle_unanswered_exit();
    }

    if (mUnansweredCloser == UnansweredCloser::kOco && untracked.size() == 2 &&
        (!mUnansweredExit || get_holding() != Holding::kSold)) {
        const types::OrderStatus* limit = nullptr;
        const types::OrderStatus* stop = nullptr;
        for (const auto* order : untracked) {
            if (order->type == types::OrderType::kLimit) {
                limit = order;
            } else if (order->type == types::OrderType::kStop) {
                stop = order;
            }
        }
        if (limit && stop && limit->oco_id == stop->oco_id &&
            limit->filled_quantity.IsZero() && stop->filled_quantity.IsZero() &&
            limit->quantity == expected_quantity &&
            stop->quantity == expected_quantity) {
            context.TrackOrder(*limit);
            context.TrackOrder(*stop);
            mTargetId = limit->order_id;
            mStopId = stop->order_id;
            mClosers[mTargetId] = "the target";
            mClosers[mStopId] = "the protective stop";
            if (mLevels && (!stop->stop_price ||
                            *stop->stop_price != Mirror(mLevels->stop))) {
                mStopMoved = true;
            }
            mUnansweredCloser = UnansweredCloser::kNone;
            Log(context).Warn(
                "adopted unanswered target {} and protective stop {}",
                mTargetId, mStopId);
            return settle_unanswered_exit();
        }
    }

    // While the market is closed no replacement can be placed, so leave any
    // non-matching protection resting until OnSessionOpen can replace it —
    // unless an unanswered exit already sold the position, in which case any
    // resting order on the closing side must come down now.
    if (!context.MarketOpen() &&
        (!mUnansweredExit || get_holding() != Holding::kSold)) {
        return ReconcileOutcome::kDeferred;
    }

    // Open orders from the unanswered call cannot serve as-is (a lone target
    // leg without a stop, a partly filled target, an old size after a late
    // entry fill, or a stop left behind after an unanswered exit filled):
    // cancel them before placing anything new.
    bool cleared = true;
    for (const auto* order : untracked) {
        mClosers.try_emplace(
            order->order_id,
            order->type == types::OrderType::kLimit    ? "the target"
            : order->type == types::OrderType::kMarket ? "the exit"
                                                       : "the protective stop");
        const auto cancelled = context.Venue().CancelOrder(order->order_id);
        if (!cancelled) {
            if (cancelled.error().category != types::ErrorCategory::kNotFound) {
                Log(context).Warn(
                    "cannot cancel unanswered order {}: {}; waiting for the "
                    "next bar",
                    order->order_id, cancelled.error().ToString());
                cleared = false;
            }
            continue;
        }
        if (*cancelled == trading::CancelOutcome::kAlreadyFilled) {
            Log(context).Info(
                "unanswered order {} filled before it could be cancelled",
                order->order_id);
            cleared = false;
        } else {
            Log(context).Warn("cancelled unanswered {} {}",
                              types::ToString(order->type), order->order_id);
        }
    }
    if (!cleared) {
        return ReconcileOutcome::kDeferred;
    }
    mUnansweredCloser = UnansweredCloser::kNone;
    return settle_unanswered_exit();
}

Breakout::StopPlacement Breakout::PlaceStop(Context& context, bool known_held) {
    if (ReconcileUnansweredClosers(context, true, known_held) !=
        ReconcileOutcome::kClear) {
        return StopPlacement::kDeferred;
    }
    if (!mStopId.empty()) {
        // Adopted above. If mStopMoved is set (stop_price differed, or
        // RaiseStop moved the level while GetOpenOrders was down), MoveStop
        // cancels mStopId and calls PlaceStop once with mUnansweredCloser ==
        // kNone and mStopId empty, so this cannot recurse further.
        if (mStopMoved && context.MarketOpen()) {
            MoveStop(context);
        }
        return StopPlacement::kPlaced;
    }
    if (DropDustToFlat(context)) {
        return StopPlacement::kPlaced;
    }
    if (!context.MarketOpen()) {
        // Every order is refused while closed (SessionGatedVenue): the
        // stop, or a due exit instead, goes at the open (OnSessionOpen).
        Log(context).Warn(
            "the market is closed: {} held without a protective stop until "
            "the open",
            mHeld.ToString());
        return StopPlacement::kDeferred;
    }
    if (context.Venue().ClosingPosition(mParams.symbol)) {
        // The risk gate is closing the position and refuses a stop beside its
        // own order: the stop goes back on the next bar, if the close leaves
        // anything held.
        Log(context).Warn(
            "the risk gate is closing the position: {} held without a "
            "protective stop until its order is done",
            mHeld.ToString());
        return StopPlacement::kDeferred;
    }
    mStopMoved = false;  // placed at mLevels->stop, or retried next bar
    const Decimal quantity = ClosingQuantity(context);
    // With an exit due or the target partly hit, the stop rests alone: a
    // pair's target would only be cancelled by the exit.
    if (mParams.resting_target && mTarget && !mNoOco && !mTargetRefused &&
        !mExitDue && !mTargetHit) {
        types::OcoRequest pair;
        pair.symbol = mParams.symbol;
        pair.side = mSide.OrderSide(Side::kSell);
        pair.quantity = quantity;
        pair.limit_price = Mirror(*mTarget);
        pair.stop_price = Mirror(mLevels->stop);
        auto ack = context.Venue().PlaceOco(pair);
        if (ack && types::IsActive(ack->limit.state) &&
            types::IsActive(ack->stop.state)) {
            mStopId = ack->stop.order_id;
            mTargetId = ack->limit.order_id;
            mClosers[mStopId] = "the protective stop";
            mClosers[mTargetId] = "the target";
            return StopPlacement::kPlaced;
        }
        if (ack && ack->stop.state == OrderState::kFilled) {
            // Through the stop already: as a stop alone that fills at once.
            mStopId = ack->stop.order_id;
            mClosers[mStopId] = "the protective stop";
            return StopPlacement::kPlaced;
        }
        if (ack) {
            // One leg closed at once: take the other down (cancelling either
            // cancels both) and try again on the next bar. A stop that sold
            // at once makes us flat by its fill.
            Log(context).Error(
                "the target and stop came back {} and {}; trying again on the "
                "next bar",
                types::ToString(ack->limit.state),
                types::ToString(ack->stop.state));
            for (const auto* leg : {&ack->limit, &ack->stop}) {
                if (types::IsActive(leg->state)) {
                    std::string id = leg->order_id;
                    CancelOther(context, id, "half-placed pair");
                }
            }
            return StopPlacement::kDeferred;
        }
        const auto& error = ack.error();
        const bool unanswered = MayHavePlaced(context.Venue(), error);
        if (unanswered || error.category == types::ErrorCategory::kRateLimit) {
            if (unanswered) {
                mUnansweredCloser = UnansweredCloser::kOco;
            }
            // It may have been placed, or may be next time: not a second
            // sell beside it now.
            Log(context).Error(
                "the target and stop failed: {}; unprotected until the next "
                "bar",
                error.ToString());
            return StopPlacement::kDeferred;
        }
        if (error.category == types::ErrorCategory::kNotImplemented) {
            Log(context).Warn(
                "{} cannot rest the target with the stop ({}); selling on a "
                "close past it instead",
                context.Venue().Name(), error.ToString());
            mNoOco = true;
        } else {
            // Refused (the price already past the target, a risk limit the
            // pair's two orders break): the stop alone, the close the target.
            Log(context).Warn(
                "the target {} cannot rest with the stop: {}; selling on a "
                "close past it instead",
                Price(*mTarget), error.ToString());
            mTargetRefused = true;
        }
    }
    types::OrderRequest request;
    request.symbol = mParams.symbol;
    request.side = Side::kSell;
    request.type = types::OrderType::kStop;
    request.quantity = quantity;
    request.stop_price = mLevels->stop;
    auto ack = context.Venue().PlaceOrder(ToVenueTerms(request));
    if (!ack) {
        Log(context).Warn("protective stop failed: {}", ack.error().ToString());
        Log(context).Error("held without a protective stop");
        if (MayHavePlaced(context.Venue(), ack.error())) {
            mUnansweredCloser = UnansweredCloser::kStop;
            return StopPlacement::kDeferred;
        }
        if (ack.error().category == types::ErrorCategory::kRateLimit) {
            return StopPlacement::kDeferred;
        }
        return StopPlacement::kRefused;
    }
    if (ClosedUnfilled(ack->state)) {
        Log(context).Warn("protective stop closed without a fill: {}",
                          types::ToString(ack->state));
        Log(context).Error("held without a protective stop");
        return StopPlacement::kRefused;
    }
    mStopId = ack->order_id;
    mClosers[mStopId] = "the protective stop";
    return StopPlacement::kPlaced;
}

bool Breakout::VolumeConfirms(Context& context, const types::Bar& bar) const {
    if (mParams.volume_ratio.Sign() <= 0) {
        return true;
    }
    const auto bars = context.Bars(mParams.symbol, mParams.timeframe);
    const std::size_t n = mParams.volume_bars;
    if (bars.size() < n + 1) {
        return false;
    }
    Decimal total;
    for (std::size_t i = bars.size() - 1 - n; i < bars.size() - 1; ++i) {
        total += bars[i].volume;
    }
    const Decimal average =
        Decimal::Divide(total, Decimal::FromInt(static_cast<std::int64_t>(n)),
                        8, Rounding::kNearest);
    // No volume (a source without it, or a dead market) confirms nothing.
    const bool enough =
        average.Sign() > 0 && bar.volume >= mParams.volume_ratio * average;
    if (!enough) {
        Log(context).Info(
            "closed above {} on {} volume, under {}x the average of {}; not "
            "counted",
            Price(mLevels->trigger), bar.volume.Normalized().ToString(),
            mParams.volume_ratio.Normalized().ToString(),
            average.Normalized().ToString());
    }
    return enough;
}

void Breakout::RaiseStop(Context& context, const types::Bar& bar) {
    if (mParams.breakeven_r.Sign() <= 0 && mParams.trail_bars == 0) {
        return;
    }
    auto info = context.SymbolInfo(mParams.symbol);
    if (!info) {
        return;
    }
    const Decimal& tick = info->tick_size;
    Decimal level = mLevels->stop;
    const char* why = nullptr;
    if (mParams.breakeven_r.Sign() > 0 && mRisk.Sign() > 0 &&
        bar.close >= mEntryPrice + mParams.breakeven_r * mRisk) {
        const Decimal even =
            mEntryPrice.RoundToIncrement(tick, Rounding::kDown);
        if (even > level) {
            level = even;
            why = "breakeven";
        }
    }
    if (mParams.trail_bars > 0) {
        const auto bars = Bars(context);
        if (mParams.trail_atr.Sign() > 0) {
            const auto atr = bars.size() >= mParams.trail_bars
                                 ? Atr(bars, mParams.atr_bars)
                                 : std::nullopt;
            if (atr && atr->Sign() > 0) {
                const auto window = bars.last(mParams.trail_bars);
                Decimal highest_close = window.front().close;
                for (const types::Bar& b : window) {
                    highest_close = std::max(highest_close, b.close);
                }
                // Chandelier Exit: highest close less trail_atr ATRs (short:
                // negated lowest close less trail_atr ATRs, so kDown rounds
                // the venue's buy-stop up).
                const Decimal raw = highest_close - mParams.trail_atr * *atr;
                const Decimal trail =
                    raw.RoundToIncrement(tick, Rounding::kDown);
                if (Mirror(trail).Sign() > 0 && trail > level &&
                    trail < bar.close) {
                    level = trail;
                    why = "trailing";
                }
            }
        } else if (const auto range = RangeOf(bars, mParams.trail_bars)) {
            const Decimal& low = range->low;
            const Decimal buffer = types::FromBps(mParams.stop_buffer_bps);
            const Decimal trail = (low - low.Abs() * buffer)
                                      .RoundToIncrement(tick, Rounding::kDown);
            if (trail > level) {
                level = trail;
                why = "trailing";
            }
        }
    }
    // A sell-stop at or above the price would sell at once.
    if (why && level < bar.close) {
        Log(context).Info("stop {} from {} to {} ({})",
                          mSide.Short() ? "lowered" : "raised",
                          Price(mLevels->stop), Price(level), why);
        mLevels->stop = level;
        mStopMoved = true;
    }
}

void Breakout::MoveStop(Context& context) {
    if (mStopId.empty()) {
        PlaceStop(context);
        return;
    }
    const auto cancelled = context.Venue().CancelOrder(mStopId);
    if (!cancelled) {
        // The old stop still protects; try again on the next bar.
        Log(context).Warn("cannot cancel the protective stop {} to move it: {}",
                          mStopId, cancelled.error().ToString());
        return;
    }
    if (*cancelled == trading::CancelOutcome::kAlreadyFilled) {
        return;  // it sold first; its fill makes us flat
    }
    if (*cancelled == trading::CancelOutcome::kAlreadyClosed &&
        !mTargetId.empty()) {
        return;  // the target sold first; its updates settle it
    }
    mStopId.clear();
    mTargetId.clear();  // cancelled with its stop
    if (PlaceStop(context) == StopPlacement::kRefused) {
        // Refused: most likely the price is already through it (an open
        // gapping below a stop raised on the close), where a venue refuses a
        // sell-stop. The raised stop said to be out: sell at market.
        Exit(context, "the raised stop was refused");
    }
}

void Breakout::Exit(Context& context, const char* why) {
    if (ReconcileUnansweredClosers(context) != ReconcileOutcome::kClear) {
        if (mState == State::kLong) {
            mExitDue = why;
            Log(context).Error(
                "exit ({}) deferred until unanswered orders settle", why);
        }
        return;
    }
    if (context.Venue().ClosingPosition(mParams.symbol)) {
        // The risk gate is closing the position and refuses another order
        // that would: this exit goes on the next bar, if the close leaves
        // anything held.
        if (mState == State::kLong) {
            mExitDue = why;
            Log(context).Warn(
                "exit ({}) deferred: the risk gate is closing the position",
                why);
        }
        return;
    }
    if (!mStopId.empty()) {
        const auto cancelled = context.Venue().CancelOrder(mStopId);
        if (cancelled && *cancelled == trading::CancelOutcome::kAlreadyFilled) {
            return;  // the stop got there first; its fill makes us flat
        }
        if (!cancelled) {
            mExitDue = why;
            Log(context).Error(
                "cannot cancel the protective stop {} to exit ({}): {}; trying "
                "again on the next bar",
                mStopId, why, cancelled.error().ToString());
            return;  // it still protects; try again on the next bar
        }
        if (*cancelled == trading::CancelOutcome::kAlreadyClosed &&
            !mTargetId.empty()) {
            mExitDue = why;
            return;  // the target sold first; its updates settle it
        }
        mStopId.clear();
        mTargetId.clear();  // cancelled with its stop
    }
    if (DropDustToFlat(context)) {
        return;
    }
    types::OrderRequest request;
    request.symbol = mParams.symbol;
    request.side = Side::kSell;
    request.type = types::OrderType::kMarket;
    request.quantity = ClosingQuantity(context);

    const std::size_t trade = mTrade;
    const char* prev_due = std::exchange(mExitDue, nullptr);
    mExitId.clear();
    mExitRemaining = request.quantity;
    mExitPartFilled = false;
    mUnansweredExit = false;
    mExitClosedInPlace.reset();
    mState = State::kExiting;
    struct PlacingGuard {
        bool& flag;
        explicit PlacingGuard(bool& f) : flag(f) { flag = true; }
        ~PlacingGuard() { flag = false; }
    } placing(mPlacingExit);
    Log(context).Info("exit ({})", why);
    auto ack = context.Venue().PlaceOrder(ToVenueTerms(request));
    mPlacingExit = false;
    const auto closed_in_place =
        std::exchange(mExitClosedInPlace, std::nullopt);
    if (mTrade != trade || mState != State::kExiting) {
        return;  // synchronous fill callback already settled the trade
    }
    if (ack && !ClosedUnfilled(ack->state) && !closed_in_place) {
        if (!ack->order_id.empty()) {
            mExitId = ack->order_id;
            mClosers[mExitId] = "the exit";
        }
        mExitRemaining =
            std::min(mExitRemaining, std::min(request.quantity, mHeld));
        if (mExitRemaining.IsZero()) {
            if (mHeld.IsZero() || DropDustToFlat(context)) {
                if (mState != State::kFlat) {
                    GoFlat();
                }
                return;
            }
            mExitId.clear();
            mState = State::kLong;
            if (mClosingSession) {
                mFlattenTrade = true;
            }
            const char* rest_why =
                mFlattenTrade ? "session closing" : "exit, the rest";
            if (context.MarketOpen()) {
                Exit(context, rest_why);
            } else {
                mExitDue = rest_why;
                PlaceStop(context);
            }
        }
        return;
    }
    const std::string closed_id =
        ack && !ack->order_id.empty() ? ack->order_id : mExitId;
    const bool part_filled = mExitRemaining < request.quantity;
    mExitId.clear();
    mExitRemaining = Decimal();
    if (mHeld.IsZero() || DropDustToFlat(context)) {
        if (mState != State::kFlat) {
            GoFlat();
        }
        return;
    }
    mState = State::kLong;
    mExitDue = prev_due;
    if (!ack) {
        Log(context).Warn("exit failed: {}", ack.error().ToString());
        if (MayHavePlaced(context.Venue(), ack.error())) {
            // The market exit may have been placed: try it again on the next
            // bar, after GetOpenOrders and the holding have been checked.
            mUnansweredExit = true;
            mExitDue = why;
            // The stop was cancelled above. Put it back now rather than leave
            // the long bare for a bar, but only where it can protect: not a
            // short (a buy-stop beside a cover that went through opens a
            // long), not past the stop (it would be refused or sell at once),
            // and only while the venue still shows the position (a stop
            // beside a sale that went through would sell short on a margin
            // or allow_short account).
            const auto bars = Bars(context);
            const bool through =
                !bars.empty() && bars.back().close <= mLevels->stop;
            const Holding holding = (mSide.Short() || through)
                                        ? Holding::kUnknown
                                        : StillHeld(context);
            if (holding != Holding::kHeld) {
                if (holding != Holding::kSold) {
                    Log(context).Error(
                        "held without a protective stop until the exit is "
                        "tried again");
                }
                return;
            }
            // PlaceStop checks GetOpenOrders first and adopts the exit if it
            // is still working; otherwise mUnansweredExit stays set for the
            // next bar, even if this stop gets no answer itself.
            PlaceStop(context, true);
            return;
        }
        // Also owed if the risk gate began closing the position as it
        // checked this order, and refused it for that: its close may not
        // sell everything.
        if (ack.error().category == types::ErrorCategory::kRateLimit ||
            mFlattenTrade || context.Venue().ClosingPosition(mParams.symbol)) {
            mExitDue = why;
        }
    } else {
        const OrderState unfilled =
            closed_in_place ? *closed_in_place : ack->state;
        if (part_filled && !closed_id.empty()) {
            Log(context).Warn("exit {} closed: {}; {} still held", closed_id,
                              types::ToString(unfilled), mHeld.ToString());
        } else {
            Log(context).Warn("exit closed without a fill: {}",
                              types::ToString(unfilled));
        }
        if (mFlattenTrade) {
            mExitDue = why;
        }
    }
    if (mState == State::kLong) {
        PlaceStop(context);  // not out: protect it again
    }
}

std::optional<Decimal> Breakout::CurrentPrice(
    Context& context, std::optional<Decimal> hint) const {
    if (hint && hint->Sign() > 0) {
        return hint;
    }
    const auto raw_bars = context.Bars(mParams.symbol, mParams.timeframe);
    if (!raw_bars.empty() && raw_bars.back().close.Sign() > 0) {
        return raw_bars.back().close;
    }
    const Decimal entry = Mirror(mEntryPrice);
    if (entry.Sign() > 0) {
        return entry;
    }
    return std::nullopt;
}

bool Breakout::IsHeldDust(Context& context,
                          std::optional<Decimal> price) const {
    if (mSide.Short() || mHeld.Sign() <= 0) {
        return false;
    }
    auto info = context.SymbolInfo(mParams.symbol);
    if (!info) {
        return false;
    }
    return info->IsDust(mHeld, CurrentPrice(context, price));
}

Decimal Breakout::ClosingQuantity(Context& context) const {
    if (!mSide.Short()) {
        const Decimal rounded = RoundDownToLot(context, mParams.symbol, mHeld);
        if (rounded.Sign() > 0) {
            return rounded;
        }
    }
    return mHeld;
}

bool Breakout::DropDustToFlat(Context& context, std::optional<Decimal> price) {
    if (!IsHeldDust(context, price)) {
        return false;
    }
    CancelOther(context, mStopId, "protective stop");
    CancelOther(context, mTargetId, "target");
    CancelOther(context, mExitId, "exit");
    Log(context).Info("holding {} is dust; treating as flat",
                      mHeld.Normalized().ToString());
    mHeld = Decimal();
    GoFlat();
    return true;
}

Breakout::Holding Breakout::StillHeld(Context& context) const {
    if (mHeld.Sign() <= 0 || IsHeldDust(context)) {
        return Holding::kSold;
    }
    const Decimal expected = ClosingQuantity(context);
    auto positions = context.Venue().GetPositions();
    if (!positions) {
        return Holding::kUnknown;
    }
    auto info = context.SymbolInfo(mParams.symbol);
    const auto mark = CurrentPrice(context);
    for (const auto& position : *positions) {
        if (position.symbol == mParams.symbol) {
            if (mSide.Short()) {
                return position.quantity <= -expected ? Holding::kHeld
                                                      : Holding::kSold;
            }
            if (info && info->IsDust(position.quantity, mark)) {
                return Holding::kSold;
            }
            return position.quantity >= expected ? Holding::kHeld
                                                 : Holding::kSold;
        }
    }
    const auto parts = types::SplitSymbol(mParams.symbol);
    if (!parts) {
        return Holding::kUnknown;
    }
    if (!parts->quote.has_value() || mSide.Short()) {
        // Position-tracked (an equity, or any short): flat positions are
        // omitted by GetPositions(), so no entry means flat.
        return Holding::kSold;
    }
    auto balances = context.Venue().GetBalances();
    if (!balances) {
        return Holding::kUnknown;
    }
    for (const auto& balance : *balances) {
        if (balance.asset == parts->base) {
            if (info && info->IsDust(balance.total, mark)) {
                return Holding::kSold;
            }
            return balance.total >= expected ? Holding::kHeld : Holding::kSold;
        }
    }
    return Holding::kSold;
}

void Breakout::SettlePartFilledExit(Context& context) {
    if (mState != State::kExiting || !mExitId.empty() || !mExitPartFilled ||
        !context.MarketOpen()) {
        return;
    }
    switch (StillHeld(context)) {
        case Holding::kUnknown:
            return;  // retry on the next bar or hook once readable
        case Holding::kSold:
            mExitPartFilled = false;
            return;  // the rest filled too; still waiting for its fill
        case Holding::kHeld:
            mExitPartFilled = false;
            mState = State::kLong;
            if (!mExitDue) {
                mExitDue = "unanswered exit, the rest";
            }
            return;
    }
}

void Breakout::AwaitUnansweredExitFill(Context& context) {
    if (mState != State::kExiting || !mExitId.empty() || mExitPartFilled) {
        return;
    }
    // The fill of an exit that got no answer can fail to come: on Schwab,
    // which has no client order IDs, the runner cannot tell it is this
    // run's and does not deliver it. Wait a couple of bars, then go by the
    // venue's holding rather than wait for good.
    constexpr std::size_t kWaitBars = 2;
    if (++mUnansweredExitBars < kWaitBars) {
        return;
    }
    switch (StillHeld(context)) {
        case Holding::kUnknown:
            return;  // look again next bar
        case Holding::kSold:
            Log(context).Error(
                "the unanswered exit's fill has not arrived after {} bars, "
                "and the venue shows the position gone; treating it as sold",
                mUnansweredExitBars);
            if (mHeld.Sign() > 0 && !IsHeldDust(context)) {
                if (const auto mark = CurrentPrice(context);
                    mark && mark->Sign() > 0) {
                    if (mSide.Short()) {
                        mVolSizer.Budget().NoteBuy(mHeld, *mark);
                    } else {
                        mVolSizer.Budget().NoteSell(mHeld, *mark);
                    }
                }
            }
            mHeld = Decimal();
            GoFlat();
            return;
        case Holding::kHeld:
            Log(context).Error(
                "the unanswered exit's fill has not arrived after {} bars, and "
                "the venue still shows the position; exiting again",
                mUnansweredExitBars);
            mUnansweredExitBars = 0;
            mState = State::kLong;
            if (!mExitDue) {
                mExitDue = "unanswered exit, still held";
            }
            return;
    }
}

void Breakout::Disarm(Context& context) {
    mBarsLeft = 0;  // if this stays armed, the next bar tries again
    if (mEntryId.empty()) {
        return;  // unanswered entry: Disarm runs once OnOrderUpdate adopts it
    }
    const auto cancelled = context.Venue().CancelOrder(mEntryId);
    if (!cancelled) {
        Log(context).Warn("cannot cancel the entry {}: {}", mEntryId,
                          cancelled.error().ToString());
        return;  // it may still fill: stay armed and keep tracking it
    }
    if (*cancelled == trading::CancelOutcome::kAlreadyFilled) {
        return;  // stays armed until the fill arrives
    }
    if (mHeld.Sign() > 0) {
        // Partly filled: hold what was bought, protected like a full entry.
        Log(context).Warn("entry {} closed after filling {} of {}", mEntryId,
                          mHeld.ToString(), mEntryQuantity.ToString());
        GoLong(context);
        return;
    }
    Log(context).Debug("entry {} cancelled unfilled", mEntryId);
    GoFlat();
}

types::OrderRequest Breakout::ToVenueTerms(types::OrderRequest request) const {
    return mSide.Mirror(std::move(request));
}

Submission Breakout::PlaceEntry(Context& context, types::OrderRequest request,
                                const char* what, const Levels& levels,
                                Due due) {
    SaveEntry(context, levels, due);
    return SubmitOrder(context, ToVenueTerms(std::move(request)), what);
}

std::optional<std::string> Breakout::Place(Context& context,
                                           types::OrderRequest request,
                                           const char* what) {
    if (auto ack = Submit(context, ToVenueTerms(std::move(request)), what)) {
        return ack->order_id;
    }
    return std::nullopt;
}

void Breakout::HandleFill(Context& context, const types::Fill& raw) {
    if (raw.symbol != mParams.symbol) {
        return;
    }
    if (const auto stray = std::ranges::find(mStrays, raw.order_id, &Stray::id);
        stray != mStrays.end() && stray->trade != mTrade) {
        Log(context).Error(
            "late fill of {} ({}) from an earlier trade; not counted",
            raw.quantity.ToString(), raw.order_id);
        return;
    }
    bool disarm_after_fill = false;
    if (mUnansweredEntry) {
        const Side expected_side =
            mUnansweredEntry->is_short ? Side::kSell : Side::kBuy;
        if (raw.side == expected_side &&
            (mUnansweredEntry->client_order_id.empty() ||
             raw.client_order_id.empty() ||
             raw.client_order_id == mUnansweredEntry->client_order_id)) {
            disarm_after_fill = (mState == State::kArmed &&
                                 (mDisarmOnAdopt || mBarsLeft == 0)) ||
                                (mState == State::kEntering && mDisarmOnAdopt);
            if (mDisarmOnAdopt && mParams.flatten_at_close) {
                mFlattenTrade = true;
            }
            if (mUnansweredEntry->flatten) {
                mFlattenTrade = true;
            }
            if (!raw.order_id.empty()) {
                mEntryId = raw.order_id;
                mUnansweredEntry.reset();
                mDisarmOnAdopt = false;
            }
            mLateEntry.reset();
        }
    } else if (mLateEntry && mHeld.IsZero() &&
               (mState == State::kFlat || mState == State::kWatching ||
                mState == State::kPending)) {
        const Side expected_side =
            mLateEntry->is_short ? Side::kSell : Side::kBuy;
        if (raw.side == expected_side &&
            (mLateEntry->client_order_id.empty() ||
             raw.client_order_id.empty() ||
             raw.client_order_id == mLateEntry->client_order_id)) {
            UnansweredEntry adopted = *std::exchange(mLateEntry, std::nullopt);
            mSide.SetShort(adopted.is_short);
            mReversal = adopted.is_reversal;
            mLevels = adopted.levels;
            mEntryQuantity = adopted.quantity;
            mDue = adopted.due;
            mEntryId = raw.order_id;
            mEntryFilled = Decimal();
            mBaseFeePaid = false;
            mCloses = 0;
            mBarsLeft = 0;
            mDisarmOnAdopt = false;
            if (mClosingSession || adopted.flatten) {
                mFlattenTrade = true;
            }
            mState = State::kEntering;
            Log(context).Warn(
                "adopting late {} fill of {} (order {}) from unanswered entry",
                mSide.Name(), raw.quantity.ToString(), raw.order_id);
            if (!mEntryId.empty() && raw.quantity.Sign() > 0 &&
                raw.quantity < mEntryQuantity) {
                types::OrderStatus active;
                active.order_id = mEntryId;
                active.client_order_id = raw.client_order_id;
                active.symbol = mParams.symbol;
                active.side = raw.side;
                active.quantity = mEntryQuantity;
                active.filled_quantity = raw.quantity;
                active.state = OrderState::kPartiallyFilled;
                active.created_time = raw.time;
                active.updated_time = raw.time;
                context.TrackOrder(active);
            }
        }
    }
    const types::Fill fill = mSide.Mirror(raw);  // in the trade's terms
    if (fill.side == Side::kBuy) {
        const Decimal received =
            mSide.Short() ? fill.quantity : ReceivedOnBuy(raw, mBaseAsset);
        if (received != fill.quantity) {
            mBaseFeePaid = true;  // a fee in the coin: less held than bought
        }
        if (mState == State::kLong) {
            // A late part of a partly filled entry (its cancel crossed this
            // fill): the stop must cover it too.
            Log(context).Warn("late entry fill of {}; resizing the stop",
                              fill.quantity.ToString());
            NoteQuoteFill(raw);
            mHeld += received;
            mEntryFilled += fill.quantity;
            if (mClosingSession) {
                mFlattenTrade = true;
            }
            if (!context.MarketOpen()) {
                if (mFlattenTrade) {
                    mExitDue = "session closing";
                }
                if (mStopId.empty()) {
                    PlaceStop(context);
                } else {
                    mStopMoved = true;
                }
                return;
            }
            if (mFlattenTrade) {
                Exit(context, "session closing");
                return;
            }
            CancelOther(context, mStopId, "protective stop");
            mTargetId.clear();  // cancelled with its stop
            PlaceStop(context);
            return;
        }
        if (mState == State::kExiting) {
            // A late part of the entry, bought by this trade: counted, though
            // the exit already out was sized before it.
            Log(context).Error("late entry fill of {} ({}) while exiting",
                               fill.quantity.ToString(), fill.order_id);
            NoteQuoteFill(raw);
            mHeld += received;
            mEntryFilled += fill.quantity;
            return;
        }
        if (mState != State::kArmed && mState != State::kEntering) {
            // Not this strategy's trade: counting it would size the next
            // trade's stop and exit for more than that trade bought.
            Log(context).Error(
                "unexpected buy of {} ({}) while {}; not counted",
                fill.quantity.ToString(), fill.order_id, StateName());
            return;
        }
        if (mHeld.Sign() == 0 && mEntryFilled.Sign() == 0) {
            mEntryPrice = fill.price;  // the target is measured from here
            mEntryTime = fill.time;
        }
        mHeld += received;
        NoteQuoteFill(raw);
        mEntryFilled += fill.quantity;
        if (mEntryFilled >= mEntryQuantity) {
            GoLong(context);
        } else if (!mEntryId.empty() &&
                   (mFlattenTrade || mClosingSession ||
                    (mState == State::kArmed &&
                     (disarm_after_fill || mBarsLeft == 0)))) {
            if (mClosingSession) {
                mFlattenTrade = true;
            }
            Disarm(context);
        }
        return;
    }
    const bool selling = mState == State::kLong || mState == State::kExiting;
    if (!selling) {
        Log(context).Error("unexpected sell of {} ({}) while {}",
                           fill.quantity.ToString(), fill.order_id,
                           StateName());
        if (mHeld.Sign() > 0) {
            types::Fill closed = raw;
            closed.quantity = std::min(raw.quantity, mHeld);
            if (closed.quantity < raw.quantity && raw.quantity.Sign() > 0 &&
                raw.fee.Sign() > 0) {
                closed.fee =
                    Decimal::Divide(raw.fee * closed.quantity, raw.quantity, 8,
                                    Rounding::kNearest);
            }
            NoteQuoteFill(closed);
        }
    } else {
        NoteQuoteFill(raw);
    }
    if (mPlacingExit && mExitId.empty() && !raw.order_id.empty() &&
        !mClosers.contains(raw.order_id) &&
        std::ranges::find(mStrays, raw.order_id, &Stray::id) == mStrays.end()) {
        mExitId = raw.order_id;
        mClosers[mExitId] = "the exit";
    }
    mHeld = std::max(mHeld - fill.quantity, Decimal());
    if (!mSide.Short() && FeeInBase(raw, mBaseAsset) && raw.fee.Sign() > 0) {
        mBaseFeePaid = true;
        mHeld = std::max(mHeld - raw.fee, Decimal());
    }
    if (selling && !mSide.Short() && mBaseFeePaid && mHeld.Sign() > 0 &&
        RoundDownToLot(context, mParams.symbol, mHeld).Sign() <= 0) {
        mHeld = Decimal();
    }
    if (mState == State::kExiting && mExitId.empty() && mHeld.Sign() > 0) {
        mExitPartFilled = true;
    }
    if (mState == State::kExiting && !mExitId.empty() &&
        fill.order_id == mExitId) {
        mExitRemaining = std::max(mExitRemaining - fill.quantity, Decimal());
        if (mExitRemaining.IsZero() && mHeld.Sign() > 0) {
            if (IsHeldDust(context, raw.price)) {
                mHeld = Decimal();
            } else if (!mPlacingExit) {
                // A late entry fill arrived while mExitId was out: mExitId has
                // filled in full, leaving the late fill's shares still held.
                mExitId.clear();
                mState = State::kLong;
                if (mClosingSession) {
                    mFlattenTrade = true;
                }
                const char* why =
                    mFlattenTrade ? "session closing" : "exit, the rest";
                if (context.MarketOpen()) {
                    Exit(context, why);
                } else {
                    mExitDue = why;
                    PlaceStop(context);
                }
                return;
            }
        }
    }
    if (!mTargetId.empty() && fill.order_id == mTargetId) {
        const bool first = !std::exchange(mTargetHit, true);
        if (first && mState == State::kLong && mHeld.Sign() > 0) {
            // In part: the price got there, so sell the rest now rather
            // than leave it to a stop sized for the whole (cancelling the
            // target cancels its stop too, on a venue that has not already).
            const auto cancelled = context.Venue().CancelOrder(mTargetId);
            if (cancelled &&
                *cancelled == trading::CancelOutcome::kAlreadyFilled) {
                return;  // it sold the rest too; that fill makes us flat
            }
            mTargetId.clear();
            if (IsHeldDust(context, raw.price)) {
                mHeld = Decimal();
            } else {
                Exit(context, "target, the rest");
                return;
            }
        }
    }
    if (selling && mHeld.Sign() == 0) {
        // Said here, for every way out: a stop or target resting on the
        // venue fills without the strategy having done anything to log.
        const auto closer = mClosers.find(fill.order_id);
        Log(context).Info("{} closed by {} at {}; entered at {}", mSide.Name(),
                          closer != mClosers.end() ? std::string(closer->second)
                                                   : "order " + fill.order_id,
                          Price(fill.price), Price(mEntryPrice));
        // A failed breakout: the stop, never moved, closed all of it.
        const bool reverse =
            mParams.reverse && !mReversal && !mClosingSession &&
            !mFlattenTrade && fill.order_id == mStopId && !mTargetHit &&
            mState == State::kLong && mLevels && mLevels->stop == mFirstStop;
        const std::optional<Levels> failed = mLevels;
        if (reverse) {
            // A cancel acknowledged may still be crossing a fill.
            for (const auto* id : {&mStopId, &mTargetId, &mExitId}) {
                if (*id != fill.order_id) {
                    AddStray(*id);
                }
            }
        }
        // Sold out, by the stop, the target or the exit: the others must not
        // sell too (the exit's cancel of the stop may not have landed yet).
        if (fill.order_id != mStopId) {
            CancelOther(context, mStopId, "protective stop");
        }
        if (fill.order_id != mTargetId) {
            CancelOther(context, mTargetId, "target");
        }
        if (fill.order_id != mExitId) {
            CancelOther(context, mExitId, "exit");
        }
        const Decimal stop_fill_price = fill.price;
        GoFlat();
        if (reverse) {
            Reverse(context, *failed, stop_fill_price);
        }
    }
}

void Breakout::Reverse(Context& context, const Levels& failed,
                       const Decimal& stop_fill_price) {
    auto info = context.SymbolInfo(mParams.symbol);
    if (!info) {
        Log(context).Warn("cannot reverse: no symbol info: {}",
                          info.error().ToString());
        return;
    }
    const Decimal buffer = types::FromBps(mParams.stop_buffer_bps);
    // In the failed trade's terms: beyond the level it broke.
    const Decimal beyond =
        (failed.high + failed.high.Abs() * buffer)
            .RoundToIncrement(info->tick_size, Rounding::kUp);
    // The other way round: the failed trade's prices negated.
    mSide.SetShort(!mSide.Short());
    mReversal = true;
    Levels levels;
    levels.trigger = levels.high = -failed.high;
    levels.stop = -beyond;
    levels.height = failed.height;
    mLevels = levels;
    Log(context).Info("the breakout failed; reversing, {} at market, stop {}",
                      mSide.Name(), Price(levels.stop));
    EnterAtMarket(context, -stop_fill_price);
    if (mState != State::kEntering) {
        GoFlat();  // refused: flat, looking for setups the usual way
    }
}

types::Bar Breakout::Mirror(const types::Bar& bar) const {
    return mSide.Mirror(bar);
}

std::span<const types::Bar> Breakout::Bars(Context& context) const {
    return mSide.Mirror(context.Bars(mParams.symbol, mParams.timeframe));
}

void Breakout::HandleOrderUpdate(Context& context,
                                 const types::OrderStatus& status) {
    if (mUnansweredEntry &&
        (status.symbol.empty() || status.symbol == mParams.symbol) &&
        (status.order_id.empty() ||
         std::ranges::find(mStrays, status.order_id, &Stray::id) ==
             mStrays.end())) {
        const Side expected_side =
            mUnansweredEntry->is_short ? Side::kSell : Side::kBuy;
        if (status.side == expected_side &&
            (mUnansweredEntry->client_order_id.empty() ||
             status.client_order_id.empty() ||
             status.client_order_id == mUnansweredEntry->client_order_id)) {
            if (types::IsActive(status.state)) {
                if (!status.order_id.empty()) {
                    const bool prev_flatten = mUnansweredEntry->flatten;
                    mEntryId = status.order_id;
                    if (status.quantity.Sign() > 0) {
                        mEntryQuantity = status.quantity;
                    }
                    mUnansweredEntry.reset();
                    mLateEntry.reset();
                    if (prev_flatten) {
                        mFlattenTrade = true;
                    }
                    context.TrackOrder(status);
                    Log(context).Info("adopted unanswered entry {} ({})",
                                      mEntryId, types::ToString(status.state));
                    if ((mState == State::kArmed &&
                         (mBarsLeft == 0 || mDisarmOnAdopt)) ||
                        (mState == State::kEntering && mDisarmOnAdopt)) {
                        const bool was_armed = mState == State::kArmed;
                        const bool was_closing =
                            std::exchange(mDisarmOnAdopt, false);
                        if ((was_closing && mParams.flatten_at_close) ||
                            (status.state == OrderState::kPartiallyFilled &&
                             mClosingSession)) {
                            mFlattenTrade = true;
                        }
                        const std::size_t left = mBarsLeft;
                        const auto levels = mLevels;
                        const Due due = mDue;
                        Disarm(context);
                        if (was_armed && was_closing &&
                            mState == State::kFlat && CarriesOver() &&
                            left > 1 && levels) {
                            mLevels = levels;
                            Pend(due, left);
                        }
                    }
                }
                return;
            }
            if (status.state == OrderState::kFilled) {
                const bool prev_flatten = mUnansweredEntry->flatten;
                if (!status.order_id.empty()) {
                    mEntryId = status.order_id;
                }
                if (status.filled_quantity.Sign() > 0) {
                    mEntryQuantity = status.filled_quantity;
                } else if (status.quantity.Sign() > 0) {
                    mEntryQuantity = status.quantity;
                }
                mUnansweredEntry.reset();
                mLateEntry.reset();
                if (prev_flatten || (std::exchange(mDisarmOnAdopt, false) &&
                                     mParams.flatten_at_close)) {
                    mFlattenTrade = true;
                }
                if (mHeld.Sign() > 0 && mEntryFilled >= mEntryQuantity) {
                    GoLong(context);
                } else {
                    mState = State::kEntering;
                }
                return;
            }
            if (ClosedUnfilled(status.state)) {
                UnansweredEntry expired = *mUnansweredEntry;
                mUnansweredEntry.reset();
                if (expired.flatten || (std::exchange(mDisarmOnAdopt, false) &&
                                        mParams.flatten_at_close)) {
                    mFlattenTrade = true;
                }
                expired.flatten =
                    expired.flatten || mFlattenTrade || mClosingSession;
                Log(context).Warn(
                    "unanswered entry {} closed: {}, {} of {} filled",
                    status.order_id.empty() ? std::string_view("unfound")
                                            : std::string_view(status.order_id),
                    types::ToString(status.state), mHeld.ToString(),
                    mEntryQuantity.ToString());
                if (mHeld.Sign() > 0) {
                    mLateEntry.reset();
                    GoLong(context);
                } else {
                    const bool unfound_grace_expiry =
                        status.order_id.empty() &&
                        status.state == OrderState::kExpired;
                    GoFlat();
                    if (unfound_grace_expiry) {
                        expired.trade = mTrade;
                        mLateEntry = std::move(expired);
                    }
                }
                return;
            }
        }
    }
    if (mPlacingExit && mState == State::kExiting &&
        (status.symbol.empty() || status.symbol == mParams.symbol) &&
        status.side == (mSide.OrderSide(Side::kSell)) &&
        (mExitId.empty() ? (!mClosers.contains(status.order_id) &&
                            std::ranges::find(mStrays, status.order_id,
                                              &Stray::id) == mStrays.end())
                         : status.order_id == mExitId)) {
        if (!status.order_id.empty() && mExitId.empty()) {
            mExitId = status.order_id;
            mClosers[mExitId] = "the exit";
        }
        if (ClosedUnfilled(status.state)) {
            mExitClosedInPlace = status.state;
        }
        return;
    }
    if (!ClosedUnfilled(status.state)) {
        return;
    }
    // Orders cancelled on purpose have had their IDs cleared already. The
    // runner delivers an update's fills before its state, so mHeld counts
    // whatever part of the order filled.
    if (!mEntryId.empty() && status.order_id == mEntryId &&
        (mState == State::kArmed || mState == State::kEntering)) {
        Log(context).Warn("entry {} closed: {}, {} of {} filled",
                          status.order_id, types::ToString(status.state),
                          mHeld.ToString(), mEntryQuantity.ToString());
        if (mHeld.Sign() > 0) {
            GoLong(context);  // protect the part bought
        } else {
            GoFlat();
        }
    } else if (!mTargetId.empty() && status.order_id == mTargetId &&
               mState == State::kLong) {
        // The pair closes together: the stop's own update follows.
        mTargetId.clear();
        if (status.state == OrderState::kRejected) {
            mTargetRefused = true;  // the price is past it: the close checks
        }
    } else if (!mStopId.empty() && status.order_id == mStopId &&
               mState == State::kLong) {
        mStopId.clear();
        if (mTargetHit && !mTargetId.empty()) {
            return;  // the target already filled in full; its fills finish it
        }
        if (!mTargetId.empty() && status.state == OrderState::kRejected) {
            mTargetRefused = true;  // the pair was refused: not again
        }
        if (!mTargetId.empty()) {
            // Closed with its target, which may have sold some: take the
            // target down too (if it is still working) before going on.
            const auto cancelled = context.Venue().CancelOrder(mTargetId);
            if (cancelled &&
                *cancelled == trading::CancelOutcome::kAlreadyFilled) {
                mTargetHit = true;
                return;  // the target sold it all; its fill makes us flat
            }
            mTargetId.clear();
        }
        if (mHeld.IsZero() || DropDustToFlat(context)) {
            if (mState != State::kFlat) {
                GoFlat();
            }
            return;
        }
        if (mTargetHit) {
            // The target sold part: the price got there, so sell the rest.
            Exit(context, "target, the rest");
            return;
        }
        if (mExitDue && !mUnansweredExit &&
            mUnansweredCloser == UnansweredCloser::kNone &&
            context.MarketOpen()) {
            Exit(context, std::exchange(mExitDue, nullptr));
            return;
        }
        Log(context).Warn(
            "protective stop {} closed: {}; placing it again for {}",
            status.order_id, types::ToString(status.state), mHeld.ToString());
        PlaceStop(context);
    } else if (!mExitId.empty() && status.order_id == mExitId &&
               mState == State::kExiting) {
        Log(context).Warn("exit {} closed: {}; {} still held", status.order_id,
                          types::ToString(status.state), mHeld.ToString());
        mExitId.clear();
        mExitRemaining = Decimal();
        if (mHeld.IsZero() || DropDustToFlat(context)) {
            if (mState != State::kFlat) {
                GoFlat();
            }
            return;
        }
        mState = State::kLong;
        if (mClosingSession) {
            mFlattenTrade = true;
        }
        if (mFlattenTrade) {
            if (context.MarketOpen()) {
                Exit(context, "session closing");
            } else {
                mExitDue = "session closing";
                PlaceStop(context);
            }
            return;
        }
        PlaceStop(context);
    }
}

void Breakout::HandleSessionOpen(Context& context) {
    mClosingSession = false;
    SettlePartFilledExit(context);
    if (mState == State::kPending) {
        const std::size_t left = mBarsLeft;
        const Levels levels = *mLevels;
        switch (mDue) {
            case Due::kStop:
                Arm(context, levels);
                break;
            case Due::kMarket:
                EnterAtMarket(context);
                break;
            case Due::kThrowback:
                ArmThrowback(context);
                break;
        }
        if (mState == State::kArmed) {
            mBarsLeft = left;
        } else if (mState == State::kPending) {
            GoFlat();  // the order was refused
        }
    } else if (!mEntryId.empty() &&
               ((mState == State::kEntering && mFlattenTrade) ||
                (mState == State::kArmed &&
                 (mFlattenTrade || mBarsLeft == 0)))) {
        Disarm(context);
    } else if (mState == State::kLong) {
        if (ReconcileUnansweredClosers(context) != ReconcileOutcome::kClear) {
            return;
        }
        if (std::exchange(mTargetAtOpen, false) && mStopId.empty() &&
            !mExitDue && TargetPassed(context, kOpenQuoteAge)) {
            mExitDue = "the target, passed by the open";
        }
        if (mStopId.empty() && !mExitDue) {
            // A stop the open has gapped through is refused (see MoveStop):
            // it said to be out, so sell.
            if (PlaceStop(context) == StopPlacement::kRefused) {
                Exit(context, "the stop was refused at the open");
            }
        } else if (mStopMoved && !mExitDue) {
            MoveStop(context);
        }
        if (mExitDue) {
            Exit(context, std::exchange(mExitDue, nullptr));
        }
    }
}

void Breakout::HandleSessionClosing(Context& context) {
    if (mParams.flatten_at_close) {
        mClosingSession = true;
        if (mUnansweredEntry) {
            mUnansweredEntry->flatten = true;
        }
        if (mLateEntry) {
            mLateEntry->flatten = true;
        }
        SettlePartFilledExit(context);
    }
    switch (mState) {
        case State::kArmed: {
            if (mParams.flatten_at_close) {
                mFlattenTrade = true;
            }
            if (mEntryId.empty()) {
                mDisarmOnAdopt = true;
                break;
            }
            const std::size_t left = mBarsLeft;
            const auto levels = mLevels;
            const Due due = mDue;
            Disarm(context);  // not into the next open
            // Daily bars: placed again at the next open while bars remain
            // (the bar closing after this close counts one).
            if (mState == State::kFlat && CarriesOver() && left > 1 && levels) {
                mLevels = levels;
                Pend(due, left);
            }
            break;
        }
        case State::kEntering:
            if (mParams.flatten_at_close) {
                mFlattenTrade = true;
                if (mEntryId.empty()) {
                    mDisarmOnAdopt = true;
                } else {
                    Disarm(context);
                }
            }
            break;
        case State::kWatching:
            // Intraday, a watch does not span the night; daily bars count
            // their closes across sessions.
            if (!CarriesOver()) {
                mState = State::kFlat;
                mLevels.reset();
            }
            break;
        case State::kLong:
            if (mParams.flatten_at_close) {
                mFlattenTrade = true;
                if (context.MarketOpen()) {
                    Exit(context, "session closing");
                } else {
                    mExitDue = "session closing";
                }
            }
            break;
        case State::kExiting:
            if (mParams.flatten_at_close) {
                mFlattenTrade = true;
            }
            break;
        case State::kFlat:
        case State::kPending:
            break;
    }
}

const char* Breakout::StateName() const {
    switch (mState) {
        case State::kFlat:
            return "flat";
        case State::kArmed:
            return "armed";
        case State::kWatching:
            return "watching";
        case State::kEntering:
            return "entering";
        case State::kLong:
            return "long";
        case State::kExiting:
            return "exiting";
        case State::kPending:
            return "pending";
    }
    return "?";
}

}  // namespace kestrel::strategy
