#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <vector>

#include "kestrel/data/data_source.hpp"
#include "kestrel/trading/paper_account.hpp"
#include "kestrel/trading/pnl_tracker.hpp"
#include "kestrel/trading/trading_venue.hpp"

namespace kestrel::trading {

// How a resting limit order is decided to have filled.
enum class LimitFillModel {
    // Fills, at its limit price and in full, on the first quote whose touch on
    // the other side has reached the limit (ask <= a buy's limit, bid >= a
    // sell's). Ignores queue position and trades: optimistic.
    kCross,
    // Conservative, for quote-driven strategies such as market makers. An
    // order fills only on evidence that it would have been reached:
    //   - the opposite touch is strictly through the limit (ask < a buy's
    //     limit): filled, in full unless capped by
    //     cap_limit_fills_at_quote_size;
    //   - a trade prints through the limit (below a buy's, above a sell's):
    //     filled in full, since every order at a better price filled first;
    //   - trades print at the limit price: they first use up the orders queued
    //     ahead of ours, and only what is left fills us. When the quote says
    //     which side took liquidity (last_taker_side), only trades against our
    //     side count: a seller hitting the bid for a buy, a buyer lifting the
    //     ask for a sell. A trade the other way at our price was a taker on
    //     our side meeting an order across from us, as when the book has
    //     moved onto our quote, and fills neither us nor the queue ahead.
    // The queue ahead is the size shown at our price when we join it, and only
    // trades shrink it: a smaller displayed size may be cancels behind or in
    // front of us, so it is ignored. If that size is not known (the quote has
    // none, or our price is behind the best), trades at the limit price never
    // fill us until the price becomes the touch and shows a size. Trades are
    // read off the quote's last/last_size/last_taker_side/exchange_time
    // changing; with no last_size a trade is known only by its price. A touch
    // equal to the limit
    // does not fill (kCross would).
    kConservative,
};

// A change of the paper venue's fees at a set time, as a venue announces one.
struct PaperFeeChange {
    types::Timestamp from;  // fills at or after this pay the rates below
    types::Decimal maker_fee_rate;
    types::Decimal taker_fee_rate;
    // The symbols it applies to (normalized); empty: every symbol.
    std::vector<types::Symbol> symbols;
};

struct PaperOptions {
    // Starting balances by asset. Defaults to 10,000 USD.
    std::map<std::string, types::Decimal> initial_balances{
        {"USD", types::Decimal(10000, 0)}};
    // Fractions of notional (0.004 = 0.40%). Kraken's entry tier: 0.25% /
    // 0.40%.
    types::Decimal maker_fee_rate{25, 4};
    types::Decimal taker_fee_rate{40, 4};
    // Later fees, in any order. A fill pays the rates of the latest change
    // in force for its symbol when it fills, whenever its order was placed;
    // of two from the same time, the one that names the symbol. Before any,
    // the two rates above. Funds are set aside at the rates in force when an
    // order is placed, so one resting across a rise needs free cash for the
    // difference, or is cancelled at its fill.
    std::vector<PaperFeeChange> fee_changes;
    // Market orders fill at ask*(1+slippage) / bid*(1-slippage).
    types::Decimal slippage{5, 4};
    // Quote asset for symbols that have none (equities like AAPL).
    std::string default_quote_asset = "USD";
    // When true, a limit fill is capped at the size shown at the touch, so
    // large orders fill in several partial fills as quotes arrive.
    bool cap_limit_fills_at_quote_size = false;
    LimitFillModel limit_fill_model = LimitFillModel::kCross;
    // Latency, so paper runs and backtests pay for the round trips a live
    // venue costs. Zero, the default, is instant.
    //
    // From PlaceOrder / CancelOrder to the order or the cancel reaching the
    // book. A new order is acknowledged as kNew and cannot fill before it
    // arrives; a post-only or fill-or-kill order is checked then, against the
    // book it arrives at, and closed with a pushed update if it fails. An
    // order being cancelled is acknowledged as kCancelled at once but can
    // still fill until the cancel arrives, so fills may follow the
    // acknowledgement; GetOpenOrders no longer lists it, so it does not count
    // against a risk gate's max_open_orders. A backtest replays quotes at the
    // times they were received, after the market data's own delay, so set this
    // to the whole round trip (the one-way trip to the venue plus that delay),
    // not half.
    std::chrono::milliseconds order_latency{0};
    // From a fill or a change of an order's state to its push through
    // StreamExecutions. Queries (GetOrder, GetFills, GetOpenOrders,
    // GetBalances) answer with the venue's state at once.
    std::chrono::milliseconds report_latency{0};
    // How long after placement an order placed while matching is deferred
    // (SetDeferMatching: a backtest's bar close) is held before it can fill,
    // on top of order_latency; it then fills at the first open-market quote at
    // or after that time. On a market that closes (DataSource::Hours), the
    // delay counts open-market time, with order_latency added after it. Only
    // those orders: one placed later, such as a buy placed when a held sell
    // fills, is not held again. Immediate-or-cancel and fill-or-kill orders
    // are held too, and decided at that quote. Zero, the default, holds none.
    // A backtest sets it from BacktestOptions::fill_delay.
    std::chrono::milliseconds deferred_fill_delay{0};
    // How much history a long run keeps: the newest max_fills fills (for
    // GetFills) and max_closed_orders closed orders (for GetOrder); older
    // ones are forgotten, so GetFills from before them returns what is kept
    // and GetOrder of a forgotten order is kNotFound. Zero keeps everything,
    // as a backtest needs; `run` keeps 100,000 of each. Balances and
    // positions are unaffected.
    std::size_t max_fills = 0;
    std::size_t max_closed_orders = 0;
    // Short selling, for paper runs and backtests (no live venue here
    // supports it). A sell of more than the free base asset is a short sale:
    // the base balance goes below zero, and the sale's proceeds and more stay
    // locked in the quote asset as collateral, short_margin times what the
    // short sold for (1.5: Reg T's 150%, the proceeds and half as much
    // again). Placing the sale reserves the part its proceeds will not cover,
    // and at its fill the order is cancelled if that is no longer free. Only
    // one symbol may hold a base asset short at a time: while it is short on
    // one symbol, a sell on another symbol for that base that would open or
    // add to the short is refused (or cancelled at fill if the other short
    // opened while it rested); buys on either symbol are unaffected, and a buy
    // in the short's quote asset of no more than the short not yet covered by
    // other buys reserves nothing in the quote asset (it is paid from the
    // collateral, released in proportion to what it covers).
    //
    // Open shorts accrue borrow interest at short_borrow_rate per 365-day year
    // on |short_qty| * mark (across a closed-market gap, at the last mark
    // before the gap, as at a broker), deducted from the quote balance and
    // collateral as time advances and attributed to the covering Fill::fee pro
    // rata when covered in the short's quote asset. When an open short's
    // buy-to-cover mark times short_maintenance_margin rises past its
    // remaining collateral while the market is open, the venue buys to cover
    // the short at market ("margin call") and then cancels active orders on
    // the symbol (delivering the cover fill before the cancels), allowing the
    // quote balance to go negative if a gap exceeds total equity. Each short
    // is checked against its own collateral: free cash elsewhere does not hold
    // off the call, as it would at a broker, which counts the account's
    // equity.
    bool allow_short = false;
    types::Decimal short_margin{15, 1};
    types::Decimal short_maintenance_margin{1, 0};
    types::Decimal short_borrow_rate{0, 0};
};

// Simulated venue that works with any DataSource. Nothing fills while the
// data source's market is closed (DataSource::Hours): orders rest until it
// opens, as at a broker, a market order included. It decides fills from live
// quotes:
//   market  fills at ask*(1+slippage) (buy) or bid*(1-slippage) (sell), taker
//           fee
//   limit   marketable on arrival -> fills at the touch as taker; otherwise
//           rests and fills at its limit price (maker fee) when
//           PaperOptions::limit_fill_model says it would have been reached
//   stop    a stop-market: once the touch reaches the stop price it becomes a
//           market order
// Spot, unless PaperOptions::allow_short; no leverage. Buys reserve quote asset
// (including worst-case fees) and sells reserve base asset, so Balance.locked
// reflects open orders (and a short's collateral). Fees are charged in the
// quote asset. A short shows as a negative balance of the base asset and a
// negative position.
//
// The reserve is a placement-time estimate: a stop's is priced at its stop
// plus slippage, and a wide spread or a gap can fill it higher. When a
// buy-stop gaps above its reserved price so free cash cannot cover the full
// quantity, it fills as many whole lots as free cash covers (if at least
// min_order_size and min_notional) and cancels the unfillable remainder with
// "insufficient funds at fill time"; any other buy whose fill exceeds free
// cash (or a short sale whose collateral is not free) is cancelled whole, and
// strategies see the updates through StreamExecutions.
//
// Thread-safe. Quotes typically arrive on the data source's WebSocket thread
// while strategies call the TradingVenue API from other threads; one mutex
// guards all state, and no network I/O happens while it is held.
//
// StreamExecutions emits ExecutionUpdate{.live = true} synchronously when a
// listener subscribes, then pushes every fill (with the order's state after it)
// and every cancel or expiry as it happens: from the quote thread for a resting
// order, or from inside PlaceOrder / CancelOrder for one that fills or closes
// there. Updates are delivered after the state mutex is released, in the
// order they happened. With latency (PaperOptions::order_latency and
// report_latency), what is due happens on the next call into the venue or
// the next quote at or after the time it is due.
class PaperTradingVenue : public TradingVenue {
   public:
    PaperTradingVenue(std::shared_ptr<data::DataSource> data_source,
                      PaperOptions options,
                      std::function<types::Timestamp()> clock = types::Now);
    ~PaperTradingVenue() override;

    // Subscribes to the data source's quotes for `symbols`. For standalone
    // use: the Runner feeds OnQuote from its own quote stream, and
    // RunBacktest pushes quotes in directly.
    types::Result<void> Start(const std::vector<std::string>& symbols);
    void Stop();

    // Feed a quote. Thread-safe; this is also the stream callback.
    void OnQuote(const types::Quote& quote);

    // The prices at which `symbol`'s resting orders or open short would trade:
    // each active limit order's limit, each untriggered stop's stop price (once
    // the order has entered the book), and while the market is open an open
    // short's margin-call trigger price, in no order. For a backtest walking a
    // bar's path: a quote at each of them on the way fills an order or calls a
    // short inside the bar at its own price. Thread-safe.
    std::vector<types::Decimal> RestingPrices(
        const types::Symbol& symbol) const;

    // While set, an order placed is not matched against the quote it was
    // placed on: it enters the book at the next quote, checked and matched
    // there as on placement (with order_latency, at the first quote after it
    // arrives). A market order, a stop it is already past and a marketable
    // limit fill at that quote, as a taker, and a post-only order that would
    // take there is rejected. A backtest sets it while a strategy handles a
    // bar's close, so that what the close called for trades at the next
    // price replayed (the next bar's open), not at the close it was decided
    // on. A buy is still reserved at the placing quote's price, so one that
    // costs more than the account has free at its fill (a gap up) is
    // cancelled then. Fill-or-kill and immediate-or-cancel orders are not
    // deferred: they are decided at once, against the quote placed on,
    // unless held by PaperOptions::deferred_fill_delay.
    // Thread-safe.
    void SetDeferMatching(bool defer);
    // How long (of open market) `symbol`'s last quote is a price to fill at;
    // without it, always. Past it, an order placed (or arriving, with
    // order_latency) of any time in force waits for the next quote that has
    // its side, and that quote replaces all of the last one: it may carry one
    // side only, and the rest is from before the feed stopped. Between the
    // two sides, a market order that must reserve money (a buy that covers no
    // short, a short sale) is refused: it has no price yet. Runner::Run
    // sets it to the risk gate's max_quote_age (a backtest's quotes come as
    // its bars do). Thread-safe.
    void SetMaxQuoteAge(const types::Symbol& symbol,
                        std::chrono::milliseconds max_age);

    // Scopes generated order IDs to `runs.run_id` (`PAPER-<run_id>-O000001`) so
    // recorded paper runs do not overwrite each other's `run_orders` rows.
    void SetRunId(std::int64_t run_id);
    void SetSymbolRunId(const types::Symbol& symbol, std::int64_t run_id);
    // Keeps the account in `store` from now on, starting from `resumed` (in
    // place of PaperOptions::initial_balances) when it is not null. Every
    // fill is saved before any listener or caller hears of it, so whatever
    // a killed process was seen to do is in the store. Borrow fees between
    // fills are saved once a minute; those since are worked out again from
    // the last accrual, the time nothing ran included. A Save that fails is
    // tried again every few seconds while trading goes on (raising a
    // notice), and once another process has the account, nothing fills and
    // every order is refused. Nothing is saved before ClaimAccount or the
    // first fill. Call it once, before anything trades.
    types::Result<void> UseAccount(std::shared_ptr<PaperAccountStore> store,
                                   const PaperAccountState* resumed);
    // Saves the account now, which makes it this process's, and fails if that
    // fails; nothing is saved after that. For when the run is ready to trade:
    // one that fails to start before it leaves the account as it was. Nothing
    // without an account.
    types::Result<void> ClaimAccount();
    // Checks that the account is still this process's, for a run that may not
    // trade, and so save, for days. Call it now and then; nothing before
    // ClaimAccount.
    void KeepAccount();

    // The account as it stands, as UseAccount saves it.
    PaperAccountState Account() const;
    // The newest quote of `symbol`, nullopt until one has a price to buy at
    // and one to sell at (so that a market order either way can fill).
    std::optional<types::Quote> LastQuote(const types::Symbol& symbol) const;

    bool AllowsShort() const { return mOptions.allow_short; }
    const std::string& DefaultQuoteAsset() const {
        return mOptions.default_quote_asset;
    }

    using TradingVenue::GetOrder;
    std::string_view Name() const override { return "paper"; }
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override;
    // Both legs are booked together; the limit is post-only, and the larger
    // of the two reserves is held once for both.
    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override;
    types::Result<CancelOutcome> CancelOrder(
        const std::string& order_id) override;
    types::Result<std::vector<std::string>> CancelAll() override;
    types::Result<std::vector<types::OrderStatus>> GetOpenOrders() override;
    types::Result<types::OrderStatus> GetOrder(
        const std::string& order_id) override;
    types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) override;
    types::Result<std::vector<types::Position>> GetPositions() override;
    types::Result<std::vector<types::Balance>> GetBalances() override;
    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        ExecutionCallback callback) override;

   private:
    struct Order;
    struct Listener {
        ExecutionCallback callback;
        bool active = true;
        std::size_t active_calls = 0;
        std::vector<std::thread::id> active_threads;
    };
    // The StreamExecutions callbacks, shared with their subscriptions so one
    // can outlive the venue.
    struct Listeners {
        // Guards entries, next and active_*; never held in callbacks.
        std::mutex mutex;
        std::condition_variable done_cv;
        std::map<std::uint64_t, std::shared_ptr<Listener>> entries;
        std::uint64_t next = 1;
        std::atomic<std::size_t> count{0};
    };
    class ExecutionSubscription;
    // Runs Deliver() when it goes out of scope. Declare it before the
    // lock_guard, so it runs once the lock is released.
    // The account is saved first: neither a listener nor the caller hears of
    // a fill that a crash would undo.
    struct DeliverOnExit {
        PaperTradingVenue& venue;
        ~DeliverOnExit() {
            venue.SaveAccount();
            venue.Deliver();
        }
    };
    class Prologue;
    struct Candidate;
    // An order request rounded to its symbol's rules, with the symbol's
    // assets.
    struct Prepared {
        types::OrderRequest request;
        types::SymbolInfo info;
        std::string base_asset;
        std::string quote_asset;
    };
    // A trade seen in a quote stream.
    struct Trade {
        types::Decimal price;
        std::optional<types::Decimal> size;
        std::optional<types::Side> taker_side;
    };

    // Hands the updates queued by Notice() to the listeners. Must be called
    // without mMutex.
    void Deliver();

    // Saves the account if it changed since the last save, waiting for a save
    // under way on another thread. With `now_or_never`, also what would
    // otherwise wait (borrow fees, a retry). Must be called without mMutex.
    void SaveAccount(bool now_or_never = false, bool claiming = false);

    // Checks and rounds an order; without mMutex (it may fetch symbol info).
    types::Result<Prepared> Prepare(const types::OrderRequest& raw) const;

    // All of these require mMutex to be held.
    // The order `prepared` describes, not yet booked, with its reserve per
    // unit priced from `quote` (a market buy needs one).
    types::Result<Order> Build(const Prepared& prepared,
                               const types::Quote* quote,
                               types::Timestamp now) const;
    // Whether `order` is post-only and would take at `quote`.
    bool WouldTake(const Order& order, const types::Quote* quote) const;
    // The book `order`'s reserve is held in: mCovering for a buy covering a
    // short, otherwise mLocked.
    std::map<std::string, types::Decimal>& Locks(const Order& order);
    // What is free for `order`'s reserve.
    types::Decimal Free(const Order& order) const;
    types::Result<void> CheckFunds(const Order& order,
                                   const types::Decimal& needed);
    std::int64_t RunIdForLocked(const types::Symbol& symbol) const;
    std::string NextOrderId(const types::Symbol& symbol = {});
    std::string NextOcoId(const types::Symbol& symbol = {});
    // Reserves for and books an order with its ID, sending it on its way with
    // order_latency; without, the caller enters it.
    Order& Book(Order order);
    // Closes the one-cancels-other partner of `order`, if it is still active.
    void CloseLinked(Order& order, types::OrderState state);
    // Queues `order`'s state, and `fill` if there is one, for the listeners.
    void Notice(const Order& order, const std::optional<types::Fill>& fill);
    // Carries out the orders and cancels whose order_latency is up.
    void ProcessPending();
    // A delayed order reaching the book: the post-only and fill-or-kill
    // checks, then Enter().
    // The order enters the market at `due`, when it was to arrive.
    void Arrive(Order& order, types::Timestamp due);
    // Cancels now, or sends the cancel on its way (order_latency).
    void Cancel(Order& order);
    // Matches an order that has reached the book against it (`book`, or a
    // fresh view of `mQuotes` when null), joins the queue, and closes an
    // immediate-or-cancel remainder.
    void Enter(Order& order, types::Quote* book = nullptr);
    std::optional<Candidate> Evaluate(const Order& order,
                                      const types::Quote& quote,
                                      bool placing) const;
    bool Execute(Order& order, const Candidate& candidate,
                 types::Liquidity liquidity);
    void Close(Order& order, types::OrderState state, std::string reason);
    // For a resting limit order under LimitFillModel::kConservative: what, if
    // anything, `trade` (new in `quote`) and `quote` fill, and the queue
    // position afterwards.
    std::optional<Candidate> EvaluateQueued(Order& order,
                                            const types::Quote& quote,
                                            std::optional<Trade>& trade) const;
    // Learns the size queued ahead of `order` from the book in `quote`.
    void UpdateQueue(Order& order, const types::Quote& quote) const;
    struct ShortPosition {
        types::Symbol symbol;
        types::SymbolInfo info;
        std::string quote_asset;
        types::Decimal collateral;
        types::Decimal unsettled_borrow;
        types::Decimal borrow_carry;
        types::Timestamp last_accrual{};
        types::Decimal last_mark;
    };

    void TryMatch(Order& order, types::Quote& quote, bool placing,
                  std::optional<Trade>& trade);
    PaperAccountState AccountLocked() const;
    // Keeps `fill` in the history, and for the next SaveAccount.
    void KeepFill(types::Fill fill);
    void ExpireDayOrders();
    void AccrueShorts(types::Timestamp now);
    void UpdateShortMark(const types::Symbol& symbol,
                         const types::Quote& quote);
    void CheckMarginCall(const types::Symbol& symbol,
                         const types::Quote& quote);
    std::optional<types::Decimal> MarginCallTrigger(
        const std::string& base, const ShortPosition& pos,
        types::Timestamp now) const;
    struct FeeRates {
        types::Decimal maker;
        types::Decimal taker;
    };
    FeeRates FeesAt(const types::Symbol& symbol, types::Timestamp now) const;
    // Whether the last quote is too old to fill at (SetMaxQuoteAge). Requires
    // mMutex.
    bool QuoteStale(const types::Symbol& symbol, types::Timestamp now) const;
    // Requires mMutex: whether an order on `side` waits for the next quote
    // with a max quote age set: the last one is stale, or its side is still
    // to come (after a gap the bid and the ask can come apart).
    bool AwaitsQuote(const types::Symbol& symbol, types::Side side,
                     const types::Quote* quote, types::Timestamp now) const;
    types::Decimal Reserve(const Order& order,
                           const types::Decimal& remaining) const;
    void Adjust(std::map<std::string, types::Decimal>& book,
                const std::string& asset, const types::Decimal& delta);

    std::shared_ptr<data::DataSource> mDataSource;
    // The data source's market hours: nothing fills while it is closed.
    std::shared_ptr<const types::MarketHours> mHours;
    const PaperOptions mOptions;
    const std::function<types::Timestamp()> mClock;

    mutable std::mutex mMutex;
    std::mutex mDeliveryMutex;    // serializes cross-thread Deliver()
    bool mDeferMatching = false;  // under mMutex
    // By normalized symbol, under mMutex: SetMaxQuoteAge's limits, and when
    // the last quote of each symbol that has one came.
    std::map<types::Symbol, std::chrono::milliseconds> mMaxQuoteAge;
    std::map<types::Symbol, types::Timestamp> mQuoteTime;
    std::atomic<std::size_t> mUndeliveredNotices{0};
    std::map<std::string, Order>
        mOrders;  // by order id; ids sort in creation order
    // The orders in mOrders that may still be active, in creation order
    // (map nodes are stable). Closed orders are dropped by ExpireDayOrders(),
    // so scans do not grow with the number of orders ever placed.
    std::vector<Order*> mActive;
    std::deque<types::Fill> mFills;  // the newest options.max_fills
    // Closed orders still in mOrders, oldest closed first, for
    // options.max_closed_orders.
    std::deque<std::string> mClosed;
    std::map<std::string, types::Decimal> mTotal;
    std::map<std::string, types::Decimal> mLocked;
    // allow_short, by base asset: the short reserved by open covering buys,
    // and the open short's collateral and borrow state.
    std::map<std::string, types::Decimal> mCovering;
    std::map<std::string, ShortPosition> mShorts;
    PnlTracker mPnl;  // positions and realized P&L, from the fills
    std::map<types::Symbol, types::Quote> mQuotes;
    std::int64_t mRunId = 0;
    std::map<types::Symbol, std::int64_t> mSymbolRunIds;
    std::uint64_t mNextOrder = 1;
    std::uint64_t mNextOco = 1;
    std::uint64_t mNextFill = 1;
    // Queued for Deliver(), with the time each is due (report_latency).
    std::deque<std::pair<types::Timestamp, ExecutionUpdate>> mNotices;
    // Orders and cancels in flight (order_latency), in the order sent.
    struct InFlight {
        types::Timestamp due;
        std::string order_id;
        bool cancel = false;
    };
    std::deque<InFlight> mInFlight;
    // Adds `action` to mInFlight, kept in order of `due` (ties in the order
    // sent), as a held order (deferred_fill_delay) is due later than one sent
    // after it.
    void Schedule(InFlight action);
    const std::shared_ptr<Listeners> mListeners = std::make_shared<Listeners>();

    // UseAccount. mAccount is set before trading starts and never changes.
    std::shared_ptr<PaperAccountStore> mAccount;
    std::mutex mSaveMutex;  // one Save at a time; taken before mMutex
    // Counts the changes to save: raised under mMutex, read without.
    std::atomic<std::uint64_t> mAccountVersion{0};
    std::atomic<std::uint64_t> mSavedVersion{0};
    std::atomic<bool> mBorrowUnsaved{false};
    std::atomic<bool> mAccountLost{false};
    bool mKeepFailing = false;  // under mSaveMutex, as mSaveError
    std::string mSaveError;     // the last failed Save's
    // The rest under mMutex.
    std::deque<types::Fill> mRecentFills;
    std::vector<PaperAccountStore::NewFill> mUnsavedFills;
    types::Timestamp mLastSave{};
    std::optional<types::Timestamp> mSaveRetry;  // after a failed Save

    std::unique_ptr<data::Subscription> mSubscription;  // last: destroyed first
};

}  // namespace kestrel::trading
