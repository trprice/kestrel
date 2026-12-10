#include "kestrel/strategy/ma_crossover.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "kestrel/strategy/patterns.hpp"

namespace kestrel::strategy {

MaCrossover::MaCrossover(MaCrossoverParams params)
    : mParams(std::move(params)),
      mSizer(mParams.symbol, mParams.timeframe, mParams.quantity,
             {mParams.target_vol, mParams.vol_bars, mParams.days_per_year,
              mParams.allocation, mParams.default_quote_asset}),
      mPosition(mParams.symbol, mParams.quantity, mSizer.Budget()) {
    if (mParams.fast_period == 0 ||
        mParams.fast_period >= mParams.slow_period) {
        throw std::invalid_argument("need 0 < fast_period < slow_period");
    }
}

Requirements MaCrossover::Needs() const {
    Requirements needs;
    needs.symbols = {mParams.symbol};
    needs.bar_timeframes = {mParams.timeframe};
    // Enough bars for the slow average (plus a bar); an EMA is smoothed over
    // the whole window, so give it four slow periods to settle.
    const std::size_t ma_bars =
        mParams.average == MaCrossoverParams::Average::kEma
            ? 4 * mParams.slow_period + 1
            : mParams.slow_period + 1;
    needs.warmup_bars = std::max(ma_bars, mSizer.WarmupBars());
    return needs;
}

void MaCrossover::OnBar(Context& context, const types::Symbol& symbol,
                        types::Timeframe timeframe, const types::Bar& bar) {
    if (symbol != mParams.symbol || timeframe != mParams.timeframe) {
        return;
    }
    mPosition.NoteReferencePrice(bar.close);
    if (mPosition.Busy()) {
        return;
    }
    if (mPosition.Long() && mPosition.RetrySell()) {
        mPosition.Sell(context);
        return;
    }
    const auto bars = context.Bars(symbol, timeframe);
    const auto average = [&](std::size_t period) {
        return mParams.average == MaCrossoverParams::Average::kEma
                   ? Ema(bars, period)
                   : Sma(bars, period);
    };
    const auto fast = average(mParams.fast_period);
    const auto slow = average(mParams.slow_period);
    if (!fast || !slow) {
        return;
    }

    if (!mPosition.Long()) {
        if (mSizer.Enabled() && !mSizer.Volatility(bars)) {
            return;
        }
        const bool signal = *fast > *slow;
        if (mEntries ? mEntries->Enter(symbol, signal) : signal) {
            if (const auto qty = mSizer.EntryQuantity(
                    context, bars, bar.close, mParams.quantity,
                    mPosition.Budget(), Log(context))) {
                mPosition.Buy(context, *qty);
            }
        }
    } else if (*fast < *slow) {
        mPosition.Sell(context);
    }
}

void MaCrossover::OnSessionOpen(Context& context) {
    if (!mPosition.Busy() && mPosition.Long() && mPosition.RetrySell()) {
        mPosition.Sell(context);
    }
}

void MaCrossover::OnFill(Context& context, const types::Fill& fill) {
    mPosition.OnFill(context, fill);
}

void MaCrossover::OnOrderUpdate(Context& context,
                                const types::OrderStatus& status) {
    mPosition.OnOrderUpdate(context, status);
}

}  // namespace kestrel::strategy
