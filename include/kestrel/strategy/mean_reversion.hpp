#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <string>

#include "kestrel/strategy/position_sizing.hpp"
#include "kestrel/strategy/single_order_position.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/types/decimal.hpp"

namespace kestrel::strategy {

// The parameters are described in docs/strategies/mean-reversion.md.
struct MeanReversionParams {
    types::Symbol symbol;
    // Base-asset units per order; with `target_vol > 0`, optional upper cap
    // (zero: no cap).
    types::Decimal quantity;
    types::Timeframe timeframe = types::Timeframe::kH1;
    std::size_t rsi_period = 14;
    types::Decimal oversold{30, 0};
    types::Decimal overbought{70, 0};  // 0 or 100: off
    std::size_t bollinger_period = 0;  // zero: off
    types::Decimal bollinger_width{2, 0};
    std::size_t exit_sma = 0;   // zero: off
    std::size_t trend_sma = 0;  // zero: off
    types::Decimal atr_stop;    // zero: off
    std::size_t atr_bars = 14;
    std::size_t max_hold_bars = 0;  // zero: never
    bool flatten_at_close = false;
    types::Decimal target_vol;  // annualized; zero: off
    std::size_t vol_bars = kDefaultVolBars;
    std::size_t days_per_year = kDefaultDaysPerYear;
    types::Decimal allocation;  // with target_vol: quote budget cap
    std::string default_quote_asset = "USD";
};

// RSI and Bollinger Band mean reversion, covering both classic RSI /
// Bollinger pullbacks and short-horizon Connors RSI(2) dips; see
// docs/strategies/mean-reversion.md.
//
// The orders go through a SingleOrderPosition: no order is placed while one
// is working, and the position changes on the fills, not on the order. An
// order due while the market is closed is sent at the next open, an entry
// only if the bars since have not cancelled its signal.
//
// With atr_stop set, the stop is a sell-stop order resting at the venue,
// which the SingleOrderPosition keeps; the close is checked against the stop
// level only while no stop order could be placed. With a state store
// (Context::State) the position, its entry price and ATR, the stop level and
// the bars held are saved, and picked up again by OnStart after a restart.
class MeanReversion : public Strategy {
   public:
    // Throws std::invalid_argument for parameters out of range.
    explicit MeanReversion(MeanReversionParams params);

    std::string_view Name() const override { return "mean_reversion"; }
    Requirements Needs() const override;
    void OnStart(Context& context) override;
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
    std::map<types::Symbol, types::Decimal> AdoptedPositions() const override {
        if (mPosition.Adopted().Sign() <= 0) {
            return {};
        }
        return {{mParams.symbol, mPosition.Adopted()}};
    }
    bool MayAdopt() const override { return true; }
    bool BusyWithOrders() const override { return mPosition.Busy(); }
    // Asked on every flat bar where the filters pass (trend_sma, with
    // atr_stop an ATR giving a stop above zero, and with target_vol the
    // volatility ready) in place of the RSI and Bollinger signal; the exits
    // and the stop stay the strategy's own.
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
    std::string StateKey() const {
        return "mean_reversion/" + mPosition.NormalizedSymbol();
    }
    // Saves the position while long, and erases the saved state when flat.
    // A failure is logged and tried again (mStateDirty).
    void SyncState(Context& context);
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

    MeanReversionParams mParams;
    VolatilitySizer mSizer;
    bool mRsiExit = true;
    // False when the saved state or the venue could not be read at the
    // start: the strategy then does nothing, rather than trade blind.
    bool mReady = true;
    SingleOrderPosition mPosition;
    types::Decimal mEntryAtr;   // the ATR when the entry was signalled
    types::Decimal mStopPrice;  // zero: none
    std::size_t mBarsHeld = 0;
    // The strategy's own record of being in a position, so that an entry
    // or an exit is taken up once however often it is reported.
    bool mInPosition = false;
    // A sell did not go out (the stop could not be cancelled, say): it is
    // sent again at the next bar or open.
    bool mExitDue = false;
    // The session began closing while the entry was still working: with
    // flatten_at_close it is sold as soon as it is in.
    bool mFlattenOnEntry = false;
    // The last save or erase of the state failed and is to be tried again.
    bool mStateDirty = false;
    std::optional<types::Side> mDueSide;  // to send at the next open
    EntryOverride* mEntries = nullptr;
};

}  // namespace kestrel::strategy
