#pragma once

#include <atomic>
#include <chrono>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <span>
#include <string>
#include <vector>

#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/trading/pnl_tracker.hpp"
#include "kestrel/trading/trading_venue.hpp"
#include "kestrel/types/decimal.hpp"
#include "kestrel/types/market.hpp"
#include "kestrel/types/market_hours.hpp"
#include "kestrel/types/symbol.hpp"
#include "kestrel/types/time.hpp"

namespace kestrel::trading {

// Every limit is optional; an unset one is not checked. Amounts are in the
// quote asset and assume all traded symbols share one quote asset.
struct RiskLimits {
    // Price * quantity of a single order.
    std::optional<types::Decimal> max_order_notional;
    // Per symbol: what is held, plus open buy orders, plus the new order.
    std::optional<types::Decimal> max_position_notional;
    // All symbols together: each symbol's position as max_position_notional
    // counts it (on its larger side, with shorts), valued at its reference
    // price, the new order's symbol at the order's price. Fails closed if a
    // symbol held or with an order open has no reference price.
    std::optional<types::Decimal> max_total_notional;
    // A symbol's position, as max_position_notional counts it, as a share of
    // the account's equity (above 0, at most 1). Equity is every balance on
    // the venue: the quote asset at 1, another asset at the reference price
    // of its symbol; an asset with no price (a coin not traded here) is left
    // out, with a warning the first time. Fails closed if the balances
    // cannot be read or equity is not above zero.
    std::optional<types::Decimal> max_symbol_share;
    std::optional<std::size_t> max_open_orders;
    // Orders that reach the venue in any sliding 60 seconds.
    std::optional<std::size_t> max_orders_per_minute;
    // Realized loss (net of fees) since the start of the UTC day or since
    // ResetDailyBaseline, summed over all symbols. Once reached, only orders
    // that reduce a position are allowed until the next UTC day. The loss is
    // worked out by the gate from the venue's fills (see PnlTracker), not read
    // from Position::realized_pnl.
    std::optional<types::Decimal> max_daily_loss;
    // Orders that reach the venue in one UTC day. Once reached, only orders
    // that reduce a position are allowed until the next day, so a strategy
    // that flips in and out of a whipsawing market cannot churn fees away.
    std::optional<std::size_t> max_orders_per_day;
    // Consecutive losing sells (a sell fill whose realized P&L, net of its
    // fee, is negative; a winning sell resets the count, as does a new UTC
    // day or ResetDailyBaseline). Once reached, only orders that reduce a
    // position are allowed until the count resets. A sell that fills in
    // several pieces counts each losing piece.
    std::optional<std::size_t> max_consecutive_losses;
    // Largest fall of the strategy's equity from its peak, in the quote
    // asset. Equity is realized P&L (net of fees) since ResetDailyBaseline
    // plus the unrealized P&L of what is held, valued at the last reference
    // price. It is measured when an order is attempted and at each reference
    // price (at most once per watch_interval), so the peak follows the market
    // between orders. Once reached, only orders that reduce a position are
    // allowed.
    // Does not reset at midnight.
    std::optional<types::Decimal> max_drawdown;
    // The same fall, measured the same way, at which the gate closes every
    // position itself: it halts (as Halt does, cancelling every open order)
    // and sells what is held, or buys back a short, at market. Trading stays
    // halted, exits aside, until a new run: Resume halts again while the fall
    // stands, and what is still held is closed again each minute while the
    // market is open. If reached while the market is closed, the halt and
    // CancelAll happen at once and the close is sent when the market opens,
    // even if the fall has eased by then: the orders that protected the
    // positions are gone. Set it alone or above max_drawdown, which then
    // blocks entries first.
    std::optional<types::Decimal> max_drawdown_close;
    // One position's unrealized loss: its quantity times the fall of the
    // reference price from its average cost (net of the fees it paid), for
    // the cost basis the loss count keeps. Measured at each reference price
    // (at most once per watch_interval) and at each order. Once reached, the
    // gate cancels the symbol's open orders, closes the position at market, and
    // refuses new positions in the symbol until the next UTC day. A price
    // noted while the market is closed only pauses the symbol: the cancel and
    // the close need the loss to stand at a price from the session that is
    // open, as a thin after-hours quote (or the last session's close) can be
    // far from where the market opens. A backstop for a strategy's own stop
    // (a gap past it, a stop the venue lost).
    std::optional<types::Decimal> max_loss_per_position;
    // Empty means any symbol.
    std::set<types::Symbol> allowed_symbols;
    // Reject orders priced from a reference price older than this. Unset
    // means a reference price never goes stale.
    std::optional<std::chrono::milliseconds> max_price_age;
    // Refuse new positions in a symbol whose quotes have stopped for this
    // long while its market is open (the Runner tells the gate, checking
    // every 10 seconds; SetQuotesStale). Exits still pass, and entries resume
    // when quotes come back. Only for a strategy that takes quotes; a bar
    // strategy is not checked.
    std::optional<std::chrono::milliseconds> max_quote_age;
    // Not a limit: the venue sells short (PaperOptions::allow_short; set by
    // the factory and the backtest, not the [risk] table). A sale of more
    // than is held opens a short, which max_position_notional counts as it
    // counts a long; a buy of no more than is short reduces a position; a
    // losing cover counts as a losing sell; and the loss count tracks shorts
    // (PnlTracker's shorts).
    bool shorts = false;
    // Not a limit: the quote asset of a symbol that names none (an equity),
    // for valuing balances under max_symbol_share
    // (PaperOptions::default_quote_asset).
    std::string default_quote_asset = "USD";
    // Not a limit: how often a reference price may measure the losses
    // (NoteReferencePrice). Each measurement reads the venue's fills, so the
    // factory sets it longer for a live venue, whose requests are counted.
    std::chrono::milliseconds watch_interval{1000};
};

struct SlotRiskConfig {
    std::string label;
    std::vector<types::Symbol> symbols;
    // Raw [risk.<label>] overrides (only keys explicitly set in
    // [risk.<label>]).
    RiskLimits overrides;
};

// A TradingVenue that checks every order against RiskLimits before passing it
// to the real venue. Strategies that only hold the gate cannot bypass it.
// Rejected orders fail with kRejected and a message starting "risk:" and never
// reach the venue. Cancels and all queries pass straight through.
//
// The gate fails closed: if a check needs data (positions, open orders, a
// price) that cannot be had, the order is rejected.
//
// Prices: a limit order is valued at its limit price and a stop at its stop
// price; a market order has no price of its own, so it is valued at the
// reference price last given to NoteReferencePrice (the Runner supplies
// these from bars and quotes, streaming the quotes itself for a strategy
// that takes only bars). Without a usable reference price a market
// order is rejected whenever a notional limit is set.
//
// An order that reduces a position (a sell of no more than is held) is the
// only kind allowed while trading is halted or a loss, drawdown, order-count
// or stale-quote limit is hit. What is held is the venue's position, or what
// the gate has seen fill (net of a fee paid in the coin) since its loss count
// started, plus what was adopted (AdoptPositions), if that is more: a venue
// that reports no positions (Binance.US spot) still has its exits let
// through, and max_position_notional counts what was bought since then.
//
// Closing: max_drawdown_close and max_loss_per_position close positions by
// themselves, with market orders the gate places on the venue directly (not
// checked, not counted towards the order limits), rounded down to the lot
// size when SetSymbolInfo gives it one. The strategy sees their fills like
// any other, and an order of its own the gate cancelled as closed. While a
// gate-placed close order is active on a symbol, competing orders that would
// reduce that position (market, limit, stop and OCO orders alike) are refused
// and ClosingPosition(symbol) reports true so strategies can defer their own
// exits and stops; the state clears by itself once the close order finishes,
// nothing closeable remains on the venue, or the one-minute close interval
// passes (on its own account the gate asks the venue at most once a second, so
// an order can be refused that long after the close has ended; a strategy's
// ClosingPosition is put to the venue). A by-hand sale of the whole position
// placed outside Kestrel and filled in parts does not go through the gate: on
// spot a competing strategy sell is refused for lack of balance, while on a
// margin account (such as Schwab) it could open a short. A symbol is closed
// at most once a minute, so a close the venue refuses is tried again then.
// Nothing is closed while the market is closed (MarketHours): outside the
// regular session, even when the strategy trades the extended hours, as a
// live market order waits for the regular session anyway (Schwab queues it;
// the paper venue would fill it, so there the gate does the waiting).
// max_drawdown_close still halts and calls CancelAll at once, and its close
// is sent when the market opens, whatever the price then. max_loss_per_position
// still pauses the symbol at once, but cancels and closes only if the loss
// stands at a price noted in the session that is open. Halts, closes at
// market, shut-market pauses and once-a-day loss-limit entry refusals are
// reported through util::Notice so configured alerts post them.
//
// Thread-safe. Orders are checked and placed one at a time, so two concurrent
// orders cannot together exceed a limit; that means the venue call is made
// while holding the gate's order lock.
class RiskGatedVenue : public TradingVenue {
   public:
    // `hours` tells when the market is open for closes (null = always open;
    // the Runner passes its data source's). Only its regular session counts.
    RiskGatedVenue(std::shared_ptr<TradingVenue> venue, RiskLimits limits,
                   std::function<types::Timestamp()> clock = types::Now,
                   std::shared_ptr<const types::MarketHours> hours =
                       types::MarketHours::AlwaysOpen());
    RiskGatedVenue(std::shared_ptr<TradingVenue> venue, RiskLimits limits,
                   std::vector<SlotRiskConfig> slots,
                   std::function<types::Timestamp()> clock = types::Now,
                   const std::shared_ptr<const types::MarketHours>& hours =
                       types::MarketHours::AlwaysOpen());

    // Latest price for valuing market orders, stamped with the clock. With
    // max_drawdown, max_drawdown_close or max_loss_per_position, also
    // measures the drawdown and each position's loss (at most once every
    // RiskLimits::watch_interval, a second by default, and not while an
    // order is being placed), closing positions as those
    // limits say. That reads the venue's fills (and, to close, its orders,
    // positions and balances) on the caller's thread, holding the order
    // lock, so a slow venue delays the caller and any order meanwhile.
    void NoteReferencePrice(const types::Symbol& symbol,
                            const types::Decimal& price);

    // Sends the max_drawdown_close close that waited for the market to open,
    // once it has. The Runner calls this as time passes (at each session
    // event and at least once a minute), so the close does not wait for the
    // next price or order. Cheap when nothing waits.
    void SendPendingClose();

    // Whether `symbol`'s quotes have stopped (max_quote_age); the Runner
    // calls this when they stop and when they come back.
    void SetQuotesStale(const types::Symbol& symbol, bool stale);

    // How a close rounds its quantity to the venue's lot size. Without one,
    // or when it fails, the quantity held is sent as it is.
    void SetSymbolInfo(
        std::function<types::Result<types::SymbolInfo>(const types::Symbol&)>
            info);

    // Optional fallback price lookup for valuing third-asset fees (e.g.
    // "BNB/USDT") when the pair is not already in NoteReferencePrice(). Note:
    // invoked from CatchUpFills -> PnlTracker::Apply while mMutex is held, so
    // an HTTP-backed lookup (Runner's FeePriceCache) should cache its answers.
    void SetFeePriceLookup(
        std::function<std::optional<types::Decimal>(const types::Symbol&)>
            lookup,
        std::shared_ptr<PnlTracker::UnpricedFeeNotices> notices = nullptr);
    // Called whenever the gate itself places a market-close order on `mVenue`
    // (max_drawdown_close or max_loss_per_position), so RunRecorder records
    // closes that bypass OrderTracker.
    using CloseOrderCallback = std::function<void(const types::RecordedOrder&)>;
    void SetCloseCallback(CloseOrderCallback callback);

    // Starts the loss count: takes the venue's current positions as the cost
    // basis and counts fills from now on. The gate does this by itself at the
    // first order if it has not been done, but a loss realized before then
    // would be missed, so call it when trading starts. Needed only with
    // max_daily_loss. A fill is counted if its time is at or after this call,
    // so the venue's and the gate's clocks should roughly agree.
    types::Result<void> ResetDailyBaseline();
    // Starts the loss count from `positions` (the runner passes what the
    // venue reports, so on spot only what fills during the run, and what
    // AdoptPositions adds, is counted), counting fills at or after `since`
    // and skipping any fill ID already in `seen_fill_ids`.
    // With `lead`, a fill stamped up to `lead` before `since` counts too, if
    // its order is one this run placed (OwnedOrders::PlacedOrder): a venue
    // whose clock is behind ours stamps a fill of an order placed just after
    // `since` before it. A fill there of any other order (an earlier run's, a
    // manual one, one the strategy adopted with TrackOrder) is not counted,
    // even on a venue that does not share its fills (HasSharedAccountFills),
    // where every fill is taken as the run's. Until `lead` has passed after
    // `since`, such a fill is read again at each catch-up if its order is not
    // known at all, as it may be the run's and not known yet (an unanswered
    // placement claimed later); then it is dropped, logged once, as is one
    // whose ownership still cannot be checked then. Only for a start before
    // which no order this run placed can have filled (the runner's, which
    // places none before `since`), as such a fill would be in `positions`
    // already.
    // As with ResetDailyBaseline(), peak equity restarts at zero (the starting
    // holdings' cost basis), so a starting holding already below its average
    // cost counts that unrealized loss towards max_drawdown,
    // max_drawdown_close and max_loss_per_position instead of forgiving losses
    // across a restart.
    void ResetDailyBaseline(const std::vector<types::Position>& positions,
                            types::Timestamp since,
                            std::span<const std::string> seen_fill_ids = {},
                            std::chrono::milliseconds lead = {});

    // What the limits have counted, as JSON, for a run that continues a saved
    // paper account ([paper] account): the day's losses, the losing streaks,
    // the day's orders, the peak equity and total the drawdown is measured
    // from, the symbols stopped for the day and a halt.
    std::string SaveCounters() const;
    // Goes on from SaveCounters' `saved`, after ResetDailyBaseline: counts
    // those of `recent_fills` (the account's, oldest first) it had not, then
    // takes `positions`, the account's, as what is held. A halt stands: with
    // the drawdown it was for, it is the account's, not the run's. kParse,
    // changing nothing, if `saved` cannot be read.
    types::Result<void> ResumeCounters(
        std::string_view saved, const std::vector<types::Position>& positions,
        std::span<const types::Fill> recent_fills);

    // Adds `positions` (longs, each at its average price as its cost) to what
    // the loss count holds: holdings a strategy took over at its start
    // (Strategy::AdoptedPositions) rather than bought. They are not fills:
    // the day's realized loss, the consecutive losses and the order counts
    // are unchanged, and peak equity is not reset (it stays where the
    // baseline put it, so an adopted holding below its cost counts that
    // unrealized loss towards the drawdown limits). From then
    // on they count as what filled does: towards max_position_notional,
    // max_total_notional and the drawdown limits; max_loss_per_position and
    // max_drawdown_close close them; their sale realizes against that cost
    // (towards max_daily_loss); and a halted gate lets them be sold. The
    // runner passes what the strategy adopted, once OnStart has run (or at
    // its first order there), beyond what the venue's positions cover, at its
    // cost from the fill history (or the startup price). A symbol held short
    // is left out, with a warning. Starts the loss count first if it has not
    // started.
    types::Result<void> AdoptPositions(
        const std::vector<types::Position>& positions);

    // Kill switch: stops all orders except position-reducing ones and cancels
    // everything open. The first cancel is issued at once, without the order
    // lock. Halt then waits for any order already in flight to land and
    // cancels again, so that order does not survive the halt. The result is
    // the IDs from both cancels (an order can appear in only one). The halt
    // holds even if a cancel fails; if the second cancel fails its error is
    // returned.
    types::Result<std::vector<std::string>> Halt(const std::string& reason);
    void Resume() {
        mDrawdownNoticed = false;
        mHalted = false;
    }
    bool IsHalted() const { return mHalted; }

    // Halts one symbol for the rest of the run: blocks orders on `symbol` that
    // do not reduce its position, emits util::Notice once per symbol, and
    // leaves other symbols unaffected. Used automatically when a venue returns
    // a mismatched order acknowledgement.
    void HaltSymbol(const types::Symbol& symbol, const std::string& reason);
    bool IsSymbolHalted(const types::Symbol& symbol) const;

    // Temporary per-symbol entry hold while an unanswered PlaceOrder or
    // PlaceOco is reconciled. Blocks new entries on `symbol` while allowing
    // exits, protective stops, closing OCOs, short covers, spot-balance closes,
    // and cancels.
    bool IsEntryHeld(const types::Symbol& symbol) const;
    void ReleaseEntryHold(const types::Symbol& symbol,
                          std::uint64_t placement_id = 0);
    bool AllowsShort() const { return mLimits.shorts; }
    // The gate's own limit, for a gate the Runner did not build.
    std::optional<std::chrono::milliseconds> MaxQuoteAge() const {
        return mLimits.max_quote_age;
    }
    std::optional<std::chrono::milliseconds> MaxQuoteAgeFor(
        const types::Symbol& symbol) const;
    bool HasMaxQuoteAge() const { return mHasMaxQuoteAge; }

    // Shared owned-order registry so Runner and RiskGatedVenue share one set
    // of placed/adopted order IDs and GetOrder ownership lookups.
    std::shared_ptr<OwnedOrders> Orders() const { return mOrders; }

    std::string_view Name() const override { return mVenue->Name(); }
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override;
    // Checked as its limit order, counting as two orders towards the order
    // limits.
    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override;
    types::Result<CancelOutcome> CancelOrder(
        const std::string& order_id) override {
        return mVenue->CancelOrder(order_id);
    }
    types::Result<std::vector<std::string>> CancelAll() override {
        return mVenue->CancelAll();
    }
    types::Result<std::vector<types::OrderStatus>> GetOpenOrders() override {
        return mVenue->GetOpenOrders();
    }
    types::Result<types::OrderStatus> GetOrder(
        const std::string& order_id) override {
        return mVenue->GetOrder(order_id);
    }
    types::Result<types::OrderStatus> GetOrder(
        std::string_view symbol, std::string_view order_id) override {
        return mVenue->GetOrder(symbol, order_id);
    }
    types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) override {
        return mVenue->GetFills(since);
    }
    types::Result<std::vector<types::Fill>> GetFillsUntilStopped(
        types::Timestamp since, const std::stop_token& stop) override {
        return mVenue->GetFillsUntilStopped(since, stop);
    }
    types::Result<std::vector<types::Fill>> GetFillsForSymbols(
        std::span<const types::Symbol> symbols, types::Timestamp since,
        const std::stop_token& stop = {}) override {
        return mVenue->GetFillsForSymbols(symbols, since, stop);
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        ExecutionCallback callback) override {
        return mVenue->StreamExecutions(std::move(callback));
    }
    bool HasSharedAccountFills() const override {
        return mVenue->HasSharedAccountFills();
    }
    std::string ClientOrderIdPrefix() const override {
        return mVenue->ClientOrderIdPrefix();
    }
    bool OwnsClientOrderId(std::string_view client_order_id) const override {
        return mVenue->OwnsClientOrderId(client_order_id);
    }
    bool ReportsPendingPlacements() const override { return true; }
    std::optional<PendingPlacement> LastPendingPlacement() const override {
        return GetLastPendingPlacement(this);
    }
    types::Result<PendingLookupResult> LookupPendingPlacement(
        const PendingPlacement& pending) override {
        return mVenue->LookupPendingPlacement(pending);
    }
    void ClaimPendingOrder(const std::string& order_id,
                           const std::string& client_order_id = {},
                           const std::string& oco_id = {}) override {
        mVenue->ClaimPendingOrder(order_id, client_order_id, oco_id);
    }
    // Takes the order lock and may ask the venue about the close (its order,
    // then positions and balances): for a strategy's hooks, never for a
    // callback the gate itself makes.
    bool ClosingPosition(const types::Symbol& symbol) const override;
    types::Result<std::vector<types::Position>> GetPositions() override {
        return mVenue->GetPositions();
    }
    types::Result<std::vector<types::Balance>> GetBalances() override {
        return mVenue->GetBalances();
    }

   private:
    // The checks PlaceOrder makes, for `orders` orders at once (an OCO is
    // two), counting them if they pass. mMutex must be held.
    types::Result<void> Admit(const types::OrderRequest& request,
                              std::size_t orders);
    struct ReferencePrice {
        types::Decimal price;
        types::Timestamp time;
    };

    // All require mMutex.
    void HaltSymbolLocked(const types::Symbol& symbol,
                          const std::string& reason);
    void HoldEntryLocked(const types::Symbol& symbol,
                         std::uint64_t placement_id,
                         const std::string& reason);
    types::Result<bool> ReducesHeldEntryLocked(
        const types::OrderRequest& request, types::Timestamp now,
        bool& caught_up,
        std::optional<std::vector<types::Position>>& cached_positions);
    void ResetBaseline(const std::vector<types::Position>& positions,
                       types::Timestamp since,
                       std::span<const std::string> seen_fill_ids,
                       std::chrono::milliseconds lead);
    types::Result<void> StartLossCount();
    // Starts the loss count if needed and applies the venue's fills since
    // the last call to mPnl.
    types::Result<void> CatchUpFills(types::Timestamp now);
    // Applies an owned fill, not seen before, to the losses.
    void CountFill(const types::Fill& fill);
    // Marks a fill stamped before mCountStart as seen without counting it,
    // logging it once.
    void DropPreStartFill(const types::Fill& fill);
    // Why trading is blocked by the losses, and whether a limit was reached
    // (not when the drawdown is only unknown, a held symbol unpriced).
    struct LossBlock {
        std::string reason;
        bool limit_reached = true;
    };
    // Whether the daily loss, consecutive loss or drawdown limit blocks
    // trading; the fills must have been caught up on.
    std::optional<LossBlock> Losses(types::Timestamp now);
    // The unrealized P&L of everything held, or nullopt if a held symbol has
    // no usable reference price.
    std::optional<types::Decimal> Unrealized(types::Timestamp now) const;
    // The fall of equity from its peak, raising the peak first; nullopt if
    // a held symbol has no usable reference price.
    std::optional<types::Decimal> Drawdown(types::Timestamp now);
    // Catches up on fills, then applies max_drawdown_close and
    // max_loss_per_position: closes what they say to close, while the market
    // is open. Measures the drawdown (raising its peak) whenever max_drawdown
    // is set.
    types::Result<void> Watch(types::Timestamp now);
    // Watch, logging a failure (once) instead of returning or throwing it.
    void WatchSafely(types::Timestamp now);
    // The reason of the max_drawdown_close close that waited for the open,
    // if the market is open now; it no longer waits.
    std::optional<std::string> TakePendingClose(types::Timestamp now);
    // Closes what is held of the symbols in `closing` (symbol -> reason), or
    // with `everything` (a reason) all that is held.
    void CloseHeld(const std::map<types::Symbol, std::string>& closing,
                   const std::optional<std::string>& everything,
                   types::Timestamp now);
    // Cancels `symbol`'s open orders and closes `held` of it at market.
    void Close(const types::Symbol& symbol, const types::Decimal& held,
               bool venue_has_position, const std::string& reason,
               types::Timestamp now);
    // Who asks whether a close is still working, which decides how old an
    // answer may be.
    enum class ClosingLook {
        // The gate, checking an order: the venue is asked at most once a
        // second (once per watch_interval, if that is shorter), and the
        // answer is "closing" in between.
        kForOrder,
        // A strategy: the venue is asked, unless the close order was
        // acknowledged within that time and nothing has been asked since.
        kForStrategy,
        // The gate, about to close the symbol again: the venue is asked.
        kBeforeClosing,
    };
    // Whether a gate-placed close order on normalized `norm` is still active
    // on the venue, still has closeable holdings left, and is within the
    // one-minute close window; clears stale close entries when false (the
    // venue is asked once more as the window ends, for what the order
    // filled). Asking the venue means the order, then positions and balances.
    bool IsClosingLocked(const types::Symbol& norm, types::Timestamp now,
                         ClosingLook look = ClosingLook::kForOrder) const;
    void EraseClosingLocked(const types::Symbol& norm) const;
    bool HasCloseableVenueHoldingLocked(const types::Symbol& norm,
                                        types::Side close_side,
                                        bool venue_reported_at_close,
                                        types::Timestamp now) const;
    bool IsCloseableQuantityLocked(const types::Symbol& norm,
                                   const types::Decimal& quantity,
                                   bool check_dust, types::Timestamp now) const;
    // The close order's status shows `filled_on_venue` filled.
    void NoteCloseFilledLocked(const types::Symbol& norm,
                               const std::string& order_id, types::Side side,
                               const types::Decimal& filled_on_venue) const;
    // Starts counting a new close order's fills, beside those of earlier
    // closes on the symbol that the loss count has still not seen.
    void StartCloseFillLocked(const types::Symbol& norm,
                              const std::string& order_id,
                              std::uint64_t placement_id, types::Side side,
                              const types::Decimal& filled_on_venue) const;
    // A fill the loss count has just taken: counts it as seen if it is a
    // close order's.
    void NoteFillOfCloseLocked(const types::Fill& fill,
                               const types::Symbol& norm);
    // Forgets the symbol's close fills once no close is working and either
    // all of them have been seen or the fills alone show the position gone.
    void DropSettledCloseFillLocked(const types::Symbol& norm) const;
    void BindPendingCloseOrderLocked(const types::Symbol& norm,
                                     const std::string& order_id,
                                     types::Side side) const;
    types::Decimal EffectivePnlHeldLocked(const types::Symbol& norm) const;
    // What is held of each symbol: the venue's position, or what the loss
    // count has seen fill if that is more (with shorts, the larger either
    // way), leaving out positive holdings that are dust. `fills` says whether
    // the loss count is up to date.
    std::map<types::Symbol, types::Decimal> Holdings(
        const std::vector<types::Position>& positions, bool fills,
        types::Timestamp now) const;
    bool IsDustLocked(const types::Symbol& symbol,
                      const types::Decimal& quantity,
                      std::optional<types::Decimal> price) const;
    // max_position_notional, max_total_notional and max_symbol_share for
    // `request`, an order that adds to a position, valued at `price`.
    types::Result<void> CheckSize(
        const types::OrderRequest& request, const types::Decimal& price,
        const types::Decimal& held,
        const std::map<types::Symbol, types::Decimal>& holdings,
        const std::vector<types::OrderStatus>& open, types::Timestamp now);
    // The account's equity in the quote asset of `symbol` (see
    // max_symbol_share).
    types::Result<types::Decimal> Equity(const types::Symbol& symbol,
                                         types::Timestamp now);
    void NewDay(std::chrono::sys_days day);
    std::optional<types::Decimal> ReferencePriceFor(const types::Symbol& symbol,
                                                    types::Timestamp now) const;
    std::optional<types::Decimal> FeePriceFor(const types::Symbol& symbol,
                                              types::Timestamp now) const;
    // Whether `symbol`'s reference price was noted in the session that is
    // open now (false while the market is shut).
    bool HasOpenMarketPrice(const types::Symbol& symbol,
                            types::Timestamp now) const;
    std::optional<types::Decimal> PriceFor(const types::OrderRequest& request,
                                           types::Timestamp now) const;

    struct SlotRiskState {
        std::string label;
        std::set<types::Symbol> symbols;
        RiskLimits overrides;
        std::deque<types::Timestamp> recent_orders;
        std::size_t orders_today = 0;
        std::chrono::sys_days order_day{};
        std::size_t consecutive_losses = 0;
        std::optional<std::chrono::sys_days> loss_notice_day;
        std::optional<std::chrono::sys_days> orders_notice_day;
    };
    const SlotRiskState* FindSlot(const types::Symbol& norm) const;
    SlotRiskState* FindSlot(const types::Symbol& norm);
    std::optional<types::Decimal> MaxOrderNotionalFor(
        const types::Symbol& norm) const;
    std::optional<types::Decimal> MaxPositionNotionalFor(
        const types::Symbol& norm) const;
    std::optional<types::Decimal> MaxLossPerPositionFor(
        const types::Symbol& norm) const;
    std::optional<std::chrono::milliseconds> MaxPriceAgeFor(
        const types::Symbol& norm) const;

    const std::shared_ptr<TradingVenue> mVenue;
    const RiskLimits mLimits;
    std::vector<SlotRiskState> mSlots;
    std::map<types::Symbol, std::size_t> mSymbolSlot;
    bool mHasLossCounting = false;
    bool mHasPriceWatch = false;
    bool mHasPositionLossLimit = false;
    bool mHasMaxQuoteAge = false;
    const std::function<types::Timestamp()> mClock;
    const types::MarketHours mHours;  // the regular session
    const std::shared_ptr<OwnedOrders> mOrders =
        std::make_shared<OwnedOrders>();

    std::atomic<bool> mHalted{false};
    // max_drawdown_close's halt has been posted (util::Notice); cleared by
    // Resume and StartLossCount. Atomic, as Resume takes no lock.
    std::atomic<bool> mDrawdownNoticed{false};

    mutable std::mutex mPriceMutex;
    std::map<types::Symbol, ReferencePrice> mPrices;
    std::set<types::Symbol> mStaleQuotes;
    std::function<types::Result<types::SymbolInfo>(const types::Symbol&)>
        mSymbolInfo;  // set before trading starts
    std::function<std::optional<types::Decimal>(const types::Symbol&)>
        mFeePriceLookup;  // guarded by mPriceMutex
    CloseOrderCallback mOnCloseOrder;

    mutable std::mutex mMutex;  // serializes checking and placing orders
    std::map<types::Symbol, std::string> mHaltedSymbols;
    std::map<types::Symbol, std::set<std::uint64_t>> mHeldEntries;
    std::map<std::string, types::Decimal> mHeldFillQuantities;
    std::deque<types::Timestamp> mRecentOrders;
    // The daily loss count. mFillCursor is the newest fill time seen, or an
    // hour before the last read if later; fills at or after it come back on
    // every poll, so mSeenFills (pruned to the cursor) filters them out.
    bool mCounting = false;
    // When the loss count started, and how far before it fills are read
    // (ResetDailyBaseline's lead); a fill stamped before it counts only if
    // this run placed its order.
    types::Timestamp mCountStart{};
    std::chrono::milliseconds mCountLead{0};
    types::Timestamp mCatchUpNow{};
    PnlTracker mPnl;
    std::chrono::sys_days mDay{};
    std::size_t mConsecutiveLosses = 0;
    types::Decimal mTotalRealized;  // since the baseline; not reset daily
    types::Decimal mPeakEquity;
    std::size_t mOrdersToday = 0;
    std::chrono::sys_days mOrderDay{};
    types::Timestamp mFillCursor;
    std::map<std::string, types::Timestamp> mSeenFills;
    types::Timestamp mLastWatch;
    bool mWatchFailing = false;     // warned that Watch could not read fills
    bool mDrawdownUnknown = false;  // warned that it could not be measured
    // Symbols that reached max_loss_per_position, and the UTC day of it.
    std::map<types::Symbol, std::chrono::sys_days> mStopped;
    std::map<types::Symbol, types::Timestamp> mLastClose;
    bool mDrawdownClosed = false;  // max_drawdown_close has halted the gate
    // The day a loss limit's refusal was last posted as a notice.
    std::optional<std::chrono::sys_days> mLossNoticeDay;
    std::optional<types::Timestamp> mLastDrawdownClose;
    // Why max_drawdown_close closes everything, while that waits for the
    // market to open.
    std::optional<std::string> mPendingDrawdownClose;
    // The close order the gate has working on a symbol (normalized).
    struct ActiveClose {
        std::string order_id;
        std::optional<PendingPlacement> pending;
        types::Side side = types::Side::kSell;
        types::Decimal quantity;
        types::Timestamp started_at{};
        bool venue_reported_holding = false;
        // When the venue was last asked about the order and the holding.
        types::Timestamp checked_at{};
        // Nothing has been asked since the order's acknowledgement, which
        // was at checked_at.
        bool acknowledged = false;
    };
    // What the gate's close orders on a symbol have filled at the venue, by
    // each order's status, against how much of that the loss count has seen
    // in the venue's fills, which can lag. The difference is sold already,
    // though mPnl still counts it as held. An entry stays until no close is
    // working and either those fills have all been seen or the fills alone
    // show the position gone, or until the count starts afresh. It does not
    // expire, and a position built again does not clear it: if the venue's
    // fills never show what a close sold, it is all that keeps that from
    // being closed, or sold by the strategy, a second time. A close's fills
    // are matched by its order id, so a venue that reported them under
    // another id would leave the entry standing once the position was built
    // again, and that position under-counted where the venue reports no
    // positions; none of the venues here does that.
    struct KnownCloseFill {
        struct Order {
            types::Decimal filled_on_venue;  // by the order's status
            types::Decimal seen_in_pnl;      // of its fills, taken by mPnl
        };
        types::Side side = types::Side::kSell;
        // Each close order on the symbol, by its id. They are counted apart:
        // one order's fills seen ahead of its status must not be taken for
        // another's.
        std::map<std::string, Order> orders;
        // The newest close order; empty while its placement is unanswered
        // (`placement_id` then names it).
        std::string order_id;
        std::uint64_t placement_id = 0;
        // While the newest close is unanswered: what it is taken to have
        // filled, and the fills on its side by orders not known as closes,
        // any of which may be its own.
        types::Decimal unanswered_filled;
        std::map<std::string, types::Decimal> candidates;
        // Filled at the venue and not yet seen by the loss count.
        types::Decimal Unseen() const;
    };
    mutable std::map<types::Symbol, ActiveClose> mClosing;
    mutable std::map<types::Symbol, KnownCloseFill> mCloseFills;
    std::set<std::string> mUnpricedAssets;  // warned about once
};

}  // namespace kestrel::trading
