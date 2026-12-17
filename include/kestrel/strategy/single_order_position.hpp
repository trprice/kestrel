#pragma once

#include <algorithm>
#include <cstddef>
#include <optional>
#include <string>
#include <vector>

#include "kestrel/strategy/position_sizing.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/strategy/trade_side.hpp"
#include "kestrel/types/decimal.hpp"

namespace kestrel::strategy {

// A position in one symbol, entered and left by market orders one at a time:
// the order handling ma_crossover, mean_reversion, squeeze_breakout and
// noise_breakout share. A strategy may also ask it to keep a protective stop
// resting at the venue (SetStop) and to pick the position up again after a
// restart (Restore); ma_crossover uses neither.
//
// Long or short. The comments below are written for a long; a short is the
// same with the order sides swapped at the venue (TradeSide::OrderSide): its
// entry is a market sell, its stop a buy-stop above the price, and its exit
// a buy to cover, while prices stay the market's own.
//
// The calls for either side are Enter (EnterLong, EnterShort), Close,
// RetryClose, FinishIncompleteEntry and InPosition. The older names are
// those same calls narrowed to a long, and never act on a short: Buy is
// EnterLong (refused while short), Sell is Close for a long (sends nothing
// while short), RetrySell and FinishIncompleteBuy answer only for a long,
// and Long() is false while short. So a long-only strategy can keep using
// them, and Sell() always means a sell order. The side is chosen by
// the entry (EnterLong, EnterShort) and can change only from flat: no stop,
// no cancel owed, nothing held but untradeable dust (which is then left
// uncounted). Late fills and updates of the old side's orders are logged
// and not counted on the new side. A venue that
// cannot short refuses the sale (the paper venue shorts with
// `[paper] allow_short`). A short is not counted in the QuoteBudget, which
// models a long's cash, so a position with a budget allocation cannot go
// short. Fees taken in the base asset are only handled for a long: a
// short assumes fees in the quote asset, as at every venue that shorts.
//
// The position changes on the fills, not on the order. An order stays
// working until its fills add up to its quantity, or, once it has closed, to
// what the venue says it filled (a venue that rounds the order fills less
// than was asked); so a market order filled in parts is one entry or one
// exit, and nothing new is sent while its parts come in. A buy's fee taken
// in the coin is off what is held, and a sell or a stop is for what is held,
// rounded down to the lot.
//
// A fill of another order (by hand, or a risk gate closing the position)
// still changes what is held. A buy makes it long. A sell leaves it long
// while more than dust remains, re-sizing any resting stop, and makes it
// flat once too little is left to sell. While the venue is closing the
// position (TradingVenue::ClosingPosition), Sell and SyncStop wait rather
// than send a competing sell or stop. A fill without an order id is taken as
// the working order's if it is on the same side.
//
// The protective stop. While long with a stop price set, one sell-stop
// (OrderType::kStop) rests at the venue for what is held. It is cancelled
// and placed again when its price or the holding changes, and cancelled
// before a market sell so that what it locks is free to sell. A stop the
// venue says has filled is waited on for its fills ("closing"); if they have
// not come after a few Ticks the venue is asked what it filled. Nothing is
// sent for a closed market: the stop goes out at the next SyncStop with the
// market open, which the strategy calls (Tick places one only to replace a
// stop it has just settled).
class SingleOrderPosition {
   public:
    // What a fill, an update or a Tick did to the position.
    enum class Change { kNone, kEntered, kExited };

    SingleOrderPosition(types::Symbol symbol, types::Decimal quantity,
                        QuoteBudget budget = {});

    QuoteBudget& Budget() { return mBudget; }
    const QuoteBudget& Budget() const { return mBudget; }
    // Records the symbol's latest positive price (locking any unpriced
    // restored holding and marking unanswered exits settled via VenueHeld).
    void NoteReferencePrice(const types::Decimal& price);

    // The symbol in its normalized form ("BTC/USD"), for keys that should
    // not depend on how the configuration spelt it.
    const types::Symbol& NormalizedSymbol() const { return mNormSymbol; }
    // Whether `symbol` is this position's, however it is spelt.
    bool MatchesSymbol(const types::Symbol& symbol) const;
    // `price` rounded to the symbol's tick, down for a long and up for a
    // short; zero if it is not positive.
    types::Decimal RoundStopPrice(Context& context,
                                  const types::Decimal& price) const;

    // Which side the position is on, or was on last while flat.
    const TradeSide& Direction() const { return mSide; }

    // An order is working, or the stop is between states (being placed,
    // waited on for its fills, possibly placed without an answer, or with a
    // cancel still to retry): the strategy sends nothing new meanwhile.
    bool Busy() const {
        return mOrder.has_value() || StopBusy() || mUnansweredStop ||
               !mPendingCancels.empty();
    }
    // In a position, on either side (Long() || Short()).
    bool InPosition() const { return mOpen; }
    bool Long() const { return mOpen && !mSide.Short(); }
    bool Short() const { return mOpen && mSide.Short(); }
    // How much is held (long) or owed (short): never negative.
    const types::Decimal& Held() const { return mHeld; }
    // Held(), negative for a short (Strategy::HeldPositions).
    types::Decimal SignedHeld() const {
        return mSide.Short() && !mHeld.IsZero() ? -mHeld : mHeld;
    }
    // What Restore took over from before the restart (for the risk gate's
    // adopted holdings); zero if nothing was.
    const types::Decimal& Adopted() const { return mAdopted; }
    // The average price of the entry's fills (and of any fill of another
    // buy while long); zero when flat.
    const types::Decimal& EntryPrice() const { return mEntryPrice; }
    // The stop price asked for, rounded to the tick; zero for none.
    const types::Decimal& StopPrice() const { return mStopPrice; }
    // A stop rests at the venue, or may (a placement that got no answer).
    // False means the position is unprotected and the strategy should watch
    // the price itself.
    bool HasStop() const {
        return (mStop && !mStop->submitting) || mUnansweredStop;
    }
    // An exit was asked for and did not go out or did not close everything:
    // the strategy should call Close again. Only ever true while in a
    // position. RetrySell is the same for a long only (false while short).
    bool RetryClose() const { return mRetrySell; }
    bool RetrySell() const { return RetryClose() && Long(); }

    // Takes up a position saved before a restart: the lesser of `saved_held`
    // and what the venue holds on that side (`is_short`: what it owes), if
    // that can be traded, with `entry_price` and `stop_price`. An open stop
    // from before that still matches is adopted; any other open order on the
    // symbol is cancelled (Kestrel owns the orders on its symbols,
    // docs/running.md), and a stop is placed if one is due. False, with the
    // position reset to flat, if the venue's holdings or open orders cannot be
    // read: the strategy should not trade.
    bool Restore(Context& context, const types::Decimal& saved_held,
                 const types::Decimal& entry_price = {},
                 const types::Decimal& stop_price = {}, bool is_short = false);

    // Sets the stop price (rounded to the tick away from the price: down for
    // a long, up for a short) and, in a position, places or moves the stop.
    // Call it after the entry when the side changes. A price of zero or less
    // removes the stop.
    void SetStop(Context& context, const types::Decimal& stop_price);
    // Brings the stop at the venue in line with the stop price and what is
    // held: places one if none rests, replaces one that no longer matches.
    // Does nothing while an order is working, the stop is between states, or
    // the venue is closing the position.
    void SyncStop(Context& context);
    // Call on every bar and session open: retries cancels that failed,
    // settles a stop whose fills have not arrived by what the venue says,
    // clears up after a stop placement that got no answer, and puts back a
    // stop deferred while the venue was closing the position.
    Change Tick(Context& context);
    // Call when the run stops: an entry that has filled in part counts as
    // the entry, so what it bought (or sold short) is saved as held.
    // FinishIncompleteBuy is the same for a long entry only (kNone for a
    // short's).
    Change FinishIncompleteEntry(Context& context);
    Change FinishIncompleteBuy(Context& context) {
        return mSide.Short() ? Change::kNone : FinishIncompleteEntry(context);
    }

    // Buys `quantity` (default: the configured quantity), rounded down to the
    // lot, at market; whether the venue took the order. Nothing is sent while
    // Busy(). Buy is EnterLong: it only ever enters or adds to a long, and
    // while short it sends nothing (Close covers).
    bool Buy(Context& context) { return EnterLong(context, mQuantity); }
    bool Buy(Context& context, const types::Decimal& quantity) {
        return EnterLong(context, quantity);
    }
    bool EnterLong(Context& context, const types::Decimal& quantity) {
        return Enter(context, TradeSide(false), quantity);
    }
    // Sells `quantity` short at market, likewise.
    bool EnterShort(Context& context, const types::Decimal& quantity) {
        return Enter(context, TradeSide(true), quantity);
    }
    // Enters, or adds to a position, on `side`. False, sending nothing, on
    // the other side from a position or anything left over from it, and for
    // a short with a budget allocation.
    bool Enter(Context& context, const TradeSide& side,
               const types::Decimal& quantity);
    // Leaves the position at market, either side: sells what a long holds,
    // or buys back what a short owes, cancelling the stop first; whether
    // the venue took the order. False while an order is working, while the
    // venue is closing the position, while the stop is still being
    // cancelled or waited on (RetryClose() then turns true, or the exit
    // follows by itself once a closing stop has settled), and when the stop
    // turns out to have closed everything already. Less than can be traded
    // is dust: nothing is sent, and the position counts as flat at once
    // (false, and InPosition() is false).
    bool Close(Context& context);
    // Close for a long: it only ever sends a sell. While short it sends
    // nothing, logs and answers false (Close buys to cover).
    bool Sell(Context& context);

    Change OnFill(Context& context, const types::Fill& fill);
    Change OnOrderUpdate(Context& context, const types::OrderStatus& status);

   private:
    // The market order being worked.
    struct Order {
        std::string id = {};  // empty until the venue has answered
        std::string client_id = {};
        types::Side side = types::Side::kBuy;
        types::Decimal requested = {};
        // `requested`, or what it filled once closed.
        types::Decimal expected = {};
        types::Decimal filled = {};
        bool closed = false;
        // The venue gave no answer and the order may be live: fills and
        // updates on its side are taken as its own until an id is known.
        bool unanswered = false;
        // PlaceOrder has not returned yet: a fill or update delivered inside
        // the call is this order's.
        bool submitting = false;
    };

    // The protective stop at the venue.
    struct Stop {
        std::string id = {};  // empty until the venue has answered
        // The order's quantity; zero when it is not known (a stop only heard
        // of through a cancel answered "already filled").
        types::Decimal qty = {};
        // How much of it has been taken off mHeld.
        types::Decimal filled = {};
        // The venue says it has filled or closed with fills that have not
        // all arrived: nothing is sent until they do, or Tick settles it.
        bool closing = false;
        // CancelOrder has not returned yet: a close reported inside the
        // call is that cancel's, not one to replace the stop after.
        bool cancelling = false;
        // Once it has settled, place a new stop for what is left.
        bool replace = false;
        // PlaceOrder has not returned yet: a sell fill or a stop update
        // delivered inside the call is this stop's.
        bool submitting = false;
        // Ticks since it began closing (see kStopFillWaitTicks).
        std::size_t wait_ticks = 0;
    };

    // context.Log() with symbol=<symbol>, which the runner's has already;
    // the messages leave the symbol out.
    LogContext Log(Context& context) const {
        return context.Log().WithDefault("symbol", mSymbol);
    }

    // --- Quantities and the venue's holdings ---

    // `amount` rounded down to the lot, or zero if that is dust (under the
    // minimum order size or, at `price` or else the entry price, under the
    // minimum notional): what of `amount` can be sold. Without the symbol's
    // rules, `amount` as it is.
    types::Decimal SellableQuantity(
        Context& context, const types::Decimal& amount,
        std::optional<types::Decimal> price = std::nullopt) const;
    // What the venue holds of the symbol: its position, or on a venue with
    // balances only, the base asset's total.
    types::Result<types::Decimal> VenueHeld(Context& context) const;

    // --- Market orders ---

    // An order side between the long terms used inside and the venue's:
    // ToVenue for an order going out, FromVenue for a fill, an update or an
    // open order coming back. For a short both swap buy and sell (the
    // mapping is its own inverse); for a long both change nothing.
    types::Side ToVenue(types::Side side) const {
        return mSide.OrderSide(side);
    }
    types::Side FromVenue(types::Side side) const {
        return mSide.OrderSide(side);
    }
    // Whether `order_id` is an order placed on the side before the last
    // switch (OtherSideIds), whose late fills and updates are not this
    // side's.
    bool IsOtherSideId(const std::string& order_id) const {
        return !order_id.empty() &&
               std::ranges::contains(mOtherSideIds, order_id);
    }
    // Whether quote cash is counted in mBudget: only for a long.
    bool Budgeted() const { return !mSide.Short(); }
    // A verb for an entry or exit in the log: "buy"/"sell" for a long,
    // "sell short"/"buy to cover" for a short.
    const char* Verb(types::Side side) const;

    // Sends a market order (`side` in long terms) and tracks it as mOrder;
    // whether the venue took it (or, for one that got no answer, false while it
    // waits).
    bool Place(Context& context, types::Side side,
               const types::Decimal& quantity);
    // The working order is done: the position it leaves.
    Change Finish(Context& context);
    // Goes flat: forgets the stop (cancelling it if it may still rest) and
    // the entry's prices. What is left of mHeld stays counted: dust, or more
    // after another order sold part of the position.
    Change Exit(Context& context);
    // Adds a buy fill to the entry's average price.
    void NoteEntryFill(const types::Decimal& quantity,
                       const types::Decimal& price);
    // Whether `order_id` is one this position knows as something other than
    // the working market order (a stop, a finished order, a queued cancel),
    // so it must not be taken for an unanswered order's.
    bool IsOtherId(const std::string& order_id) const;
    // Whether a fill or update on `side` with these ids can be the working
    // order's while its own id is not known yet.
    bool MatchesPendingOrder(types::Side side, const std::string& order_id,
                             const std::string& client_id) const;

    // --- The protective stop ---

    // The stop is being placed or waited on for its fills.
    bool StopBusy() const {
        return mStop && (mStop->closing || mStop->submitting);
    }
    // Places the stop for `quantity` at mStopPrice (SyncStop's last step).
    void PlaceStop(Context& context, const types::Decimal& quantity);
    // Cancels the resting stop. True once it is cancelled, or the venue says
    // it has filled (it then waits as closing); false if the cancel failed
    // and it still rests.
    bool CancelActiveStop(Context& context);
    // Changes the side from flat: drops untradeable dust and remembers the
    // old side's order ids (mOtherSideIds).
    void SwitchSide(Context& context, const TradeSide& side);
    // Forgets mStop, keeping its id and fill count so that a late fill or
    // update of it is recognised (mLastStopId). With `queue_cancel`, a stop
    // that may still rest is queued for cancelling.
    void RememberStop(bool queue_cancel = false);
    // A closing stop has all its fills (or the venue's word for them): goes
    // flat if only dust is left, or else sends the sell that waited on it,
    // or places a new stop (`can_replace`, or one was asked for meanwhile).
    Change SettleClosingStop(Context& context, bool can_replace);
    // Tick's part for a closing stop whose fills are overdue: asks the venue
    // what it filled (or, if the venue no longer has it, what is still
    // held), takes that off mHeld and settles it.
    Change SettleOverdueStop(Context& context);
    // Marks `quantity` of stop `id` as counted without its fill, so that
    // the fill is skipped if it arrives after all.
    void NoteCountedStopFill(const std::string& id,
                             const types::Decimal& quantity);
    // A sell fill that is not the working order's: counts it on the stop it
    // belongs to, if any, and returns what that did to the position.
    Change OnOtherSellFill(Context& context, const types::Fill& fill,
                           const types::Decimal& quantity);
    // SyncStop, then `change`; or kExited, if that was kNone and the stop
    // filled inside the call and ended a position that was long before it.
    Change SyncStopThen(Context& context, Change change);
    // An update for the stop (or one forgotten): the rest of OnOrderUpdate.
    Change OnStopUpdate(Context& context, const types::OrderStatus& status);

    void QueueCancel(const std::string& id) {
        if (!id.empty() && !std::ranges::contains(mPendingCancels, id)) {
            mPendingCancels.push_back(id);
        }
    }
    // Tries the queued cancels again; those that still fail stay queued.
    void RetryPendingCancels(Context& context);

    // --- Startup and open orders ---

    // Reads the venue's open orders for the symbol and adopts the stop that
    // matches the position or cancels what does not belong. At `startup`
    // every open order is looked at; otherwise it runs only after a stop
    // placement got no answer, and only looks at closing-side orders (sells
    // for a long, buys for a short) it does not know.
    // False if the orders cannot be read or (not at startup) something is
    // still to be cancelled or waited on, so no stop should be placed yet.
    bool ReconcileOpenOrders(Context& context, bool startup);

    types::Symbol mSymbol;
    types::Symbol mNormSymbol;
    types::Decimal mQuantity;
    types::Decimal mLastBuyQuantity;
    std::string mBaseAsset;
    QuoteBudget mBudget;
    types::Decimal mAdopted;
    types::Decimal mHeld;
    bool mOpen = false;
    // The side; changed only by Enter from flat, or Restore.
    TradeSide mSide;
    // The last orders of the sides before (a few at most): a late fill or
    // update of one is logged and not counted on this side.
    std::vector<std::string> mOtherSideIds;
    std::optional<Order> mOrder;
    // The last finished order the venue gave an id, so that a late fill of
    // it is counted on it.
    std::optional<Order> mLastOrder;

    std::optional<Stop> mStop;
    // The stop price asked for (zero: none), and whether the stop resting at
    // the venue no longer matches it or the holding and is to be replaced.
    types::Decimal mStopPrice;
    bool mStopDirty = false;
    // A stop placement or replacement waited for the venue's own close to
    // finish: Tick or SyncStop puts it back if the close leaves holdings.
    bool mDeferredStop = false;
    // The last stop forgotten and how much of it was counted, for its late
    // fills and updates.
    std::string mLastStopId;
    types::Decimal mLastStopFilled;
    // A stop settled by the venue's word (SettleOverdueStop) and how much of
    // it was counted without a fill: that much of its late fills is skipped.
    std::string mBookedStopId;
    types::Decimal mCountedStopFill;
    // Orders whose cancel failed, to cancel again.
    std::vector<std::string> mPendingCancels;
    // A stop placement got no answer and may rest at the venue: the open
    // orders are read before another is placed.
    bool mUnansweredStop = false;
    bool mRetrySell = false;
    // Sell was called while the stop was closing: once it has settled, what
    // is left is sold.
    bool mSellAfterStop = false;

    types::Decimal mEntryCost;
    types::Decimal mEntryFilled;
    types::Decimal mEntryPrice;
    types::Decimal mLastPrice;
};

}  // namespace kestrel::strategy
