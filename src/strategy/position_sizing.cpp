#include "kestrel/strategy/position_sizing.hpp"

#include <algorithm>
#include <chrono>
#include <stdexcept>
#include <utility>

#include "kestrel/strategy/orders.hpp"
#include "kestrel/strategy/patterns.hpp"

namespace kestrel::strategy {

using types::Decimal;
using types::Rounding;
using types::Side;

namespace {

constexpr std::int64_t kMaxGapBars = 7;
constexpr std::chrono::seconds kMaxGap = std::chrono::days(7);

// Divides `a / b` (`a >= 0, b > 0`) rounded down to `places` decimal places;
// if the quotient at `places` overflows int64 and `allow_coarser_scale` is
// true, tries smaller scales down to 0 before returning nullopt.
std::optional<Decimal> SafeDivideDown(const Decimal& a, const Decimal& b,
                                      int places, bool allow_coarser_scale) {
    const int min_scale = allow_coarser_scale ? 0 : places;
    for (int scale = places; scale >= min_scale; --scale) {
        try {
            return Decimal::Divide(a, b, scale, Rounding::kDown);
        } catch (const std::overflow_error&) {
            if (scale == min_scale) {
                return std::nullopt;  // no coarser scale left to try
            }
        }
    }
    return std::nullopt;
}

// Whether `quantity * price < threshold` (`quantity > 0, price > 0,
// threshold > 0`) without risking `quantity * price` overflowing Decimal when
// `quantity` is a huge user cap.
bool ProductBelow(const Decimal& quantity, const Decimal& price,
                  const Decimal& threshold) {
    try {
        return quantity * price < threshold;
    } catch (const std::overflow_error&) {
        // An overflowed positive product exceeds INT64_MAX, which is strictly
        // above any representable `threshold`.
        return false;
    }
}

// Whether `a * b <= limit` (`a >= 0, b >= 0, limit >= 0`), treating an
// overflowed product as strictly above any representable `limit`.
bool ProductAtMost(const Decimal& a, const Decimal& b, const Decimal& limit) {
    try {
        return a * b <= limit;
    } catch (const std::overflow_error&) {
        return false;
    }
}

}  // namespace

std::size_t PeriodsPerYear(types::Timeframe timeframe,
                           std::size_t days_per_year) {
    const auto step = types::FixedDuration(timeframe);
    if (!step) {
        throw std::invalid_argument("timeframe must have a fixed length");
    }
    if (days_per_year < 1 || days_per_year > 366) {
        throw std::invalid_argument("days_per_year must be 1 to 366");
    }
    std::size_t periods = 0;
    if (timeframe == types::Timeframe::kD1) {
        periods = days_per_year;
    } else {
        if (days_per_year != kDefaultDaysPerYear) {
            throw std::invalid_argument(
                "days_per_year other than 365 needs daily bars (timeframe 1d)");
        }
        periods = static_cast<std::size_t>(
            std::chrono::seconds(std::chrono::days(kDefaultDaysPerYear)) /
            *step);
    }
    if (periods == 0) {
        throw std::invalid_argument("timeframe must be under a year");
    }
    return periods;
}

std::span<const types::Bar> ActiveBarSegment(std::span<const types::Bar> bars,
                                             types::Timeframe timeframe) {
    if (bars.size() <= 1) {
        return bars;
    }
    const auto step = types::FixedDuration(timeframe);
    if (!step) {
        return bars;
    }
    const std::chrono::seconds max_gap =
        std::max(*step * kMaxGapBars, kMaxGap);
    for (std::size_t k = bars.size() - 1; k > 0; --k) {
        if (bars[k].open_time - bars[k - 1].open_time > max_gap) {
            return bars.subspan(k);
        }
    }
    return bars;
}

std::optional<Decimal> AnnualizedVolatility(std::span<const types::Bar> bars,
                                            types::Timeframe timeframe,
                                            std::size_t vol_bars,
                                            std::size_t periods_per_year) {
    return Volatility(ActiveBarSegment(bars, timeframe), vol_bars,
                      periods_per_year);
}

Decimal VolatilityTargetWeight(const Decimal& target_vol,
                               const Decimal& volatility,
                               const Decimal& max_weight) {
    if (target_vol.Sign() <= 0 || max_weight.Sign() <= 0 ||
        volatility.IsNegative()) {
        return Decimal();
    }
    if (volatility.IsZero() ||
        ProductAtMost(max_weight, volatility, target_vol)) {
        return max_weight;
    }
    const auto divided = SafeDivideDown(target_vol, volatility, 8,
                                        /*allow_coarser_scale=*/true);
    return divided ? std::min(*divided, max_weight) : max_weight;
}

std::optional<Decimal> SizePositionForNotional(const Decimal& notional,
                                               const Decimal& entry_price,
                                               const types::SymbolInfo& info,
                                               const Decimal& max_quantity) {
    const Decimal price = entry_price.Abs();
    if (notional.Sign() <= 0 || price.Sign() <= 0) {
        return std::nullopt;
    }
    const bool has_lot = info.lot_size.Sign() > 0;
    const Decimal lot = has_lot ? info.lot_size.Normalized() : Decimal();
    const int places = has_lot ? lot.Scale() : 8;

    std::optional<Decimal> divided = SafeDivideDown(
        notional, price, places, /*allow_coarser_scale=*/!has_lot);
    Decimal size;
    if (max_quantity.Sign() > 0) {
        if (!divided || *divided > max_quantity) {
            size = max_quantity;
        } else {
            size = *divided;
        }
    } else {
        if (!divided) {
            return std::nullopt;
        }
        size = *divided;
    }

    if (has_lot) {
        try {
            size = size.RoundToIncrement(lot, Rounding::kDown);
        } catch (const std::overflow_error&) {
            return std::nullopt;
        }
    }
    size = size.Normalized();
    if (size.Sign() <= 0 || size < info.min_order_size ||
        (has_lot && size < lot) ||
        (info.min_notional.Sign() > 0 &&
         ProductBelow(size, price, info.min_notional))) {
        return std::nullopt;
    }
    return size;
}

QuoteBudget::QuoteBudget(std::string quote_asset, const Decimal& allocation)
    : mQuoteAsset(std::move(quote_asset)), mAllocation(allocation) {
    if (mAllocation.IsNegative()) {
        throw std::invalid_argument("allocation cannot be negative");
    }
}

void QuoteBudget::Reset() {
    mNetQuoteSpent = Decimal();
    mUnpricedAdopted = Decimal();
    mAdoptedPrice = Decimal();
    mCountedSells.clear();
}

void QuoteBudget::Resume(const Decimal& spent) {
    Reset();
    mNetQuoteSpent = spent;
}

void QuoteBudget::NoteAdopted(const Decimal& quantity,
                              const Decimal& entry_price) {
    if (quantity.Sign() <= 0) {
        return;
    }
    if (entry_price.Sign() > 0) {
        mNetQuoteSpent += quantity * entry_price;
        mAdoptedPrice = entry_price;
    } else {
        mUnpricedAdopted += quantity;
    }
}

void QuoteBudget::LockUnpricedAdopted(const Decimal& price) const {
    if (price.Sign() <= 0 || mUnpricedAdopted.Sign() <= 0) {
        return;
    }
    mNetQuoteSpent += mUnpricedAdopted * price;
    mAdoptedPrice = price;
    mUnpricedAdopted = Decimal();
}

void QuoteBudget::DropUnpricedAdopted(const Decimal& quantity) {
    if (quantity.Sign() <= 0 || mUnpricedAdopted.Sign() <= 0) {
        return;
    }
    mUnpricedAdopted = std::max(Decimal(), mUnpricedAdopted - quantity);
}

void QuoteBudget::NoteFallbackExit(const Decimal& quantity,
                                   const Decimal& preferred_price) {
    if (quantity.Sign() <= 0) {
        return;
    }
    const Decimal price =
        preferred_price.Sign() > 0 ? preferred_price : mAdoptedPrice;
    if (price.Sign() > 0) {
        NoteSell(quantity, price);
    } else {
        DropUnpricedAdopted(quantity);
    }
}

void QuoteBudget::NoteFill(const types::Fill& fill) {
    if (fill.price.Sign() <= 0 || fill.quantity.Sign() <= 0 ||
        fill.fee.Sign() < 0) {
        return;
    }
    const Decimal quote_fee =
        (!mQuoteAsset.empty() && fill.fee_asset == mQuoteAsset) ? fill.fee
                                                                : Decimal();
    if (fill.side == Side::kBuy) {
        NoteBuy(fill.quantity, fill.price, quote_fee);
    } else {
        NoteSell(fill.quantity, fill.price, quote_fee);
    }
}

void QuoteBudget::NoteBuy(const Decimal& quantity, const Decimal& price,
                          const Decimal& quote_fee) {
    if (quantity.Sign() <= 0 || price.Sign() <= 0 || quote_fee.IsNegative()) {
        return;
    }
    LockUnpricedAdopted(price);
    mNetQuoteSpent += quantity * price + quote_fee;
}

void QuoteBudget::NoteSell(const Decimal& quantity, const Decimal& price,
                           const Decimal& quote_fee) {
    if (quantity.Sign() <= 0 || price.Sign() <= 0 || quote_fee.IsNegative()) {
        return;
    }
    LockUnpricedAdopted(price);
    mNetQuoteSpent -= quantity * price;
    mNetQuoteSpent += quote_fee;
}

void QuoteBudget::NoteCountedSell(const std::string& order_id,
                                  const Decimal& quantity,
                                  const Decimal& estimated_price) {
    if (quantity.Sign() <= 0) {
        return;
    }
    if (estimated_price.Sign() > 0) {
        LockUnpricedAdopted(estimated_price);
    }
    if (order_id.empty()) {
        NoteFallbackExit(quantity, estimated_price);
        return;
    }
    auto& entry = mCountedSells[order_id];
    entry.remaining += quantity;
    if (!entry.price && estimated_price.Sign() > 0) {
        entry.price = estimated_price;
    } else if (!entry.price && mAdoptedPrice.Sign() > 0) {
        entry.price = mAdoptedPrice;
    }
}

void QuoteBudget::ReconcileCountedSell(const std::string& order_id,
                                       const Decimal& quantity,
                                       const Decimal& actual_price,
                                       const Decimal& quote_fee) {
    if (quantity.Sign() <= 0 || order_id.empty() ||
        actual_price.Sign() <= 0) {
        return;
    }
    const auto it = mCountedSells.find(order_id);
    if (it == mCountedSells.end()) {
        return;
    }
    const Decimal matched = std::min(quantity, it->second.remaining);
    it->second.remaining -= matched;
    if (it->second.remaining.Sign() <= 0) {
        mCountedSells.erase(it);
    }
    if (matched.Sign() <= 0) {
        return;
    }
    Decimal fee = quote_fee.IsNegative() ? Decimal() : quote_fee;
    if (matched < quantity && fee.Sign() > 0) {
        fee = Decimal::Divide(fee * matched, quantity, 8, Rounding::kNearest);
    }
    NoteSell(matched, actual_price, fee);
}

std::optional<Decimal> QuoteBudget::AvailableCapital(
    Context& context, const LogContext& log,
    std::optional<Decimal> reference_price) const {
    auto balances = context.Venue().GetBalances();
    if (!balances) {
        log.Warn("cannot read balances to size the entry: {}",
                 balances.error().ToString());
        return std::nullopt;
    }
    Decimal available;
    for (const auto& balance : *balances) {
        if (balance.asset == mQuoteAsset) {
            available = balance.available;
            break;
        }
    }
    if (available.Sign() <= 0) {
        log.Info("no available {} balance to size the entry; no entry",
                 mQuoteAsset);
        return std::nullopt;
    }
    if (mAllocation.Sign() <= 0) {
        return available;
    }
    const std::optional<Decimal> pos_ref =
        (reference_price && !reference_price->IsZero())
            ? std::optional<Decimal>(reference_price->Abs())
            : std::nullopt;
    if (mUnpricedAdopted.Sign() > 0) {
        if (!pos_ref) {
            log.Warn(
                "cannot value adopted holding to check {} allocation; no entry",
                mQuoteAsset);
            return std::nullopt;
        }
        LockUnpricedAdopted(*pos_ref);
    }
    Decimal spent = mNetQuoteSpent;
    for (const auto& [id, counted] : mCountedSells) {
        (void)id;
        if (counted.remaining.Sign() <= 0) {
            continue;
        }
        const auto price = counted.price ? counted.price : pos_ref;
        if (!price || price->Sign() <= 0) {
            log.Warn(
                "cannot value settled sell to check {} allocation; no entry",
                mQuoteAsset);
            return std::nullopt;
        }
        spent -= counted.remaining * *price;
    }
    const Decimal net_committed_or_lost = std::max(Decimal(), spent);
    const Decimal remaining =
        std::max(Decimal(), mAllocation - net_committed_or_lost);
    const Decimal capital = std::min(available, remaining);
    if (capital.Sign() <= 0) {
        log.Info("no remaining {} allocation to size the entry; no entry",
                 mQuoteAsset);
        return std::nullopt;
    }
    return capital;
}

VolatilitySizer::VolatilitySizer(const types::Symbol& symbol,
                                 types::Timeframe timeframe,
                                 const Decimal& quantity,
                                 VolatilitySizingParams params,
                                 bool allow_allocation_without_target_vol)
    : mSymbol(types::NormalizeSymbol(symbol).value_or(symbol)),
      mTimeframe(timeframe),
      mParams(std::move(params)),
      mBudget(strategy::QuoteAsset(mSymbol, mParams.default_quote_asset),
              mParams.allocation) {
    if (mParams.target_vol.IsNegative()) {
        throw std::invalid_argument("target_vol cannot be negative");
    }
    if (mParams.vol_bars < 2 || mParams.vol_bars > kMaxVolBars) {
        throw std::invalid_argument("vol_bars must be 2 to 10000");
    }
    if (mParams.days_per_year < 1 || mParams.days_per_year > 366) {
        throw std::invalid_argument("days_per_year must be 1 to 366");
    }
    if (mParams.days_per_year != kDefaultDaysPerYear &&
        mTimeframe != types::Timeframe::kD1) {
        throw std::invalid_argument(
            "days_per_year other than 365 needs daily bars (timeframe 1d)");
    }
    if (mParams.target_vol.IsZero()) {
        if (quantity.Sign() <= 0) {
            throw std::invalid_argument("quantity must be positive");
        }
        if (!allow_allocation_without_target_vol &&
            mParams.allocation.Sign() > 0) {
            throw std::invalid_argument("allocation requires target_vol");
        }
        return;
    }
    if (quantity.IsNegative()) {
        throw std::invalid_argument("quantity cannot be negative");
    }
    mPeriodsPerYear = strategy::PeriodsPerYear(mTimeframe,
                                               mParams.days_per_year);
    if (mBudget.QuoteAsset().empty()) {
        throw std::invalid_argument("target_vol requires a quote asset");
    }
}

std::optional<Decimal> VolatilitySizer::Volatility(
    std::span<const types::Bar> bars) const {
    if (!Enabled()) {
        return std::nullopt;
    }
    return AnnualizedVolatility(bars, mTimeframe, mParams.vol_bars,
                                mPeriodsPerYear);
}

std::optional<Decimal> VolatilitySizer::EntryQuantity(
    Context& context, std::span<const types::Bar> bars,
    const Decimal& entry_price, const Decimal& max_quantity,
    const QuoteBudget& budget, const LogContext& log) const {
    if (!Enabled()) {
        return max_quantity;
    }
    const Decimal price = entry_price.Abs();
    if (price.Sign() <= 0) {
        log.Warn("entry price {} is not positive; no entry",
                 entry_price.ToString());
        return std::nullopt;
    }
    auto info = context.SymbolInfo(mSymbol);
    if (!info) {
        log.Warn("cannot size the entry: {}", info.error().ToString());
        return std::nullopt;
    }
    const auto vol = Volatility(bars);
    if (!vol) {
        log.Debug(
            "no volatility over {} bars ({} loaded) to size the entry; no "
            "entry",
            mParams.vol_bars, bars.size());
        return std::nullopt;
    }
    const auto capital = budget.AvailableCapital(context, log, price);
    if (!capital) {
        return std::nullopt;
    }
    const Decimal weight =
        VolatilityTargetWeight(mParams.target_vol, *vol,
                               kMaxCapitalNotionalShare);
    const Decimal notional = (*capital * weight).Normalized();
    const auto size =
        SizePositionForNotional(notional, price, *info, max_quantity);
    if (!size) {
        log.Info(
            "entry for notional {} at {} (volatility {}, target {}) is under "
            "the venue's minimum; no entry",
            notional.ToString(), price.ToString(), vol->ToString(),
            mParams.target_vol.ToString());
        return std::nullopt;
    }
    return size;
}

}  // namespace kestrel::strategy
