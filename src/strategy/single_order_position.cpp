#include "kestrel/strategy/single_order_position.hpp"

#include <utility>

#include "kestrel/strategy/orders.hpp"

namespace kestrel::strategy {

using types::Decimal;
using types::OrderState;
using types::OrderType;
using types::Rounding;
using types::Side;

namespace {

// A stop the venue says has filled is waited on for this many Ticks (bars
// and session opens) before the venue is asked what it filled: the fills
// normally arrive at once, and the runner's own backstop for a missed fill
// comes first.
constexpr std::size_t kStopFillWaitTicks = 3;

}  // namespace

SingleOrderPosition::SingleOrderPosition(types::Symbol symbol, Decimal quantity,
                                         QuoteBudget budget)
    : mSymbol(std::move(symbol)),
      mNormSymbol(types::NormalizeSymbol(mSymbol).value_or(mSymbol)),
      mQuantity(quantity),
      mLastBuyQuantity(mQuantity),
      mBaseAsset(BaseAsset(mNormSymbol)),
      mBudget(std::move(budget)) {}

void SingleOrderPosition::NoteReferencePrice(const Decimal& price) {
    if (price.Sign() <= 0) {
        return;
    }
    mLastPrice = price;
    mBudget.LockUnpricedAdopted(price);
}

bool SingleOrderPosition::MatchesSymbol(const types::Symbol& symbol) const {
    return symbol == mSymbol ||
           (!symbol.empty() &&
            types::NormalizeSymbol(symbol).value_or(symbol) == mNormSymbol);
}

// ---------------------------------------------------------------------------
// Quantities and the venue's holdings
// ---------------------------------------------------------------------------

Decimal SingleOrderPosition::SellableQuantity(
    Context& context, const Decimal& amount,
    std::optional<Decimal> price) const {
    if (amount.Sign() <= 0) {
        return Decimal();
    }
    auto info = context.SymbolInfo(mSymbol);
    if (!info) {
        return amount;
    }
    // The minimum notional needs a price: the one given, or else what was
    // paid. Without either only the lot and the minimum size are checked.
    std::optional<Decimal> reference;
    if (price && price->Sign() > 0) {
        reference = price;
    } else if (mEntryPrice.Sign() > 0) {
        reference = mEntryPrice;
    }
    const Decimal lots =
        info->lot_size.Sign() > 0
            ? amount.RoundToIncrement(info->lot_size, Rounding::kDown)
            : amount;
    if (lots.Sign() <= 0 || info->IsDust(amount, reference) ||
        info->IsDust(lots, reference)) {
        return Decimal();
    }
    return lots;
}

Decimal SingleOrderPosition::RoundStopPrice(Context& context,
                                            const Decimal& price) const {
    if (price.Sign() <= 0) {
        return Decimal();
    }
    auto info = context.SymbolInfo(mSymbol);
    if (info && info->tick_size.Sign() > 0) {
        return price.RoundToIncrement(info->tick_size, Rounding::kDown)
            .Normalized();
    }
    return price.Normalized();
}

types::Result<Decimal> SingleOrderPosition::VenueHeld(Context& context) const {
    auto positions = context.Venue().GetPositions();
    if (!positions) {
        return std::unexpected(positions.error());
    }
    for (const auto& position : *positions) {
        if (MatchesSymbol(position.symbol)) {
            return std::max(position.quantity, Decimal());
        }
    }
    // A spot venue reports balances, not positions: what is held is the
    // base asset's total (a stop's locked part included).
    const auto parts = types::SplitSymbol(mNormSymbol);
    if (!parts || !parts->quote.has_value()) {
        return Decimal();
    }
    auto balances = context.Venue().GetBalances();
    if (!balances) {
        return std::unexpected(balances.error());
    }
    for (const auto& balance : *balances) {
        if (balance.asset == parts->base) {
            return std::max(balance.total, Decimal());
        }
    }
    return Decimal();
}

// ---------------------------------------------------------------------------
// Market orders
// ---------------------------------------------------------------------------

bool SingleOrderPosition::Buy(Context& context, const Decimal& requested) {
    if (Busy()) {
        return false;
    }
    const Decimal quantity = RoundDownToLot(context, mSymbol, requested);
    if (quantity.Sign() <= 0) {
        Log(context).Warn("quantity {} is under one lot; no buy",
                          requested.ToString());
        return false;
    }
    const Decimal prev_last_buy = mLastBuyQuantity;
    mLastBuyQuantity = quantity;
    const bool placed = Place(context, Side::kBuy, quantity);
    if (!placed && !mOrder && !mLong) {
        mLastBuyQuantity = prev_last_buy;
    }
    return placed;
}

bool SingleOrderPosition::Sell(Context& context) {
    if (mOrder) {
        return false;
    }
    if (mLong && context.Venue().ClosingPosition(mSymbol)) {
        mRetrySell = true;
        return false;
    }
    // The stop locks what it would sell, so it goes first: any cancel still
    // owed is tried again, a stop that may have been placed without an
    // answer is looked for, and the resting one is cancelled.
    if (!StopBusy()) {
        RetryPendingCancels(context);
    }
    const bool stop_cleared = !StopBusy() && mPendingCancels.empty() &&
                              ReconcileOpenOrders(context, false) &&
                              (!mStop || CancelActiveStop(context)) &&
                              !mOrder && !StopBusy();
    if (!stop_cleared) {
        // The sell is still wanted. If the stop turned out to be filling,
        // it follows once the stop has settled (SettleClosingStop);
        // otherwise the strategy asks again (RetrySell).
        if (mLong && !mOrder) {
            if (mStop && mStop->closing) {
                mSellAfterStop = true;
            } else {
                mRetrySell = true;
            }
        }
        return false;
    }
    if (!mLong) {
        // The stop sold it all while it was being cancelled.
        mRetrySell = false;
        return false;
    }
    // Long with nothing counted (a venue that reported no fill quantities):
    // sell what was bought.
    const Decimal quantity =
        SellableQuantity(context, mHeld.Sign() > 0 ? mHeld : mLastBuyQuantity);
    if (quantity.Sign() <= 0) {
        Log(context).Warn("{} is too little to sell; flat", mHeld.ToString());
        Exit(context);
        return false;
    }
    if (Place(context, Side::kSell, quantity) || mOrder || !mLong) {
        if (!mOrder) {
            // Done inside the call: all sold, or closed there with some
            // still held, and Finish has asked for the retry.
            return !mLong;
        }
        mRetrySell = false;
        return !mOrder->unanswered;
    }
    if (mLong && context.Venue().ClosingPosition(mSymbol)) {
        mRetrySell = true;
        return false;
    }
    // Refused, and the stop is gone: put it back.
    if (mLong && mStopPrice.Sign() > 0) {
        SyncStop(context);
    }
    return false;
}

bool SingleOrderPosition::Place(Context& context, Side side,
                                const Decimal& quantity) {
    if (side == Side::kBuy && !mLong) {
        mEntryCost = mEntryFilled = mEntryPrice = Decimal();
    }
    // Tracked before it is sent: a venue that fills inside PlaceOrder
    // delivers the fills before the call returns.
    mOrder = Order{"", "", side, quantity, quantity, {}, false, false, true};
    types::OrderRequest request;
    request.symbol = mSymbol;
    request.side = side;
    request.type = OrderType::kMarket;
    request.quantity = quantity;
    const auto sub = SubmitOrder(context, request, types::ToString(side));
    if (!mOrder || !mOrder->submitting) {
        // It filled and finished inside the call (or another order took its
        // place there).
        if (sub.ack) {
            Log(context).Info("{} {} (order {})", types::ToString(side),
                              quantity.ToString(), sub.ack->order_id);
        }
        return sub.ack.has_value() || (side == Side::kBuy ? mLong : !mLong);
    }
    mOrder->submitting = false;
    mOrder->client_id = sub.client_order_id;
    if (sub.outcome == SubmitOutcome::kRefused) {
        if (mOrder->filled.Sign() <= 0) {
            mOrder.reset();
            return false;
        }
        // Refused, yet fills came inside the call: done at what it filled.
        mOrder->closed = true;
        mOrder->expected = mOrder->filled;
        Finish(context);
        return true;
    }
    if (sub.outcome == SubmitOutcome::kUnanswered) {
        // Still unanswered unless a fill inside the call gave its id.
        mOrder->unanswered = mOrder->id.empty();
        Log(context).Warn(
            "{} {} got no answer; waiting for the venue before sending another",
            types::ToString(side), quantity.ToString());
        return false;
    }
    if (!mOrder->id.empty() && mOrder->id != sub.ack->order_id) {
        // The id taken from a fill inside the call was another order's:
        // that fill was not this order's after all.
        mOrder->filled = Decimal();
        mOrder->expected = quantity;
        mOrder->closed = false;
    }
    mOrder->id = sub.ack->order_id;
    Log(context).Info("{} {} (order {})", types::ToString(side),
                      quantity.ToString(), sub.ack->order_id);
    return true;
}

SingleOrderPosition::Change SingleOrderPosition::FinishIncompleteBuy(
    Context& context) {
    if (!mOrder || mOrder->side != Side::kBuy || mOrder->filled.Sign() <= 0 ||
        mHeld.Sign() <= 0) {
        return Change::kNone;
    }
    mOrder->closed = true;
    mOrder->expected = mOrder->filled;
    return Finish(context);
}

SingleOrderPosition::Change SingleOrderPosition::Finish(Context& context) {
    if (!mOrder) {
        return Change::kNone;
    }
    const Order order = *std::exchange(mOrder, std::nullopt);
    if (!order.id.empty()) {
        mLastOrder = order;
    }
    if (order.side == Side::kBuy) {
        if ((order.filled.Sign() <= 0 || mHeld.Sign() <= 0) && !mLong) {
            mEntryCost = mEntryFilled = mEntryPrice = Decimal();
            return Change::kNone;  // nothing bought
        }
        if (order.closed && order.filled.Sign() > 0 &&
            order.filled < order.requested) {
            Log(context).Warn("bought {} of {}", order.filled.ToString(),
                              order.requested.ToString());
        }
        const bool entered = !std::exchange(mLong, true);
        if (entered) {
            mRetrySell = false;
            mSellAfterStop = false;
        }
        return SyncStopThen(context,
                            entered ? Change::kEntered : Change::kNone);
    }
    // A sell that got no answer and then closed with nothing filled may have
    // sold all the same: go by what the venue holds.
    if (order.unanswered && order.filled.Sign() <= 0) {
        if (auto held = VenueHeld(context);
            held && SellableQuantity(context, *held).Sign() <= 0) {
            if (mHeld.Sign() > 0) {
                const Decimal mark =
                    mLastPrice.Sign() > 0 ? mLastPrice : mEntryPrice;
                mBudget.NoteFallbackExit(mHeld, mark);
            }
            mHeld = Decimal();
        }
    }
    // Nothing left to sell, or the position went flat while this sell was
    // working (another order's sell): there is no sell to retry.
    if (!mLong || SellableQuantity(context, mHeld).Sign() <= 0) {
        return Exit(context);
    }
    Log(context).Warn("sold {} of {}; still holds {}", order.filled.ToString(),
                      order.requested.ToString(), mHeld.ToString());
    // Still long: the strategy sells again, and the stop goes back meanwhile.
    mRetrySell = true;
    return SyncStopThen(context, Change::kNone);
}

SingleOrderPosition::Change SingleOrderPosition::Exit(Context& context) {
    const bool was_long = std::exchange(mLong, false);
    // What is left stays counted in mHeld and goes with the next exit: dust
    // (under a lot, from a fee in the coin), or more after another order
    // sold part of the position.
    RememberStop(true);
    RetryPendingCancels(context);
    mEntryCost = mEntryFilled = mEntryPrice = mStopPrice = Decimal();
    mStopDirty = mDeferredStop = mRetrySell = mSellAfterStop = false;
    return was_long ? Change::kExited : Change::kNone;
}

void SingleOrderPosition::NoteEntryFill(const Decimal& quantity,
                                        const Decimal& price) {
    if (price.Sign() <= 0 || quantity.Sign() <= 0) {
        return;
    }
    if (mEntryFilled.Sign() == 0) {
        mEntryCost = quantity * price;
        mEntryFilled = quantity;
        mEntryPrice = price;
        return;
    }
    mEntryCost += quantity * price;
    mEntryFilled += quantity;
    mEntryPrice = Decimal::Divide(
        mEntryCost, mEntryFilled,
        std::max({8, mEntryPrice.Scale(), price.Scale()}), Rounding::kNearest);
}

bool SingleOrderPosition::IsOtherId(const std::string& order_id) const {
    return !order_id.empty() &&
           ((mStop && order_id == mStop->id) || order_id == mLastStopId ||
            order_id == mBookedStopId ||
            (mLastOrder && order_id == mLastOrder->id) ||
            std::ranges::contains(mPendingCancels, order_id));
}

bool SingleOrderPosition::MatchesPendingOrder(
    Side side, const std::string& order_id,
    const std::string& client_id) const {
    return mOrder && side == mOrder->side && !IsOtherId(order_id) &&
           (mOrder->client_id.empty() || client_id.empty() ||
            client_id == mOrder->client_id);
}

// ---------------------------------------------------------------------------
// The protective stop
// ---------------------------------------------------------------------------

void SingleOrderPosition::SetStop(Context& context, const Decimal& stop_price) {
    const Decimal rounded = RoundStopPrice(context, stop_price);
    if (rounded.Sign() <= 0) {
        // No stop wanted: cancel the one that rests.
        mStopPrice = Decimal();
        mStopDirty = mDeferredStop = false;
        RememberStop(true);
        RetryPendingCancels(context);
        return;
    }
    if (rounded != mStopPrice) {
        mStopPrice = rounded;
        // A resting stop is at the old price.
        mStopDirty = (mStop && !mStop->closing) || mStopDirty;
    }
    if (mLong) {
        SyncStop(context);
    }
}

void SingleOrderPosition::SyncStop(Context& context) {
    RetryPendingCancels(context);
    // Nothing to protect, or not the time: an order is working, the stop is
    // between states, or an order that may be an unanswered stop is still
    // being cleared up. ReconcileOpenOrders can itself find the position
    // sold or a stop filling, hence the second look.
    if (!mLong || mStopPrice.Sign() <= 0 || mOrder || StopBusy() ||
        !mPendingCancels.empty() || !ReconcileOpenOrders(context, false) ||
        !mLong || StopBusy()) {
        return;
    }
    if (context.Venue().ClosingPosition(mSymbol)) {
        if (!mStop || mStopDirty) {
            mDeferredStop = true;
        }
        return;
    }
    // A resting stop that no longer matches is cancelled first. With the
    // market closed it is left as it is, to be replaced at the open.
    if (mStop && mStopDirty && context.MarketOpen()) {
        const bool cancelled = CancelActiveStop(context);
        if (!cancelled || !mLong || mOrder || StopBusy()) {
            // The cancel failed, or the stop had filled: if it is filling,
            // the new one follows once it has settled.
            if (mLong && mStop && mStop->closing) {
                mStop->replace = true;
            }
            return;
        }
    }
    if (mStop) {
        return;  // it rests, and matches
    }
    const Decimal quantity = SellableQuantity(context, mHeld);
    if (quantity.Sign() <= 0 || !context.MarketOpen()) {
        Log(context).Warn(
            "{}: {} held without stop",
            quantity.Sign() <= 0 ? "under minimum" : "market closed",
            mHeld.ToString());
        return;
    }
    PlaceStop(context, quantity);
}

void SingleOrderPosition::PlaceStop(Context& context, const Decimal& quantity) {
    mStopDirty = mDeferredStop = false;
    // Tracked before it is sent, as a market order is (see Place).
    mStop = Stop{"", quantity, {}, false, false, false, true, 0};
    types::OrderRequest request;
    request.symbol = mSymbol;
    request.side = Side::kSell;
    request.type = OrderType::kStop;
    request.quantity = quantity;
    request.stop_price = mStopPrice;
    auto ack = context.Venue().PlaceOrder(request);

    // What was delivered inside the call may have ended the need for it:
    // the position went flat, the stop was removed, or this stop was settled
    // or forgotten there. Then a stop that did get placed is cancelled, and
    // one that may have been is looked for later.
    if (!mLong || !mStop || !mStop->submitting || mStopPrice.Sign() <= 0) {
        if (ack && types::IsActive(ack->state) &&
            ack->order_id != mLastStopId) {
            QueueCancel(ack->order_id);
            RetryPendingCancels(context);
        } else if (!ack) {
            mUnansweredStop =
                mUnansweredStop || MayHavePlaced(context.Venue(), ack.error());
        }
        if (mStop && mStop->submitting) {
            RememberStop();
        }
        return;
    }
    mStop->submitting = false;
    const auto log_failed = [&] {
        Log(context).Error(
            "protective stop failed ({}); held without stop",
            ack ? types::ToString(ack->state) : ack.error().ToString());
    };
    const bool may_have_placed =
        !ack && MayHavePlaced(context.Venue(), ack.error());
    if (!ack && !may_have_placed) {
        mStop.reset();  // refused outright
        log_failed();
        return;
    }
    if (ack && !ack->order_id.empty()) {
        if (!mStop->id.empty() && mStop->id != ack->order_id) {
            // The id taken from a fill or update inside the call was another
            // order's: this stop starts clean, and what that fill sold has
            // changed the size it should have.
            mStop->qty = quantity;
            mStop->filled = Decimal();
            mStop->closing = mStop->replace = false;
            mStopDirty =
                mStopDirty || SellableQuantity(context, mHeld) != quantity;
        }
        mStop->id = ack->order_id;
    }
    // No stop rests: it got no answer (and no fill inside the call gave its
    // id), or it closed at once with nothing filled.
    const bool failed =
        ack ? ClosedUnfilled(ack->state) && !mStop->closing : mStop->id.empty();
    if (failed) {
        if (may_have_placed && mStop->filled.IsZero()) {
            mUnansweredStop = true;
        }
        RememberStop();
        log_failed();
        return;
    }
    if ((ack && ack->state == OrderState::kFilled) || mStop->closing) {
        // It has filled already (the price was through the stop, or an
        // update inside the call said so). With all its fills in it is
        // settled here, or else waited on.
        if (!mStop->qty.IsZero() && mStop->filled >= mStop->qty) {
            SettleClosingStop(context, !mStop->closing || mStop->replace);
        } else {
            mStop->closing = true;
        }
        return;
    }
    Log(context).Info("protective stop {} at {} for {}", mStop->id,
                      mStopPrice.Normalized().ToString(), quantity.ToString());
    // The holding or the price changed inside the call: size it again.
    if (mStopDirty && context.MarketOpen()) {
        SyncStop(context);
    }
}

bool SingleOrderPosition::CancelActiveStop(Context& context) {
    if (!mStop || StopBusy()) {
        return true;
    }
    const bool was_dirty = std::exchange(mStopDirty, false);
    const std::string id = mStop->id;
    mStop->cancelling = true;
    const auto result = context.Venue().CancelOrder(id);
    if (!mStop || mStop->id != id) {
        return true;  // settled or forgotten inside the call
    }
    mStop->cancelling = false;
    if (!result && result.error().category != types::ErrorCategory::kNotFound) {
        if (!mStop->closing) {
            mStopDirty = was_dirty;  // it still rests, and still mismatches
        }
        Log(context).Error("cannot cancel protective stop {}: {}", id,
                           result.error().ToString());
        return false;
    }
    if (result && *result == trading::CancelOutcome::kAlreadyFilled && mLong &&
        (mStop->qty.IsZero() || mStop->filled < mStop->qty)) {
        // It has filled, and its fills are still to come: wait for them.
        mStop->closing = true;
        mStop->wait_ticks = 0;
    } else if (!mStop->closing) {
        RememberStop();  // cancelled, or gone from the venue
    }
    return true;
}

void SingleOrderPosition::RememberStop(bool queue_cancel) {
    if (mStop && !mStop->id.empty()) {
        if (queue_cancel && !mStop->closing) {
            QueueCancel(mStop->id);
        }
        mLastStopId = mStop->id;
        mLastStopFilled = mStop->filled;
    }
    mStop.reset();
}

void SingleOrderPosition::RetryPendingCancels(Context& context) {
    for (const auto& id : std::exchange(mPendingCancels, {})) {
        const auto result = context.Venue().CancelOrder(id);
        if (!result &&
            result.error().category != types::ErrorCategory::kNotFound) {
            Log(context).Warn("still cannot cancel {}: {}", id,
                              result.error().ToString());
            QueueCancel(id);
        } else if (result &&
                   *result == trading::CancelOutcome::kAlreadyFilled && mLong &&
                   !mStop) {
            // It filled before the cancel got there: its fills are still to
            // be counted, and its size is not known.
            mStop = Stop{id, Decimal(), Decimal(), true};
        }
    }
}

SingleOrderPosition::Change SingleOrderPosition::SettleClosingStop(
    Context& context, bool can_replace) {
    const bool replace = (mStop && mStop->replace) || can_replace;
    const bool sell_now = std::exchange(mSellAfterStop, false);
    RememberStop();
    if (SellableQuantity(context, mHeld).Sign() <= 0) {
        return Exit(context);  // the stop sold it all
    }
    // It sold only part. A sell that waited on it goes out now, or is left
    // for the strategy to retry if it cannot. Otherwise a new stop covers
    // what is left, if one is to be placed (`replace`) and no sell is owed.
    if (!mLong || mOrder || (sell_now && !context.MarketOpen())) {
        mRetrySell = mRetrySell || (sell_now && mLong);
    } else if (sell_now) {
        Sell(context);
        if (!mLong) {
            return Change::kExited;  // sold inside the call
        }
    } else if (!mRetrySell && replace) {
        return SyncStopThen(context, Change::kNone);
    }
    return Change::kNone;
}

SingleOrderPosition::Change SingleOrderPosition::Tick(Context& context) {
    RetryPendingCancels(context);
    if (mStop && mStop->closing) {
        if (++mStop->wait_ticks >= kStopFillWaitTicks) {
            return SettleOverdueStop(context);
        }
        return Change::kNone;
    }
    if (!mOrder && !StopBusy() && mPendingCancels.empty()) {
        if (ReconcileOpenOrders(context, false) && mDeferredStop &&
            !mRetrySell && mLong && mStopPrice.Sign() > 0 &&
            context.MarketOpen() && !context.Venue().ClosingPosition(mSymbol)) {
            mDeferredStop = false;
            return SyncStopThen(context, Change::kNone);
        }
    }
    return Change::kNone;
}

void SingleOrderPosition::NoteCountedStopFill(const std::string& id,
                                              const Decimal& quantity) {
    if (quantity.Sign() <= 0 || id.empty()) {
        return;
    }
    mCountedStopFill =
        mBookedStopId == id ? mCountedStopFill + quantity : quantity;
    mBookedStopId = id;
}

SingleOrderPosition::Change SingleOrderPosition::SettleOverdueStop(
    Context& context) {
    if (!mStop->id.empty()) {
        const std::string id = mStop->id;
        auto status = context.Venue().GetOrder(mSymbol, id);
        if (!mStop || !mStop->closing || mStop->id != id) {
            return Change::kNone;  // settled inside the call
        }
        if (status && status->side != Side::kSell) {
            // Not a stop of this position after all.
            mStop.reset();
            if (std::exchange(mSellAfterStop, false) && mLong) {
                mRetrySell = true;
            }
            return Change::kNone;
        }
        if (status && types::IsActive(status->state)) {
            // It has not closed after all: it rests again.
            context.TrackOrder(*status);
            mStop = Stop{status->order_id, status->quantity, mStop->filled};
            mStopDirty = status->stop_price != mStopPrice;
            if (std::exchange(mSellAfterStop, false) && mLong) {
                mRetrySell = true;
            }
            return Change::kNone;
        }
        if (status) {
            // Closed: what it filled, less what has arrived, is taken off
            // without waiting longer. A venue that says "filled" without a
            // quantity filled the whole order.
            const Decimal whole =
                status->quantity.Sign() > 0 ? status->quantity : mHeld;
            const Decimal total = (status->state == OrderState::kFilled &&
                                   status->filled_quantity.IsZero())
                                      ? whole
                                      : status->filled_quantity;
            if (const Decimal unseen = total - mStop->filled;
                unseen.Sign() > 0) {
                const Decimal fallback_mark =
                    mLastPrice.Sign() > 0 ? mLastPrice : mEntryPrice;
                const Decimal est_price =
                    (status->average_fill_price &&
                     status->average_fill_price->Sign() > 0)
                        ? *status->average_fill_price
                        : (mStopPrice.Sign() > 0 ? mStopPrice : fallback_mark);
                const Decimal credited = std::min(unseen, mHeld);
                mHeld = std::max(mHeld - unseen, Decimal());
                mStop->filled += unseen;
                NoteCountedStopFill(id, unseen);
                if (credited.Sign() > 0) {
                    mBudget.NoteCountedSell(id, credited, est_price);
                }
            }
            return SettleClosingStop(context,
                                     status->state != OrderState::kRejected);
        }
        if (status.error().category != types::ErrorCategory::kNotFound) {
            return Change::kNone;  // ask again at the next Tick
        }
    }
    // The venue no longer has the order (or its id was never known): go by
    // what is still held there, never counting more than was held here.
    auto venue_held = VenueHeld(context);
    if (!venue_held || !mStop || !mStop->closing) {
        return Change::kNone;
    }
    const Decimal left = SellableQuantity(context, *venue_held).Sign() <= 0
                             ? Decimal()
                             : std::min(mHeld, *venue_held);
    // Counted on the stop as well, so that a late update saying it filled
    // is not taken for fills still to come (see OnStopUpdate).
    const Decimal sold = mHeld - left;
    if (sold.Sign() > 0) {
        const Decimal fallback_mark =
            mLastPrice.Sign() > 0 ? mLastPrice : mEntryPrice;
        const Decimal est_price =
            mStopPrice.Sign() > 0 ? mStopPrice : fallback_mark;
        NoteCountedStopFill(mStop->id, sold);
        mBudget.NoteCountedSell(mStop->id, sold, est_price);
    }
    mStop->filled += sold;
    mHeld = left;
    return SettleClosingStop(context, false);
}

// ---------------------------------------------------------------------------
// Startup and open orders
// ---------------------------------------------------------------------------

bool SingleOrderPosition::Restore(Context& context, const Decimal& saved_held,
                                  const Decimal& entry_price,
                                  const Decimal& stop_price) {
    auto venue_held = VenueHeld(context);
    if (!venue_held) {
        Log(context).Error("cannot read holdings ({}); not trading",
                           venue_held.error().ToString());
        return false;
    }
    const auto reset = [&] {
        mAdopted = mHeld = Decimal();
        mBudget.Reset();
        mUnansweredStop = false;
        Exit(context);
    };
    reset();
    // Never more than the venue holds (some was sold while the run was
    // down), and never more than was saved (the rest is not this run's).
    const Decimal held = std::min(saved_held, *venue_held);
    if (SellableQuantity(context, held, entry_price).Sign() > 0) {
        mHeld = mAdopted = held;
        mLong = true;
        mEntryPrice = entry_price;
        mEntryCost = held * entry_price;
        mEntryFilled = entry_price.Sign() > 0 ? held : Decimal();
        mStopPrice = RoundStopPrice(context, stop_price);
        mBudget.NoteAdopted(held, entry_price);
    }
    if (!ReconcileOpenOrders(context, true)) {
        reset();
        return false;
    }
    if (mLong) {
        SyncStop(context);
    } else {
        Log(context).Info("saved {} not on venue; flat",
                          saved_held.Normalized().ToString());
    }
    return true;
}

bool SingleOrderPosition::ReconcileOpenOrders(Context& context, bool startup) {
    if (!startup && !mUnansweredStop) {
        return true;
    }
    if (!startup && context.Venue().ClosingPosition(mSymbol)) {
        // Looked for again, and the stop put right, once the close is over.
        mDeferredStop = mLong;
        return false;
    }
    auto open = context.Venue().GetOpenOrders();
    if (!open) {
        Log(context).Error("cannot read open orders: {}",
                           open.error().ToString());
        return false;
    }
    // Kestrel owns the orders on its symbols (docs/running.md). At startup
    // every active order on this one is from before the restart; later, an
    // active sell this position does not know is the stop whose placement
    // got no answer.
    std::vector<const types::OrderStatus*> strays;
    for (const auto& order : *open) {
        if (!MatchesSymbol(order.symbol) || !types::IsActive(order.state)) {
            continue;
        }
        const bool known =
            (mStop && order.order_id == mStop->id) ||
            (mOrder && order.order_id == mOrder->id) ||
            std::ranges::contains(mPendingCancels, order.order_id);
        if (startup || (order.side == Side::kSell && !known)) {
            strays.push_back(&order);
        }
    }
    if (strays.empty()) {
        mUnansweredStop = false;
        return true;
    }

    // A single sell-stop for what is held, while a stop is wanted, is the
    // position's own: adopt it.
    const Decimal quantity =
        mLong ? SellableQuantity(context, mHeld) : Decimal();
    if (mLong && mStopPrice.Sign() > 0 && strays.size() == 1 &&
        strays[0]->side == Side::kSell && strays[0]->type == OrderType::kStop &&
        quantity.Sign() > 0) {
        const auto& stop = *strays[0];
        const Decimal remaining = stop.quantity - stop.filled_quantity;
        // At startup what it has filled is already off the saved holding,
        // so its remainder must match, at the saved price (with the market
        // closed a stop at another price cannot be replaced: it is kept and
        // moved at the open). Later the stop was placed for what is held
        // now, or its remainder matches because its fills have been counted.
        const bool matches =
            startup ? remaining == quantity && (stop.stop_price == mStopPrice ||
                                                !context.MarketOpen())
                    : stop.quantity == quantity || remaining == quantity;
        if (matches) {
            context.TrackOrder(stop);
            // Fills of a stop placed for the whole holding are still to be
            // taken off it; any others have been counted already.
            const Decimal counted = (!startup && stop.quantity == quantity)
                                        ? Decimal()
                                        : stop.filled_quantity;
            mStop = Stop{stop.order_id, stop.quantity, counted};
            mStopDirty = stop.stop_price != mStopPrice;
            mUnansweredStop = false;
            Log(context).Info("adopted protective stop {} for {}", mStop->id,
                              quantity.ToString());
            return true;
        }
    }
    // The rest are cancelled; not for a closed market, though, where the
    // position would be left with no stop until the open.
    if (!startup && mLong && !context.MarketOpen()) {
        return false;
    }
    bool sold_out = false;
    for (const auto* order : strays) {
        const auto result = context.Venue().CancelOrder(order->order_id);
        if (!result &&
            result.error().category != types::ErrorCategory::kNotFound) {
            if (mLong) {
                Log(context).Warn("cannot cancel {}", order->order_id);
            }
            QueueCancel(order->order_id);
        } else if (order->side == Side::kSell && result &&
                   *result == trading::CancelOutcome::kAlreadyFilled) {
            // A sell that filled before the cancel got there: at startup the
            // venue's holding says whether it sold everything; if not, it is
            // waited on as a closing stop so that its fills are counted.
            context.TrackOrder(*order);
            if (startup && mLong) {
                auto venue_held = VenueHeld(context);
                sold_out = venue_held &&
                           SellableQuantity(context, *venue_held).Sign() <= 0;
            }
            if (!sold_out && mLong && !mStop) {
                mStop =
                    Stop{order->order_id, order->quantity,
                         startup ? order->filled_quantity : Decimal(), true};
            }
        }
    }
    mUnansweredStop = false;
    if (sold_out) {
        mAdopted = mHeld = Decimal();
        mBudget.Reset();
        Exit(context);
    }
    return startup || (mPendingCancels.empty() && !(mStop && mStop->closing));
}

// ---------------------------------------------------------------------------
// Fills and order updates
// ---------------------------------------------------------------------------

SingleOrderPosition::Change SingleOrderPosition::OnFill(
    Context& context, const types::Fill& fill) {
    if (!MatchesSymbol(fill.symbol)) {
        return Change::kNone;
    }
    if (fill.price.Sign() <= 0 || fill.quantity.Sign() < 0 ||
        fill.fee.Sign() < 0) {
        Log(context).Error(
            "ignoring fill '{}' (order '{}') with impossible values "
            "(price={}, quantity={}, fee={})",
            fill.fill_id, fill.order_id, fill.price.ToString(),
            fill.quantity.ToString(), fill.fee.ToString());
        return Change::kNone;
    }
    // Whether it is the working order's. While that order's id is not known
    // (still being placed, or unanswered), a fill on its side is, unless its
    // id is one known to be something else; its id is then taken from it.
    const bool id_pending = mOrder && mOrder->id.empty() &&
                            (mOrder->submitting || mOrder->unanswered);
    bool ours = false;
    if (id_pending) {
        ours =
            MatchesPendingOrder(fill.side, fill.order_id, fill.client_order_id);
        if (ours && !fill.order_id.empty()) {
            mOrder->id = fill.order_id;
            mOrder->unanswered = false;
        }
    } else if (mOrder) {
        ours = fill.order_id == mOrder->id ||
               (fill.order_id.empty() && fill.side == mOrder->side);
    }
    // A venue that reports no quantity: the rest of the order, or for
    // another order's fill, a whole entry or everything held.
    Decimal quantity = fill.quantity;
    if (quantity.IsZero()) {
        if (ours) {
            quantity = std::max(mOrder->expected - mOrder->filled, Decimal());
        } else if (fill.side == Side::kBuy) {
            quantity = mLastBuyQuantity;
        } else {
            quantity = mHeld;
        }
    }
    NoteReferencePrice(fill.price);
    const Decimal raw_quantity = quantity;
    const Decimal total_quote_fee =
        (!mBudget.QuoteAsset().empty() &&
         fill.fee_asset == mBudget.QuoteAsset())
            ? fill.fee
            : Decimal();
    Decimal remaining_quote_fee = total_quote_fee;
    // A fill of a stop already settled by the venue's word (see
    // SettleOverdueStop): what was counted then is not counted again.
    if (fill.side == Side::kSell && !mBookedStopId.empty() &&
        fill.order_id == mBookedStopId && mCountedStopFill.Sign() > 0) {
        const Decimal skip = std::min(quantity, mCountedStopFill);
        const Decimal skip_fee =
            (raw_quantity.Sign() <= 0 || skip >= raw_quantity)
                ? remaining_quote_fee
                : Decimal::Divide(total_quote_fee * skip, raw_quantity, 8,
                                  Rounding::kNearest);
        remaining_quote_fee =
            std::max(Decimal(), remaining_quote_fee - skip_fee);
        mBudget.ReconcileCountedSell(fill.order_id, skip, fill.price, skip_fee);
        quantity -= skip;
        mCountedStopFill -= skip;
        if (mCountedStopFill.Sign() <= 0) {
            mBookedStopId.clear();
        }
        if (quantity.Sign() <= 0) {
            return Change::kNone;
        }
    }
    if (fill.side == Side::kBuy) {
        mBudget.NoteBuy(quantity, fill.price, remaining_quote_fee);
        mHeld += ReceivedOnBuy(fill, mBaseAsset, quantity);
        NoteEntryFill(quantity, fill.price);
    } else {
        const Decimal credited = std::min(quantity, mHeld);
        if (credited.Sign() > 0) {
            const Decimal sell_fee =
                credited >= quantity
                    ? remaining_quote_fee
                    : Decimal::Divide(remaining_quote_fee * credited, quantity,
                                      8, Rounding::kNearest);
            mBudget.NoteSell(credited, fill.price, sell_fee);
        }
        mHeld = std::max(mHeld - quantity, Decimal());
    }

    if (ours) {
        mOrder->filled += quantity;
        if (mOrder->filled > mOrder->requested) {
            Log(context).Error(
                "order {} overfilled: filled {} exceeds requested {}",
                mOrder->id, mOrder->filled.ToString(),
                mOrder->requested.ToString());
        }
        return mOrder->filled >= mOrder->expected ? Finish(context)
                                                  : Change::kNone;
    }
    // Not the working order's. A late fill of the order before it is counted
    // on that order.
    const bool of_last_order =
        mLastOrder && !fill.order_id.empty() && fill.order_id == mLastOrder->id;
    if (of_last_order) {
        mLastOrder->filled += quantity;
        if (mLastOrder->filled > mLastOrder->requested) {
            Log(context).Error(
                "order {} overfilled: filled {} exceeds requested {}",
                mLastOrder->id, mLastOrder->filled.ToString(),
                mLastOrder->requested.ToString());
        }
    }
    if (fill.side == Side::kBuy) {
        const bool entered = !std::exchange(mLong, true);
        if (entered) {
            mRetrySell = false;
            mSellAfterStop = false;
        }
        // More is held than the resting stop covers.
        mStopDirty = (mStop && !mStop->closing) || mStopDirty;
        return SyncStopThen(context,
                            entered ? Change::kEntered : Change::kNone);
    }
    return OnOtherSellFill(context, fill, quantity);
}

SingleOrderPosition::Change SingleOrderPosition::OnOtherSellFill(
    Context& context, const types::Fill& fill, const Decimal& quantity) {
    // A sell fill delivered inside the stop's own PlaceOrder is the stop's.
    if (mStop && mStop->submitting && mStop->id.empty() &&
        !fill.order_id.empty() && !IsOtherId(fill.order_id)) {
        mStop->id = fill.order_id;
    }
    bool of_stop = false;
    if (mStop) {
        of_stop = !mStop->id.empty()
                      ? fill.order_id == mStop->id
                      : mStop->submitting && fill.order_id.empty();
    }
    const bool of_last_stop =
        !of_stop && !mLastStopId.empty() && fill.order_id == mLastStopId;
    if (of_stop) {
        mStop->filled += quantity;
    } else if (of_last_stop) {
        mLastStopFilled += quantity;
    }

    if (SellableQuantity(context, mHeld, fill.price).Sign() <= 0) {
        // While an entry buy is still filling, keep its price paid so far for
        // the remaining buy fills rather than wiping entry state prematurely.
        if (!mLong && mOrder && mOrder->side == Side::kBuy) {
            return Change::kNone;
        }
        // Nothing left to sell: flat. A stop that is done is forgotten here
        // so that Exit does not try to cancel it.
        if (of_stop && (mStop->closing || (!mStop->qty.IsZero() &&
                                           mStop->filled >= mStop->qty))) {
            RememberStop();
        }
        return Exit(context);
    }
    if (of_stop && mStop->closing && !mStop->qty.IsZero() &&
        mStop->filled >= mStop->qty) {
        return SettleClosingStop(context, false);  // its last fill
    }
    // Still sellable: stay long in what is left, and re-size any resting stop.
    if (mLong && !of_stop && mStop && !mStop->closing) {
        mStopDirty = true;
        return SyncStopThen(context, Change::kNone);
    }
    return Change::kNone;
}

SingleOrderPosition::Change SingleOrderPosition::SyncStopThen(Context& context,
                                                              Change change) {
    const bool was_long = mLong;
    SyncStop(context);
    // A stop placed with the price already through it can fill inside the
    // call and end the position there.
    if (was_long && !mLong && change == Change::kNone) {
        return Change::kExited;
    }
    return change;
}

SingleOrderPosition::Change SingleOrderPosition::OnOrderUpdate(
    Context& context, const types::OrderStatus& status) {
    // Is it the working order's? While that order's id is not known, an
    // update for a market order on its side is taken as its own.
    bool of_order = false;
    if (mOrder && mOrder->id.empty() &&
        (mOrder->submitting || mOrder->unanswered)) {
        const bool matches =
            (status.symbol.empty() || MatchesSymbol(status.symbol)) &&
            status.type == OrderType::kMarket &&
            MatchesPendingOrder(status.side, status.order_id,
                                status.client_order_id);
        if (matches && !status.order_id.empty()) {
            mOrder->id = status.order_id;
            if (std::exchange(mOrder->unanswered, false)) {
                Log(context).Info("adopted unanswered {} order {} ({})",
                                  types::ToString(mOrder->side), mOrder->id,
                                  types::ToString(status.state));
                if (types::IsActive(status.state)) {
                    context.TrackOrder(status);
                }
            }
            if (types::IsActive(status.state)) {
                return Change::kNone;
            }
            of_order = true;
        } else if (matches) {
            // Without an id, only a cancel, reject or expiry says anything.
            of_order = ClosedUnfilled(status.state);
        }
    } else if (mOrder && status.order_id == mOrder->id) {
        of_order = true;
    }
    if (!of_order) {
        return OnStopUpdate(context, status);
    }

    if (status.state == OrderState::kFilled) {
        // Filled: what it filled is final, and may be less than was asked
        // if the venue rounded the order, so wait for that much, not more.
        if (status.filled_quantity.Sign() > 0) {
            mOrder->expected = status.filled_quantity;
        }
    } else if (ClosedUnfilled(status.state)) {
        // Closed early: what it filled is final, though its fills may still
        // be on their way. A venue that reports less than has already
        // arrived (some report nothing filled on a cancel) is behind: go by
        // the fills.
        mOrder->closed = true;
        mOrder->expected = std::max(status.filled_quantity, mOrder->filled);
        if (mOrder->expected.IsZero()) {
            Log(context).Warn("order {} closed without a fill: {}",
                              status.order_id.empty()
                                  ? std::string_view("unanswered")
                                  : std::string_view(status.order_id),
                              types::ToString(status.state));
        }
    } else {
        return Change::kNone;
    }
    return mOrder->filled >= mOrder->expected ? Finish(context) : Change::kNone;
}

SingleOrderPosition::Change SingleOrderPosition::OnStopUpdate(
    Context& context, const types::OrderStatus& status) {
    // A stop update delivered inside the stop's own PlaceOrder is the
    // stop's: take its id from it.
    if (mStop && mStop->submitting && mStop->id.empty() &&
        !status.order_id.empty() && !IsOtherId(status.order_id) &&
        (status.symbol.empty() || MatchesSymbol(status.symbol)) &&
        status.side == Side::kSell && status.type == OrderType::kStop) {
        mStop->id = status.order_id;
    }
    const bool filled = status.state == OrderState::kFilled;
    if (!filled && !ClosedUnfilled(status.state)) {
        return Change::kNone;  // still working: nothing to do
    }
    // A stop the venue rejected is not placed again; one that was cancelled
    // or expired is.
    const bool can_replace = status.state != OrderState::kRejected;

    // The stop already forgotten (cancelled, as far as was known) turns out
    // to have filled more than was counted: wait for those fills.
    if (!mStop && mLong && !mLastStopId.empty() &&
        status.order_id == mLastStopId &&
        status.filled_quantity > mLastStopFilled) {
        mStop = Stop{mLastStopId,     status.filled_quantity,
                     mLastStopFilled, true,
                     false,           can_replace};
        return Change::kNone;
    }
    if (!mStop || status.order_id.empty() || status.order_id != mStop->id) {
        return Change::kNone;
    }

    // It closed with fills still to arrive: what the venue says it filled
    // is what to wait for.
    if (filled && status.filled_quantity.Sign() > 0) {
        mStop->qty = status.filled_quantity;
    }
    const bool fills_to_come =
        filled ? mStop->qty.IsZero() || mStop->filled < mStop->qty
               : status.filled_quantity > mStop->filled;
    if (fills_to_come) {
        if (!filled) {
            mStop->qty = status.filled_quantity;
        }
        mStop->closing = true;
        mStop->replace = mStop->replace || can_replace;
        mStop->wait_ticks = 0;
        return Change::kNone;
    }
    // It closed and every fill is in.
    if (filled || mStop->closing) {
        if (!mStop->submitting) {
            return SettleClosingStop(context, can_replace);
        }
        // Still inside its PlaceOrder, which settles it when it returns.
        mStop->closing = true;
        mStop->replace = mStop->replace || can_replace;
        return Change::kNone;
    }
    // It closed with no fills still to come: none at all, or all counted.
    if (mStop->cancelling) {
        return Change::kNone;  // this position's own cancel
    }
    const bool was_submitting = mStop->submitting;
    RememberStop();
    if (was_submitting) {
        Log(context).Error("protective stop failed ({}); held without stop",
                           types::ToString(status.state));
        return Change::kNone;
    }
    mStopDirty = false;
    if (mLong && !mOrder && mStopPrice.Sign() > 0) {
        if (!can_replace) {
            Log(context).Error("protective stop {} rejected", status.order_id);
        } else if (context.Venue().ClosingPosition(mSymbol)) {
            mDeferredStop = true;
        } else {
            Log(context).Warn("protective stop {} closed; replacing",
                              status.order_id);
            return SyncStopThen(context, Change::kNone);
        }
    }
    return Change::kNone;
}

}  // namespace kestrel::strategy
