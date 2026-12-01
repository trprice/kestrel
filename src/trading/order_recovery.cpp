#include "kestrel/trading/order_recovery.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>

#include "kestrel/util/notice.hpp"

namespace kestrel::trading {

bool PlacedLookup::AllFound() const {
    return std::ranges::all_of(
        found, [](const auto& order) { return order.has_value(); });
}

PlacedLookup LookUpPlaced(
    const std::vector<std::string>& client_ids,
    const std::function<types::Result<types::OrderStatus>(const std::string&)>&
        lookup,
    int looks, const std::function<void()>& pause) {
    PlacedLookup result;
    result.found.resize(client_ids.size());
    for (int look = 0; look < looks && !result.failure; ++look) {
        if (look > 0) {
            pause();
        }
        for (std::size_t i = 0; i < client_ids.size(); ++i) {
            if (result.found[i]) {
                continue;
            }
            auto order = lookup(client_ids[i]);
            if (order) {
                result.found[i] = std::move(*order);
            } else if (order.error().category !=
                       types::ErrorCategory::kNotFound) {
                result.failure = order.error();
                break;
            }
        }
        if (result.AllFound()) {
            break;
        }
    }
    return result;
}

void NoteLookup(types::Error& error, std::string_view what,
                const std::optional<types::Error>& failure) {
    const std::string name(what);
    error.message += failure
                         ? " (" + name + " could not be looked up either: " +
                               failure->ToString() + "; it may exist)"
                         : " (" + name +
                               " was not found afterwards, but may still "
                               "appear)";
}

types::Error AckMismatchError(std::string_view venue, std::string_view detail) {
    return types::Error{
        types::ErrorCategory::kParse,
        std::string(venue) + " " + std::string(kAckMismatchMarker) +
            std::string(detail),
        std::nullopt,
        std::string(venue),
        std::nullopt,
    };
}

bool IsAckMismatch(const types::Error& error) {
    return error.category == types::ErrorCategory::kParse &&
           error.message.find(kAckMismatchMarker) != std::string::npos;
}

std::optional<std::string> CheckAcknowledgement(
    const types::OrderAcknowledgement& ack,
    std::string_view expected_client_id, bool require_client_id) {
    if (ack.order_id.empty()) {
        return "venue returned an empty order_id";
    }
    if (!expected_client_id.empty()) {
        if (require_client_id && ack.client_order_id.empty()) {
            return "venue omitted client_order_id on order " + ack.order_id +
                   " (expected '" + std::string(expected_client_id) + "')";
        }
        if (!ack.client_order_id.empty() &&
            ack.client_order_id != expected_client_id) {
            return "client_order_id mismatch on order " + ack.order_id +
                   ": expected '" + std::string(expected_client_id) +
                   "', got '" + ack.client_order_id + "'";
        }
    }
    return std::nullopt;
}

std::optional<std::string> CheckPlacedOrder(
    const types::OrderStatus& status, const types::OrderRequest& ruled_request,
    std::string_view expected_client_id, bool require_client_id) {
    types::OrderAcknowledgement ack{status.order_id, status.client_order_id,
                                    status.state, status.updated_time};
    if (auto bad =
            CheckAcknowledgement(ack, expected_client_id, require_client_id)) {
        return bad;
    }
    const types::Symbol exp_symbol =
        types::NormalizeSymbol(ruled_request.symbol)
            .value_or(ruled_request.symbol);
    const types::Symbol got_symbol =
        types::NormalizeSymbol(status.symbol).value_or(status.symbol);
    if (got_symbol != exp_symbol) {
        return "symbol mismatch on order " + status.order_id + ": expected " +
               exp_symbol + ", got " + status.symbol;
    }
    if (status.side != ruled_request.side) {
        return "side mismatch on order " + status.order_id + ": expected " +
               std::string(types::ToString(ruled_request.side)) + ", got " +
               std::string(types::ToString(status.side));
    }
    if (status.quantity != ruled_request.quantity) {
        return "quantity mismatch on order " + status.order_id + ": expected " +
               ruled_request.quantity.ToString() + ", got " +
               status.quantity.ToString();
    }
    return std::nullopt;
}

bool OwnedOrders::BoundedSet::Insert(const std::string& key) {
    if (key.empty() || !items.insert(key).second) {
        return false;
    }
    order.push_back(key);
    while (items.size() > capacity && !order.empty()) {
        items.erase(order.front());
        order.pop_front();
    }
    return true;
}

void OwnedOrders::BoundedSet::Erase(const std::string& key) {
    if (items.erase(key) > 0) {
        std::erase(order, key);
    }
}

bool OwnedOrders::BoundedSet::Contains(const std::string& key) const {
    return items.contains(key);
}

std::string OwnedOrders::OrderKey(std::string_view symbol,
                                  const std::string& order_id) {
    if (symbol.empty()) {
        return '\n' + order_id;
    }
    const std::string raw(symbol);
    const types::Symbol norm = types::NormalizeSymbol(raw).value_or(raw);
    return norm + '\n' + order_id;
}

bool OwnedOrders::KnowsOrderLocked(std::string_view symbol,
                                   const std::string& order_id) const {
    if (mOwned.Contains(OrderKey(symbol, order_id))) {
        return true;
    }
    return !symbol.empty() && mOwned.Contains(OrderKey({}, order_id));
}

void OwnedOrders::RememberOrder(const std::string& order_id,
                                std::string_view symbol) {
    if (order_id.empty()) {
        return;
    }
    const std::string key = OrderKey(symbol, order_id);
    std::lock_guard lock(mMutex);
    mForeign.Erase(key);
    mOwned.Insert(key);
}

void OwnedOrders::RememberClientId(const std::string& client_id) {
    if (client_id.empty()) {
        return;
    }
    std::lock_guard lock(mMutex);
    mClientIds.Insert(client_id);
}

bool OwnedOrders::KnowsOrder(const std::string& order_id,
                             std::string_view symbol) const {
    std::lock_guard lock(mMutex);
    return KnowsOrderLocked(symbol, order_id);
}

bool OwnedOrders::NoteForeignFillWarned(const std::string& fill_id) {
    if (fill_id.empty()) {
        return true;
    }
    std::lock_guard lock(mMutex);
    return mWarnedForeignFills.Insert(fill_id);
}

bool OwnedOrders::MatchesClientLocked(std::string_view client_id,
                                      bool venue_owns) const {
    if (client_id.empty()) {
        return false;
    }
    return venue_owns || mClientIds.Contains(std::string(client_id));
}

OwnershipVerdict OwnedOrders::Classify(const types::Fill& fill,
                                       TradingVenue& venue) {
    if (!venue.HasSharedAccountFills()) {
        return {FillOwnership::kOwned, {}};
    }
    if (fill.order_id.empty()) {
        return {FillOwnership::kForeign, "fill has an empty order_id"};
    }
    const std::string key = OrderKey(fill.symbol, fill.order_id);
    const auto venue_owns = [&venue](const std::string& client_id) {
        return !client_id.empty() && venue.OwnsClientOrderId(client_id);
    };
    const bool fill_ours = venue_owns(fill.client_order_id);
    {
        std::lock_guard lock(mMutex);
        if (KnowsOrderLocked(fill.symbol, fill.order_id)) {
            return {FillOwnership::kOwned, {}};
        }
        if (MatchesClientLocked(fill.client_order_id, fill_ours)) {
            mForeign.Erase(key);
            mOwned.Insert(key);
            return {FillOwnership::kOwned, {}};
        }
        if (mForeign.Contains(key)) {
            return {FillOwnership::kForeign,
                    "order belongs to another run or manual trade"};
        }
    }

    auto order = venue.GetOrder(fill.symbol, fill.order_id);
    const bool order_ours = order && venue_owns(order->client_order_id);
    std::lock_guard lock(mMutex);
    if (KnowsOrderLocked(fill.symbol, fill.order_id)) {
        return {FillOwnership::kOwned, {}};
    }
    if (order) {
        if (!fill.symbol.empty() && !order->symbol.empty()) {
            const types::Symbol exp_sym =
                types::NormalizeSymbol(fill.symbol).value_or(fill.symbol);
            const types::Symbol got_sym =
                types::NormalizeSymbol(order->symbol).value_or(order->symbol);
            if (got_sym != exp_sym) {
                mForeign.Insert(key);
                return {FillOwnership::kForeign,
                        "order symbol " + got_sym + " does not match fill " +
                            exp_sym};
            }
        }
        if (MatchesClientLocked(order->client_order_id, order_ours)) {
            mForeign.Erase(key);
            mOwned.Insert(key);
            return {FillOwnership::kOwned, {}};
        }
        mForeign.Insert(key);
        const std::string detail =
            order->client_order_id.empty()
                ? "order has no client_order_id from this run"
                : "client_order_id '" + order->client_order_id +
                      "' belongs to another run";
        return {FillOwnership::kForeign, detail};
    }
    if (order.error().category == types::ErrorCategory::kNotFound) {
        mForeign.Insert(key);
        return {FillOwnership::kForeign, "order not found on venue"};
    }
    return {FillOwnership::kUnverified, order.error().ToString()};
}

bool BadFillTracker::ReportOnce(std::string_view venue,
                                std::string_view fill_key,
                                std::string_view symbol,
                                std::string_view detail) {
    const std::string key =
        fill_key.empty() ? std::string("<empty>") : std::string(fill_key);
    {
        std::lock_guard lock(mMutex);
        if (!mSeen.Insert(key)) {
            return false;
        }
    }
    const std::string msg =
        std::string(venue) + ": skipping impossible fill '" + key + "'" +
        (symbol.empty() ? "" : " on " + std::string(symbol)) + " (" +
        std::string(detail) + ")";
    spdlog::error("{}", msg);
    util::Notice(msg);
    return true;
}

}  // namespace kestrel::trading
