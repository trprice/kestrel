#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>
#include <string_view>

#include "kestrel/strategy/position_sizing.hpp"
#include "kestrel/strategy/single_order_position.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/types/decimal.hpp"

namespace kestrel::strategy {

// The parameters are described in docs/strategies/squeeze-breakout.md.
struct SqueezeBreakoutParams {
    types::Symbol symbol;
    // Base-asset units per order; with `target_vol > 0`, optional upper cap
    // (zero: no cap).
    types::Decimal quantity;
    types::Timeframe timeframe = types::Timeframe::kH1;
    std::size_t bb_period = 20;
    types::Decimal bb_width{2, 0};  // 2.0 standard deviations
    std::size_t kc_ema_period = 20;
    std::size_t kc_atr_period = 20;
    types::Decimal kc_multiplier{15, 1};  // 1.5 ATRs (Carter's TTM Squeeze)
    std::size_t squeeze_bars = 6;         // consecutive squeezed bars before 0
    std::size_t trend_sma = 0;            // zero: off
    types::Decimal atr_stop;              // zero: off
    std::size_t max_hold_bars = 0;        // zero: never
    bool flatten_at_close = false;
    types::Decimal target_vol;  // annualized; zero: off
    std::size_t vol_bars = kDefaultVolBars;
    std::size_t days_per_year = kDefaultDaysPerYear;
    types::Decimal allocation;  // with target_vol: quote budget cap
    std::string default_quote_asset = "USD";
};

// Long-only volatility squeeze breakout (John Carter, Mastering the Trade,
// 2005 — TTM Squeeze); see docs/strategies/squeeze-breakout.md.
//
// A bar at offset `back` is in a squeeze when Bollinger(bb_period = 20,
// bb_width = 2.0) lies strictly inside Keltner(kc_ema_period = 20,
// kc_atr_period = 20, kc_multiplier = 1.5):
//   bb.upper < kc.upper && bb.lower > kc.lower
// When flat, after `squeeze_bars` (default 6) consecutive squeezed bars
// (`back = 1 .. squeeze_bars`), it buys `quantity` at market on a newest bar
// (`back = 0`) whose bands widen out of the squeeze
//   (bb0.upper >= kc0.upper || bb0.lower <= kc0.lower)
// with an upside close strictly above the upper Bollinger band
// (`bar.close > bb0.upper`), provided `bar.close > *Sma(bars, trend_sma)` when
// `trend_sma > 0`.
//
// While long, the default exit sells at market when a bar closes at or below
// the Bollinger midline (`bar.close <= bb0.middle`). Opt-in exits are
// `atr_stop` (a resting sell-stop order at `entry_price - atr_stop * kc0.atr`
// kept by SingleOrderPosition, falling back to `bar.close <= stop` only while
// no stop order rests), `max_hold_bars`, and `flatten_at_close`. Saved-state
// persistence across restarts is omitted until the strategy passes a
// pre-registered screen.
class SqueezeBreakout : public Strategy {
   public:
    // Throws std::invalid_argument for parameters out of range.
    explicit SqueezeBreakout(SqueezeBreakoutParams params);

    std::string_view Name() const override { return "squeeze_breakout"; }
    Requirements Needs() const override;
    void OnBar(Context& context, const types::Symbol& symbol,
               types::Timeframe timeframe, const types::Bar& bar) override;
    void OnFill(Context& context, const types::Fill& fill) override;
    void OnOrderUpdate(Context& context,
                       const types::OrderStatus& status) override;
    void OnSessionOpen(Context& context) override;
    void OnSessionClosing(Context& context, types::Timestamp close) override;
    void OnStop(Context& context) override;
    std::optional<std::map<types::Symbol, types::Decimal>> HeldPositions()
        const override {
        return std::map<types::Symbol, types::Decimal>{
            {mParams.symbol, mPosition.Held()}};
    }
    bool BusyWithOrders() const override { return mPosition.Busy(); }
    // Asked on every flat bar where the indicators (and, with target_vol, the
    // volatility) are ready, not in the closing window with flatten_at_close,
    // and the filters pass (trend_sma, and with atr_stop a Keltner ATR giving
    // a stop above zero) in place of the squeeze-release signal; the exits and
    // the stop stay its own.
    bool SetEntryOverride(EntryOverride* entries) override {
        mEntries = entries;
        return true;
    }

   private:
    // context.Log() with symbol=<symbol>, which the runner's has already;
    // the messages leave the symbol out.
    LogContext Log(Context& context) const {
        return context.Log().WithDefault("symbol", mParams.symbol);
    }
    // Sets mStopPrice atr_stop ATRs under the average price paid.
    void UpdateStopFromEntry(Context& context);
    // Has the position place or move its stop, and takes the exit if that
    // stop filled at once.
    void SyncStopAndApply(Context& context);
    // Sends the buy or the sell, or holds it for the next open if the
    // market is closed.
    void Trade(Context& context, types::Side side);
    // Takes up what the position reports: entered or exited.
    void Apply(Context& context, SingleOrderPosition::Change change);

    SqueezeBreakoutParams mParams;
    VolatilitySizer mSizer;
    SingleOrderPosition mPosition;
    types::Decimal mEntryAtr;   // kc0.atr when the entry was signalled
    types::Decimal mStopPrice;  // zero: none
    std::size_t mBarsHeld = 0;
    // The strategy's own record of being in a position, so that an entry
    // or an exit is taken up once however often it is reported.
    bool mInPosition = false;
    // A sell did not go out (the stop could not be cancelled, say): it is
    // sent again at the next bar or open.
    bool mExitDue = false;
    // With flatten_at_close: true from OnSessionClosing until OnSessionOpen
    // so no new entry starts in the closing window, and any in-flight buy
    // sells as soon as it fills.
    bool mClosingSession = false;
    bool mFlattenOnEntry = false;
    std::optional<types::Side> mDueSide;  // to send at the next open
    EntryOverride* mEntries = nullptr;
};

}  // namespace kestrel::strategy
