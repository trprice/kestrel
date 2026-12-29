#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>

#include "kestrel/strategy/strategy.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/market.hpp"
#include "kestrel/types/timeframe.hpp"

// Volatility-targeted position sizing and per-slot quote-budget tracking for
// single-symbol bar strategies (ma_crossover, mean_reversion, squeeze_breakout,
// breakout).
namespace kestrel::strategy {

inline constexpr std::size_t kDefaultVolBars = 90;
inline constexpr std::size_t kMaxVolBars = 10000;
inline constexpr std::size_t kDefaultDaysPerYear = 365;

// At most 99% of the available (or allocated) quote capital is spent on one
// entry, leaving 1% headroom for fees and slippage / stop-trigger gaps.
inline const types::Decimal kMaxCapitalNotionalShare{99, 2};

// Bars of `timeframe` in a trading year: `days_per_year` for daily bars (365
// for crypto, 252 for US equities), or the number of `timeframe` bars in 365
// round-the-clock days for other fixed-duration timeframes (which require
// `days_per_year == 365`). Throws std::invalid_argument if `days_per_year` is
// outside [1, 366], `timeframe` has no fixed duration or is a year or longer,
// or `days_per_year != 365` on non-daily bars.
std::size_t PeriodsPerYear(types::Timeframe timeframe,
                           std::size_t days_per_year = kDefaultDaysPerYear);

// The trailing contiguous segment of `bars` after any halt or delisting gap
// (adjacent bars more than max(7 periods, 7 days) apart), so return volatility
// never joins prices across a multi-week suspension as a single bar's return.
std::span<const types::Bar> ActiveBarSegment(std::span<const types::Bar> bars,
                                             types::Timeframe timeframe);

// Annualized sample standard deviation of the last `vol_bars` close-to-close
// returns since the last halt/relisting gap; nullopt when fewer than
// `vol_bars + 1` bars exist after the gap or any close is non-positive.
std::optional<types::Decimal> AnnualizedVolatility(
    std::span<const types::Bar> bars, types::Timeframe timeframe,
    std::size_t vol_bars, std::size_t periods_per_year);

// Capital fraction `min(target_vol / volatility, max_weight)` to 8 decimal
// places (rounded down). When `volatility == 0` (flat positive closes) or
// `target_vol >= max_weight * volatility`, returns `max_weight` without
// dividing so arbitrarily small volatility cannot overflow Decimal. Returns 0
// when `target_vol <= 0`, `max_weight <= 0`, or `volatility < 0`.
types::Decimal VolatilityTargetWeight(
    const types::Decimal& target_vol, const types::Decimal& volatility,
    const types::Decimal& max_weight = kMaxCapitalNotionalShare);

// Base-asset quantity for a quote `notional` at `entry_price` (using
// `|entry_price|`), capped by `max_quantity` when positive, rounded down to
// `info.lot_size` (or 8 places when `info.lot_size <= 0`), and checked against
// `info.min_order_size` and `info.min_notional`. Nullopt when the resulting
// size is zero, dust, or unrepresentable in Decimal.
std::optional<types::Decimal> SizePositionForNotional(
    const types::Decimal& notional, const types::Decimal& entry_price,
    const types::SymbolInfo& info, const types::Decimal& max_quantity = {});

// Quote-asset capital available to a strategy slot, optionally capped by
// `allocation`. Net realized quote losses (plus currently deployed quote cost)
// reduce what remains of `allocation`, while net profits do not raise the cap,
// matching SpotBook and Breakout (#87).
class QuoteBudget {
   public:
    QuoteBudget() = default;
    // Throws std::invalid_argument if `allocation` is negative.
    QuoteBudget(std::string quote_asset, const types::Decimal& allocation);

    const std::string& QuoteAsset() const { return mQuoteAsset; }
    const types::Decimal& Allocation() const { return mAllocation; }
    const types::Decimal& NetQuoteSpent() const { return mNetQuoteSpent; }

    void Reset();

    // Goes on from `spent`, the net quote cash put in before a restart (gains
    // and losses included).
    void Resume(const types::Decimal& spent);

    // Startup restoration/adoption of `quantity` held from before a restart.
    // When `entry_price > 0`, counts `quantity * entry_price` as deployed;
    // otherwise defers valuation until LockUnpricedAdopted sees a positive
    // price.
    void NoteAdopted(const types::Decimal& quantity,
                     const types::Decimal& entry_price);
    void LockUnpricedAdopted(const types::Decimal& price) const;
    void DropUnpricedAdopted(const types::Decimal& quantity);
    // Credits an exit settled without fills (e.g. an unanswered market sell
    // confirmed via VenueHeld) at `preferred_price` when positive, falling back
    // to any locked adopted price, or dropping unpriced adopted shares if no
    // positive price has ever been seen.
    void NoteFallbackExit(const types::Decimal& quantity,
                          const types::Decimal& preferred_price);

    // Records a fill's quote cash flow (`Side::kBuy` spends, `Side::kSell`
    // returns; fees in `QuoteAsset()` add to spend).
    void NoteFill(const types::Fill& fill);
    void NoteBuy(const types::Decimal& quantity, const types::Decimal& price,
                 const types::Decimal& quote_fee = {});
    void NoteSell(const types::Decimal& quantity, const types::Decimal& price,
                  const types::Decimal& quote_fee = {});

    // Records `quantity` sold by a closed order whose fills have not arrived
    // yet (e.g. an overdue stop settled via GetOrder / VenueHeld). If the late
    // fill for `order_id` arrives afterwards, ReconcileCountedSell replaces the
    // estimated proceeds for `quantity` with the actual fill price and fee.
    void NoteCountedSell(const std::string& order_id,
                         const types::Decimal& quantity,
                         const types::Decimal& estimated_price);
    void ReconcileCountedSell(const std::string& order_id,
                              const types::Decimal& quantity,
                              const types::Decimal& actual_price,
                              const types::Decimal& quote_fee = {});

    // Reads `GetBalances()` for `QuoteAsset()` and applies `allocation` when
    // positive. Logs and returns nullopt if balances cannot be read, no quote
    // balance is available, or no `allocation` remains.
    std::optional<types::Decimal> AvailableCapital(
        Context& context, const LogContext& log,
        std::optional<types::Decimal> reference_price = std::nullopt) const;

   private:
    struct CountedSell {
        types::Decimal remaining;
        std::optional<types::Decimal> price;
    };

    std::string mQuoteAsset;
    types::Decimal mAllocation;
    mutable types::Decimal mNetQuoteSpent;
    mutable types::Decimal mUnpricedAdopted;
    mutable types::Decimal mAdoptedPrice;
    std::map<std::string, CountedSell> mCountedSells;
};

struct VolatilitySizingParams {
    types::Decimal target_vol;  // annualized; 0: off
    std::size_t vol_bars = kDefaultVolBars;
    std::size_t days_per_year = kDefaultDaysPerYear;
    types::Decimal allocation;  // quote budget cap; 0: none
    std::string default_quote_asset = "USD";
};

// Reusable volatility-targeted entry sizer for single-symbol strategies.
//
// When `params.target_vol == 0`, sizing is disabled (`Enabled() == false`),
// `WarmupBars()` is 0, and `EntryQuantity` returns `max_quantity` directly.
// When `params.target_vol > 0`, `EntryQuantity` sizes each entry to
// `min(target_vol / vol, 0.99)` of `budget.AvailableCapital(...)` divided by
// `|entry_price|`, optionally capped by `max_quantity` (when positive),
// rounded down to the venue's lot size, and skipped when under the venue's
// minimum order size or notional.
class VolatilitySizer {
   public:
    VolatilitySizer() = default;
    // Validates `params` and `quantity` for `symbol` and `timeframe`.
    // When `params.target_vol == 0`, `quantity` must be positive, and
    // `allocation > 0` requires `allow_allocation_without_target_vol` (for
    // strategies like `breakout` that also use `allocation` with
    // `risk_fraction`). When `params.target_vol > 0`, `quantity` may be zero
    // (uncapped) or positive (an upper cap), never negative.
    VolatilitySizer(const types::Symbol& symbol, types::Timeframe timeframe,
                    const types::Decimal& quantity,
                    VolatilitySizingParams params,
                    bool allow_allocation_without_target_vol = false);

    bool Enabled() const { return mParams.target_vol.Sign() > 0; }
    std::size_t WarmupBars() const {
        return Enabled() ? mParams.vol_bars + 1 : 0;
    }
    std::size_t PeriodsPerYear() const { return mPeriodsPerYear; }
    const types::Decimal& TargetVol() const { return mParams.target_vol; }
    std::size_t VolBars() const { return mParams.vol_bars; }
    const std::string& QuoteAsset() const { return mBudget.QuoteAsset(); }

    QuoteBudget& Budget() { return mBudget; }
    const QuoteBudget& Budget() const { return mBudget; }

    // Annualized close-to-close return volatility over the active bar segment;
    // nullopt when disabled or too few valid bars are loaded.
    std::optional<types::Decimal> Volatility(
        std::span<const types::Bar> bars) const;

    // Entry size using an external `QuoteBudget` (e.g. `SingleOrderPosition`'s
    // value-owned budget) or this sizer's own `Budget()`. A strategy on
    // `SingleOrderPosition` must pass `Position().Budget()`: that is the
    // ledger its fills update, and the sizer's own copy never sees them. The
    // overload without a budget is for strategies (such as `breakout`) that
    // feed `Budget()` themselves.
    std::optional<types::Decimal> EntryQuantity(
        Context& context, std::span<const types::Bar> bars,
        const types::Decimal& entry_price, const types::Decimal& max_quantity,
        const QuoteBudget& budget, const LogContext& log) const;
    std::optional<types::Decimal> EntryQuantity(
        Context& context, std::span<const types::Bar> bars,
        const types::Decimal& entry_price, const types::Decimal& max_quantity,
        const LogContext& log) const {
        return EntryQuantity(context, bars, entry_price, max_quantity, mBudget,
                             log);
    }

   private:
    types::Symbol mSymbol;
    types::Timeframe mTimeframe = types::Timeframe::kD1;
    VolatilitySizingParams mParams;
    QuoteBudget mBudget;
    std::size_t mPeriodsPerYear = 0;
};

}  // namespace kestrel::strategy
