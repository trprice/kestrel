#include "kestrel/strategy/squeeze_breakout.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "kestrel/strategy/patterns.hpp"

namespace kestrel::strategy {

using types::Decimal;
using types::Side;

namespace {

const types::Symbol& CheckedSymbol(const types::Symbol& symbol) {
    if (auto norm = types::NormalizeSymbol(symbol); !norm) {
        throw std::invalid_argument(norm.error().message);
    }
    return symbol;
}

}  // namespace

SqueezeBreakout::SqueezeBreakout(SqueezeBreakoutParams params)
    : mParams(std::move(params)),
      mSizer(CheckedSymbol(mParams.symbol), mParams.timeframe, mParams.quantity,
             {mParams.target_vol, mParams.vol_bars, mParams.days_per_year,
              mParams.allocation, mParams.default_quote_asset}),
      mPosition(mParams.symbol, mParams.quantity, mSizer.Budget()) {
    if (mParams.bb_period < 2) {
        throw std::invalid_argument("bb_period must be at least 2");
    }
    if (mParams.bb_width.Sign() <= 0) {
        throw std::invalid_argument("bb_width must be positive");
    }
    if (mParams.kc_ema_period == 0) {
        throw std::invalid_argument("kc_ema_period must be positive");
    }
    if (mParams.kc_atr_period == 0) {
        throw std::invalid_argument("kc_atr_period must be positive");
    }
    if (mParams.kc_multiplier.Sign() <= 0) {
        throw std::invalid_argument("kc_multiplier must be positive");
    }
    if (mParams.squeeze_bars == 0) {
        throw std::invalid_argument("squeeze_bars must be positive");
    }
    // An average of one bar is the close itself: the trend filter would never
    // pass.
    if (mParams.trend_sma == 1) {
        throw std::invalid_argument("trend_sma must be 0 or at least 2");
    }
    if (mParams.atr_stop.IsNegative()) {
        throw std::invalid_argument("atr_stop cannot be negative");
    }
}

Requirements SqueezeBreakout::Needs() const {
    Requirements needs;
    needs.symbols = {mParams.symbol};
    needs.bar_timeframes = {mParams.timeframe};
    needs.state = false;
    // Keltner smooths both an EMA (alpha = 2 / (n + 1)) and Wilder's ATR
    // (alpha = 1 / n) over the whole window, and is evaluated back to
    // `squeeze_bars` bars ago: 3 EMA periods and 6 ATR periods + 1 leave both
    // seeds' weight small across all `squeeze_bars + 1` evaluated bars.
    const std::size_t keltner_bars =
        std::max(3 * mParams.kc_ema_period, 6 * mParams.kc_atr_period + 1);
    needs.warmup_bars =
        std::max({mParams.bb_period + mParams.squeeze_bars,
                  keltner_bars + mParams.squeeze_bars, mParams.trend_sma,
                  mSizer.WarmupBars()});
    return needs;
}

// ---------------------------------------------------------------------------
// Bars
// ---------------------------------------------------------------------------

void SqueezeBreakout::OnBar(Context& context, const types::Symbol& symbol,
                            types::Timeframe timeframe, const types::Bar& bar) {
    if (!mPosition.MatchesSymbol(symbol) || timeframe != mParams.timeframe) {
        return;
    }
    mPosition.NoteReferencePrice(bar.close);
    // The position's own housekeeping, which can settle a stop whose fills
    // never came and so change what is held.
    Apply(context, mPosition.Tick(context));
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
        if (mClosingSession && mParams.flatten_at_close) {
            return;
        }
        const auto bb0 = Bollinger(bars, mParams.bb_period, mParams.bb_width);
        const auto kc0 =
            Keltner(bars, mParams.kc_ema_period, mParams.kc_atr_period,
                    mParams.kc_multiplier);
        if (!bb0 || !kc0) {
            return;
        }
        // Release: at least one Bollinger band widens to or outside Keltner,
        // and the close breaks strictly above the upper Bollinger band.
        const bool released =
            bb0->upper >= kc0->upper || bb0->lower <= kc0->lower;
        const bool breakout = released && bar.close > bb0->upper;
        if (!breakout && !mEntries) {
            return;  // skip the squeeze_bars lookback on non-breakout bars
        }
        // Check back = squeeze_bars first so a window too short for the full
        // squeeze lookback stops here before mEntries is asked.
        bool prior_squeeze = true;
        for (std::size_t back = mParams.squeeze_bars; back >= 1; --back) {
            const auto bb =
                Bollinger(bars, mParams.bb_period, mParams.bb_width, back);
            const auto kc =
                Keltner(bars, mParams.kc_ema_period, mParams.kc_atr_period,
                        mParams.kc_multiplier, back);
            if (!bb || !kc) {
                return;
            }
            if (bb->upper >= kc->upper || bb->lower <= kc->lower) {
                prior_squeeze = false;
                break;
            }
        }
        const bool signal = prior_squeeze && breakout;
        if (!signal && !mEntries) {
            return;  // nothing to ask about
        }
        // The filters, which a random entry (mEntries) must pass too.
        if (mParams.trend_sma > 0) {
            const auto trend = Sma(bars, mParams.trend_sma);
            if (!trend || bar.close <= *trend) {
                return;
            }
        }
        if (mParams.atr_stop.Sign() > 0) {
            if (kc0->atr.Sign() <= 0) {
                return;
            }
            const Decimal stop = mPosition.RoundStopPrice(
                context, bar.close - mParams.atr_stop * kc0->atr);
            if (stop.Sign() <= 0) {
                if (signal) {
                    Log(context).Warn(
                        "{} ATRs of {} under {} is no price for a stop; no "
                        "entry",
                        mParams.atr_stop.ToString(), kc0->atr.ToString(),
                        bar.close.ToString());
                }
                return;
            }
            mEntryAtr = kc0->atr;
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

    const auto bb0 = Bollinger(bars, mParams.bb_period, mParams.bb_width);
    const bool midline_exit = bb0 && bar.close <= bb0->middle;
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

    if (retry || midline_exit || stop_hit || time_exit) {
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

void SqueezeBreakout::OnFill(Context& context, const types::Fill& fill) {
    const Decimal entry_before = mPosition.EntryPrice();
    const auto change = mPosition.OnFill(context, fill);
    Apply(context, change);
    // Still long at another average price (a later part of the entry or
    // another order's buy): the stop follows the price paid.
    if (change != SingleOrderPosition::Change::kNone || !mPosition.Long()) {
        return;
    }
    if (mPosition.EntryPrice() != entry_before && mStopPrice.Sign() > 0) {
        UpdateStopFromEntry(context);
        mPosition.SetStop(context, mStopPrice);
        if (!mPosition.Long()) {
            // The new stop filled as it was placed.
            Apply(context, SingleOrderPosition::Change::kExited);
        }
    }
}

void SqueezeBreakout::OnOrderUpdate(Context& context,
                                    const types::OrderStatus& status) {
    Apply(context, mPosition.OnOrderUpdate(context, status));
    // An entry that closed with nothing bought: its signal's ATR and stop
    // go, unless it is to be tried again at the open.
    if (!mPosition.Long() && !mPosition.Busy() && !mDueSide) {
        mEntryAtr = Decimal();
        mStopPrice = Decimal();
        mFlattenOnEntry = false;
    }
}

void SqueezeBreakout::Apply(Context& context,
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
        if (mDueSide == Side::kBuy) {
            mDueSide.reset();
        }
        mBarsHeld = 0;
        // The stop is set from the price paid, not the signal's close.
        UpdateStopFromEntry(context);
        // The session began closing while the buy was working: out again.
        if ((std::exchange(mFlattenOnEntry, false) || mClosingSession) &&
            mParams.flatten_at_close) {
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
    }
}

void SqueezeBreakout::UpdateStopFromEntry(Context& context) {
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

void SqueezeBreakout::SyncStopAndApply(Context& context) {
    mPosition.SyncStop(context);
    if (!mPosition.Long()) {
        // A stop placed with the price already through it filled at once.
        Apply(context, SingleOrderPosition::Change::kExited);
    }
}

// ---------------------------------------------------------------------------
// Sessions and orders
// ---------------------------------------------------------------------------

void SqueezeBreakout::OnSessionOpen(Context& context) {
    mClosingSession = false;
    mFlattenOnEntry = false;
    Apply(context, mPosition.Tick(context));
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
            return;
        }
    }
    // A stop that could not be placed for the closed market goes out now.
    if (mPosition.Long() && mParams.atr_stop.Sign() > 0 &&
        mStopPrice.Sign() > 0) {
        SyncStopAndApply(context);
    }
}

void SqueezeBreakout::OnSessionClosing(Context& context, types::Timestamp) {
    if (mDueSide == Side::kBuy) {
        mDueSide.reset();
    }
    if (!mParams.flatten_at_close) {
        return;
    }
    mClosingSession = true;
    if (mPosition.Long()) {
        Trade(context, Side::kSell);
    } else if (mPosition.Busy()) {
        mFlattenOnEntry = true;  // an entry is still working: sell it then
    }
}

void SqueezeBreakout::OnStop(Context& context) {
    mClosingSession = false;
    mFlattenOnEntry = false;
    // What a part-filled entry has bought is held: protect it with its stop.
    Apply(context, mPosition.FinishIncompleteBuy(context));
}

void SqueezeBreakout::Trade(Context& context, Side side) {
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
