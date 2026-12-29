#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <vector>

#include "kestrel/strategy/strategy.hpp"
#include "kestrel/types/decimal.hpp"

// Bookkeeping for long-only spot strategies that trade several symbols
// against one quote asset (momentum_rotation, trend_ensemble).
namespace kestrel::strategy {

// What the strategy holds of each symbol and the orders it has out.
//
// Only what the strategy bought itself counts as held, as the account's
// other balances may belong to someone else, unless AdoptHoldings is told
// the account is the strategy's own. Prices are the last close of
// `timeframe`.
class SpotBook {
   public:
    // A symbol without a quote asset (a stock, "SPY") is quoted in
    // `default_quote`. `allocation` optionally caps the quote-asset budget
    // put in (cash left of `allocation`, reduced by net losses, plus holdings
    // and open buy orders; 0 uses the whole available quote balance). Throws
    // std::invalid_argument when `allocation` is negative, or when a symbol
    // has no quote asset and there is no default, is listed twice, shares its
    // base asset with another ("SPY" and "SPY/USD": their holdings would be
    // one balance), or the quote assets differ.
    SpotBook(const std::vector<types::Symbol>& symbols,
             types::Timeframe timeframe, const std::string& default_quote = {},
             const types::Decimal& allocation = {});

    const std::string& Quote() const { return mQuote; }
    const types::Decimal& Allocation() const { return mAllocation; }

    // For OnStart: with `adopt`, counts the universe's coins the account
    // holds (their free part) as held, so a restarted run sells or keeps
    // them (and the Runner's risk gate counts them, through Adopted);
    // without, warns that they are neither counted nor sold.
    void AdoptHoldings(Context& context, bool adopt);
    // For OnStart, when the run continues a saved paper account
    // (Context::ResumedAccount): counts what the account's fills left held of
    // the universe's symbols, and the quote cash they spent, gains and losses
    // included, so `allocation` goes on where it was.
    void ResumeAccount(Context& context,
                       const trading::PaperAccountState& account);
    // What AdoptHoldings took over, for Strategy::AdoptedPositions.
    // No two symbols share a base asset (the constructor refuses it), so a
    // balance is adopted once.
    const std::map<types::Symbol, types::Decimal>& Adopted() const {
        return mAdopted;
    }

    // An order found closed without its closing update.
    struct Closed {
        bool sell = false;
        bool filled = false;
        types::Symbol symbol;
    };
    // Asks the venue about each order still out (one whose closing update
    // never came would hold up every rebalance), counts what those found
    // closed filled, and drops them.
    std::vector<Closed> Reconcile(Context& context);
    bool OrdersOut() const { return !mOrders.empty() || !mPending.empty(); }
    std::size_t OrderCount() const { return mOrders.size() + mPending.size(); }
    bool SellOut() const;
    bool HasPending(const types::Symbol& symbol) const;

    // Bought and not yet sold.
    types::Decimal Held(const types::Symbol& symbol) const;
    std::map<types::Symbol, types::Decimal> Holdings() const;
    // What of `symbol` can be sold: held, to the lot size; zero for dust
    // under the minimum order.
    types::Decimal Sellable(Context& context,
                            const types::Symbol& symbol) const;
    std::optional<types::Decimal> LastClose(Context& context,
                                            const types::Symbol& symbol) const;
    // Holdings at their last close, plus this book's own open/unanswered buy
    // reserve and free quote cash (capped to `allocation` when positive, and
    // excluding quote cash locked by other slots); nullopt if balances cannot
    // be read or a holding or open buy order has no price.
    std::optional<types::Decimal> Equity(Context& context) const;
    std::optional<types::Decimal> FreeCash(Context& context) const;

    // Places a market order and logs it; its ID if the venue took it. It is
    // tracked (OrdersOut) until its fills total its quantity, its closing
    // update comes, or Reconcile finds it closed: even one the venue reports
    // filled at once, until its fills are counted.
    std::optional<std::string> Place(Context& context,
                                     const types::Symbol& symbol,
                                     types::Side side,
                                     const types::Decimal& quantity);

    // Counts a fill of one of the universe's symbols. A fee taken in the
    // coin (Binance.US takes a buy's fee in what was bought) leaves less
    // held than was filled.
    void OnFill(const types::Fill& fill);
    // An order of ours closed: what of it filled counted (once, whether its
    // fills come before or after), dropped, and returned, with whether it
    // filled completely. An order whose fills already totalled its quantity
    // was dropped then, and is not returned.
    struct Done {
        bool sell = false;
        bool filled = false;
        types::Symbol symbol;
    };
    std::optional<Done> OnOrderUpdate(const types::OrderStatus& status);

   private:
    const types::Timeframe mTimeframe;
    std::string mQuote;                          // the shared quote asset
    types::Decimal mAllocation;                  // quote budget cap; 0 = none
    mutable types::Decimal mNetQuoteSpent;       // net quote cash put in so far
    mutable std::map<types::Symbol, types::Decimal> mUnpricedAdopted;
    std::map<types::Symbol, std::string> mBase;  // each symbol's base asset
    std::map<types::Symbol, types::Decimal> mHeld;
    std::map<types::Symbol, types::Decimal> mAdopted;
    struct OrderInfo {
        bool sell = false;
        types::Symbol symbol;
        types::Decimal quantity;  // ordered
        types::Decimal filled;    // seen as fills
        std::optional<types::Decimal> placed_price;
        // What the venue says filled (an acknowledgement as kFilled, or an
        // update while it stays open): paid for, but not counted in mHeld
        // until its fills come. Under the runner, OpenBuyReserve adds the part
        // beyond `filled`, which the runner's reserve no longer holds.
        types::Decimal venue_filled;
    };
    std::optional<types::Decimal> AvailableQuote(Context& context) const;
    std::optional<types::Decimal> HeldValue(Context& context) const;
    std::optional<types::Decimal> OpenBuyReserve(Context& context) const;
    std::optional<types::Decimal> NetQuoteSpent(Context& context) const;
    std::optional<types::Decimal> BudgetedCash(
        Context& context, const types::Decimal& available,
        const types::Decimal& held, const types::Decimal& reserved) const;
    void LockUnpricedAdopted(const types::Symbol& symbol,
                             const types::Decimal& price);
    // Counts what a closed order's status says filled beyond the fills seen,
    // and notes it so those fills are not counted again when they come.
    void CountFilled(const std::string& order_id, const OrderInfo& info,
                     const types::Symbol& symbol,
                     const types::Decimal& filled_quantity,
                     const std::optional<types::Decimal>& fill_price);
    struct PendingOrder {
        bool sell = false;
        types::Symbol symbol;
        std::string client_order_id;
        types::Decimal quantity;
        types::Decimal filled;
        std::optional<types::Decimal> placed_price;
        trading::PendingPlacement placement;
    };
    std::map<std::string, OrderInfo> mOrders;  // active orders by ID
    std::vector<PendingOrder> mPending;        // unanswered orders
    // Of orders found closed by Reconcile or OnOrderUpdate, what was counted
    // from their status and not yet seen as fills: those fills are not counted
    // again, and their estimated quote flow holds its place until OnFill.
    struct CountedOrder {
        bool sell = false;
        types::Symbol symbol;
        types::Decimal remaining;
        std::optional<types::Decimal> price;
    };
    std::map<std::string, CountedOrder> mCounted;
};

// Gathers one period's bars across a universe that arrive one at a time.
// A period is complete once every symbol's bar for it is in, or once a bar
// of the next arrives (a symbol without one is then left out). A symbol that
// missed a period, halted or not listed yet, is not waited for again until
// it sends a bar, so it holds up only the first period it misses rather than
// every one after. Bars backfilled symbol by symbol after a disconnect can
// shrink the set the same way (the first symbol's bars complete each
// period alone); the others are waited for again from their next bar, so
// that costs a period, not a symbol.
class PeriodGate {
   public:
    explicit PeriodGate(std::size_t symbols) : mSymbols(symbols) {}
    // The bar of `symbol` opening at `open_time`: the periods this
    // completes, oldest first (the last one, late, and this one, if its bar
    // was the only one missing). Each period is returned once; a bar of a
    // period already returned or older is ignored.
    std::vector<types::Timestamp> Add(const types::Symbol& symbol,
                                      types::Timestamp open_time);

   private:
    // Whether mSeen holds every symbol waited for.
    bool Complete() const;

    const std::size_t mSymbols;
    std::optional<types::Timestamp> mPeriod;  // being collected
    std::set<types::Symbol> mSeen;            // with a bar for it so far
    bool mDone = false;                       // returned already
    // Those with a bar for the last complete period (and any since): the
    // ones waited for. Until a period has completed, all of them.
    std::set<types::Symbol> mActive;
};

}  // namespace kestrel::strategy
