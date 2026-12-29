#include "kestrel/strategy/spot_book.hpp"

#include <algorithm>
#include <stdexcept>
#include <utility>

#include "kestrel/strategy/orders.hpp"
#include "kestrel/trading/order_recovery.hpp"

namespace kestrel::strategy {

using types::Decimal;
using types::OrderState;
using types::Rounding;
using types::Side;

namespace {

bool IsClosed(OrderState state) {
    return state == OrderState::kFilled || ClosedUnfilled(state);
}

std::optional<Decimal> PositiveOr(const std::optional<Decimal>& primary,
                                  const std::optional<Decimal>& fallback) {
    if (primary && primary->Sign() > 0) {
        return primary;
    }
    if (fallback && fallback->Sign() > 0) {
        return fallback;
    }
    return std::nullopt;
}

}  // namespace

SpotBook::SpotBook(const std::vector<types::Symbol>& symbols,
                   types::Timeframe timeframe, const std::string& default_quote,
                   const Decimal& allocation)
    : mTimeframe(timeframe), mAllocation(allocation) {
    if (mAllocation.IsNegative()) {
        throw std::invalid_argument("allocation cannot be negative");
    }
    for (const auto& symbol : symbols) {
        auto parts = types::SplitSymbol(symbol);
        if (parts && !parts->quote && !default_quote.empty()) {
            parts->quote = default_quote;
        }
        if (!parts || !parts->quote) {
            throw std::invalid_argument("symbol " + symbol +
                                        " has no quote asset");
        }
        if (parts->base == *parts->quote) {
            // A ticker named like the cash ("USD", an ETF): its holdings
            // and the cash balance could not be told apart.
            throw std::invalid_argument("symbol " + symbol +
                                        " is named like its quote asset");
        }
        if (!mBase.emplace(symbol, parts->base).second) {
            throw std::invalid_argument("symbol " + symbol +
                                        " is listed twice");
        }
        for (const auto& [other, base] : mBase) {
            if (other != symbol && base == parts->base) {
                std::string message = "symbols ";
                message += other;
                message += " and ";
                message += symbol;
                message += " share the base asset ";
                message += base;
                throw std::invalid_argument(message);
            }
        }
        if (mQuote.empty()) {
            mQuote = *parts->quote;
        } else if (*parts->quote != mQuote) {
            throw std::invalid_argument(
                "all symbols must share one quote asset (" + mQuote + ", " +
                *parts->quote + ")");
        }
    }
}

void SpotBook::AdoptHoldings(Context& context, bool adopt) {
    auto balances = context.Venue().GetBalances();
    if (!balances) {
        if (adopt) {
            context.Log().Warn(
                "cannot read the account's balances: {}; nothing adopted",
                balances.error().ToString());
        }
        return;
    }
    for (const auto& balance : *balances) {
        for (const auto& [symbol, base] : mBase) {
            if (balance.asset != base || balance.total.Sign() <= 0) {
                continue;
            }
            const std::string amount = balance.total.Normalized().ToString();
            if (!adopt) {
                context.Log().Warn(
                    "the account holds {} {}, which this run did not buy: it "
                    "is not counted, and not sold (adopt_holdings counts it)",
                    amount, base);
            } else if (balance.available.Sign() > 0) {
                // What is free to sell: a part locked in an order is not.
                mHeld[symbol] = balance.available;
                mAdopted[symbol] = balance.available;
                if (const auto price = LastClose(context, symbol);
                    price && price->Sign() > 0) {
                    mNetQuoteSpent += balance.available * *price;
                } else {
                    mUnpricedAdopted[symbol] = balance.available;
                }
                context.Log().Info(
                    "adopting {} {} the account holds: held from now on",
                    balance.available.Normalized().ToString(), base);
            }
        }
    }
}

void SpotBook::ResumeAccount(Context& context,
                             const trading::PaperAccountState& account) {
    for (const auto& position : account.positions) {
        if (!mBase.contains(position.symbol)) {
            continue;
        }
        // Spent less got back is what is held at cost, less what has been
        // realized (which has every fee off it).
        mNetQuoteSpent +=
            position.quantity * position.average_price - position.realized_pnl;
        if (position.quantity.Sign() > 0) {
            mHeld[position.symbol] = position.quantity;
            context.Log().Info("took up {} {} from before the restart",
                               position.quantity.Normalized().ToString(),
                               position.symbol);
        }
    }
}

std::vector<SpotBook::Closed> SpotBook::Reconcile(Context& context) {
    std::vector<Closed> closed;
    for (auto it = mOrders.begin(); it != mOrders.end();) {
        auto status = context.Venue().GetOrder(it->first);
        const bool gone = (status && IsClosed(status->state)) ||
                          (!status && status.error().category ==
                                          types::ErrorCategory::kNotFound);
        if (!gone) {
            if (status) {
                it->second.venue_filled =
                    std::max(it->second.venue_filled, status->filled_quantity);
            }
            ++it;
            continue;
        }
        context.Log().Warn("order {} had closed unnoticed", it->first);
        const types::Symbol sym = status && !status->symbol.empty()
                                      ? status->symbol
                                      : it->second.symbol;
        const bool any_filled =
            (status && (status->state == OrderState::kFilled ||
                        status->filled_quantity.Sign() > 0)) ||
            it->second.filled.Sign() > 0;
        if (status) {
            const auto fill_price =
                PositiveOr(status->average_fill_price, it->second.placed_price);
            CountFilled(it->first, it->second, sym, status->filled_quantity,
                        fill_price);
        }
        closed.push_back({it->second.sell, any_filled, sym});
        it = mOrders.erase(it);
    }
    for (auto it = mPending.begin(); it != mPending.end();) {
        auto looked = context.Venue().LookupPendingPlacement(it->placement);
        if (!looked || looked->found.empty()) {
            ++it;
            continue;
        }
        const auto& status = looked->found[0];
        if (!status.order_id.empty() && types::IsActive(status.state)) {
            context.TrackOrder(status);
            const Decimal venue_filled =
                std::max(it->filled, status.filled_quantity);
            mOrders[status.order_id] = OrderInfo{
                it->sell, it->symbol, it->quantity, it->filled,
                it->placed_price, venue_filled};
            it = mPending.erase(it);
            continue;
        }
        if (IsClosed(status.state)) {
            context.Log().Warn("unanswered order {} had closed",
                               status.order_id);
            const types::Symbol sym =
                !status.symbol.empty() ? status.symbol : it->symbol;
            const bool any_filled = status.state == OrderState::kFilled ||
                                    status.filled_quantity.Sign() > 0 ||
                                    it->filled.Sign() > 0;
            if (!status.order_id.empty()) {
                const auto fill_price =
                    PositiveOr(status.average_fill_price, it->placed_price);
                CountFilled(status.order_id,
                            OrderInfo{it->sell, it->symbol, it->quantity,
                                      it->filled, it->placed_price, Decimal()},
                            sym, status.filled_quantity, fill_price);
            }
            closed.push_back({it->sell, any_filled, sym});
            it = mPending.erase(it);
            continue;
        }
        ++it;
    }
    return closed;
}

void SpotBook::LockUnpricedAdopted(const types::Symbol& symbol,
                                   const Decimal& price) {
    if (price.Sign() <= 0) {
        return;
    }
    if (const auto it = mUnpricedAdopted.find(symbol);
        it != mUnpricedAdopted.end()) {
        mNetQuoteSpent += it->second * price;
        mUnpricedAdopted.erase(it);
    }
}

void SpotBook::CountFilled(const std::string& order_id, const OrderInfo& info,
                           const types::Symbol& symbol,
                           const Decimal& filled_quantity,
                           const std::optional<Decimal>& fill_price) {
    if (order_id.empty() || filled_quantity <= info.filled || symbol.empty()) {
        return;
    }
    if (fill_price && fill_price->Sign() > 0) {
        LockUnpricedAdopted(symbol, *fill_price);
    }
    const Decimal delta = filled_quantity - info.filled;
    Decimal& held = mHeld[symbol];
    held = info.sell ? std::max(held - delta, Decimal()) : held + delta;
    auto& counted = mCounted[order_id];
    counted.sell = info.sell;
    counted.symbol = symbol;
    counted.remaining += delta;
    if (!counted.price && fill_price && fill_price->Sign() > 0) {
        counted.price = fill_price;
    }
}

bool SpotBook::SellOut() const {
    return std::ranges::any_of(
               mOrders, [](const auto& order) { return order.second.sell; }) ||
           std::ranges::any_of(
               mPending, [](const PendingOrder& p) { return p.sell; });
}

bool SpotBook::HasPending(const types::Symbol& symbol) const {
    return std::ranges::any_of(mPending, [&](const PendingOrder& p) {
        return p.symbol == symbol;
    });
}

Decimal SpotBook::Held(const types::Symbol& symbol) const {
    const auto it = mHeld.find(symbol);
    return it == mHeld.end() ? Decimal() : it->second;
}

std::map<types::Symbol, Decimal> SpotBook::Holdings() const {
    std::map<types::Symbol, Decimal> out;
    for (const auto& [symbol, base] : mBase) {
        (void)base;
        out[symbol] = Held(symbol);
    }
    return out;
}

Decimal SpotBook::Sellable(Context& context,
                           const types::Symbol& symbol) const {
    const Decimal held = Held(symbol);
    if (held.Sign() <= 0) {
        return Decimal();
    }
    auto info = context.SymbolInfo(symbol);
    if (!info) {
        return Decimal();
    }
    const Decimal quantity =
        held.RoundToIncrement(info->lot_size, Rounding::kDown);
    const auto price = LastClose(context, symbol);
    if (quantity < info->min_order_size ||
        (info->min_notional.Sign() > 0 && price &&
         quantity * *price < info->min_notional)) {
        return Decimal();  // dust: as good as not held
    }
    return quantity;
}

std::optional<Decimal> SpotBook::LastClose(Context& context,
                                           const types::Symbol& symbol) const {
    const auto bars = context.Bars(symbol, mTimeframe);
    if (bars.empty()) {
        return std::nullopt;
    }
    return bars.back().close;
}

std::optional<Decimal> SpotBook::AvailableQuote(Context& context) const {
    auto balances = context.Venue().GetBalances();
    if (!balances) {
        return std::nullopt;
    }
    Decimal cash;
    for (const auto& balance : *balances) {
        if (balance.asset == mQuote) {
            cash = balance.available;
        }
    }
    return cash;
}

std::optional<Decimal> SpotBook::HeldValue(Context& context) const {
    Decimal total;
    for (const auto& [symbol, held] : mHeld) {
        if (held.Sign() > 0) {
            const auto price = LastClose(context, symbol);
            if (!price) {
                return std::nullopt;
            }
            total += held * *price;
        }
    }
    return total;
}

// B_self. Under the runner, what it holds back for these buys (R_i(Q)), so
// Equity = H + B_self + A_eff stays H + total for a book alone on the
// account. Elsewhere, the book's own buys at the last close.
std::optional<Decimal> SpotBook::OpenBuyReserve(Context& context) const {
    if (auto tracked = context.OwnBuyReserve(mQuote)) {
        // The runner reserves only what is still to fill. What the venue has
        // filled but this book has not yet seen as fills is paid for and not
        // yet in the holdings either: it belongs here until the fills come.
        Decimal reserve = *tracked;
        for (const auto& [id, order] : mOrders) {
            const Decimal venue_filled =
                std::max(order.venue_filled,
                         context.VenueFilled(order.symbol, id));
            const Decimal unseen = venue_filled - order.filled;
            if (order.sell || unseen.Sign() <= 0) {
                continue;
            }
            auto price = LastClose(context, order.symbol);
            if (!price) {
                price = order.placed_price;
            }
            if (!price) {
                return std::nullopt;
            }
            reserve += unseen * *price;
        }
        return reserve;
    } else if (tracked.error().category !=
               types::ErrorCategory::kUnsupported) {
        return std::nullopt;
    }
    Decimal reserve;
    const auto add = [&](bool sell, const types::Symbol& symbol,
                         const Decimal& quantity, const Decimal& filled,
                         const std::optional<Decimal>& placed_price) -> bool {
        if (sell || quantity <= filled) {
            return true;
        }
        auto price = LastClose(context, symbol);
        if (!price) {
            price = placed_price;
        }
        if (!price) {
            return false;
        }
        reserve += (quantity - filled) * *price;
        return true;
    };
    for (const auto& [id, order] : mOrders) {
        (void)id;
        if (!add(order.sell, order.symbol, order.quantity, order.filled,
                 order.placed_price)) {
            return std::nullopt;
        }
    }
    for (const auto& pending : mPending) {
        if (!add(pending.sell, pending.symbol, pending.quantity, pending.filled,
                 pending.placed_price)) {
            return std::nullopt;
        }
    }
    return reserve;
}

std::optional<Decimal> SpotBook::NetQuoteSpent(Context& context) const {
    for (auto it = mUnpricedAdopted.begin(); it != mUnpricedAdopted.end();) {
        const auto price = LastClose(context, it->first);
        if (!price || price->Sign() <= 0) {
            return std::nullopt;
        }
        mNetQuoteSpent += it->second * *price;
        it = mUnpricedAdopted.erase(it);
    }
    Decimal spent = mNetQuoteSpent;
    for (const auto& [id, counted] : mCounted) {
        (void)id;
        if (counted.remaining.Sign() <= 0) {
            continue;
        }
        auto price = counted.price ? counted.price
                                   : LastClose(context, counted.symbol);
        if (!price || price->Sign() <= 0) {
            return std::nullopt;
        }
        const Decimal notional = counted.remaining * *price;
        spent += counted.sell ? -notional : notional;
    }
    return spent;
}

std::optional<Decimal> SpotBook::BudgetedCash(Context& context,
                                              const Decimal& available,
                                              const Decimal& held,
                                              const Decimal& reserved) const {
    const auto spent = NetQuoteSpent(context);
    if (!spent) {
        return std::nullopt;
    }
    const Decimal committed = std::max(held, *spent) + reserved;
    return std::min(available, std::max(Decimal(), mAllocation - committed));
}

std::optional<Decimal> SpotBook::Equity(Context& context) const {
    const auto available = AvailableQuote(context);
    if (!available) {
        return std::nullopt;
    }
    const auto held = HeldValue(context);
    const auto reserved = OpenBuyReserve(context);
    if (!held || !reserved) {
        return std::nullopt;
    }
    Decimal cash = *available;
    if (mAllocation.Sign() > 0) {
        const auto budgeted = BudgetedCash(context, *available, *held,
                                           *reserved);
        if (!budgeted) {
            return std::nullopt;
        }
        cash = *budgeted;
    }
    return *held + *reserved + cash;
}

std::optional<Decimal> SpotBook::FreeCash(Context& context) const {
    const auto available = AvailableQuote(context);
    if (!available || mAllocation.IsZero()) {
        return available;
    }
    const auto held = HeldValue(context);
    const auto reserved = OpenBuyReserve(context);
    if (!held || !reserved) {
        return std::nullopt;
    }
    return BudgetedCash(context, *available, *held, *reserved);
}

std::optional<std::string> SpotBook::Place(Context& context,
                                           const types::Symbol& symbol,
                                           Side side, const Decimal& quantity) {
    const auto placed_price = LastClose(context, symbol);
    types::OrderRequest request;
    request.symbol = symbol;
    request.side = side;
    request.type = types::OrderType::kMarket;
    request.quantity = quantity;
    const auto sub = SubmitOrder(
        context, request,
        std::string(types::ToString(side)) + " " + quantity.ToString());
    if (sub.outcome == SubmitOutcome::kRefused) {
        return std::nullopt;
    }
    if (sub.outcome == SubmitOutcome::kUnanswered) {
        trading::PendingPlacement placement = sub.pending.value_or(
            trading::BuildPendingPlacement(request, context.Now()));
        mPending.push_back(PendingOrder{side == Side::kSell, symbol,
                                        sub.client_order_id, quantity,
                                        Decimal(), placed_price,
                                        std::move(placement)});
        return std::nullopt;
    }
    context.Log().Info("{} {} {} (order {}, {})", types::ToString(side),
                       quantity.ToString(), symbol, sub.ack->order_id,
                       types::ToString(sub.ack->state));
    // Tracked even when it filled at once (a market order on the paper venue
    // or Binance.US): its cash has moved but its fill is still on the way,
    // and until that is counted the holdings are out of date.
    if (!ClosedUnfilled(sub.ack->state)) {
        mOrders[sub.ack->order_id] = OrderInfo{
            side == Side::kSell, symbol, quantity, Decimal(), placed_price,
            sub.ack->state == OrderState::kFilled ? quantity : Decimal()};
    }
    return sub.ack->order_id;
}

void SpotBook::OnFill(const types::Fill& fill) {
    if (fill.price.Sign() <= 0 || fill.quantity.Sign() <= 0 ||
        fill.fee.Sign() < 0) {
        return;
    }
    const auto base = mBase.find(fill.symbol);
    if (base == mBase.end()) {
        return;
    }
    if (const auto ord = mOrders.find(fill.order_id); ord != mOrders.end()) {
        ord->second.filled += fill.quantity;
        if (ord->second.filled >= ord->second.quantity) {
            mOrders.erase(ord);  // all of it filled and counted
        }
    } else {
        const bool is_sell = fill.side == Side::kSell;
        for (auto p = mPending.begin(); p != mPending.end(); ++p) {
            if (p->symbol != fill.symbol || p->sell != is_sell ||
                (!p->client_order_id.empty() &&
                 !fill.client_order_id.empty() &&
                 p->client_order_id != fill.client_order_id)) {
                continue;
            }
            p->filled += fill.quantity;
            if (p->filled >= p->quantity) {
                mPending.erase(p);
            } else if (!fill.order_id.empty()) {
                mOrders[fill.order_id] =
                    OrderInfo{p->sell, p->symbol, p->quantity, p->filled,
                              p->placed_price, p->filled};
                mPending.erase(p);
            }
            break;
        }
    }
    // A fill of an order Reconcile counted from its status: not again.
    LockUnpricedAdopted(fill.symbol, fill.price);
    const Decimal quote_notional = fill.quantity * fill.price;
    if (fill.side == Side::kBuy) {
        mNetQuoteSpent += quote_notional;
    } else {
        mNetQuoteSpent -= quote_notional;
    }
    if (fill.fee_asset == mQuote) {
        mNetQuoteSpent += fill.fee;
    }
    Decimal quantity = fill.quantity;
    if (const auto counted = mCounted.find(fill.order_id);
        counted != mCounted.end()) {
        const Decimal skip = std::min(quantity, counted->second.remaining);
        quantity -= skip;
        counted->second.remaining -= skip;
        if (counted->second.remaining.Sign() <= 0) {
            mCounted.erase(counted);
        }
    }
    Decimal& held = mHeld[fill.symbol];
    if (fill.side == Side::kBuy) {
        held += quantity;
    } else {
        held -= quantity;
    }
    if (fill.fee_asset == base->second) {
        held -= fill.fee;
    }
    held = std::max(held, Decimal());
}

std::optional<SpotBook::Done> SpotBook::OnOrderUpdate(
    const types::OrderStatus& status) {
    if (!status.order_id.empty()) {
        if (const auto it = mOrders.find(status.order_id);
            it != mOrders.end()) {
            if (!IsClosed(status.state)) {
                it->second.venue_filled =
                    std::max(it->second.venue_filled, status.filled_quantity);
                return std::nullopt;
            }
            Done done{it->second.sell, status.state == OrderState::kFilled,
                      !status.symbol.empty() ? status.symbol
                                             : it->second.symbol};
            // Its fills may not have been seen yet (an update can come before
            // them): counted from the status, and not again when they come.
            const auto fill_price =
                PositiveOr(status.average_fill_price, it->second.placed_price);
            CountFilled(it->first, it->second, done.symbol,
                        status.filled_quantity, fill_price);
            mOrders.erase(it);
            return done;
        }
    }
    const bool is_sell = status.side == Side::kSell;
    for (auto p = mPending.begin(); p != mPending.end(); ++p) {
        if ((!status.symbol.empty() && status.symbol != p->symbol) ||
            p->sell != is_sell ||
            (!p->client_order_id.empty() && !status.client_order_id.empty() &&
             p->client_order_id != status.client_order_id)) {
            continue;
        }
        if (types::IsActive(status.state)) {
            if (!status.order_id.empty()) {
                const Decimal venue_filled =
                    std::max(p->filled, status.filled_quantity);
                mOrders[status.order_id] = OrderInfo{
                    p->sell, p->symbol, p->quantity, p->filled,
                    p->placed_price, venue_filled};
                mPending.erase(p);
            }
            return std::nullopt;
        }
        if (IsClosed(status.state)) {
            Done done{p->sell, status.state == OrderState::kFilled,
                      !status.symbol.empty() ? status.symbol : p->symbol};
            if (!status.order_id.empty()) {
                const auto fill_price =
                    PositiveOr(status.average_fill_price, p->placed_price);
                CountFilled(
                    status.order_id,
                    OrderInfo{p->sell, p->symbol, p->quantity, p->filled,
                              p->placed_price, Decimal()},
                    done.symbol, status.filled_quantity, fill_price);
            }
            mPending.erase(p);
            return done;
        }
        return std::nullopt;
    }
    return std::nullopt;
}

bool PeriodGate::Complete() const {
    if (mSeen.size() == mSymbols) {
        return true;
    }
    return !mActive.empty() &&
           std::ranges::includes(mSeen, mActive);  // both sorted sets
}

std::vector<types::Timestamp> PeriodGate::Add(const types::Symbol& symbol,
                                              types::Timestamp open_time) {
    std::vector<types::Timestamp> complete;
    if (!mPeriod || open_time > *mPeriod) {
        // A new period: the last one, if a bar of it never came, is complete
        // with what did, and the symbols missing from it are not waited for.
        if (mPeriod && !mDone && !mSeen.empty()) {
            complete.push_back(*mPeriod);
            mActive = mSeen;
        }
        mPeriod = open_time;
        mSeen.clear();
        mDone = false;
    } else if (open_time < *mPeriod) {
        return complete;  // a period already complete
    } else if (mDone) {
        // After the period completed without it: waited for from now on.
        mActive.insert(symbol);
        return complete;
    }
    mSeen.insert(symbol);
    if (Complete()) {
        mDone = true;
        mActive = mSeen;
        complete.push_back(*mPeriod);
    }
    return complete;
}

}  // namespace kestrel::strategy
