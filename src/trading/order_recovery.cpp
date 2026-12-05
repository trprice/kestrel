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

namespace {

struct ThreadPendingEntry {
    const TradingVenue* venue = nullptr;
    PendingPlacement placement;
};

std::vector<ThreadPendingEntry>& ThreadPending() {
    thread_local std::vector<ThreadPendingEntry> entries;
    return entries;
}

types::Symbol NormSym(std::string_view symbol) {
    if (symbol.empty()) {
        return {};
    }
    const std::string raw(symbol);
    return types::NormalizeSymbol(raw).value_or(raw);
}

}  // namespace

void ClearLastPendingPlacement(const TradingVenue* venue) {
    auto& entries = ThreadPending();
    std::erase_if(entries, [venue](const ThreadPendingEntry& e) {
        return e.venue == venue;
    });
}

void SetLastPendingPlacement(const TradingVenue* venue,
                             PendingPlacement placement) {
    auto& entries = ThreadPending();
    for (auto& entry : entries) {
        if (entry.venue == venue) {
            entry.placement = std::move(placement);
            return;
        }
    }
    if (entries.size() >= 16) {
        entries.erase(entries.begin());
    }
    entries.push_back(ThreadPendingEntry{venue, std::move(placement)});
}

std::optional<PendingPlacement> GetLastPendingPlacement(
    const TradingVenue* venue) {
    const auto& entries = ThreadPending();
    for (const auto& entry : entries) {
        if (entry.venue == venue) {
            return entry.placement;
        }
    }
    return std::nullopt;
}

PendingPlacement BuildPendingPlacement(const types::OrderRequest& request,
                                       types::Timestamp placed_at) {
    PendingPlacement pending;
    pending.symbol = NormSym(request.symbol);
    types::OrderRequest norm_req = request;
    norm_req.symbol = pending.symbol;
    pending.legs.push_back(PendingOrderLeg{
        std::move(norm_req), request.client_order_id,
        !request.client_order_id.empty()});
    pending.placed_at = placed_at;
    return pending;
}

PendingPlacement BuildPendingOcoPlacement(const types::OcoRequest& request,
                                          types::Timestamp placed_at) {
    PendingPlacement pending;
    pending.symbol = NormSym(request.symbol);
    pending.is_oco = true;
    pending.placed_at = placed_at;

    types::OrderRequest limit_leg;
    limit_leg.symbol = pending.symbol;
    limit_leg.side = request.side;
    limit_leg.type = types::OrderType::kLimit;
    limit_leg.quantity = request.quantity;
    limit_leg.limit_price = request.limit_price;
    limit_leg.time_in_force = types::TimeInForce::kGtc;
    limit_leg.post_only = true;

    types::OrderRequest stop_leg;
    stop_leg.symbol = pending.symbol;
    stop_leg.side = request.side;
    stop_leg.type = types::OrderType::kStop;
    stop_leg.quantity = request.quantity;
    stop_leg.stop_price = request.stop_price;
    stop_leg.time_in_force = types::TimeInForce::kGtc;

    pending.legs.push_back(PendingOrderLeg{std::move(limit_leg), {}, false});
    pending.legs.push_back(PendingOrderLeg{std::move(stop_leg), {}, false});
    return pending;
}

bool MatchesPendingOrder(const types::OrderStatus& order,
                         const types::OrderRequest& request,
                         types::Timestamp placed_at,
                         const std::unordered_set<std::string>& known_before) {
    if (order.order_id.empty() || known_before.contains(order.order_id)) {
        return false;
    }
    if (NormSym(order.symbol) != NormSym(request.symbol) ||
        order.side != request.side || order.type != request.type ||
        order.quantity != request.quantity) {
        return false;
    }
    const bool tif_ok =
        order.time_in_force == request.time_in_force ||
        (request.type == types::OrderType::kMarket &&
         order.time_in_force == types::TimeInForce::kDay);
    if (!tif_ok) {
        return false;
    }
    if (request.type == types::OrderType::kLimit &&
        order.limit_price != request.limit_price) {
        return false;
    }
    if (request.type == types::OrderType::kStop &&
        order.stop_price != request.stop_price) {
        return false;
    }
    if (placed_at != types::Timestamp{} &&
        order.created_time != types::Timestamp{} &&
        (order.created_time < placed_at - kPendingClockSkew ||
         order.created_time > placed_at + kPendingMatchWindow)) {
        return false;
    }
    return true;
}

types::Result<PendingLookupResult> TradingVenue::LookupPendingPlacement(
    const PendingPlacement& pending) {
    auto open = GetOpenOrders();
    if (!open) {
        return std::unexpected(open.error());
    }
    PendingLookupResult out;
    std::unordered_set<std::string> used;
    for (const auto& leg : pending.legs) {
        std::optional<types::OrderStatus> matched;
        for (const auto& status : *open) {
            if (status.order_id.empty() || used.contains(status.order_id) ||
                pending.known_before.contains(status.order_id)) {
                continue;
            }
            if (!leg.client_order_id.empty() &&
                !status.client_order_id.empty()) {
                if (status.client_order_id == leg.client_order_id &&
                    NormSym(status.symbol) == NormSym(leg.request.symbol)) {
                    matched = status;
                    break;
                }
                continue;
            }
            if (leg.client_order_id.empty() &&
                status.client_order_id.empty() &&
                MatchesPendingOrder(status, leg.request, pending.placed_at,
                                    pending.known_before)) {
                matched = status;
                break;
            }
        }
        if (matched) {
            used.insert(matched->order_id);
            out.found.push_back(std::move(*matched));
        }
    }
    return out;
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

void OwnedOrders::NoteAdopted(const std::string& order_id,
                              std::string_view symbol) {
    if (order_id.empty()) {
        return;
    }
    std::lock_guard lock(mMutex);
    mAdopted.Insert(OrderKey(symbol, order_id));
}

bool OwnedOrders::PlacedOrder(const std::string& order_id,
                              std::string_view symbol) const {
    std::lock_guard lock(mMutex);
    if (!KnowsOrderLocked(symbol, order_id)) {
        return false;
    }
    return !mAdopted.Contains(OrderKey(symbol, order_id)) &&
           !mAdopted.Contains(OrderKey({}, order_id));
}

std::uint64_t OwnedOrders::RememberPending(PendingPlacement& placement) {
    std::lock_guard lock(mMutex);
    if (placement.id == 0) {
        placement.id = ++mNextPendingId;
    }
    if (placement.placed_at != types::Timestamp{}) {
        std::erase_if(mPending, [&](const PendingSlot& slot) {
            return slot.claimed_order_id.empty() &&
                   slot.placed_at != types::Timestamp{} &&
                   slot.placed_at <
                       placement.placed_at - kPendingSlotLifetime;
        });
    }
    for (std::size_t i = 0; i < placement.legs.size(); ++i) {
        auto& leg = placement.legs[i];
        leg.request.symbol = NormSym(leg.request.symbol);
        if (!leg.client_order_id.empty()) {
            mClientIds.Insert(leg.client_order_id);
        }
        mPending.push_back(
            PendingSlot{placement.id, i, leg.request, leg.client_order_id,
                        placement.placed_at, placement.known_before, {}});
        while (mPending.size() > kMaxPending) {
            mPending.pop_front();
        }
    }
    return placement.id;
}

void OwnedOrders::ClaimPending(std::uint64_t placement_id,
                               std::size_t leg_index,
                               const std::string& order_id,
                               std::string_view symbol) {
    if (order_id.empty()) {
        return;
    }
    const std::string key = OrderKey(symbol, order_id);
    std::lock_guard lock(mMutex);
    mForeign.Erase(key);
    mOwned.Insert(key);
    for (auto& slot : mPending) {
        if (slot.placement_id == placement_id && slot.leg_index == leg_index &&
            slot.claimed_order_id.empty()) {
            slot.claimed_order_id = order_id;
            break;
        }
    }
}

std::optional<OwnedOrders::ClaimedPending> OwnedOrders::FindClaimedByOrder(
    const std::string& order_id, std::string_view symbol) const {
    if (order_id.empty()) {
        return std::nullopt;
    }
    const types::Symbol exp_sym = NormSym(symbol);
    std::lock_guard lock(mMutex);
    for (const auto& slot : mPending) {
        if (slot.claimed_order_id == order_id &&
            (exp_sym.empty() || slot.request.symbol == exp_sym)) {
            return ClaimedPending{slot.placement_id,    slot.leg_index,
                                  slot.request,         slot.client_order_id,
                                  slot.placed_at,       slot.claimed_order_id};
        }
    }
    return std::nullopt;
}

std::vector<OwnedOrders::ClaimedPending> OwnedOrders::FindClaimedByPlacement(
    std::uint64_t placement_id) const {
    std::vector<ClaimedPending> out;
    if (placement_id == 0) {
        return out;
    }
    std::lock_guard lock(mMutex);
    for (const auto& slot : mPending) {
        if (slot.placement_id == placement_id &&
            !slot.claimed_order_id.empty()) {
            out.push_back(ClaimedPending{
                slot.placement_id, slot.leg_index, slot.request,
                slot.client_order_id, slot.placed_at, slot.claimed_order_id});
        }
    }
    return out;
}

bool OwnedOrders::HasClaimedPlacement(std::uint64_t placement_id) const {
    if (placement_id == 0) {
        return false;
    }
    std::lock_guard lock(mMutex);
    return std::ranges::any_of(mPending, [placement_id](const PendingSlot& s) {
        return s.placement_id == placement_id && !s.claimed_order_id.empty();
    });
}

std::optional<OwnedOrders::ClaimedPending> OwnedOrders::TryClaimStatus(
    const types::OrderStatus& status, TradingVenue& venue) {
    if (status.order_id.empty()) {
        return std::nullopt;
    }
    const std::string key = OrderKey(status.symbol, status.order_id);
    std::optional<ClaimedPending> out;
    std::string claim_cid;
    std::string claim_oco;
    bool notify_venue = false;
    {
        std::lock_guard lock(mMutex);
        for (auto& slot : mPending) {
            if (slot.claimed_order_id == status.order_id &&
                (status.symbol.empty() ||
                 slot.request.symbol == NormSym(status.symbol))) {
                return ClaimedPending{
                    slot.placement_id, slot.leg_index, slot.request,
                    slot.client_order_id, slot.placed_at,
                    slot.claimed_order_id};
            }
        }
        for (auto& slot : mPending) {
            if (!slot.claimed_order_id.empty()) {
                continue;
            }
            if (!status.client_order_id.empty()) {
                if (!slot.client_order_id.empty() &&
                    slot.client_order_id == status.client_order_id) {
                    slot.claimed_order_id = status.order_id;
                    mForeign.Erase(key);
                    mOwned.Insert(key);
                    return ClaimedPending{
                        slot.placement_id, slot.leg_index, slot.request,
                        slot.client_order_id, slot.placed_at,
                        slot.claimed_order_id};
                }
                continue;
            }
            // By details alone (no client order ID): only an order whose
            // creation time places it within the window of this placement.
            if (!KnowsOrderLocked(status.symbol, status.order_id) &&
                status.created_time != types::Timestamp{} &&
                MatchesPendingOrder(status, slot.request, slot.placed_at,
                                    slot.known_before)) {
                slot.claimed_order_id = status.order_id;
                mForeign.Erase(key);
                mOwned.Insert(key);
                claim_cid = slot.client_order_id;
                claim_oco = status.oco_id;
                notify_venue = true;
                out = ClaimedPending{slot.placement_id,    slot.leg_index,
                                     slot.request,         slot.client_order_id,
                                     slot.placed_at,       status.order_id};
                break;
            }
        }
    }
    if (notify_venue) {
        venue.ClaimPendingOrder(status.order_id, claim_cid, claim_oco);
    }
    return out;
}

void OwnedOrders::MarkClientPendingLocked(std::string_view client_id,
                                          const std::string& order_id) {
    if (client_id.empty() || order_id.empty()) {
        return;
    }
    for (auto& slot : mPending) {
        if (slot.claimed_order_id.empty() &&
            slot.client_order_id == client_id) {
            slot.claimed_order_id = order_id;
            return;
        }
    }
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
            MarkClientPendingLocked(fill.client_order_id, fill.order_id);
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
    std::string claim_order_id;
    std::string claim_cid;
    std::string claim_oco;
    {
        std::lock_guard lock(mMutex);
        if (KnowsOrderLocked(fill.symbol, fill.order_id)) {
            return {FillOwnership::kOwned, {}};
        }
        if (order) {
            if (!fill.symbol.empty() && !order->symbol.empty()) {
                const types::Symbol exp_sym =
                    types::NormalizeSymbol(fill.symbol).value_or(fill.symbol);
                const types::Symbol got_sym =
                    types::NormalizeSymbol(order->symbol)
                        .value_or(order->symbol);
                if (got_sym != exp_sym) {
                    mForeign.Insert(key);
                    return {FillOwnership::kForeign,
                            "order symbol " + got_sym +
                                " does not match fill " + exp_sym};
                }
            }
            if (MatchesClientLocked(order->client_order_id, order_ours)) {
                MarkClientPendingLocked(order->client_order_id,
                                        order->order_id);
                mForeign.Erase(key);
                mOwned.Insert(key);
                return {FillOwnership::kOwned, {}};
            }
            if (order->client_order_id.empty()) {
                for (auto& slot : mPending) {
                    // By details alone: only an order whose creation time
                    // places it within the window of this placement, so a
                    // later manual order of the same size is not claimed.
                    if (slot.claimed_order_id.empty() &&
                        order->created_time != types::Timestamp{} &&
                        MatchesPendingOrder(*order, slot.request,
                                            slot.placed_at,
                                            slot.known_before)) {
                        slot.claimed_order_id = order->order_id;
                        mForeign.Erase(key);
                        mOwned.Insert(key);
                        claim_order_id = order->order_id;
                        claim_cid = slot.client_order_id;
                        claim_oco = order->oco_id;
                        break;
                    }
                }
            }
            if (claim_order_id.empty()) {
                mForeign.Insert(key);
                const std::string detail =
                    order->client_order_id.empty()
                        ? "order has no client_order_id from this run"
                        : "client_order_id '" + order->client_order_id +
                              "' belongs to another run";
                return {FillOwnership::kForeign, detail};
            }
        } else {
            if (order.error().category == types::ErrorCategory::kNotFound) {
                mForeign.Insert(key);
                return {FillOwnership::kForeign, "order not found on venue"};
            }
            return {FillOwnership::kUnverified, order.error().ToString()};
        }
    }
    venue.ClaimPendingOrder(claim_order_id, claim_cid, claim_oco);
    return {FillOwnership::kOwned, {}};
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
