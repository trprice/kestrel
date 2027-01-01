#include "kestrel/strategy/noise_breakout.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>

#include "kestrel/strategy/orders.hpp"
#include "kestrel/strategy/patterns.hpp"
#include "kestrel/types/time.hpp"
#include "kestrel/types/timeframe.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::strategy {

using types::Decimal;
using Change = SingleOrderPosition::Change;

namespace {

// A regular US equity session, for the default warmup only.
constexpr std::chrono::minutes kUsSession{390};

std::chrono::seconds BarLength(types::Timeframe timeframe) {
    const auto length = types::FixedDuration(timeframe);
    if (!length || *length <= std::chrono::seconds(0) ||
        *length >= std::chrono::hours(24)) {
        throw std::invalid_argument(
            "timeframe must be an intraday bar such as 5m");
    }
    return *length;
}

// A stop worked out from an ATR, rounded to 6 places before it is rounded
// to the tick. The ATR is good to 8 places, so a stop that should sit exactly
// on a tick (3.5 ATR(14) is the true ranges' sum over 4, a multiple of
// 0.0625 on NQ's 0.25 ticks) can come out a hair beyond it, and rounding away
// from the price would then move it a whole tick.
Decimal WithoutIndicatorNoise(const Decimal& price) {
    constexpr int kPlaces = 6;
    return price.Scale() > kPlaces
               ? price.Rescale(kPlaces, types::Rounding::kNearest)
               : price;
}

types::Symbol CheckedSymbol(const types::Symbol& symbol) {
    if (auto norm = types::NormalizeSymbol(symbol); !norm) {
        throw std::invalid_argument(norm.error().message);
    }
    return symbol;
}

}  // namespace

std::size_t MinimumNoiseBreakoutWarmup(const NoiseBreakoutParams& params) {
    // Each needs one bar before its window: the SMA's rise, the breakout's
    // signal bar, the ratio's first change and the first true range.
    return std::max({params.sma_bars + 1, params.breakout_bars + 1,
                     params.er_bars + 1, params.atr_bars + 1});
}

std::size_t DefaultNoiseBreakoutWarmup(const NoiseBreakoutParams& params) {
    const auto length = BarLength(params.timeframe);
    const auto per_session = static_cast<std::size_t>(
        (std::chrono::duration_cast<std::chrono::seconds>(kUsSession) + length -
         std::chrono::seconds(1)) /
        length);
    return std::max((params.noise_days + 2) * per_session,
                    MinimumNoiseBreakoutWarmup(params));
}

NoiseBreakout::NoiseBreakout(NoiseBreakoutParams params)
    : mParams(std::move(params)),
      mPosition(CheckedSymbol(mParams.symbol), mParams.quantity) {
    BarLength(mParams.timeframe);
    if (mParams.quantity.IsNegative()) {
        throw std::invalid_argument("quantity cannot be negative");
    }
    if (mParams.risk_per_trade.IsNegative()) {
        throw std::invalid_argument("risk_per_trade cannot be negative");
    }
    if (mParams.risk_per_trade.IsZero() && mParams.quantity.Sign() <= 0) {
        throw std::invalid_argument(
            "quantity must be positive without risk_per_trade");
    }
    if (mParams.sma_bars < 2) {
        throw std::invalid_argument("sma_bars must be at least 2");
    }
    if (mParams.breakout_bars == 0 || mParams.er_bars == 0 ||
        mParams.atr_bars == 0 || mParams.noise_days == 0) {
        throw std::invalid_argument(
            "breakout_bars, er_bars, atr_bars and noise_days must be "
            "positive");
    }
    if (mParams.min_er.IsNegative() || mParams.min_er >= Decimal::FromInt(1)) {
        throw std::invalid_argument("min_er must be from 0 up to (not) 1");
    }
    if (mParams.atr_stop.Sign() <= 0) {
        throw std::invalid_argument("atr_stop must be positive");
    }
    if (mParams.trail_atr.IsNegative()) {
        throw std::invalid_argument("trail_atr cannot be negative");
    }
    if (mParams.entry_before_close_minutes <
        mParams.exit_before_close_minutes) {
        throw std::invalid_argument(
            "entry_before_close_minutes cannot be under "
            "exit_before_close_minutes: entries would come after the exit");
    }
    if (mParams.warmup_bars != 0 &&
        mParams.warmup_bars < MinimumNoiseBreakoutWarmup(mParams)) {
        throw std::invalid_argument(
            "warmup_bars must be at least " +
            std::to_string(MinimumNoiseBreakoutWarmup(mParams)) +
            " for these bar counts (or 0 for the default)");
    }
}

Requirements NoiseBreakout::Needs() const {
    Requirements needs;
    needs.symbols = {mParams.symbol};
    needs.bar_timeframes = {mParams.timeframe};
    needs.state = true;
    needs.warmup_bars = mParams.warmup_bars != 0
                            ? mParams.warmup_bars
                            : DefaultNoiseBreakoutWarmup(mParams);
    return needs;
}

// ---------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------

std::optional<types::MarketHours::Session> NoiseBreakout::SessionAt(
    types::Timestamp t) const {
    return mRegular->SessionContaining(t);
}

bool NoiseBreakout::LaterSessionBegun(
    Context& context, const types::MarketHours::Session& session) const {
    const auto now = context.Now();
    if (const auto regular = SessionAt(now)) {
        return regular->start != session.start;
    }
    // With extended_hours the next one is under way before its regular open.
    const auto trading = context.CurrentOrNextSession();
    return trading && now >= trading->start && session.end <= trading->start;
}

std::span<const types::Bar> NoiseBreakout::SessionBars(
    std::span<const types::Bar> bars) {
    // Sessions are looked up once each, from the newest bar back: a bar
    // inside the session last found needs no lookup.
    std::optional<types::MarketHours::Session> session;
    const auto inside = [&](const types::Bar& bar) {
        if (session && bar.open_time >= session->start &&
            bar.open_time < session->end) {
            return true;
        }
        session = SessionAt(bar.open_time);
        return session.has_value();
    };
    std::size_t first_outside = bars.size();
    for (std::size_t i = bars.size(); i-- > 0;) {
        if (!inside(bars[i])) {
            first_outside = i;
            break;
        }
    }
    if (first_outside == bars.size()) {
        return bars;  // all regular-session bars: no copy
    }
    mSessionBars.clear();
    mSessionBars.reserve(bars.size());
    session.reset();
    for (std::size_t i = bars.size(); i-- > 0;) {
        if (!inside(bars[i])) {
            continue;
        }
        mSessionBars.push_back(bars[i]);
    }
    std::ranges::reverse(mSessionBars);
    return mSessionBars;
}

// ---------------------------------------------------------------------------
// The saved state
// ---------------------------------------------------------------------------

void NoiseBreakout::OnStart(Context& context) {
    mReady = false;
    mInPosition = false;
    // The warmup bars are the current contract's: no roll to skip until the
    // contract changes.
    mContract = context.Contract(mParams.symbol);
    mContractSession = 0;
    mRollSkipsLeft = 0;
    mRollSession = 0;
    mRegular = std::make_shared<types::MarketHours>(context.Hours()->Regular());
    if (mRegular->IsAlwaysOpen()) {
        Log(context).Error(
            "the market has no sessions for a noise area; not trading");
        return;
    }
    StateStore* store = context.State();
    if (!store) {
        mReady = true;  // a backtest, or a run without a database: flat
        return;
    }
    // A state that cannot be read may hide a position: do not trade, rather
    // than start flat and open a second one.
    auto value = store->Load(StateKey());
    if (!value) {
        Log(context).Error("cannot read the saved state ({}); not trading",
                           value.error().ToString());
        return;
    }
    // A saved paper account's position is this strategy's whatever its own
    // saved state says: that can be a fill behind.
    const auto account = ResumedPosition(context, mParams.symbol);
    const Decimal account_held = account ? account->quantity : Decimal();
    if (!*value) {
        if (!account_held.IsZero()) {
            Log(context).Error(
                "the saved account holds {} with no saved trade; not trading",
                account_held.ToString());
            return;
        }
        mReady = true;
        return;
    }
    auto json = util::ParseJson(**value);
    const bool is_object = json && json->is_object();
    bool readable = is_object;
    // A field as a decimal of zero or more (zero when missing).
    const auto decimal = [&](const char* key) {
        if (!readable || !json->contains(key)) {
            return Decimal();
        }
        auto parsed = util::JsonDecimal((*json)[key]);
        if (!parsed || parsed->IsNegative()) {
            readable = false;
            return Decimal();
        }
        return *parsed;
    };
    Decimal held = decimal("held");
    Decimal entry_price = decimal("entry_price");
    const Decimal entry_atr = decimal("entry_atr");
    const Decimal stop = decimal("stop");
    const Decimal best = decimal("best");
    bool is_short = false;
    std::int64_t traded = 0;
    if (readable && json->contains("short")) {
        readable = (*json)["short"].is_boolean();
        is_short = readable && (*json)["short"].get<bool>();
    }
    if (readable && json->contains("traded_session")) {
        const auto& t = (*json)["traded_session"];
        readable = t.is_number_integer() && t.get<std::int64_t>() >= 0;
        traded = readable ? t.get<std::int64_t>() : 0;
    }
    bool entering = false;
    if (readable && json->contains("entering")) {
        readable = (*json)["entering"].is_boolean();
        entering = readable && (*json)["entering"].get<bool>();
    }
    std::optional<types::Timestamp> last_bar;
    if (readable && json->contains("last_bar")) {
        const auto& t = (*json)["last_bar"];
        readable = t.is_number_integer();
        if (readable) {
            last_bar = types::FromEpochSeconds(t.get<std::int64_t>());
        }
    }
    if (!readable) {
        Log(context).Error("the saved state is not readable ({}); not trading",
                           **value);
        return;
    }
    mTradedSession = traded;
    // The entry filled, but the run ended before the trade was saved.
    bool from_entry = false;
    const Decimal saved_held = held;
    if (!account_held.IsZero()) {
        // Nothing of it saved, or only a part before the first bar: the stop
        // follows the price paid, as in OnFill.
        from_entry =
            (held.IsZero() && entering) ||
            (held.Sign() > 0 && best.IsZero() && account_held.Abs() > held);
        if ((held.IsZero() && !entering) ||
            account_held.IsNegative() != is_short) {
            Log(context).Error(
                "the saved account holds {}, which the saved trade ({}) does "
                "not explain; not trading",
                account_held.ToString(), **value);
            return;
        }
        if (account_held.Abs() > held) {
            entry_price = account->average_price;  // more of the entry filled
        }
        held = account_held.Abs();
    }
    if (held.IsZero()) {
        mReady = true;
        return;
    }
    if (!mPosition.Restore(context, held, entry_price, stop, is_short)) {
        return;
    }
    mReady = true;
    if (!mPosition.InPosition()) {
        SyncState(context);  // closed while the run was down
        return;
    }
    const auto warmup = context.Bars(mParams.symbol, mParams.timeframe);
    if (!warmup.empty()) {
        mPosition.NoteReferencePrice(warmup.back().close);
    }
    mInPosition = true;
    mSide = mPosition.Direction();
    mEntryAtr = entry_atr;
    if (mPosition.StopPrice().Sign() > 0) {
        mStop = mSide.Price(mPosition.StopPrice());
    }
    if (best.Sign() > 0) {
        mBest = mSide.Price(best);
    }
    if (from_entry) {
        StopFromEntry(context);
        PlaceStop(context);
        if (!mPosition.InPosition()) {
            return;  // the stop filled as it was placed
        }
    }
    Log(context).Info("took up the {} {} from before the restart, stop {}",
                      mSide.Name(), mPosition.Held().ToString(),
                      mPosition.StopPrice().ToString());
    if (from_entry || mPosition.Held() != saved_held ||
        mPosition.StopPrice() != stop) {
        SyncState(context);
    }
    if (account && context.MarketOpen() && !mPosition.Busy() &&
        FromEarlierSession(context)) {
        Close(context, "held from an earlier session");
        return;
    }
    if (account && last_bar) {
        TrailMissedBars(context, *last_bar);
    }
}

void NoiseBreakout::TrailMissedBars(Context& context, types::Timestamp last) {
    const auto bars =
        SessionBars(context.Bars(mParams.symbol, mParams.timeframe));
    if (bars.empty() || bars.back().open_time <= last || mPosition.Busy() ||
        !context.MarketOpen() || FromEarlierSession(context)) {
        return;  // none missed, or the trade is about to be closed anyway
    }
    for (const auto& bar : bars) {
        if (bar.open_time > last) {
            const Decimal high = mSide.Mirror(bar).high;
            mBest = mBest ? std::max(*mBest, high) : high;
        }
    }
    const types::Bar newest = bars.back();
    Trail(context, bars, newest);
}

void NoiseBreakout::NoteLastBar(Context& context, nlohmann::json& json) const {
    const auto bars = context.Bars(mParams.symbol, mParams.timeframe);
    if (context.AccountState() && !bars.empty()) {
        json["last_bar"] = types::ToEpochSeconds(bars.back().open_time);
    }
}

void NoiseBreakout::SaveEntry(Context& context) {
    StateStore* store = context.State();
    if (!store || !context.AccountState()) {
        return;
    }
    nlohmann::json json = {{"traded_session", mTradedSession},
                           {"entering", true},
                           {"short", mSide.Short()},
                           {"entry_atr", mEntryAtr.Normalized().ToString()}};
    NoteLastBar(context, json);
    auto saved = store->Save(StateKey(), json.dump());
    mStateDirty = !saved;
    if (!saved) {
        Log(context).Warn("cannot save the entry: {}",
                          saved.error().ToString());
    }
}

void NoiseBreakout::SyncState(Context& context) {
    StateStore* store = context.State();
    if (!store || !mReady) {
        return;
    }
    if (context.AccountState() && !mPosition.InPosition() && mPosition.Busy() &&
        mEntryAtr.Sign() > 0) {
        SaveEntry(context);  // still out: it may have filled unseen
        return;
    }
    nlohmann::json json = {{"traded_session", mTradedSession}};
    if (mPosition.InPosition() && mPosition.Held().Sign() > 0) {
        json["held"] = mPosition.Held().Normalized().ToString();
        json["short"] = mSide.Short();
        json["entry_price"] = mPosition.EntryPrice().Normalized().ToString();
        json["entry_atr"] = mEntryAtr.Normalized().ToString();
        json["stop"] = mPosition.StopPrice().Normalized().ToString();
        if (mBest) {
            json["best"] = mSide.Price(*mBest).Normalized().ToString();
        }
        NoteLastBar(context, json);
    }
    auto saved = store->Save(StateKey(), json.dump());
    mStateDirty = !saved;
    if (!saved) {
        Log(context).Warn("cannot save state: {}", saved.error().ToString());
    }
}

// ---------------------------------------------------------------------------
// Bars
// ---------------------------------------------------------------------------

void NoiseBreakout::OnBar(Context& context, const types::Symbol& symbol,
                          types::Timeframe timeframe, const types::Bar& bar) {
    if (!mReady || !mPosition.MatchesSymbol(symbol) ||
        timeframe != mParams.timeframe) {
        return;
    }
    mPosition.NoteReferencePrice(bar.close);
    if (mStateDirty) {
        SyncState(context);
    }
    Apply(context, mPosition.Tick(context));
    const auto session = SessionAt(bar.open_time);
    if (!session) {
        return;  // outside the regular session
    }
    NoteContract(context, *session);
    const auto bar_end = bar.open_time + BarLength(mParams.timeframe);
    if (bar_end + std::chrono::minutes(mParams.exit_before_close_minutes) >=
        session->end) {
        // A bar missed in a disconnect can come sessions later: an earlier
        // session's close says nothing about the one under way.
        mClosing = mClosing || !LaterSessionBegun(context, *session);
    }
    if (mPosition.Busy()) {
        return;
    }
    const auto bars =
        SessionBars(context.Bars(mParams.symbol, mParams.timeframe));
    if (mPosition.InPosition()) {
        if (mClosing) {
            Close(context, "the session's end");
        } else if (types::ToEpochSeconds(session->start) != mTradedSession ||
                   FromEarlierSession(context)) {
            // Intraday only: a trade from an earlier session (busy at the
            // open, or taken up after a restart) is closed once it can be.
            Close(context, "held from an earlier session");
        } else if (mExitDue || mPosition.RetryClose()) {
            Close(context, "an exit to send again");
        } else if (mStop && !mPosition.HasStop() &&
                   mSide.Price(bar.close) <= *mStop) {
            // No stop rests at the venue (refused, say): the close decides.
            Close(context, "the stop, with none resting");
        } else {
            Trail(context, bars, bar);
        }
        return;
    }
    if (!mClosing && context.MarketOpen()) {
        LookForEntry(context, bars, bar, *session);
    }
}

void NoiseBreakout::NoteContract(Context& context,
                                 const types::MarketHours::Session& session) {
    const std::int64_t session_id = types::ToEpochSeconds(session.start);
    if (session_id == mContractSession) {
        return;  // looked once a session, at its first bar
    }
    mContractSession = session_id;
    const auto now = context.Contract(mParams.symbol);
    if (!now.empty() && !mContract.empty() && now != mContract) {
        mRollSkipsLeft = 2;
        Log(context).Info(
            "{} rolled from {} to {}: no entry this session or the next (as "
            "the tested rule; the indicators still hold the old contract's "
            "bars)",
            mParams.symbol, mContract, now);
    }
    if (!now.empty()) {
        mContract = now;
    }
    if (mRollSkipsLeft > 0) {
        --mRollSkipsLeft;
        mRollSession = session_id;
    }
}

void NoiseBreakout::LookForEntry(Context& context,
                                 std::span<const types::Bar> bars,
                                 const types::Bar& bar,
                                 const types::MarketHours::Session& session) {
    const std::int64_t session_id = types::ToEpochSeconds(session.start);
    if (mTradedSession == session_id || mRollSession == session_id ||
        bars.empty() || bars.back().open_time != bar.open_time) {
        return;
    }
    const auto bar_end = bar.open_time + BarLength(mParams.timeframe);
    if (bar_end < session.start +
                      std::chrono::minutes(mParams.entry_after_open_minutes) ||
        bar_end > session.end - std::chrono::minutes(
                                    mParams.entry_before_close_minutes)) {
        return;
    }
    const auto sma = Sma(bars, mParams.sma_bars);
    const auto sma_before = Sma(bars, mParams.sma_bars, 1);
    const auto before =
        RangeOf(bars.first(bars.size() - 1), mParams.breakout_bars);
    const auto er = EfficiencyRatio(bars, mParams.er_bars);
    const auto atr = SimpleAtr(bars, mParams.atr_bars);
    if (!sma || !sma_before || !before || !er || !atr) {
        return;
    }
    const auto noise = NoiseAreaOf(bars, *mRegular, mParams.noise_days);
    if (!noise) {
        if (!mWarnedWarmup) {
            mWarnedWarmup = true;
            Log(context).Warn(
                "no noise area: today's opening bar is missing, or the last "
                "{} bars hold fewer than {} sessions with this bar (raise "
                "warmup_bars)",
                Needs().warmup_bars, mParams.noise_days);
        }
        return;
    }
    const Decimal& close = bar.close;
    const bool efficient = *er > mParams.min_er;
    const bool up = efficient && close > *sma && *sma > *sma_before &&
                    close > before->high && close > noise->upper;
    const bool down = efficient && close < *sma && *sma < *sma_before &&
                      close < before->low && close < noise->lower;
    const bool long_ok =
        mParams.direction != NoiseBreakoutParams::Direction::kShort;
    const bool short_ok =
        mParams.direction != NoiseBreakoutParams::Direction::kLong;
    if (!(up && long_ok) && !(down && short_ok)) {
        return;
    }
    // One signal a session, taken or not, as the rule was tested.
    mTradedSession = session_id;
    // Bars missed in a disconnect come late, all at once. A signal is for the
    // price at its bar's close: once the next bar has closed too, it is gone.
    if (context.Now() >= bar_end + BarLength(mParams.timeframe)) {
        Log(context).Warn(
            "{} signal missed: its bar closed at {} {} s ago; no entry this "
            "session",
            TradeSide(down).Name(), close.ToString(),
            std::chrono::duration_cast<std::chrono::seconds>(context.Now() -
                                                             bar_end)
                .count());
        SyncState(context);
        return;
    }
    mSide = TradeSide(down);
    const Decimal quantity = EntryQuantity(context, *atr);
    Log(context).Info(
        "{} signal: close {} past {} (band {}), SMA {} from {}, ER {}, ATR {}; "
        "{} {}",
        mSide.Name(), close.ToString(),
        (down ? before->low : before->high).ToString(),
        (down ? noise->lower : noise->upper).ToString(), sma->ToString(),
        sma_before->ToString(), er->ToString(), atr->ToString(),
        quantity.Sign() > 0 ? "entering" : "no entry: quantity",
        quantity.ToString());
    if (quantity.Sign() <= 0) {
        SyncState(context);
        return;
    }
    mEntryAtr = *atr;
    SaveEntry(context);
    const bool placed = mSide.Short() ? mPosition.EnterShort(context, quantity)
                                      : mPosition.EnterLong(context, quantity);
    if (mPosition.InPosition()) {
        Apply(context, Change::kEntered);  // filled inside the call
    } else if (!placed && !mPosition.Busy()) {
        mEntryAtr = Decimal();
    }
    SyncState(context);
}

Decimal NoiseBreakout::EntryQuantity(Context& context,
                                     const Decimal& atr) const {
    if (mParams.risk_per_trade.IsZero()) {
        return RoundDownToLot(context, mParams.symbol, mParams.quantity);
    }
    const Decimal distance = mParams.atr_stop * atr;
    if (distance.Sign() <= 0) {
        return Decimal();
    }
    Decimal units = Decimal::Divide(mParams.risk_per_trade, distance, 8,
                                    types::Rounding::kDown);
    if (mParams.quantity.Sign() > 0) {
        units = std::min(units, mParams.quantity);
    }
    return RoundDownToLot(context, mParams.symbol, units);
}

void NoiseBreakout::Trail(Context& context, std::span<const types::Bar> bars,
                          const types::Bar& bar) {
    const Decimal high = mSide.Mirror(bar).high;  // the best price, either way
    mBest = mBest ? std::max(*mBest, high) : high;
    const auto atr = SimpleAtr(bars, mParams.atr_bars);
    if (mParams.trail_atr.Sign() > 0 && atr) {
        const Decimal market = mSide.Price(*mBest - mParams.trail_atr * *atr);
        const Decimal rounded =
            mPosition.RoundStopPrice(context, WithoutIndicatorNoise(market));
        if (market.Sign() > 0 && rounded.Sign() > 0) {
            const Decimal trail = mSide.Price(rounded);
            if (!mStop || trail > *mStop) {
                mStop = trail;
                PlaceStop(context);
                if (!mPosition.InPosition()) {
                    return;  // filled as it was placed
                }
            }
        }
    }
    // Staying in: a stop that failed to place or was closed by the venue is
    // put back.
    if (mStop && !mPosition.HasStop()) {
        mPosition.SyncStop(context);
        if (!mPosition.InPosition()) {
            Apply(context, Change::kExited);
            return;
        }
    }
    SyncState(context);
}

void NoiseBreakout::StopFromEntry(Context& context) {
    const Decimal paid = mPosition.EntryPrice();
    if (paid.Sign() <= 0 || mEntryAtr.Sign() <= 0) {
        return;
    }
    const Decimal market =
        mSide.Price(mSide.Price(paid) - mParams.atr_stop * mEntryAtr);
    const Decimal rounded =
        mPosition.RoundStopPrice(context, WithoutIndicatorNoise(market));
    if (market.Sign() <= 0 || rounded.Sign() <= 0) {
        Log(context).Warn("{} ATRs of {} from {} is no price for a stop",
                          mParams.atr_stop.ToString(), mEntryAtr.ToString(),
                          paid.ToString());
        return;
    }
    const Decimal stop = mSide.Price(rounded);
    // Before the first bar the stop is the entry's; after, the trail may be
    // tighter.
    mStop = (mStop && mBest) ? std::max(*mStop, stop) : stop;
}

void NoiseBreakout::PlaceStop(Context& context) {
    if (!mStop) {
        return;
    }
    mPosition.SetStop(context, mSide.Price(*mStop));
    if (!mPosition.InPosition()) {
        Apply(context, Change::kExited);  // the stop filled as it was placed
    }
}

bool NoiseBreakout::FromEarlierSession(Context& context) const {
    const auto now = SessionAt(context.Now());
    return !now || types::ToEpochSeconds(now->start) != mTradedSession;
}

void NoiseBreakout::Close(Context& context, const char* why) {
    if (!context.MarketOpen()) {
        mExitDue = true;  // sent at the next open
        return;
    }
    Log(context).Info("closing the {} {}: {}", mSide.Name(),
                      mPosition.Held().ToString(), why);
    const bool placed = mPosition.Close(context);
    if (!mPosition.InPosition()) {
        Apply(context, Change::kExited);  // closed inside the call, or dust
    } else {
        mExitDue = !placed;
    }
}

// ---------------------------------------------------------------------------
// Fills, order updates and the position's changes
// ---------------------------------------------------------------------------

void NoiseBreakout::OnFill(Context& context, const types::Fill& fill) {
    const Decimal paid_before = mPosition.EntryPrice();
    const Decimal held_before = mPosition.Held();
    const auto change = mPosition.OnFill(context, fill);
    Apply(context, change);
    if (change != Change::kNone || !mPosition.InPosition()) {
        return;
    }
    // A later part of the entry: the stop follows the price paid.
    if (mPosition.EntryPrice() != paid_before && !mBest) {
        StopFromEntry(context);
        PlaceStop(context);
    }
    if (mPosition.InPosition() && mPosition.Held() != held_before) {
        SyncState(context);
    }
}

void NoiseBreakout::OnOrderUpdate(Context& context,
                                  const types::OrderStatus& status) {
    Apply(context, mPosition.OnOrderUpdate(context, status));
    if (!mPosition.InPosition() && !mPosition.Busy() && !mInPosition) {
        mEntryAtr = Decimal();  // an entry that closed with nothing filled
    }
}

void NoiseBreakout::Apply(Context& context, Change change) {
    // mInPosition makes each transition count once; an exit the position
    // did not report (a stop filling inside another call) is taken from
    // where it stands.
    if (change == Change::kNone && mInPosition && !mPosition.InPosition()) {
        change = Change::kExited;
    }
    if (change == Change::kEntered) {
        if (std::exchange(mInPosition, true)) {
            return;
        }
        mSide = mPosition.Direction();
        mStop.reset();
        mBest.reset();
        StopFromEntry(context);
        Log(context).Info("{} {} at {}, stop {}", mSide.Name(),
                          mPosition.Held().ToString(),
                          mPosition.EntryPrice().ToString(),
                          mStop ? mSide.Price(*mStop).ToString() : "none");
        if (mClosing || FromEarlierSession(context)) {
            // The session began closing (or ended) while the entry was
            // working.
            Close(context, "the session's end");
            if (!mPosition.InPosition() || mPosition.Busy()) {
                SyncState(context);
                return;
            }
        }
        PlaceStop(context);
        SyncState(context);
    } else if (change == Change::kExited) {
        if (!std::exchange(mInPosition, false)) {
            return;
        }
        Log(context).Info("flat");
        mStop.reset();
        mBest.reset();
        mEntryAtr = Decimal();
        mExitDue = false;
        SyncState(context);
    }
}

// ---------------------------------------------------------------------------
// Sessions
// ---------------------------------------------------------------------------

void NoiseBreakout::OnSessionOpen(Context& context) {
    if (!mReady) {
        return;
    }
    mClosing = false;
    mWarnedWarmup = false;
    Apply(context, mPosition.Tick(context));
    // An intraday trade: one still open from an earlier session (an exit
    // that did not go out, or a restart) is closed at the open, or, if an
    // order is still settling, at the first bar after (OnBar).
    if (mPosition.InPosition() && !mPosition.Busy()) {
        Close(context, "held from an earlier session");
    }
}

void NoiseBreakout::OnSessionClosing(Context& context, types::Timestamp) {
    if (!mReady) {
        return;
    }
    mClosing = true;
    if (mPosition.InPosition() && !mPosition.Busy()) {
        Close(context, "the session's end");
    }
}

void NoiseBreakout::OnStop(Context& context) {
    if (!mReady) {
        return;
    }
    // What a part-filled entry has bought (or sold short) is held: protect
    // it with its stop.
    Apply(context, mPosition.FinishIncompleteEntry(context));
    SyncState(context);
}

}  // namespace kestrel::strategy
