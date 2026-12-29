#pragma once

#include <optional>
#include <string>
#include <string_view>

#include "kestrel/strategy/strategy.hpp"
#include "kestrel/types/decimal.hpp"

// Small pieces of order handling the strategies share.
namespace kestrel::strategy {

// The base asset of a symbol ("BTC" of "BTC/USD"); empty if it does not
// split into one.
std::string BaseAsset(const types::Symbol& symbol);

// The quote asset of a symbol ("USD" of "BTC/USD"), or `fallback` when the
// symbol has none (an equity such as "AAPL").
std::string QuoteAsset(const types::Symbol& symbol, std::string_view fallback);

// Closed without filling completely (perhaps partly): cancelled, rejected or
// expired.
bool ClosedUnfilled(types::OrderState state);

// Whether the fill's fee was taken in `base_asset` (Binance.US takes a buy's
// fee in what was bought). False for an empty `base_asset`.
bool FeeInBase(const types::Fill& fill, std::string_view base_asset);

// What a buy's fill added to the base balance: its quantity (or `quantity`,
// for a fill that reported none), less a fee taken in the base asset; never
// below zero.
types::Decimal ReceivedOnBuy(const types::Fill& fill,
                             std::string_view base_asset);
types::Decimal ReceivedOnBuy(const types::Fill& fill,
                             std::string_view base_asset,
                             const types::Decimal& quantity);

// `quantity` rounded down to the symbol's lot size, which may make it zero;
// unchanged if the venue gives no lot size.
types::Decimal RoundDownToLot(Context& context, const types::Symbol& symbol,
                              const types::Decimal& quantity);

// `symbol`'s position in the saved paper account the run continues
// (Context::ResumedAccount), signed, with what it realized since the account
// was opened (a flat one too); nullopt without one.
std::optional<types::Position> ResumedPosition(const Context& context,
                                               const types::Symbol& symbol);

// Whether `error` from a PlaceOrder or PlaceOco call on `venue` means the
// order may have taken effect on the venue (excluding acknowledgement
// mismatches and pre-send errors that never reached the venue).
bool MayHavePlaced(const trading::TradingVenue& venue,
                   const types::Error& error);

enum class SubmitOutcome { kAccepted, kRefused, kUnanswered };

struct Submission {
    SubmitOutcome outcome = SubmitOutcome::kRefused;
    std::optional<types::OrderAcknowledgement> ack;
    std::string client_order_id;
    std::optional<trading::PendingPlacement> pending;

    explicit operator bool() const {
        return outcome == SubmitOutcome::kAccepted;
    }
};

// Places the order and distinguishes an accepted order, a definite refusal or
// immediate unfilled close, and an unanswered call that may have taken effect.
Submission SubmitOrder(Context& context, const types::OrderRequest& request,
                       std::string_view what);

// Places the order. If the venue refuses it, or acknowledges it already
// closed without a fill (no fill will come), logs a warning through
// context.Log() and returns nothing.
std::optional<types::OrderAcknowledgement> Submit(
    Context& context, const types::OrderRequest& request,
    std::string_view what);

}  // namespace kestrel::strategy
