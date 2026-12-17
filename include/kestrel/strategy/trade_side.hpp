#pragma once

#include <optional>
#include <span>
#include <vector>

#include "kestrel/types/decimal.hpp"
#include "kestrel/types/market.hpp"
#include "kestrel/types/orders.hpp"

namespace kestrel::strategy {

// Which way a trade goes, for strategies whose logic is written once in long
// terms: a short is the long side with every price negated. Bars are
// mirrored on the way in (a short's "high" is the negated low), orders on the
// way out (buy and sell swapped, prices negated) and fills and order updates
// on the way back, so "buy to enter, sell-stop below to protect, highest
// high since entry" reads the same either way. Each mapping is its own
// inverse. Offsets that scale with the price must then be written as
// p ± |p|·f, not p·(1 ± f), so they move the same way either side of zero.
//
// Quantities are never negated: an order for 10 is 10 shares either way.
class TradeSide {
   public:
    TradeSide() = default;
    explicit TradeSide(bool is_short) : mShort(is_short) {}

    bool Short() const { return mShort; }
    void SetShort(bool is_short) { mShort = is_short; }
    const char* Name() const { return mShort ? "short" : "long"; }

    // A price between the trade's terms and the market's.
    types::Decimal Price(const types::Decimal& price) const {
        return mShort ? -price : price;
    }
    std::optional<types::Decimal> Price(
        const std::optional<types::Decimal>& price) const {
        if (!price) {
            return std::nullopt;
        }
        return Price(*price);
    }
    // An order side between the trade's terms and the market's.
    types::Side OrderSide(types::Side side) const {
        if (!mShort) {
            return side;
        }
        return side == types::Side::kBuy ? types::Side::kSell
                                         : types::Side::kBuy;
    }

    types::Bar Mirror(const types::Bar& bar) const {
        if (!mShort) {
            return bar;
        }
        types::Bar out = bar;
        out.open = -bar.open;
        out.high = -bar.low;
        out.low = -bar.high;
        out.close = -bar.close;
        return out;
    }
    // `bars` in the trade's terms. For a short, the mirrored bars are kept in
    // this object until the next call, so the span is good until then.
    std::span<const types::Bar> Mirror(std::span<const types::Bar> bars) const {
        if (!mShort) {
            return bars;
        }
        mMirrored.clear();
        mMirrored.reserve(bars.size());
        for (const types::Bar& bar : bars) {
            mMirrored.push_back(Mirror(bar));
        }
        return mMirrored;
    }

    types::OrderRequest Mirror(types::OrderRequest request) const {
        request.side = OrderSide(request.side);
        request.limit_price = Price(request.limit_price);
        request.stop_price = Price(request.stop_price);
        return request;
    }
    types::OcoRequest Mirror(types::OcoRequest request) const {
        request.side = OrderSide(request.side);
        request.limit_price = Price(request.limit_price);
        request.stop_price = Price(request.stop_price);
        return request;
    }
    types::Fill Mirror(types::Fill fill) const {
        fill.side = OrderSide(fill.side);
        fill.price = Price(fill.price);
        return fill;
    }
    types::OrderStatus Mirror(types::OrderStatus status) const {
        status.side = OrderSide(status.side);
        status.limit_price = Price(status.limit_price);
        status.stop_price = Price(status.stop_price);
        status.average_fill_price = Price(status.average_fill_price);
        return status;
    }

   private:
    bool mShort = false;
    mutable std::vector<types::Bar> mMirrored;
};

}  // namespace kestrel::strategy
