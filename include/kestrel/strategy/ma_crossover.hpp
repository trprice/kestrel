#pragma once

#include <cstddef>
#include <string>

#include "kestrel/strategy/position_sizing.hpp"
#include "kestrel/strategy/single_order_position.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/types/decimal.hpp"

namespace kestrel::strategy {

// The parameters are described in docs/strategies/ma-crossover.md.
struct MaCrossoverParams {
    enum class Average { kSma, kEma };
    types::Symbol symbol;
    types::Timeframe timeframe = types::Timeframe::kH1;
    std::size_t fast_period = 10;
    std::size_t slow_period = 30;
    Average average = Average::kSma;
    // Base-asset units per order; with `target_vol > 0`, optional upper cap
    // (zero: no cap).
    types::Decimal quantity;
    // Annualized target volatility to size each entry to (zero: off, buys
    // `quantity`).
    types::Decimal target_vol;
    std::size_t vol_bars = kDefaultVolBars;
    std::size_t days_per_year = kDefaultDaysPerYear;
    // With `target_vol > 0`: optional cap on quote-asset capital sized from and
    // spent (reduced by net losses, not raised by profits).
    types::Decimal allocation;
    std::string default_quote_asset = "USD";
};

// A moving-average crossover, the worked example of the Strategy interface;
// see docs/strategies/ma-crossover.md.
//
// The orders go through a SingleOrderPosition: no order is placed while one
// is working, so a cross back and forth inside one order's fills cannot stack
// two orders, and the position changes on the fills, not on the order.
class MaCrossover : public Strategy {
   public:
    // Throws std::invalid_argument for parameters out of range.
    explicit MaCrossover(MaCrossoverParams params);

    std::string_view Name() const override { return "ma_crossover"; }
    Requirements Needs() const override;
    void OnBar(Context& context, const types::Symbol& symbol,
               types::Timeframe timeframe, const types::Bar& bar) override;
    void OnSessionOpen(Context& context) override;
    void OnFill(Context& context, const types::Fill& fill) override;
    void OnOrderUpdate(Context& context,
                       const types::OrderStatus& status) override;
    std::optional<std::map<types::Symbol, types::Decimal>> HeldPositions()
        const override {
        return std::map<types::Symbol, types::Decimal>{
            {mParams.symbol, mPosition.Held()}};
    }
    bool BusyWithOrders() const override { return mPosition.Busy(); }
    // Asked on every flat bar with both averages (and, with `target_vol`, the
    // volatility) known; the exit stays any bar with the fast average under
    // the slow.
    bool SetEntryOverride(EntryOverride* entries) override {
        mEntries = entries;
        return true;
    }

   private:
    LogContext Log(Context& context) const {
        return context.Log().WithDefault("symbol", mParams.symbol);
    }

    MaCrossoverParams mParams;
    VolatilitySizer mSizer;
    SingleOrderPosition mPosition;
    EntryOverride* mEntries = nullptr;
};

}  // namespace kestrel::strategy
