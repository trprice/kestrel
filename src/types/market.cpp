#include "kestrel/types/market.hpp"

#include "kestrel/types/orders.hpp"

namespace kestrel::types {

void Quote::MergeFrom(const Quote& update) {
    if (!update.symbol.empty()) {
        symbol = update.symbol;
    }
    if (!update.venue.empty()) {
        venue = update.venue;
    }
    received_time = update.received_time;
    if (update.exchange_time) {
        exchange_time = update.exchange_time;
    }
    if (update.full_book) {
        bid = update.bid;
        bid_size = update.bid_size;
        ask = update.ask;
        ask_size = update.ask_size;
        full_book = true;
    } else {
        if (update.bid) {
            bid = update.bid;
        }
        if (update.bid_size) {
            bid_size = update.bid_size;
        }
        if (update.ask) {
            ask = update.ask;
        }
        if (update.ask_size) {
            ask_size = update.ask_size;
        }
    }
    if (update.last) {
        last = update.last;
        last_taker_side = update.last_taker_side;
    }
    if (update.last_size) {
        last_size = update.last_size;
    }
}

std::optional<Decimal> Quote::PriceFor(Side side) const {
    const auto& touch = side == Side::kBuy ? ask : bid;
    return touch || full_book ? touch : last;
}

std::optional<SymbolInfo::Dust> SymbolInfo::CheckDust(
    const Decimal& quantity, std::optional<Decimal> price) const {
    if (quantity.Sign() <= 0) {
        return std::nullopt;
    }
    if (lot_size.Sign() > 0 && quantity < lot_size) {
        return Dust{DustReason::kLotSize, lot_size, std::nullopt, std::nullopt};
    }
    if (min_order_size.Sign() > 0 && quantity < min_order_size) {
        return Dust{DustReason::kMinOrderSize, min_order_size, std::nullopt,
                    std::nullopt};
    }
    if (min_notional.Sign() > 0 && price && price->Sign() > 0) {
        __extension__ using u128 = unsigned __int128;
        const auto pow10 = [](int exp) {
            u128 p = 1;
            for (int i = 0; i < exp; ++i) {
                p *= 10;
            }
            return p;
        };
        const int prod_exp = quantity.Scale() + price->Scale();
        const int lim_exp = min_notional.Scale();
        const u128 prod_scale = pow10(prod_exp);
        const u128 lim_scale = pow10(lim_exp);
        const u128 prod = static_cast<u128>(quantity.Mantissa()) *
                          static_cast<u128>(price->Mantissa());
        const u128 lim = static_cast<u128>(min_notional.Mantissa());
        const u128 prod_int = prod / prod_scale;
        const u128 lim_int = lim / lim_scale;
        bool below = prod_int < lim_int;
        if (prod_int == lim_int) {
            const u128 prod_rem = prod % prod_scale;
            const u128 lim_rem = lim % lim_scale;
            below = prod_exp >= lim_exp
                        ? prod_rem < lim_rem * pow10(prod_exp - lim_exp)
                        : prod_rem * pow10(lim_exp - prod_exp) < lim_rem;
        }
        if (below) {
            return Dust{DustReason::kMinNotional, min_notional, price,
                        quantity * *price};
        }
    }
    return std::nullopt;
}

std::string FormatDust(const Symbol& symbol, const Decimal& quantity,
                       const SymbolInfo::Dust& dust) {
    const Symbol norm = NormalizeSymbol(symbol).value_or(symbol);
    const auto parts = SplitSymbol(norm);
    std::string out = quantity.Normalized().ToString();
    if (parts && parts->quote) {
        out += ' ';
        out += parts->base;
        out += " on ";
        out += norm;
    } else {
        out += ' ';
        out += norm;
    }
    out += ", below the ";
    out += dust.limit.Normalized().ToString();
    switch (dust.reason) {
        case SymbolInfo::DustReason::kLotSize:
            out += " lot";
            break;
        case SymbolInfo::DustReason::kMinOrderSize:
            out += " minimum order size";
            break;
        case SymbolInfo::DustReason::kMinNotional:
            if (parts && parts->quote && !parts->quote->empty()) {
                out += ' ';
                out += *parts->quote;
            }
            out += " minimum notional";
            if (dust.notional && dust.price) {
                out += " (";
                out += dust.notional->Normalized().ToString();
                out += " at ";
                out += dust.price->Normalized().ToString();
                out += ')';
            }
            break;
    }
    return out;
}

std::string_view ToString(Side s) { return s == Side::kBuy ? "buy" : "sell"; }

std::string_view ToString(OrderType t) {
    switch (t) {
        case OrderType::kMarket:
            return "market";
        case OrderType::kLimit:
            return "limit";
        case OrderType::kStop:
            return "stop";
    }
    return "unknown";
}

std::string_view ToString(TimeInForce t) {
    switch (t) {
        case TimeInForce::kGtc:
            return "gtc";
        case TimeInForce::kIoc:
            return "ioc";
        case TimeInForce::kFok:
            return "fok";
        case TimeInForce::kDay:
            return "day";
    }
    return "unknown";
}

std::string_view ToString(OrderState s) {
    switch (s) {
        case OrderState::kNew:
            return "new";
        case OrderState::kPartiallyFilled:
            return "partially_filled";
        case OrderState::kFilled:
            return "filled";
        case OrderState::kCancelled:
            return "cancelled";
        case OrderState::kRejected:
            return "rejected";
        case OrderState::kExpired:
            return "expired";
    }
    return "unknown";
}

}  // namespace kestrel::types
