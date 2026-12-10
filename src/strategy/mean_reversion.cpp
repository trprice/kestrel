#include "kestrel/strategy/mean_reversion.hpp"

#include <algorithm>
#include <cstdint>
#include <nlohmann/json.hpp>
#include <stdexcept>
#include <utility>

#include "kestrel/strategy/patterns.hpp"
#include "kestrel/util/json.hpp"

namespace kestrel::strategy {

using types::Decimal;
using types::Side;

MeanReversion::MeanReversion(MeanReversionParams params)
    : mParams(std::move(params)),
      mSizer(mParams.symbol, mParams.timeframe, mParams.quantity,
             {mParams.target_vol, mParams.vol_bars, mParams.days_per_year,
              mParams.allocation, mParams.default_quote_asset}),
      mPosition(mParams.symbol, mParams.quantity, mSizer.Budget()) {
    if (mParams.rsi_period == 0) {
        throw std::invalid_argument("rsi_period must be positive");
    }
    const Decimal hundred = Decimal::FromInt(100);
    if (mParams.oversold.Sign() <= 0 || mParams.oversold >= hundred) {
        throw std::invalid_argument("need 0 < oversold < 100");
    }
    mRsiExit = !mParams.overbought.IsZero() && mParams.overbought != hundred;
    if (mRsiExit && (mParams.overbought <= mParams.oversold ||
                     mParams.overbought >= hundred)) {
        throw std::invalid_argument(
            "overbought must be 0 or 100 (off), or between oversold and 100");
    }
    if (mParams.bollinger_period == 1) {
        throw std::invalid_argument("bollinger_period must be 0 or at least 2");
    }
    if (mParams.bollinger_width.Sign() <= 0) {
        throw std::invalid_argument("bollinger_width must be positive");
    }
    if (mParams.atr_stop.IsNegative()) {
        throw std::invalid_argument("atr_stop cannot be negative");
    }
    if (mParams.atr_bars == 0) {
        throw std::invalid_argument("atr_bars must be positive");
    }
    // An average of one bar is the close itself: the exit would come on the
    // first bar, the trend filter never pass.
    if (mParams.exit_sma == 1 || mParams.trend_sma == 1) {
        throw std::invalid_argument(
            "exit_sma and trend_sma must be 0 or at least 2");
    }
    if (!mRsiExit && mParams.exit_sma == 0 && mParams.atr_stop.IsZero() &&
        mParams.max_hold_bars == 0 && !mParams.flatten_at_close) {
        throw std::invalid_argument(
            "with overbought off, set exit_sma, atr_stop, max_hold_bars or "
            "flatten_at_close");
    }
}

Requirements MeanReversion::Needs() const {
    Requirements needs;
    needs.symbols = {mParams.symbol};
    needs.bar_timeframes = {mParams.timeframe};
    needs.state = true;
    // Rsi and Atr use Wilder's smoothing (alpha = 1/n) over the whole window;
    // six periods leave the initial seed under 1%.
    needs.warmup_bars =
        std::max({6 * mParams.rsi_period + 1, mParams.bollinger_period,
                  mParams.exit_sma, mParams.trend_sma,
                  mParams.atr_stop.Sign() > 0 ? 6 * mParams.atr_bars + 1
                                              : std::size_t{0},
                  mSizer.WarmupBars()});
    return needs;
}

// ---------------------------------------------------------------------------
// The saved state
// ---------------------------------------------------------------------------

void MeanReversion::OnStart(Context& context) {
    mReady = true;
    mInPosition = false;
    StateStore* store = context.State();
    if (!store) {
        return;  // a backtest, or a run without a database: starts flat
    }
    // A state that cannot be read may hide a position: do not trade, rather
    // than start flat and buy a second one.
    auto value = store->Load(StateKey());
    if (!value) {
        Log(context).Error("cannot read the saved state ({}); not trading",
                           value.error().ToString());
        mReady = false;
        return;
    }
    if (!*value) {
        return;  // nothing saved: flat
    }
    auto json = util::ParseJson(**value);
    const bool is_object = json && json->is_object();
    // A field as a decimal of zero or more, or nullopt.
    const auto decimal = [&](const char* key) -> std::optional<Decimal> {
        if (!is_object || !json->contains(key)) {
            return std::nullopt;
        }
        auto parsed = util::JsonDecimal((*json)[key]);
        if (!parsed || parsed->IsNegative()) {
            return std::nullopt;
        }
        return *parsed;
    };
    const auto held = decimal("held");
    const auto entry_price = decimal("entry_price");
    const auto entry_atr = decimal("entry_atr");
    const auto stop_price = decimal("stop_price");
    bool bars_held_ok = false;
    if (is_object && json->contains("bars_held")) {
        const auto& bars_held = (*json)["bars_held"];
        bars_held_ok = bars_held.is_number_unsigned() ||
                       (bars_held.is_number_integer() &&
                        bars_held.get<std::int64_t>() >= 0);
    }
    if (!held || !entry_price || !entry_atr || !stop_price || !bars_held_ok) {
        Log(context).Error("the saved state is not readable ({}); not trading",
                           **value);
        mReady = false;
        return;
    }
    if (held->IsZero()) {
        return;
    }

    // The stop is worked out again from the price paid and the entry's ATR,
    // so a changed atr_stop applies; the saved level stands if that gives no
    // price. With atr_stop now off there is none.
    Decimal stop;
    if (mParams.atr_stop.Sign() > 0) {
        stop = *stop_price;
        if (entry_price->Sign() > 0 && entry_atr->Sign() > 0) {
            const Decimal recomputed = mPosition.RoundStopPrice(
                context, *entry_price - mParams.atr_stop * *entry_atr);
            if (recomputed.Sign() > 0) {
                stop = recomputed;
            }
        }
        stop = mPosition.RoundStopPrice(context, stop);
    }
    mReady = mPosition.Restore(context, *held, *entry_price, stop);
    if (!mReady) {
        return;
    }
    if (!mPosition.Long()) {
        SyncState(context);  // sold while the run was down: erase it
        return;
    }
    const auto warmup = context.Bars(mParams.symbol, mParams.timeframe);
    if (!warmup.empty() && warmup.back().close.Sign() > 0) {
        mPosition.NoteReferencePrice(warmup.back().close);
    }
    mInPosition = true;
    mEntryAtr = *entry_atr;
    mStopPrice = mPosition.StopPrice();
    mBarsHeld =
        static_cast<std::size_t>((*json)["bars_held"].get<std::uint64_t>());
    if (mPosition.Held() != *held || mStopPrice != *stop_price) {
        SyncState(context);
    }
}

void MeanReversion::SyncState(Context& context) {
    StateStore* store = context.State();
    if (!store || !mReady) {
        return;
    }
    if (mPosition.Long() && mPosition.Held().Sign() > 0) {
        const nlohmann::json json = {
            {"held", mPosition.Held().Normalized().ToString()},
            {"entry_price", mPosition.EntryPrice().Normalized().ToString()},
            {"entry_atr", mEntryAtr.Normalized().ToString()},
            {"stop_price", mStopPrice.Normalized().ToString()},
            {"bars_held", mBarsHeld}};
        auto saved = store->Save(StateKey(), json.dump());
        mStateDirty = !saved;
        if (!saved) {
            Log(context).Warn("cannot save state: {}",
                              saved.error().ToString());
        }
        return;
    }
    auto erased = store->Erase(StateKey());
    mStateDirty = !erased;
    if (!erased) {
        Log(context).Warn("cannot erase state: {}", erased.error().ToString());
    }
}

// ---------------------------------------------------------------------------
// Bars
// ---------------------------------------------------------------------------

void MeanReversion::OnBar(Context& context, const types::Symbol& symbol,
                          types::Timeframe timeframe, const types::Bar& bar) {
    if (!mReady || !mPosition.MatchesSymbol(symbol) ||
        timeframe != mParams.timeframe) {
        return;
    }
    mPosition.NoteReferencePrice(bar.close);
    // A flat state that could not be erased is tried again.
    if (mStateDirty && !mPosition.Long()) {
        SyncState(context);
    }
    // The position's own housekeeping, which can settle a stop whose fills
    // never came and so change what is held.
    const Decimal held_before = mPosition.Held();
    Apply(context, mPosition.Tick(context));
    if (mPosition.Long() && mPosition.Held() != held_before) {
        SyncState(context);
    }
    if (mPosition.Busy()) {
        return;
    }
    const auto bars = context.Bars(symbol, timeframe);

    if (!mPosition.Long()) {
        // An entry due at the next open stands only while its signal does,
        // and the ATR and stop are this bar's signal's or none.
        mDueSide.reset();
        mEntryAtr = Decimal();
        mStopPrice = Decimal();
        const auto rsi = Rsi(bars, mParams.rsi_period);
        if (!rsi) {
            return;
        }
        // The signal: oversold, and under the lower band if one is set.
        bool signal = *rsi <= mParams.oversold;
        if (!signal && !mEntries) {
            return;  // nothing to ask about
        }
        if (mParams.bollinger_period > 0) {
            const auto bands = Bollinger(bars, mParams.bollinger_period,
                                         mParams.bollinger_width);
            if (!bands) {
                return;
            }
            signal = signal && bar.close <= bands->lower;
        }
        // The filters, which a random entry (mEntries) must pass too.
        if (mParams.trend_sma > 0) {
            const auto trend = Sma(bars, mParams.trend_sma);
            if (!trend || bar.close <= *trend) {
                return;
            }
        }
        if (mParams.atr_stop.Sign() > 0) {
            const auto atr = Atr(bars, mParams.atr_bars);
            if (!atr || atr->Sign() <= 0) {
                return;
            }
            const Decimal stop = mPosition.RoundStopPrice(
                context, bar.close - mParams.atr_stop * *atr);
            if (stop.Sign() <= 0) {
                if (signal) {
                    Log(context).Warn(
                        "{} ATRs of {} under {} is no price for a stop; no "
                        "entry",
                        mParams.atr_stop.ToString(), atr->ToString(),
                        bar.close.ToString());
                }
                return;
            }
            mEntryAtr = *atr;
            mStopPrice = stop;
        }
        if (mSizer.Enabled() && !mSizer.Volatility(bars)) {
            mEntryAtr = Decimal();
            mStopPrice = Decimal();
            return;
        }
        if (!(mEntries ? mEntries->Enter(mParams.symbol, signal) : signal)) {
            mEntryAtr = Decimal();
            mStopPrice = Decimal();
            return;
        }
        Trade(context, Side::kBuy);
        return;
    }

    ++mBarsHeld;
    SyncState(context);

    bool overbought = false;
    if (mRsiExit) {
        const auto rsi = Rsi(bars, mParams.rsi_period);
        overbought = rsi && *rsi >= mParams.overbought;
    }
    bool sma_exit = false;
    if (mParams.exit_sma > 0) {
        const auto avg = Sma(bars, mParams.exit_sma);
        sma_exit = avg && bar.close >= *avg;
    }
    // The stop rests at the venue and fills there. Only when none could be
    // placed (rejected, say, with the price already through it) is the
    // close checked against it here.
    const bool stop_hit = mParams.atr_stop.Sign() > 0 &&
                          mStopPrice.Sign() > 0 && !mPosition.HasStop() &&
                          bar.close <= mStopPrice;
    const bool time_exit =
        mParams.max_hold_bars > 0 && mBarsHeld >= mParams.max_hold_bars;
    // An exit that did not go out or did not sell everything is sent again.
    const bool retry = mExitDue || mPosition.RetrySell();

    if (retry || overbought || sma_exit || stop_hit || time_exit) {
        Trade(context, Side::kSell);
        return;
    }
    // Staying in: a stop that failed to place or was closed by the venue is
    // put back.
    if (mParams.atr_stop.Sign() > 0 && mStopPrice.Sign() > 0) {
        SyncStopAndApply(context);
    }
}

// ---------------------------------------------------------------------------
// Fills, order updates and the position's changes
// ---------------------------------------------------------------------------

void MeanReversion::OnFill(Context& context, const types::Fill& fill) {
    if (!mReady) {
        return;
    }
    const Decimal held_before = mPosition.Held();
    const Decimal entry_before = mPosition.EntryPrice();
    const auto change = mPosition.OnFill(context, fill);
    Apply(context, change);
    // Still long with more or less held, or at another average price (a
    // later part of the entry, another order's buy, part of the stop):
    // the stop follows the price paid, and the state what is held.
    const bool moved = mPosition.Held() != held_before ||
                       mPosition.EntryPrice() != entry_before;
    if (change != SingleOrderPosition::Change::kNone || !mPosition.Long() ||
        !moved) {
        return;
    }
    if (mPosition.EntryPrice() != entry_before && mStopPrice.Sign() > 0) {
        UpdateStopFromEntry(context);
        mPosition.SetStop(context, mStopPrice);
        if (!mPosition.Long()) {
            // The new stop filled as it was placed.
            Apply(context, SingleOrderPosition::Change::kExited);
            return;
        }
    }
    SyncState(context);
}

void MeanReversion::OnOrderUpdate(Context& context,
                                  const types::OrderStatus& status) {
    if (!mReady) {
        return;
    }
    Apply(context, mPosition.OnOrderUpdate(context, status));
    // An entry that closed with nothing bought: its signal's ATR and stop
    // go, unless it is to be tried again at the open.
    if (!mPosition.Long() && !mPosition.Busy() && !mDueSide) {
        mEntryAtr = Decimal();
        mStopPrice = Decimal();
        mFlattenOnEntry = false;
    }
}

void MeanReversion::Apply(Context& context,
                          SingleOrderPosition::Change change) {
    // mInPosition makes each transition count once: the position can report
    // one both as a Change and, after a call that returns none, by Long().
    // An exit is also taken from where the position stands, so that one it
    // did not report (a stop filling inside another call) is not missed.
    if (change == SingleOrderPosition::Change::kNone && mInPosition &&
        !mPosition.Long()) {
        change = SingleOrderPosition::Change::kExited;
    }
    if (change == SingleOrderPosition::Change::kEntered) {
        if (std::exchange(mInPosition, true)) {
            return;
        }
        mBarsHeld = 0;
        // The stop is set from the price paid, not the signal's close.
        UpdateStopFromEntry(context);
        SyncState(context);
        // The session began closing while the buy was working: out again.
        if (std::exchange(mFlattenOnEntry, false) && mParams.flatten_at_close) {
            Trade(context, Side::kSell);
            if (!mPosition.Long() || mPosition.Busy()) {
                return;
            }
        }
        if (mParams.atr_stop.Sign() > 0 && mStopPrice.Sign() > 0) {
            mPosition.SetStop(context, mStopPrice);
            if (!mPosition.Long()) {
                // The stop filled as it was placed.
                Apply(context, SingleOrderPosition::Change::kExited);
            }
        }
    } else if (change == SingleOrderPosition::Change::kExited) {
        if (!std::exchange(mInPosition, false)) {
            return;
        }
        mBarsHeld = 0;
        mEntryAtr = Decimal();
        mStopPrice = Decimal();
        mExitDue = false;
        mFlattenOnEntry = false;
        mDueSide.reset();
        SyncState(context);
    }
}

void MeanReversion::UpdateStopFromEntry(Context& context) {
    if (mParams.atr_stop.Sign() <= 0 || mEntryAtr.Sign() <= 0 ||
        mPosition.EntryPrice().Sign() <= 0) {
        return;
    }
    const Decimal stop = mPosition.RoundStopPrice(
        context, mPosition.EntryPrice() - mParams.atr_stop * mEntryAtr);
    if (stop.Sign() > 0) {
        mStopPrice = stop;
    } else {
        Log(context).Warn(
            "paid {}, too little for a stop {} ATRs under; the signal's stop "
            "{} stands",
            mPosition.EntryPrice().ToString(), mParams.atr_stop.ToString(),
            mStopPrice.ToString());
    }
}

void MeanReversion::SyncStopAndApply(Context& context) {
    mPosition.SyncStop(context);
    if (!mPosition.Long()) {
        // A stop placed with the price already through it filled at once.
        Apply(context, SingleOrderPosition::Change::kExited);
    }
}

// ---------------------------------------------------------------------------
// Sessions and orders
// ---------------------------------------------------------------------------

void MeanReversion::OnSessionOpen(Context& context) {
    if (!mReady) {
        return;
    }
    mFlattenOnEntry = false;
    const Decimal held_before = mPosition.Held();
    Apply(context, mPosition.Tick(context));
    if (mPosition.Long() && mPosition.Held() != held_before) {
        SyncState(context);
    }
    // An exit due since the close, or one to try again, always goes.
    if (mDueSide == Side::kSell || mExitDue || mPosition.RetrySell()) {
        if (mDueSide == Side::kSell) {
            mDueSide.reset();
        }
        if (mPosition.Long()) {
            Trade(context, Side::kSell);
        }
        return;
    }
    // An entry due goes if its signal still stood on the last bar (OnBar
    // clears it otherwise).
    if (mDueSide == Side::kBuy) {
        if (mPosition.Busy()) {
            return;
        }
        mDueSide.reset();
        if (!mPosition.Long()) {
            Trade(context, Side::kBuy);
        }
        return;
    }
    // A stop that could not be placed for the closed market goes out now.
    if (mPosition.Long() && mParams.atr_stop.Sign() > 0 &&
        mStopPrice.Sign() > 0) {
        SyncStopAndApply(context);
    }
}

void MeanReversion::OnSessionClosing(Context& context, types::Timestamp) {
    if (!mReady) {
        return;
    }
    if (mDueSide == Side::kBuy) {
        mDueSide.reset();
    }
    if (!mParams.flatten_at_close) {
        return;
    }
    if (mPosition.Long()) {
        Trade(context, Side::kSell);
    } else if (mPosition.Busy()) {
        mFlattenOnEntry = true;  // an entry is still working: sell it then
    }
}

void MeanReversion::OnStop(Context& context) {
    if (!mReady) {
        return;
    }
    mFlattenOnEntry = false;
    // What a part-filled entry has bought is held: save it as the position.
    Apply(context, mPosition.FinishIncompleteBuy(context));
    if (mStateDirty) {
        SyncState(context);
    }
}

void MeanReversion::Trade(Context& context, Side side) {
    if (!context.MarketOpen()) {
        mDueSide = side;  // sent at the next open
        return;
    }
    if (side == Side::kBuy) {
        bool placed = false;
        if (mSizer.Enabled()) {
            const auto bars = context.Bars(mParams.symbol, mParams.timeframe);
            const Decimal ref_price =
                bars.empty() ? Decimal() : bars.back().close;
            if (const auto qty = mSizer.EntryQuantity(
                    context, bars, ref_price, mParams.quantity,
                    mPosition.Budget(), Log(context))) {
                placed = mPosition.Buy(context, *qty);
            }
        } else {
            placed = mPosition.Buy(context);
        }
        if (mPosition.Long()) {
            // Filled inside the call.
            Apply(context, SingleOrderPosition::Change::kEntered);
        } else if (!placed && !mPosition.Busy()) {
            // Refused: the signal's ATR and stop go with it.
            mEntryAtr = Decimal();
            mStopPrice = Decimal();
        }
        return;
    }
    const bool placed = mPosition.Sell(context);
    if (!mPosition.Long()) {
        // Sold inside the call, or only dust was held: flat at once.
        Apply(context, SingleOrderPosition::Change::kExited);
    } else {
        mExitDue = !placed;
    }
}

}  // namespace kestrel::strategy
