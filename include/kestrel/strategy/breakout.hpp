#pragma once

#include <cstddef>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <vector>

#include "kestrel/strategy/orders.hpp"
#include "kestrel/strategy/patterns.hpp"
#include "kestrel/strategy/position_sizing.hpp"
#include "kestrel/strategy/strategy.hpp"
#include "kestrel/strategy/trade_side.hpp"
#include "kestrel/types/decimal.hpp"

namespace kestrel::strategy {

// The parameters are described in docs/strategies/breakout.md.
struct BreakoutParams {
    enum class Setup {
        kNarrowRange,
        kInsideBar,
        kRange,
        kRectangle,
        kPipeBottom,
        kFailedBreakdown,
        kMultipleBottom,  // a double or triple bottom: `bottoms`
        kOpeningRange,
        kInverseHeadShoulders,
        kTriangle,  // ascending or symmetrical: `triangle`
        kCupHandle,
        kFairValueGap,
    };
    enum class Confirm { kNone, kCloses, kPercent };
    enum class Entry { kStop, kThrowback };
    enum class Direction { kLong, kShort };

    types::Symbol symbol;
    // Base-asset units per entry; cap with `risk_per_trade`, `risk_fraction` or
    // `target_vol` (optional with `target_vol`: zero means no base-unit cap).
    types::Decimal quantity;
    types::Timeframe timeframe = types::Timeframe::kH1;
    Setup setup = Setup::kNarrowRange;
    Direction direction = Direction::kLong;
    bool reverse = false;
    std::size_t nr_bars = 4;
    std::size_t range_bars = 20;
    types::Decimal touch_zone{1, 1};  // 0.1 of the pattern's height
    std::size_t min_touches = 2;
    bool shortfall = false;
    std::size_t decline_bars = 10;
    std::size_t reclaim_bars = 3;
    std::size_t bottoms = 2;
    std::size_t swing_bars = 2;
    TriangleKind triangle = TriangleKind::kAscending;
    std::size_t opening_bars = 6;
    // `fvg`: the least gap, in bps of the price at its top. Zero: any gap.
    types::Decimal min_gap_bps;
    Confirm confirm = Confirm::kNone;
    std::size_t confirm_closes = 2;
    types::Decimal confirm_percent{5, 1};  // 0.5 (%)
    Entry entry = Entry::kStop;
    std::size_t throwback_bars = 3;
    types::Decimal stop_buffer_bps{10, 0};
    types::Decimal atr_stop;  // zero: the stop goes below the setup's low
    std::size_t atr_bars = 14;
    types::Decimal target_multiple{1, 0};  // zero: no target
    std::size_t arm_bars = 1;
    std::size_t max_hold_bars = 0;  // zero: never
    std::size_t trend_sma = 0;      // zero: no trend filter
    bool flatten_at_close = false;
    bool resting_target = false;
    types::Decimal volume_ratio;  // zero: no volume confirmation
    std::size_t volume_bars = 20;
    types::Decimal breakeven_r;  // zero: off
    std::size_t trail_bars = 0;  // zero: off
    // Zero: lowest low of trail_bars; > 0: highest close less trail_atr ATRs.
    types::Decimal trail_atr;
    // Zero: every entry buys `quantity`. Else at most this much to lose
    // between the entry and the stop, so `quantity` is a cap.
    types::Decimal risk_per_trade;
    // Share of the available quote-asset balance (at most 0.1) to risk per
    // trade instead of a fixed `risk_per_trade`. Exclusive with
    // `risk_per_trade`; the entry also costs at most 99% of the available
    // balance (or `allocation`), leaving room for costs, and `quantity` caps
    // it.
    types::Decimal risk_fraction;
    // Annualized target volatility to size each entry to (zero: off).
    // Exclusive with `risk_per_trade` and `risk_fraction`; `quantity` (when
    // positive) caps the base-asset size.
    types::Decimal target_vol;
    std::size_t vol_bars = kDefaultVolBars;
    std::size_t days_per_year = kDefaultDaysPerYear;
    // Optional cap on the quote-asset balance that `risk_fraction` or
    // `target_vol` sizes from and spends (reduced by net losses, not raised by
    // profits; for accounts such as Schwab where cash is the whole account's).
    types::Decimal allocation;
    // Quote asset for symbols without one (equities); USD in live mode, or
    // `[paper] default_quote_asset` in paper mode.
    std::string default_quote_asset = "USD";
};

// Breakout of a bar setup, long or short; how it trades is described in
// docs/strategies/breakout.md.
//
// A short is the long side with every price negated (TradeSide): bars are
// mirrored on the way in (Bars, Mirror), orders on the way out (Place,
// PlaceStop) and fills on the way back (OnFill), so the setups and the state
// machine below are written once, in long terms.
class Breakout : public Strategy {
   public:
    // Throws std::invalid_argument for parameters out of range.
    explicit Breakout(BreakoutParams params);

    std::string_view Name() const override { return "breakout"; }
    Requirements Needs() const override;
    void OnStart(Context& context) override;
    void OnBar(Context& context, const types::Symbol& symbol,
               types::Timeframe timeframe, const types::Bar& bar) override;
    void OnFill(Context& context, const types::Fill& fill) override;
    void OnOrderUpdate(Context& context,
                       const types::OrderStatus& status) override;
    void OnSessionOpen(Context& context) override;
    void OnSessionClosing(Context& context, types::Timestamp close) override;
    std::optional<std::map<types::Symbol, types::Decimal>> HeldPositions()
        const override {
        const types::Decimal signed_held =
            mHeld.IsZero() ? types::Decimal()
                           : (mSide.Short() ? -mHeld : mHeld);
        return std::map<types::Symbol, types::Decimal>{
            {mParams.symbol, signed_held}};
    }
    bool BusyWithOrders() const override {
        return mState == State::kEntering || mState == State::kExiting ||
               mUnansweredEntry.has_value() ||
               mUnansweredCloser != UnansweredCloser::kNone ||
               mUnansweredExit || !mStrays.empty();
    }

    bool ContinuesAccount() const override { return true; }

   private:
    // context.Log() with symbol=<symbol>, which the runner's has already;
    // the messages leave the symbol out.
    LogContext Log(Context& context) const;

    // What a setup gives a trade.
    struct Levels {
        // Per setup: see docs/strategies/breakout.md#the-setups.
        types::Decimal trigger;  // one tick (or confirm_percent) above high
        types::Decimal stop;
        types::Decimal height;  // the target's distance from the entry
        types::Decimal high;    // the level broken; the throwback's limit
    };
    enum class State {
        kFlat,
        kArmed,     // an entry rests (mEntryId): a buy-stop, or the
                    // throwback's limit
        kWatching,  // kCloses or kThrowback: counting closes above
                    // mLevels->trigger
        kEntering,  // a market buy is out (mEntryId)
        kLong,      // holding; the protective stop rests (mStopId)
        kExiting,   // a market sell is out (mExitId), or an unanswered exit
                    // already filled on the venue (mExitId empty)
        kPending,   // daily bars: an entry (mDue) waits for the next open
    };
    // The entry an armed or pending setup places.
    enum class Due {
        kStop,       // the buy-stop
        kMarket,     // a market buy after confirming closes
        kThrowback,  // the throwback's limit
    };
    // What an unanswered PlaceStop call tried to place, so GetOpenOrders can
    // adopt or clear it before another closing order is sent. An unanswered
    // Exit is tracked separately by mUnansweredExit so a protective stop put
    // back without an answer does not overwrite it.
    enum class UnansweredCloser { kNone, kStop, kOco };
    enum class ReconcileOutcome { kClear, kDeferred };
    enum class StopPlacement { kPlaced, kDeferred, kRefused };
    enum class Holding { kHeld, kSold, kUnknown };
    struct SizingBudget {
        types::Decimal risk;
        std::optional<types::Decimal> max_notional;
    };

    // The hooks, each followed by SaveTrade.
    void HandleBar(Context& context, const types::Symbol& symbol,
                   types::Timeframe timeframe, const types::Bar& raw);
    void HandleFill(Context& context, const types::Fill& raw);
    void HandleOrderUpdate(Context& context, const types::OrderStatus& status);
    void HandleSessionOpen(Context& context);
    void HandleSessionClosing(Context& context);

    // With a saved paper account ([paper] account), the trade or setup in
    // progress is kept beside it (Context::AccountState) and taken up again
    // after a restart. Any other run keeps nothing, as before.
    //
    // Saves it if it changed. SaveEntry saves what the entry about to be
    // placed would open, so that a crash after its fill, and before the next
    // SaveTrade, leaves enough to take the position up.
    void SaveTrade(Context& context);
    void SaveEntry(Context& context, const Levels& levels, Due due);
    std::string TradeJson(const char* state, const Levels* levels,
                          Due due) const;
    void SaveText(Context& context, std::string text);
    struct SavedTrade;
    // Throws std::exception if `text` cannot be read.
    static SavedTrade ReadTrade(const std::string& text);
    // Holding `held` (above zero): long again with the saved trade, its stop
    // or a due exit placed. False if the saved trade does not explain it.
    bool ResumeHeld(Context& context, const SavedTrade& saved,
                    const types::Position& position);
    // Whether `bar` closed after `last`, the newest bar the last run saw, and
    // after the entry.
    bool ClosedUnseen(const types::Bar& bar, types::Timestamp last) const;
    // The price a market order on `side` would now fill at, in the trade's
    // terms (mSide); nullopt without a quote.
    std::optional<types::Decimal> PaperPrice(Context& context,
                                             types::Side side) const;
    // Whether the price is where the resting target would have sold; not by
    // a quote older than `max_age`.
    bool TargetPassed(Context& context,
                      types::Timestamp::duration max_age =
                          types::Timestamp::duration::max()) const;
    // The breakeven move a bar missed since `last` would have made.
    void RaiseMissedBreakeven(Context& context, types::Timestamp last);
    // Why the entry a saved setup waited for can no longer be had at its
    // price, null while it can. Uses the side in mSide.
    const char* EntryPassed(Context& context, const SavedTrade& saved,
                            std::size_t missed);
    // Flat: a setup that still has bars left is armed (or watched) again.
    void ResumeSetup(Context& context, const SavedTrade& saved);
    // The bars closed since `last`, as far as the history shows.
    std::size_t BarsSince(Context& context, types::Timestamp last) const;

    std::optional<Levels> FindSetup(Context& context,
                                    std::span<const types::Bar> bars) const;
    void Arm(Context& context, const Levels& levels);
    // Daily bars: the entry `due` at the next open, for `bars` bars.
    void Pend(Due due, std::size_t bars);
    // Whether the timeframe's bars close after the market (a day or more),
    // so what they call for is done at the next open.
    bool CarriesOver() const;
    void ArmThrowback(Context& context);
    // Quote-asset risk and optional notional cap for the next entry from
    // `risk_per_trade` or `risk_fraction` (capped by `allocation`). nullopt
    // (logged) when the quote balance cannot be read or none is available.
    std::optional<SizingBudget> EntryBudget(Context& context) const;
    void NoteQuoteFill(const types::Fill& raw);
    // The entry's size, buying at `entry` with the stop at `stop`: quantity,
    // or with risk_per_trade / risk_fraction what loses that much at the stop
    // (and with risk_fraction costs at most 99% of the available or
    // allocated quote balance), rounded down to the lot. nullopt (logged) if
    // that is under the venue's minimum or the balance cannot be read.
    std::optional<types::Decimal> EntrySize(Context& context,
                                            const types::Decimal& entry,
                                            const types::Decimal& stop) const;
    // Closes above the trigger that confirm the breakout.
    std::size_t ClosesNeeded() const;
    void EnterAtMarket(
        Context& context,
        std::optional<types::Decimal> reference_price = std::nullopt);
    // Resolves an earlier unanswered stop, OCO or exit via GetOpenOrders (and,
    // for mUnansweredExit, StillHeld): adopts a matching order or pair
    // (calling Context::TrackOrder), moves into kExiting when an unanswered
    // exit already sold on the venue, or cancels any other open closing orders
    // when the market is open. With `for_stop`, keeps mUnansweredExit set for
    // the exit's own retry and defers stop placement on kUnknown or a short.
    ReconcileOutcome ReconcileUnansweredClosers(Context& context,
                                                bool for_stop = false,
                                                bool known_held = false);
    // Places the protective stop (or target+stop OCO pair with resting_target)
    // for mHeld at mLevels->stop. Outcomes:
    //   kPlaced   resting (or adopted from GetOpenOrders, then moved if
    //             mStopMoved was set), or filled at once
    //   kDeferred unanswered (MayHaveTakenEffect), rate-limited, half-placed,
    //             or still reconciling an earlier unanswered closer
    //   kRefused  definitively rejected or closed unfilled on arrival
    StopPlacement PlaceStop(Context& context, bool known_held = false);
    // Whether the venue still shows mHeld (short: -mHeld): the symbol's
    // position, or for a long spot pair the base asset's balance. kSold when
    // flat or below the expected holding; kUnknown when the read fails.
    Holding StillHeld(Context& context) const;
    std::optional<types::Decimal> CurrentPrice(
        Context& context,
        std::optional<types::Decimal> hint = std::nullopt) const;
    bool IsHeldDust(Context& context,
                    std::optional<types::Decimal> price = std::nullopt) const;
    types::Decimal ClosingQuantity(Context& context) const;
    bool DropDustToFlat(Context& context,
                        std::optional<types::Decimal> price = std::nullopt);
    void SettlePartFilledExit(Context& context);
    // kExiting on an unanswered exit judged already sold: after a couple of
    // bars without its fill, goes by StillHeld (sold: flat; held: exit again;
    // unknown: wait on).
    void AwaitUnansweredExitFill(Context& context);
    // Long, on a close that is no exit: raises mLevels->stop as breakeven_r,
    // trail_bars and trail_atr say, and marks the stop to be moved.
    void RaiseStop(Context& context, const types::Bar& bar);
    // Moves the resting stop to mLevels->stop (cancel, then place).
    void MoveStop(Context& context);
    // volume_ratio: whether `bar`, the newest, traded enough.
    bool VolumeConfirms(Context& context, const types::Bar& bar) const;
    void Exit(Context& context, const char* why);
    // Cancels the entry: flat, or long if it had partly filled; still armed or
    // entering if the cancel failed or the venue says it filled.
    void Disarm(Context& context);
    // On the entry's (whole or partial) fill: long mHeld, the stop placed.
    // With `protect`, places its stop (or its exit, if one is due) too.
    void GoLong(Context& context, bool protect = true);
    // A bar in each state; whether the bar may also arm a new setup.
    bool ArmedBar(Context& context);
    bool WatchingBar(Context& context, const types::Bar& bar);
    bool PendingBar();
    void LongBar(Context& context, const types::Bar& bar);
    void LookForSetup(Context& context);
    // Counts a bar off mBarsLeft; whether none are left (zero already
    // counts: the last bar's work is being retried).
    bool CountDown();
    void GoFlat();
    // Cancels the order `id` and clears it; one not known to be closed is
    // kept as a stray.
    void CancelOther(Context& context, std::string& id, const char* what);
    void AddStray(const std::string& id);
    void RetryStrays(Context& context);
    const char* StateName() const;
    // Converts `request` from the trade's terms to the venue's (for a short,
    // flips the side and negates the prices).
    types::OrderRequest ToVenueTerms(types::OrderRequest request) const;
    // Places an order; the ID if the venue took it and it is still active.
    // `request` is in the trade's terms: mirrored for a short.
    // Saves the entry first (SaveEntry), opening on `levels`.
    Submission PlaceEntry(Context& context, types::OrderRequest request,
                          const char* what, const Levels& levels, Due due);
    std::optional<std::string> Place(Context& context,
                                     types::OrderRequest request,
                                     const char* what);
    // A price between the trade's terms and the market's (negated for a
    // short; its own inverse).
    types::Decimal Mirror(const types::Decimal& price) const {
        return mSide.Price(price);
    }
    std::string Price(const types::Decimal& price) const {
        return Mirror(price).Normalized().ToString();
    }
    types::Bar Mirror(const types::Bar& bar) const;
    // The symbol's bars, in the trade's terms.
    std::span<const types::Bar> Bars(Context& context) const;
    // reverse: after the stop closed the trade at `stop_fill_price` with
    // `failed` levels, the other way at market.
    void Reverse(Context& context, const Levels& failed,
                 const types::Decimal& stop_fill_price);

    BreakoutParams mParams;
    State mState = State::kFlat;
    // The trade, or while flat the setup looked for, is short: prices are
    // mirrored, and buys are sells.
    TradeSide mSide;
    bool mReversal = false;     // this trade reverses a failed one
    types::Decimal mFirstStop;  // kLong: the stop as first placed
    // Orders given up on whose cancel is not known to have landed: a failed
    // cancel, one that crossed a fill, or the orders of a trade just
    // reversed. Their cancels are retried each bar until the venue answers,
    // and kept a bar longer for a fill still on its way. A stray of an
    // earlier trade is not this trade's: its fill is logged and not counted
    // (one of this trade's still sells what this trade holds).
    struct Stray {
        std::string id;
        std::size_t trade = 0;  // mTrade when it was given up
        std::size_t tries = 0;
        bool answered = false;
    };
    std::vector<Stray> mStrays;
    std::size_t mTrade = 0;  // counts trades: GoFlat starts the next
    // Bars(): a short's mirrored bars.
    std::optional<Levels> mLevels;  // the setup being traded
    std::size_t mBarsLeft = 0;      // kArmed / kWatching: bars still allowed
    std::size_t mCloses = 0;        // kWatching: closes above so far
    std::size_t mBarsHeld = 0;      // kLong: whole bars since the entry
    types::Timestamp mEntryTime;    // kLong: when the entry first filled
    types::Decimal mEntryPrice;     // the entry's first fill price
    types::Decimal mRisk;           // kLong: the entry less the first stop
    bool mStopMoved = false;  // kLong: mLevels->stop is above the resting stop
    types::Decimal mHeld;     // base asset bought and not yet sold
    types::Decimal mEntryFilled;    // gross entry quantity filled so far
    types::Decimal mEntryQuantity;  // what the entry out (or last) buys
    std::string mBaseAsset;         // base asset of mParams.symbol
    std::string mQuoteAsset;        // quote asset of mParams.symbol
    VolatilitySizer mVolSizer;      // volatility sizing and quote-budget ledger
    bool mBaseFeePaid = false;      // whether a buy paid a base-asset fee
    std::optional<types::Decimal> mTarget;
    Due mDue = Due::kStop;
    struct UnansweredEntry {
        Levels levels;
        types::Decimal quantity;
        Due due = Due::kStop;
        bool is_short = false;
        bool is_reversal = false;
        std::string client_order_id;
        std::size_t trade = 0;
        bool flatten = false;
    };
    std::optional<UnansweredEntry> mUnansweredEntry;
    std::optional<UnansweredEntry> mLateEntry;
    bool mDisarmOnAdopt = false;
    // flatten_at_close: from OnSessionClosing until OnSessionOpen, so no new
    // intraday trade or reversal starts after the hook and any late fill
    // flattens.
    bool mClosingSession = false;
    // flatten_at_close: this trade reached OnSessionClosing (or filled after
    // it) and must flatten rather than rest overnight.
    bool mFlattenTrade = false;
    UnansweredCloser mUnansweredCloser = UnansweredCloser::kNone;
    bool mUnansweredExit = false;
    std::size_t mReconcileFailures = 0;
    // kLong: an exit due at the next open, or deferred until an unanswered
    // closer or stop cancel settles.
    const char* mExitDue = nullptr;
    std::string mEntryId;
    std::string mStopId;
    std::string mExitId;
    types::Decimal mExitRemaining;  // shares still to fill on mExitId
    // resting_target: the target's limit, paired with mStopId.
    std::string mTargetId;
    // Every order placed to close this trade, by id, with what it was ("the
    // target"), for the line that says which one closed it: the ids above
    // can be cleared before an order's last fill comes in.
    std::map<std::string, const char*> mClosers;
    bool mTargetHit = false;       // the target has sold some of the position
    bool mTargetRefused = false;   // refused this trade: the close checks it
    bool mTargetAtOpen = false;    // taken up while closed: TargetPassed then
    bool mExitPartFilled = false;  // kExiting without mExitId: part filled
    bool mPlacingExit = false;     // inside Exit's PlaceOrder call
    std::optional<types::OrderState> mExitClosedInPlace;
    // Bars spent in kExiting waiting for an unanswered exit's fill.
    std::size_t mUnansweredExitBars = 0;
    bool mNoOco = false;  // the venue has no one-cancels-other
    // The saved account holds what no saved trade explains: not trading.
    bool mBlocked = false;
    std::optional<types::Timestamp> mLastBar;  // the newest bar handled
    std::string mSavedText;                    // SaveTrade's last
};

}  // namespace kestrel::strategy
