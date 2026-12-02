#pragma once

#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/data/data_source.hpp"
#include "kestrel/types/error.hpp"
#include "kestrel/types/orders.hpp"

namespace kestrel::trading {

enum class CancelOutcome {
    kCancelled,      // the order was active and is now cancelled
    kAlreadyFilled,  // too late: it filled first (a normal outcome, not an
                     // error)
    kAlreadyClosed,  // already cancelled, expired or rejected
};

// Something that happened to an order, as the venue pushes it: a new fill, the
// order's state, both (the state after the fill), or a stream liveness or
// catch-up notice.
struct ExecutionUpdate {
    std::optional<types::Fill> fill = std::nullopt;
    std::optional<types::OrderStatus> order = std::nullopt;
    // Stream liveness: `true` once the subscription is confirmed live (both on
    // initial connect and after every reconnect), `false` when the stream
    // disconnects, unsubscribes, or stops being live. Unset on ordinary order
    // and fill updates.
    std::optional<bool> live = std::nullopt;
    // Set when the venue dropped an unparseable or uncached event and needs a
    // REST catch-up poll (`GetFills` and active orders) without changing
    // `live`. The runner polls as soon as fill_poll_interval has passed since
    // its last poll.
    bool catch_up = false;
};

// THREADING: called from whichever thread the venue learns of the change on
// (a stream thread, or the thread that called PlaceOrder or CancelOrder), one
// update at a time and in the order they happened. It must be thread-safe,
// return quickly, not throw, and not call back into the venue.
using ExecutionCallback = std::function<void(const ExecutionUpdate&)>;

// Order execution, separated from market data. Live and paper venues
// implement the same interface so strategies never know which one they use.
// All methods are thread-safe.
class TradingVenue {
   public:
    virtual ~TradingVenue() = default;
    TradingVenue() = default;
    // An interface: implementations are held by pointer, never copied.
    TradingVenue(const TradingVenue&) = delete;
    TradingVenue& operator=(const TradingVenue&) = delete;

    virtual std::string_view Name() const = 0;

    // Rounds the price to the symbol's tick size (buy limits down, sell limits
    // up) and the quantity down to its lot size, rejects orders under the
    // minimum size, then submits. Returns the venue's order ID and initial
    // state.
    virtual types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) = 0;

    // Places a one-cancels-other pair (types::OcoRequest), rounded and checked
    // as PlaceOrder does each order. Each leg is an ordinary order to
    // CancelOrder, GetOrder, GetOpenOrders and the fills. The quantity is held
    // for both at once: once either fills, or the stop triggers, the venue
    // closes the other (kExpired or kCancelled), and cancelling either cancels
    // both. The paper venue also closes the other after a part fill; Binance.US
    // documents only the cancel, so a caller should not rely on that. A pair
    // whose limit would take at once is refused as a whole. Optional: a venue
    // without them returns kNotImplemented.
    virtual types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) {
        (void)request;
        return types::MakeError(
            types::ErrorCategory::kNotImplemented,
            std::string(Name()) + " has no one-cancels-other orders");
    }

    // An unknown ID is kNotFound; an order that already filled is a normal
    // outcome reported via CancelOutcome.
    virtual types::Result<CancelOutcome> CancelOrder(
        const std::string& order_id) = 0;

    // Cancels every active order; returns the IDs that were cancelled.
    virtual types::Result<std::vector<std::string>> CancelAll() = 0;

    virtual types::Result<std::vector<types::OrderStatus>> GetOpenOrders() = 0;

    // The current state of one order, open or closed (filled, cancelled,
    // rejected or expired). An unknown ID is kNotFound. Venues that forget
    // closed orders after a while report those as kNotFound too.
    virtual types::Result<types::OrderStatus> GetOrder(
        const std::string& order_id) = 0;

    // Symbol-scoped order lookup for venues whose order IDs are per-symbol
    // (Binance.US) rather than account-wide.
    virtual types::Result<types::OrderStatus> GetOrder(
        std::string_view symbol, std::string_view order_id) {
        (void)symbol;
        return GetOrder(std::string(order_id));
    }

    // Every fill, partial fills included, with fill time >= since.
    virtual types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) = 0;

    virtual types::Result<std::vector<types::Position>> GetPositions() = 0;
    virtual types::Result<std::vector<types::Balance>> GetBalances() = 0;

    // Pushes fills and order changes to `callback` as they happen, until the
    // subscription is stopped or destroyed, so a caller need not wait for its
    // next GetFills poll. Optional: a venue without a push channel returns
    // kNotImplemented, and callers poll. A stream reports `live = true` once
    // its subscription is active (and after every reconnect), `live = false`
    // when it drops, and `catch_up = true` if it had to drop an event, so
    // callers can poll fast while the stream is down, catch up over REST when
    // it comes up or drops an event, and slow to a periodic backstop poll while
    // it is live (deduplicating fills by ID).
    virtual types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        ExecutionCallback callback) {
        (void)callback;
        return types::MakeError(
            types::ErrorCategory::kNotImplemented,
            std::string(Name()) + " does not push executions");
    }

    // True on live venues where GetFills returns every trade on the account,
    // including manual orders or another process's fills. Paper and in-memory
    // test venues return false.
    virtual bool HasSharedAccountFills() const { return false; }

    // Prefix stamped onto client order IDs generated by this venue instance
    // when client_order_id is left blank (e.g. "kst-68-a1b2-" when SetRunId is
    // active, or "kst-abcd1234-" / "kstabcd1" when unrecorded); empty when the
    // venue uses none.
    virtual std::string ClientOrderIdPrefix() const { return {}; }

    // Whether `client_order_id` was generated by this venue instance: by
    // default, whether it starts with ClientOrderIdPrefix(). A venue whose
    // generated IDs can change form mid-run (a recorded run's falling back to
    // the random tag) accepts every form it has used, so fill ownership still
    // recognizes an order sent before the switch.
    virtual bool OwnsClientOrderId(std::string_view client_order_id) const {
        const std::string prefix = ClientOrderIdPrefix();
        return !prefix.empty() && client_order_id.starts_with(prefix);
    }
};

}  // namespace kestrel::trading
