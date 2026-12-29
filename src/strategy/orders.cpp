#include "kestrel/strategy/orders.hpp"

#include <algorithm>

#include "kestrel/trading/order_recovery.hpp"

namespace kestrel::strategy {

using types::Decimal;
using types::OrderState;

std::string BaseAsset(const types::Symbol& symbol) {
    if (const auto parts = types::SplitSymbol(symbol)) {
        return parts->base;
    }
    return {};
}

std::string QuoteAsset(const types::Symbol& symbol, std::string_view fallback) {
    if (const auto parts = types::SplitSymbol(symbol); parts && parts->quote) {
        return *parts->quote;
    }
    return std::string(fallback);
}

bool ClosedUnfilled(OrderState state) {
    return state == OrderState::kCancelled || state == OrderState::kRejected ||
           state == OrderState::kExpired;
}

bool FeeInBase(const types::Fill& fill, std::string_view base_asset) {
    return fill.fee.Sign() > 0 && !base_asset.empty() &&
           fill.fee_asset == base_asset;
}

Decimal ReceivedOnBuy(const types::Fill& fill, std::string_view base_asset) {
    return ReceivedOnBuy(fill, base_asset, fill.quantity);
}

Decimal ReceivedOnBuy(const types::Fill& fill, std::string_view base_asset,
                      const Decimal& quantity) {
    if (!FeeInBase(fill, base_asset)) {
        return quantity;
    }
    return std::max(quantity - fill.fee, Decimal());
}

Decimal RoundDownToLot(Context& context, const types::Symbol& symbol,
                       const Decimal& quantity) {
    if (auto info = context.SymbolInfo(symbol);
        info && info->lot_size.Sign() > 0) {
        return quantity.RoundToIncrement(info->lot_size,
                                         types::Rounding::kDown);
    }
    return quantity;
}

std::optional<types::Position> ResumedPosition(const Context& context,
                                               const types::Symbol& symbol) {
    const auto* account = context.ResumedAccount();
    if (!account) {
        return std::nullopt;
    }
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    for (const auto& position : account->positions) {
        if (position.symbol == norm) {
            return position;
        }
    }
    return std::nullopt;
}

bool MayHavePlaced(const trading::TradingVenue& venue,
                   const types::Error& error) {
    if (!error.MayHaveTakenEffect() || trading::IsAckMismatch(error)) {
        return false;
    }
    if (venue.ReportsPendingPlacements()) {
        return venue.LastPendingPlacement().has_value();
    }
    return true;
}

Submission SubmitOrder(Context& context, const types::OrderRequest& request,
                       std::string_view what) {
    auto ack = context.Venue().PlaceOrder(request);
    if (!ack) {
        context.Log().Warn("{} {} failed: {}", what, request.symbol,
                           ack.error().ToString());
        if (MayHavePlaced(context.Venue(), ack.error())) {
            Submission out;
            out.outcome = SubmitOutcome::kUnanswered;
            out.pending = context.Venue().LastPendingPlacement();
            if (!out.pending) {
                out.pending =
                    trading::BuildPendingPlacement(request, context.Now());
            }
            if (!out.pending->legs.empty()) {
                out.client_order_id = out.pending->legs[0].client_order_id;
            } else {
                out.client_order_id = request.client_order_id;
            }
            return out;
        }
        return Submission{};
    }
    if (ClosedUnfilled(ack->state)) {
        context.Log().Warn("{} {} closed without a fill: {}", what,
                           request.symbol, types::ToString(ack->state));
        return Submission{};
    }
    Submission out;
    out.outcome = SubmitOutcome::kAccepted;
    out.client_order_id = !ack->client_order_id.empty()
                              ? ack->client_order_id
                              : request.client_order_id;
    out.ack = *std::move(ack);
    return out;
}

std::optional<types::OrderAcknowledgement> Submit(
    Context& context, const types::OrderRequest& request,
    std::string_view what) {
    return SubmitOrder(context, request, what).ack;
}

}  // namespace kestrel::strategy
