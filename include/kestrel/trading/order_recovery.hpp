#pragma once

#include <cstddef>
#include <deque>
#include <functional>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <vector>

#include "kestrel/trading/trading_venue.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/orders.hpp"

namespace kestrel::trading {

// Recovery after placing orders whose outcome is unknown (the send's error
// MayHaveTakenEffect, or a 2xx answer that could not be read): look each up
// by the client ID it was sent with, rather than report a refusal or send it
// again. Venues that take client IDs (Binance.US, Kraken) use it; Schwab,
// which takes none, matches its recent orders by content instead.
struct PlacedLookup {
    // Per client ID, in the order given: what the venue holds, if found.
    std::vector<std::optional<types::OrderStatus>> found;
    // Set if a lookup failed with anything but kNotFound: the rest were not
    // looked for again, and any not found may still exist.
    std::optional<types::Error> failure;

    bool AllFound() const;
};

// Looks up each of `client_ids` with `lookup`, up to `looks` times, calling
// `pause` between rounds (an order can take a moment to show), and asking
// again only for those still not found. Stops at the first lookup failure
// other than kNotFound.
PlacedLookup LookUpPlaced(
    const std::vector<std::string>& client_ids,
    const std::function<types::Result<types::OrderStatus>(const std::string&)>&
        lookup,
    int looks, const std::function<void()>& pause);

// Says in `error`'s message what the lookup of `what` (e.g. "order kst12" or
// "OCO abc") found: that it could not be looked up and may exist, or that it
// was not found but may still appear.
void NoteLookup(types::Error& error, std::string_view what,
                const std::optional<types::Error>& failure);

inline constexpr std::string_view kAckMismatchMarker =
    "acknowledgement mismatch: ";

// Builds a non-transient kParse error tagged so RiskGatedVenue halts the
// symbol when a venue's acknowledgement contradicts what was sent.
types::Error AckMismatchError(std::string_view venue, std::string_view detail);
bool IsAckMismatch(const types::Error& error);

// Checks an order acknowledgement for a non-empty order_id and, when
// `expected_client_id` is non-empty, a matching client_order_id (required to
// be present when `require_client_id` is true, otherwise checked when echoed).
// Returns a description of the mismatch, or nullopt when consistent.
std::optional<std::string> CheckAcknowledgement(
    const types::OrderAcknowledgement& ack,
    std::string_view expected_client_id = {}, bool require_client_id = false);

// Checks a full OrderStatus returned on placement or lookup against the ruled
// OrderRequest (`symbol`, `side`, `quantity`, `order_id`, `client_order_id`).
// Returns a description of the first mismatch, or nullopt when consistent.
std::optional<std::string> CheckPlacedOrder(
    const types::OrderStatus& status, const types::OrderRequest& ruled_request,
    std::string_view expected_client_id = {}, bool require_client_id = false);

enum class FillOwnership {
    kOwned,       // placed or adopted by this run
    kForeign,     // placed by another run or manually on the account
    kUnverified,  // GetOrder failed transiently; retry on the next poll
};

struct OwnershipVerdict {
    FillOwnership ownership = FillOwnership::kOwned;
    std::string detail;
};

// Thread-safe registry of order IDs and client order IDs belonging to this
// run, shared by RiskGatedVenue and Runner so live account-wide GetFills
// streams ignore manual or concurrent runs' fills. Leaf lock: Classify never
// holds its mutex while calling venue.GetOrder.
class OwnedOrders {
   public:
    static constexpr std::size_t kMaxEntries = 100'000;

    struct BoundedSet {
        std::size_t capacity = kMaxEntries;
        std::unordered_set<std::string> items;
        std::deque<std::string> order;

        explicit BoundedSet(std::size_t max_entries = kMaxEntries)
            : capacity(max_entries) {}

        bool Insert(const std::string& key);
        void Erase(const std::string& key);
        bool Contains(const std::string& key) const;
    };

    void RememberOrder(const std::string& order_id,
                       std::string_view symbol = {});
    void RememberClientId(const std::string& client_id);
    bool KnowsOrder(const std::string& order_id,
                    std::string_view symbol = {}) const;

    // Returns true the first time `fill_id` is noted as a foreign fill, so
    // shared callers log each ignored foreign fill at most once.
    bool NoteForeignFillWarned(const std::string& fill_id);

    OwnershipVerdict Classify(const types::Fill& fill, TradingVenue& venue);

   private:
    static std::string OrderKey(std::string_view symbol,
                                const std::string& order_id);
    bool KnowsOrderLocked(std::string_view symbol,
                          const std::string& order_id) const;
    // Whether `client_id` is this run's: the venue generated it
    // (`venue_owns`, asked outside the lock) or the caller supplied it.
    bool MatchesClientLocked(std::string_view client_id,
                             bool venue_owns) const;

    mutable std::mutex mMutex;
    BoundedSet mOwned;
    BoundedSet mClientIds;
    BoundedSet mForeign;
    BoundedSet mWarnedForeignFills;
};

// Thread-safe bounded tracker for impossible trade/fill rows skipped in
// GetFills: logs spdlog::error and emits util::Notice once per fill ID so a
// bad row staying in the venue's query window neither wedges polling nor
// spams alerts on every poll.
class BadFillTracker {
   public:
    static constexpr std::size_t kMaxEntries = 10'000;

    bool ReportOnce(std::string_view venue, std::string_view fill_key,
                    std::string_view symbol, std::string_view detail);

   private:
    std::mutex mMutex;
    OwnedOrders::BoundedSet mSeen{kMaxEntries};
};

}  // namespace kestrel::trading
