#include "kestrel/strategy/runner.hpp"

#include <algorithm>
#include <random>

#include "kestrel/data/recent_bars.hpp"
#include "kestrel/strategy/orders.hpp"
#include "kestrel/strategy/run_recorder.hpp"
#include "kestrel/strategy/state_store.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "kestrel/trading/client_order_id.hpp"
#include "kestrel/trading/kraken_trading_venue.hpp"
#include "kestrel/trading/order_latency.hpp"
#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/trading/paper_trading_venue.hpp"
#include "kestrel/trading/session_gated_venue.hpp"
#include "kestrel/util/notice.hpp"

namespace kestrel::strategy {

using types::Decimal;
using types::ErrorCategory;
using types::MakeError;

namespace {

// How recent a bar's close must be to mark the recorder's P&L at startup (and
// to beat an M1 lookup in StartupReferencePrice).
constexpr auto kFreshBarAge = std::chrono::minutes(15);

types::Timestamp BarCloseTime(const types::Bar& bar, types::Timeframe tf) {
    return bar.open_time +
           types::FixedDuration(tf).value_or(std::chrono::seconds::zero());
}

// What a market order should be valued at: the midpoint when both sides of the
// book are known, otherwise whichever price the quote has.
std::optional<Decimal> QuotePrice(const types::Quote& quote) {
    if (quote.bid && quote.ask) {
        return Decimal::Divide(*quote.bid + *quote.ask, Decimal::FromInt(2), 8,
                               types::Rounding::kNearest);
    }
    if (quote.last) {
        return quote.last;
    }
    return quote.ask ? quote.ask : quote.bid;
}

// Resolves and caches recent bar closes for third-asset fee pairs (e.g.
// "BNB/USDT" when a run only streams "ZEC/USDT"), shared by the risk gate and
// the run recorder. Note: RiskGatedVenue::CatchUpFills -> PnlTracker::Apply
// calls Lookup() while RiskGatedVenue::mMutex is held, so a cache miss fetches
// bars over HTTP under that lock; positive (15 m) and negative (1 m) TTLs
// bound how often that happens.
class FeePriceCache {
   public:
    FeePriceCache(std::shared_ptr<data::DataSource> data,
                  std::function<types::Timestamp()> clock)
        : mData(std::move(data)), mClock(std::move(clock)) {}

    std::optional<Decimal> Lookup(const types::Symbol& raw) {
        if (!mData) {
            return std::nullopt;
        }
        const types::Symbol symbol = types::NormalizeSymbol(raw).value_or(raw);
        const types::Timestamp now = mClock();
        {
            std::lock_guard lock(mMutex);
            if (const auto it = mCache.find(symbol); it != mCache.end()) {
                const auto ttl =
                    it->second.second ? kFreshBarAge : std::chrono::minutes(1);
                if (now >= it->second.first && now - it->second.first <= ttl) {
                    return it->second.second;
                }
            }
        }
        std::optional<Decimal> found;
        auto m1 = mData->GetBars(symbol, types::Timeframe::kM1,
                                 now - kFreshBarAge, now);
        if (m1 && !m1->empty() && m1->back().close.Sign() > 0) {
            found = m1->back().close;
        } else if (m1 ||
                   (m1.error().category != types::ErrorCategory::kNotFound &&
                    m1.error().category !=
                        types::ErrorCategory::kInvalidArgument)) {
            if (auto h1 = mData->GetBars(symbol, types::Timeframe::kH1,
                                         now - std::chrono::hours(24), now);
                h1 && !h1->empty() && h1->back().close.Sign() > 0) {
                found = h1->back().close;
            }
        }
        {
            std::lock_guard lock(mMutex);
            mCache[symbol] = {now, found};
        }
        return found;
    }

   private:
    std::shared_ptr<data::DataSource> mData;
    std::function<types::Timestamp()> mClock;
    std::mutex mMutex;
    std::map<types::Symbol, std::pair<types::Timestamp, std::optional<Decimal>>>
        mCache;
};

bool VenueEchoesAckServerTime(std::string_view name) {
    return name != "kraken" && name != "schwab" && name != "paper";
}

// Times order placements and cancels that reach the underlying venue, and
// samples clock skew on venues whose direct order acknowledgements carry an
// exchange timestamp. Placed below RiskGatedVenue and SessionGatedVenue so
// local gate refusals and pre-order risk queries are not timed as order_ack.
class TimedVenue final : public trading::TradingVenue {
   public:
    using SteadyClock = std::function<std::chrono::steady_clock::time_point()>;

    TimedVenue(std::shared_ptr<trading::TradingVenue> venue,
               std::shared_ptr<trading::OrderLatencyStats> stats,
               std::shared_ptr<std::atomic<bool>> live_skew,
               SteadyClock steady_clock,
               std::function<types::Timestamp()> wall_clock,
               bool wraps_risk_gate)
        : mVenue(std::move(venue)),
          mStats(std::move(stats)),
          mLiveSkew(std::move(live_skew)),
          mSteadyClock(steady_clock ? std::move(steady_clock)
                                    : std::chrono::steady_clock::now),
          mWallClock(std::move(wall_clock)),
          mWrapsRiskGate(wraps_risk_gate) {}

    std::string_view Name() const override { return mVenue->Name(); }
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        const types::Timestamp wall_before = mWallClock();
        const auto start = mSteadyClock();
        auto ack = mVenue->PlaceOrder(request);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(
                mSteadyClock() - start);
        const types::Timestamp wall_after = mWallClock();
        if (ack || ShouldRecordCall(ack.error())) {
            mStats->Record(trading::kOrderAckMetric, elapsed, ack.has_value());
        }
        // Skip timeout-recovery lookups (> 2 s), where ack->time reflects the
        // original placement rather than the recovery GET's response time.
        if (ack && ack->time > types::Timestamp{} &&
            elapsed <= kMaxAckSkewLatency &&
            mLiveSkew->load(std::memory_order_relaxed) &&
            VenueEchoesAckServerTime(mVenue->Name())) {
            mStats->RecordOffset(trading::kClockSkewMetric,
                                 ack->time - Midpoint(wall_before, wall_after));
        }
        return ack;
    }
    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override {
        const types::Timestamp wall_before = mWallClock();
        const auto start = mSteadyClock();
        auto ack = mVenue->PlaceOco(request);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(
                mSteadyClock() - start);
        const types::Timestamp wall_after = mWallClock();
        if (ack || ShouldRecordCall(ack.error())) {
            mStats->Record(trading::kOrderAckMetric, elapsed, ack.has_value());
        }
        if (ack && elapsed <= kMaxAckSkewLatency &&
            mLiveSkew->load(std::memory_order_relaxed) &&
            VenueEchoesAckServerTime(mVenue->Name())) {
            const types::Timestamp ack_time =
                ack->limit.time > types::Timestamp{} ? ack->limit.time
                                                     : ack->stop.time;
            if (ack_time > types::Timestamp{}) {
                mStats->RecordOffset(
                    trading::kClockSkewMetric,
                    ack_time - Midpoint(wall_before, wall_after));
            }
        }
        return ack;
    }
    types::Result<trading::CancelOutcome> CancelOrder(
        const std::string& order_id) override {
        const auto start = mSteadyClock();
        auto res = mVenue->CancelOrder(order_id);
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(
                mSteadyClock() - start);
        if (res || ShouldRecordCall(res.error())) {
            mStats->Record(trading::kCancelAckMetric, elapsed, res.has_value());
        }
        return res;
    }
    types::Result<std::vector<std::string>> CancelAll() override {
        const auto start = mSteadyClock();
        auto res = mVenue->CancelAll();
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::microseconds>(
                mSteadyClock() - start);
        if (res || ShouldRecordCall(res.error())) {
            mStats->Record(trading::kCancelAckMetric, elapsed, res.has_value());
        }
        return res;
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
    types::Result<std::vector<types::Position>> GetPositions() override {
        return mVenue->GetPositions();
    }
    types::Result<std::vector<types::Balance>> GetBalances() override {
        return mVenue->GetBalances();
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        trading::ExecutionCallback callback) override {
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
    bool ReportsPendingPlacements() const override {
        return mVenue->ReportsPendingPlacements();
    }
    std::optional<trading::PendingPlacement> LastPendingPlacement()
        const override {
        return mVenue->LastPendingPlacement();
    }
    types::Result<trading::PendingLookupResult> LookupPendingPlacement(
        const trading::PendingPlacement& pending) override {
        return mVenue->LookupPendingPlacement(pending);
    }
    void ClaimPendingOrder(const std::string& order_id,
                           const std::string& client_order_id = {},
                           const std::string& oco_id = {}) override {
        mVenue->ClaimPendingOrder(order_id, client_order_id, oco_id);
    }
    bool ClosingPosition(const types::Symbol& symbol) const override {
        return mVenue->ClosingPosition(symbol);
    }

   private:
    static constexpr auto kMaxAckSkewLatency = std::chrono::seconds(2);

    static types::Timestamp Midpoint(types::Timestamp before,
                                     types::Timestamp after) {
        if (after <= before) {
            return after;
        }
        return before + std::chrono::duration_cast<types::Timestamp::duration>(
                            (after - before) / 2);
    }

    static bool IsLocalGateRefusal(const types::Error& err) {
        return err.category == ErrorCategory::kRejected &&
               err.message.starts_with("risk:");
    }

    bool ShouldRecordCall(const types::Error& err) const {
        if (err.category == ErrorCategory::kInvalidArgument ||
            err.category == ErrorCategory::kNotImplemented ||
            err.category == ErrorCategory::kUnsupported) {
            return false;
        }
        return !mWrapsRiskGate || !IsLocalGateRefusal(err);
    }

    const std::shared_ptr<trading::TradingVenue> mVenue;
    const std::shared_ptr<trading::OrderLatencyStats> mStats;
    const std::shared_ptr<std::atomic<bool>> mLiveSkew;
    const SteadyClock mSteadyClock;
    const std::function<types::Timestamp()> mWallClock;
    const bool mWrapsRiskGate;
};

std::string RandomTag4() {
    static constexpr char kAlphabet[] = "abcdefghijklmnopqrstuvwxyz0123456789";
    std::random_device device;
    std::uniform_int_distribution<int> pick(0, sizeof kAlphabet - 2);
    std::string tag;
    tag.reserve(4);
    for (int i = 0; i < 4; ++i) {
        tag += kAlphabet[pick(device)];
    }
    return tag;
}

bool HasAnyRiskOverride(const trading::RiskLimits& limits) {
    return limits.max_order_notional.has_value() ||
           limits.max_position_notional.has_value() ||
           limits.max_total_notional.has_value() ||
           limits.max_symbol_share.has_value() ||
           limits.max_open_orders.has_value() ||
           limits.max_orders_per_minute.has_value() ||
           limits.max_daily_loss.has_value() ||
           limits.max_orders_per_day.has_value() ||
           limits.max_consecutive_losses.has_value() ||
           limits.max_drawdown.has_value() ||
           limits.max_drawdown_close.has_value() ||
           limits.max_loss_per_position.has_value() ||
           !limits.allowed_symbols.empty() ||
           limits.max_price_age.has_value() || limits.max_quote_age.has_value();
}

}  // namespace

// Passes everything to the venue it wraps and remembers the orders that were
// still active when acknowledged, plus placed/adopted order quantities,
// overdue kFilled acknowledgements, and owned-order IDs.
class OrderTracker : public trading::TradingVenue {
   public:
    static constexpr std::size_t kMaxKnownOrders = 100'000;
    static constexpr std::size_t kMaxRecentFillOrders = 10'000;

    struct OrderMeta {
        std::string order_id;
        std::string client_order_id;
        std::string oco_id;
        types::Symbol symbol;
        types::Side side = types::Side::kBuy;
        types::OrderType type = types::OrderType::kMarket;
        types::TimeInForce time_in_force = types::TimeInForce::kGtc;
        Decimal quantity;
        std::optional<Decimal> limit_price;
        std::optional<Decimal> stop_price;
        std::optional<Decimal> average_fill_price;
        std::optional<Decimal> reference_price;
        std::optional<Decimal> oco_reserve_price;
        std::uint64_t oco_group = 0;
        std::uint64_t placement_seq = 0;
        types::Timestamp created_time;
    };
    struct Seen {
        std::string order_id;
        types::Symbol symbol;
        types::OrderState state{};
        Decimal filled;
        bool pending_initial = false;
        std::size_t not_found_polls = 0;
        std::uint64_t synthetic_id = 0;
        bool from_overdue_fill = false;
        OrderMeta meta;
        bool venue_closed = false;
        Decimal venue_filled{};
        Decimal venue_fill_qty{};
    };
    struct MissingOrder {
        std::size_t polls = 0;
        std::optional<types::OrderStatus> terminal;
    };
    struct OverdueOrder {
        std::string order_id;
        types::Symbol symbol;
        Decimal quantity;
        Decimal seen_quantity;
        std::size_t polls = 0;
        bool first_warning = false;
    };
    struct UnansweredPollItem {
        trading::PendingPlacement pending;
        std::size_t polls = 0;
    };
    struct UnansweredStep {
        std::size_t polls = 0;
        std::vector<types::OrderStatus> terminals;
    };

   private:
    struct AwaitingFill {
        std::string order_id;
        types::Symbol symbol;
        Decimal quantity;
        Decimal seen_quantity;
        std::set<std::string> seen_fill_ids;
        std::size_t polls = 0;
        bool warned = false;
        OrderMeta meta;
        // GetOrder confirmed it filled: its fills are late, not lost, so it
        // is not looked up again and only its fills end it.
        bool confirmed = false;
    };
    struct UnansweredLeg {
        OrderMeta meta;
        bool resolved = false;
        std::string venue_order_id{};
    };
    struct VenueProgress {
        types::Symbol symbol;
        std::string order_id;
        types::Side side = types::Side::kBuy;
        bool side_known = false;
        bool owned = false;
        Decimal order_qty{};
        Decimal status_filled{};
        Decimal adopted_filled{};
        types::Timestamp adopted_at{};
        Decimal fill_qty{};
        Decimal post_adopt_fill_qty{};
        std::set<std::string> fill_ids{};
        bool closed = false;
        bool closed_full = false;

        Decimal KnownFilled() const {
            Decimal known = std::max({status_filled, fill_qty,
                                      adopted_filled + post_adopt_fill_qty});
            if (closed_full && order_qty.Sign() > 0) {
                known = std::max(known, order_qty);
            }
            if (order_qty.Sign() > 0) {
                known = std::min(known, order_qty);
            }
            return known;
        }
    };
    struct UnansweredEntry {
        trading::PendingPlacement pending;
        std::vector<UnansweredLeg> legs;
        std::size_t polls = 0;
        std::uint64_t synthetic_id = 0;
    };
    struct QueuedUnanswered {
        std::uint64_t placement_id = 0;
        std::size_t leg_index = 0;
        std::uint64_t tag = 0;
        bool last_leg = false;
    };
    struct RollbackEntry {
        std::string key{};
        std::uint64_t tag = 0;
        std::optional<AwaitingFill> awaiting{};
        std::uint64_t unanswered_id = 0;
        bool added_active = false;
        bool added_awaiting = false;
        std::optional<std::pair<types::Symbol, std::uint64_t>> attached_hold{};
        std::optional<UnansweredEntry> saved_unanswered{};
    };

   public:
    class PollGuard {
       public:
        explicit PollGuard(OrderTracker& tracker) : mTracker(&tracker) {}
        PollGuard(const PollGuard&) = delete;
        PollGuard& operator=(const PollGuard&) = delete;
        ~PollGuard() {
            if (mTracker && !mEntries.empty()) {
                mTracker->RollbackPolled(mEntries);
            }
        }
        void Commit() { mTracker = nullptr; }

       private:
        friend class OrderTracker;
        OrderTracker* mTracker;
        std::vector<RollbackEntry> mEntries;
    };

    using OrderCallback = std::function<void(const types::RecordedOrder&)>;
    using PriceLookup =
        std::function<std::optional<Decimal>(const types::Symbol&)>;
    using ReleaseHoldCallback =
        std::function<void(const types::Symbol&, std::uint64_t)>;

    OrderTracker(std::shared_ptr<trading::TradingVenue> venue,
                 std::shared_ptr<trading::OwnedOrders> orders,
                 std::function<types::Timestamp()> clock, bool allow_short,
                 LogContext log)
        : mVenue(std::move(venue)),
          mOrders(orders ? std::move(orders)
                         : std::make_shared<trading::OwnedOrders>()),
          mClock(std::move(clock)),
          mAllowShort(allow_short),
          mLog(std::move(log)) {}

    const std::shared_ptr<trading::OwnedOrders>& Orders() const {
        return mOrders;
    }

    void SetLog(LogContext log) {
        std::lock_guard lock(mMutex);
        mLog = std::move(log);
    }

    void SetOrderCallback(OrderCallback callback) {
        std::lock_guard lock(mMutex);
        mOnOrder = std::move(callback);
    }

    void SetReleaseHoldCallback(ReleaseHoldCallback callback) {
        std::lock_guard lock(mMutex);
        mOnReleaseHold = std::move(callback);
    }

    // Called before each order or OCO is placed, on the placing thread (the
    // runner's AdoptForGate while OnStart runs); null for none.
    void SetBeforeOrderCallback(std::function<void()> callback) {
        std::lock_guard lock(mMutex);
        mBeforeOrder = std::move(callback);
    }

    static std::string NormSymbol(std::string_view symbol) {
        if (symbol.empty()) {
            return {};
        }
        const std::string raw(symbol);
        return types::NormalizeSymbol(raw).value_or(raw);
    }
    static std::string OrderKey(std::string_view symbol,
                                const std::string& order_id) {
        return NormSymbol(symbol) + '\n' + order_id;
    }
    template <typename Map>
    static auto FindOrder(Map& map, std::string_view symbol,
                          const std::string& order_id) {
        auto it = map.find(OrderKey(symbol, order_id));
        if (it != map.end()) {
            return it;
        }
        if (!symbol.empty()) {
            return map.find(OrderKey({}, order_id));
        }
        const std::string suffix = '\n' + order_id;
        for (auto m = map.begin(); m != map.end(); ++m) {
            if (m->first.ends_with(suffix)) {
                return m;
            }
        }
        return map.end();
    }

    bool AllowsShort() const { return mAllowShort; }

    void SetDefaultQuoteAsset(std::string quote_asset) {
        std::lock_guard lock(mMutex);
        mDefaultQuoteAsset = std::move(quote_asset);
    }

    void SetPriceLookup(PriceLookup lookup) {
        std::lock_guard lock(mMutex);
        mPriceLookup = std::move(lookup);
    }

    void SetStartingPositions(const std::vector<types::Position>& positions) {
        std::lock_guard lock(mMutex);
        mStartingHeld.clear();
        for (const auto& pos : positions) {
            mStartingHeld[NormSymbol(pos.symbol)] += pos.quantity;
        }
    }

    void AddOwnedClientIdPrefix(std::string prefix) {
        if (prefix.empty()) {
            return;
        }
        std::lock_guard lock(mMutex);
        mOwnedPrefixes.insert(std::move(prefix));
    }

    // Records venue-confirmed fill quantities and terminal order states on
    // `mVenueProgress` (and `Seen` / `mUnanswered` when present) as soon as a
    // pushed execution arrives, even if it beats `PlaceOrder`'s return, so
    // GetEffectiveBalances does not reserve cash the venue already deducted.
    void NoteVenueExecution(const trading::ExecutionUpdate& update) {
        std::lock_guard lock(mMutex);
        if (update.fill) {
            const types::Fill& fill = *update.fill;
            if (!fill.order_id.empty() && fill.price.Sign() > 0 &&
                fill.quantity.Sign() > 0 && fill.fee.Sign() >= 0) {
                const types::Symbol norm =
                    ResolveOrderSymbolLocked(fill.symbol, fill.order_id);
                VenueProgress& prog =
                    TouchVenueProgressLocked(norm, fill.order_id);
                prog.side = fill.side;
                prog.side_known = true;
                NoteProgressFillLocked(prog, fill);
                if (auto it = FindOrder(mActive, norm, fill.order_id);
                    it != mActive.end()) {
                    prog.owned = true;
                    prog.side = it->second.meta.side;
                    if (it->second.meta.quantity.Sign() > 0) {
                        prog.order_qty =
                            std::max(prog.order_qty, it->second.meta.quantity);
                    }
                    SyncSeenFromProgressLocked(it->second);
                } else if (FindOrder(mKnown, norm, fill.order_id) !=
                               mKnown.end() ||
                           FindOrder(mAwaitingFill, norm, fill.order_id) !=
                               mAwaitingFill.end()) {
                    prog.owned = true;
                } else if (!mUnanswered.empty()) {
                    BindUnansweredVenueOrderLocked(norm, fill.side,
                                                   fill.client_order_id,
                                                   fill.order_id, prog);
                }
            }
        }
        if (update.order) {
            const types::OrderStatus& status = *update.order;
            if (!status.order_id.empty()) {
                const types::Symbol norm =
                    ResolveOrderSymbolLocked(status.symbol, status.order_id);
                VenueProgress& prog =
                    TouchVenueProgressLocked(norm, status.order_id);
                if (status.quantity.Sign() > 0) {
                    prog.order_qty = std::max(prog.order_qty, status.quantity);
                }
                if (status.filled_quantity.Sign() > 0) {
                    prog.status_filled =
                        std::max(prog.status_filled, status.filled_quantity);
                }
                if (status.state == types::OrderState::kFilled) {
                    prog.closed = true;
                    prog.closed_full = true;
                } else if (!types::IsActive(status.state)) {
                    prog.closed = true;
                }
                if (auto it = FindOrder(mActive, norm, status.order_id);
                    it != mActive.end()) {
                    prog.owned = true;
                    prog.side = it->second.meta.side;
                    prog.side_known = true;
                    if (it->second.meta.quantity.Sign() > 0) {
                        prog.order_qty =
                            std::max(prog.order_qty, it->second.meta.quantity);
                    }
                    SyncSeenFromProgressLocked(it->second);
                } else if (FindOrder(mKnown, norm, status.order_id) !=
                               mKnown.end() ||
                           FindOrder(mAwaitingFill, norm, status.order_id) !=
                               mAwaitingFill.end()) {
                    prog.owned = true;
                    if (!prog.side_known) {
                        prog.side = status.side;
                        prog.side_known = true;
                    }
                } else if (!mUnanswered.empty()) {
                    BindUnansweredVenueOrderLocked(norm, status.side,
                                                   status.client_order_id,
                                                   status.order_id, prog);
                }
            }
        }
    }

    Decimal VenueFilled(const types::Symbol& symbol,
                        const std::string& order_id) const {
        if (order_id.empty()) {
            return {};
        }
        std::lock_guard lock(mMutex);
        const types::Symbol norm = ResolveOrderSymbolLocked(symbol, order_id);
        const Decimal delivered = DeliveredFilledLocked(norm, order_id);
        const Decimal recent = RecentFillsLocked(norm, order_id).quantity;
        Decimal known = std::max(delivered, recent);
        Decimal cap{};
        if (const auto it = FindOrder(mActive, norm, order_id);
            it != mActive.end()) {
            known = std::max({known, it->second.filled, it->second.venue_filled,
                              it->second.venue_fill_qty});
            cap = it->second.meta.quantity;
        }
        if (const auto aw = FindOrder(mAwaitingFill, norm, order_id);
            aw != mAwaitingFill.end()) {
            known = std::max(
                {known, aw->second.quantity, aw->second.seen_quantity});
            if (cap.Sign() <= 0) {
                cap = aw->second.meta.quantity;
            }
        }
        if (const auto vp = FindOrder(mVenueProgress, norm, order_id);
            vp != mVenueProgress.end() && vp->second.owned) {
            known = std::max(known, vp->second.KnownFilled());
            if (cap.Sign() <= 0) {
                cap = vp->second.order_qty;
            }
        }
        if (cap.Sign() > 0) {
            known = std::min(known, cap);
        }
        return known;
    }

    std::optional<types::Symbol> SymbolForOrder(
        const std::string& order_id) const {
        if (order_id.empty()) {
            return std::nullopt;
        }
        std::lock_guard lock(mMutex);
        if (const auto it = FindOrder(mActive, {}, order_id);
            it != mActive.end() && !it->second.symbol.empty()) {
            return it->second.symbol;
        }
        if (const auto it = FindOrder(mKnown, {}, order_id);
            it != mKnown.end() && !it->second.symbol.empty()) {
            return it->second.symbol;
        }
        if (const auto it = FindOrder(mAwaitingFill, {}, order_id);
            it != mAwaitingFill.end() && !it->second.symbol.empty()) {
            return it->second.symbol;
        }
        return std::nullopt;
    }

    // Quote cash held back for open and unanswered buys, by quote asset.
    // `unpriced` names a quote asset with a buy no price is known for (a
    // market buy before any quote, bar or fill): its size in cash is unknown,
    // so the overlay treats all of that asset as spoken for until it resolves
    // rather than letting another slot spend it.
    struct QuoteReservations {
        std::map<std::string, Decimal> amounts;
        std::set<std::string> unpriced;
    };

    // With `only`, just the buys on those (normalized) symbols: one slot's
    // own reserve, R_i(Q).
    QuoteReservations ReservedQuoteCash(
        const std::set<types::Symbol>* only = nullptr) const {
        struct LogicalBuy {
            types::Symbol symbol;
            bool is_market = false;
            Decimal remaining_qty;
            std::optional<Decimal> fixed_price;
            std::optional<Decimal> fallback_ref;
            std::uint64_t seq = 0;
        };
        struct OcoGroupAcc {
            types::Symbol symbol;
            Decimal max_qty;
            Decimal sum_filled;
            std::optional<Decimal> max_price;
            std::uint64_t min_seq = 0;
            bool any_open = false;
        };

        std::vector<LogicalBuy> buys;
        std::string default_quote;
        PriceLookup price_lookup;
        {
            std::lock_guard lock(mMutex);
            default_quote = mDefaultQuoteAsset;
            price_lookup = mPriceLookup;

            std::map<std::string, std::size_t> oco_index;
            std::vector<OcoGroupAcc> oco_groups;
            std::vector<std::pair<bool, std::size_t>> sequence;

            const auto add_max_opt = [](std::optional<Decimal>& acc,
                                        const std::optional<Decimal>& cand) {
                if (cand && cand->Sign() > 0) {
                    acc = acc ? std::max(*acc, *cand) : *cand;
                }
            };

            const auto collect_meta = [&](const OrderMeta& meta,
                                          const Decimal& leg_filled,
                                          bool venue_closed) {
                if (meta.side != types::Side::kBuy ||
                    meta.quantity.Sign() <= 0) {
                    return;
                }
                std::string oco_key;
                if (meta.oco_group != 0) {
                    oco_key = "g:" + std::to_string(meta.oco_group);
                } else if (!meta.oco_id.empty()) {
                    oco_key = "id:" + meta.symbol + '\n' + meta.oco_id;
                }
                if (!oco_key.empty()) {
                    auto [it, inserted] =
                        oco_index.try_emplace(oco_key, oco_groups.size());
                    if (inserted) {
                        oco_groups.push_back(
                            OcoGroupAcc{meta.symbol, Decimal(), Decimal(),
                                        std::nullopt, 0, false});
                        sequence.emplace_back(true, it->second);
                    }
                    OcoGroupAcc& g = oco_groups[it->second];
                    if (g.symbol.empty()) {
                        g.symbol = meta.symbol;
                    }
                    g.sum_filled += std::max(Decimal(), leg_filled);
                    if (!venue_closed) {
                        g.any_open = true;
                        if (g.min_seq == 0 ||
                            (meta.placement_seq != 0 &&
                             meta.placement_seq < g.min_seq)) {
                            g.min_seq = meta.placement_seq;
                        }
                        g.max_qty = std::max(g.max_qty, meta.quantity);
                        add_max_opt(g.max_price, meta.oco_reserve_price);
                        add_max_opt(g.max_price, meta.limit_price);
                        add_max_opt(g.max_price, meta.stop_price);
                    }
                    return;
                }
                if (venue_closed) {
                    return;
                }
                const Decimal rem =
                    std::max(Decimal(), meta.quantity - leg_filled);
                if (rem.Sign() <= 0) {
                    return;
                }
                LogicalBuy lb;
                lb.symbol = meta.symbol;
                lb.remaining_qty = rem;
                lb.seq = meta.placement_seq;
                if (meta.type == types::OrderType::kLimit) {
                    lb.fixed_price = meta.limit_price;
                } else if (meta.type == types::OrderType::kStop) {
                    lb.fixed_price = meta.stop_price;
                } else if (meta.type == types::OrderType::kMarket) {
                    lb.is_market = true;
                    lb.fallback_ref = meta.reference_price
                                          ? meta.reference_price
                                          : meta.average_fill_price;
                } else {
                    lb.fixed_price =
                        meta.limit_price ? meta.limit_price : meta.stop_price;
                }
                sequence.emplace_back(false, buys.size());
                buys.push_back(std::move(lb));
            };

            std::map<types::Symbol, Decimal> undelivered_buy_filled;
            if (mAllowShort) {
                for (const auto& [vp_key, prog] : mVenueProgress) {
                    (void)vp_key;
                    if (!prog.owned || !prog.side_known ||
                        prog.side != types::Side::kBuy || prog.symbol.empty()) {
                        continue;
                    }
                    const Decimal known = prog.KnownFilled();
                    const Decimal deliv =
                        DeliveredFilledLocked(prog.symbol, prog.order_id);
                    if (known > deliv) {
                        undelivered_buy_filled[NormSymbol(prog.symbol)] +=
                            known - deliv;
                    }
                }
            }
            for (const auto& [key, seen] : mActive) {
                (void)key;
                if (seen.synthetic_id != 0 || !types::IsActive(seen.state)) {
                    continue;
                }
                const Decimal delivered =
                    DeliveredFilledLocked(seen.symbol, seen.order_id);
                Decimal filled = std::max({seen.filled, seen.venue_filled,
                                           seen.venue_fill_qty, delivered});
                if (const auto vp =
                        FindOrder(mVenueProgress, seen.symbol, seen.order_id);
                    vp != mVenueProgress.end()) {
                    filled = std::max(filled, vp->second.KnownFilled());
                }
                if (seen.meta.quantity.Sign() > 0) {
                    filled = std::min(filled, seen.meta.quantity);
                }
                if (only && !only->contains(NormSymbol(seen.meta.symbol))) {
                    continue;
                }
                collect_meta(seen.meta, filled, seen.venue_closed);
            }
            for (const auto& [id, entry] : mUnanswered) {
                (void)id;
                if (entry.synthetic_id != 0) {
                    continue;
                }
                for (const auto& leg : entry.legs) {
                    if (leg.resolved || (only && !only->contains(NormSymbol(
                                                     leg.meta.symbol)))) {
                        continue;
                    }
                    const std::string& oid = !leg.meta.order_id.empty()
                                                 ? leg.meta.order_id
                                                 : leg.venue_order_id;
                    Decimal filled = oid.empty() ? Decimal()
                                                 : DeliveredFilledLocked(
                                                       leg.meta.symbol, oid);
                    bool closed = false;
                    if (!oid.empty()) {
                        if (const auto vp =
                                FindOrder(mVenueProgress, leg.meta.symbol, oid);
                            vp != mVenueProgress.end()) {
                            filled = std::max(filled, vp->second.KnownFilled());
                            closed = vp->second.closed ||
                                     (leg.meta.quantity.Sign() > 0 &&
                                      filled >= leg.meta.quantity);
                        }
                    }
                    if (leg.meta.quantity.Sign() > 0) {
                        filled = std::min(filled, leg.meta.quantity);
                    }
                    collect_meta(leg.meta, filled, closed);
                }
            }

            std::vector<LogicalBuy> ordered;
            ordered.reserve(sequence.size());
            for (const auto& [is_oco, idx] : sequence) {
                if (is_oco) {
                    const OcoGroupAcc& g = oco_groups[idx];
                    if (!g.any_open) {
                        continue;
                    }
                    const Decimal rem =
                        std::max(Decimal(), g.max_qty - g.sum_filled);
                    if (rem.Sign() > 0) {
                        ordered.push_back(LogicalBuy{g.symbol, false, rem,
                                                     g.max_price, std::nullopt,
                                                     g.min_seq});
                    }
                } else {
                    ordered.push_back(std::move(buys[idx]));
                }
            }

            if (mAllowShort && !ordered.empty()) {
                std::ranges::stable_sort(ordered, {}, &LogicalBuy::seq);
                std::map<types::Symbol, Decimal> short_room;
                for (const auto& item : ordered) {
                    const types::Symbol item_sym = NormSymbol(item.symbol);
                    if (short_room.contains(item_sym)) {
                        continue;
                    }
                    Decimal net;
                    if (const auto s = mStartingHeld.find(item_sym);
                        s != mStartingHeld.end()) {
                        net += s->second;
                    }
                    if (const auto d = mDeliveredHeld.find(item_sym);
                        d != mDeliveredHeld.end()) {
                        net += d->second;
                    }
                    if (const auto u = undelivered_buy_filled.find(item_sym);
                        u != undelivered_buy_filled.end()) {
                        net += u->second;
                    }
                    short_room[item_sym] = net.Sign() < 0 ? -net : Decimal();
                }
                buys.clear();
                for (auto& item : ordered) {
                    Decimal& room = short_room[NormSymbol(item.symbol)];
                    if (room.Sign() > 0) {
                        const Decimal covered =
                            std::min(item.remaining_qty, room);
                        item.remaining_qty -= covered;
                        room -= covered;
                    }
                    if (item.remaining_qty.Sign() > 0) {
                        buys.push_back(std::move(item));
                    }
                }
            } else {
                buys = std::move(ordered);
            }
        }

        QuoteReservations reserved;
        if (buys.empty()) {
            return reserved;
        }
        std::map<types::Symbol, std::optional<Decimal>> looked_up;
        for (const auto& buy : buys) {
            std::optional<Decimal> price;
            if (buy.is_market) {
                auto [it, inserted] = looked_up.try_emplace(buy.symbol);
                if (inserted && price_lookup) {
                    it->second = price_lookup(buy.symbol);
                }
                price = (it->second && it->second->Sign() > 0)
                            ? it->second
                            : buy.fallback_ref;
            } else {
                price = buy.fixed_price;
            }
            const std::string quote = QuoteAsset(buy.symbol, default_quote);
            if (quote.empty()) {
                continue;
            }
            if (!price || price->Sign() <= 0) {
                reserved.unpriced.insert(quote);
                continue;
            }
            reserved.amounts[quote] += buy.remaining_qty * (*price);
        }
        return reserved;
    }

    types::Result<std::vector<types::Balance>> GetEffectiveBalances() {
        // Reserves first: a buy that fills between the two reads is then
        // both still reserved and already paid for (free cash under-counted
        // until the next read), never neither (over-counted).
        const auto reserved = ReservedQuoteCash();
        auto balances = mVenue->GetBalances();
        if (!balances) {
            return balances;
        }
        if (reserved.amounts.empty() && reserved.unpriced.empty()) {
            return balances;
        }
        for (auto& bal : *balances) {
            if (reserved.unpriced.contains(bal.asset)) {
                bal.available = Decimal();
                bal.locked = std::max(bal.locked, bal.total);
                continue;
            }
            const auto it = reserved.amounts.find(bal.asset);
            if (it == reserved.amounts.end() || it->second.Sign() <= 0) {
                continue;
            }
            const Decimal uncapped =
                std::max(Decimal(), bal.total - it->second);
            const Decimal a_eff = std::min(bal.available, uncapped);
            bal.available = a_eff;
            bal.locked =
                std::max(bal.locked, std::max(Decimal(), bal.total - a_eff));
        }
        return balances;
    }

    // The symbol of an order this tracker knows (active or awaiting an
    // answer), by venue order ID.
    std::optional<types::Symbol> KnownSymbolOf(
        const std::string& order_id) const {
        if (order_id.empty()) {
            return std::nullopt;
        }
        std::lock_guard lock(mMutex);
        for (const auto& [key, seen] : mActive) {
            (void)key;
            if (seen.order_id == order_id) {
                return seen.symbol;
            }
        }
        for (const auto& [id, entry] : mUnanswered) {
            (void)id;
            for (const auto& leg : entry.legs) {
                if (leg.meta.order_id == order_id) {
                    return leg.meta.symbol;
                }
            }
        }
        return std::nullopt;
    }

    bool IsEntryHeld(const types::Symbol& symbol) const {
        const types::Symbol norm = NormSymbol(symbol);
        std::lock_guard lock(mMutex);
        const auto it = mHeldEntries.find(norm);
        return it != mHeldEntries.end() && !it->second.empty();
    }

    std::string_view Name() const override { return mVenue->Name(); }
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        trading::ClearLastPendingPlacement(this);
        BeforeOrder();
        const types::Symbol norm = NormSymbol(request.symbol);
        if (auto allowed = CheckEntryHold(norm, request.side, request.quantity);
            !allowed) {
            return std::unexpected(allowed.error());
        }
        const std::optional<Decimal> ref_price =
            request.side == types::Side::kBuy ? LookupPrice(norm)
                                              : std::nullopt;
        if (!request.client_order_id.empty()) {
            mOrders->RememberClientId(request.client_order_id);
        }
        auto ack = mVenue->PlaceOrder(request);
        if (!ack) {
            if (!trading::IsAckMismatch(ack.error()) &&
                ack.error().MayHaveTakenEffect()) {
                types::OrderRequest norm_req = request;
                norm_req.symbol = norm;
                std::optional<trading::PendingPlacement> pending =
                    mVenue->ReportsPendingPlacements()
                        ? mVenue->LastPendingPlacement()
                        : std::optional<trading::PendingPlacement>(
                              trading::BuildPendingPlacement(norm_req,
                                                             mClock()));
                if (pending) {
                    RecordUnanswered(std::move(*pending), ack.error(), false,
                                     ref_price, std::nullopt);
                }
            }
            return ack;
        }
        if (ack->order_id.empty()) {
            return ack;
        }
        mOrders->RememberOrder(ack->order_id, norm);
        const std::string key = OrderKey(norm, ack->order_id);
        const types::Timestamp local_now = mClock();
        const types::Timestamp placed_at =
            ack->time != types::Timestamp{} ? ack->time : local_now;
        OrderMeta meta;
        meta.order_id = ack->order_id;
        meta.client_order_id = !ack->client_order_id.empty()
                                   ? ack->client_order_id
                                   : request.client_order_id;
        meta.symbol = norm;
        meta.side = request.side;
        meta.type = request.type;
        meta.time_in_force = request.time_in_force;
        meta.quantity = request.quantity;
        meta.limit_price = request.limit_price;
        meta.stop_price = request.stop_price;
        meta.reference_price = ref_price;
        meta.created_time = placed_at;
        OrderCallback on_order;
        {
            std::lock_guard lock(mMutex);
            meta.placement_seq = ++mNextPlacementSeq;
            RememberKnownLocked(key, norm, request.quantity, local_now);
            NoteMetaInProgressLocked(meta, ack->state, Decimal());
            if (types::IsActive(ack->state)) {
                mActive[key] = Seen{ack->order_id,  norm, ack->state, Decimal(),
                                    false,          0,    0,          false,
                                    std::move(meta)};
                SyncSeenFromProgressLocked(mActive[key]);
            } else if (ack->state == types::OrderState::kFilled) {
                const RecentFills recent =
                    RecentFillsLocked(norm, ack->order_id);
                const bool fulfilled =
                    recent.complete ||
                    (request.quantity.Sign() <= 0
                         ? recent.quantity.Sign() > 0
                         : recent.quantity >= request.quantity);
                if (!fulfilled) {
                    mAwaitingFill.try_emplace(
                        key, AwaitingFill{ack->order_id, norm, request.quantity,
                                          recent.quantity, recent.ids, 0, false,
                                          std::move(meta)});
                }
            }
            on_order = mOnOrder;
        }
        if (on_order) {
            types::RecordedOrder recorded;
            recorded.venue = std::string(mVenue->Name());
            recorded.order_id = ack->order_id;
            recorded.client_order_id = !ack->client_order_id.empty()
                                           ? ack->client_order_id
                                           : request.client_order_id;
            recorded.symbol = norm;
            recorded.side = request.side;
            recorded.type = request.type;
            recorded.placed_at = placed_at;
            on_order(recorded);
        }
        return ack;
    }
    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override {
        trading::ClearLastPendingPlacement(this);
        BeforeOrder();
        const types::Symbol norm = NormSymbol(request.symbol);
        if (auto allowed = CheckEntryHold(norm, request.side, request.quantity);
            !allowed) {
            return std::unexpected(allowed.error());
        }
        const std::optional<Decimal> oco_reserve =
            request.side == types::Side::kBuy
                ? std::optional<Decimal>(
                      std::max(request.limit_price, request.stop_price))
                : std::nullopt;
        auto ack = mVenue->PlaceOco(request);
        if (!ack) {
            if (!trading::IsAckMismatch(ack.error()) &&
                ack.error().MayHaveTakenEffect()) {
                types::OcoRequest norm_req = request;
                norm_req.symbol = norm;
                std::optional<trading::PendingPlacement> pending =
                    mVenue->ReportsPendingPlacements()
                        ? mVenue->LastPendingPlacement()
                        : std::optional<trading::PendingPlacement>(
                              trading::BuildPendingOcoPlacement(norm_req,
                                                                mClock()));
                if (pending) {
                    RecordUnanswered(std::move(*pending), ack.error(), true,
                                     std::nullopt, oco_reserve);
                }
            }
            return ack;
        }
        if (!ack->limit.order_id.empty()) {
            mOrders->RememberOrder(ack->limit.order_id, norm);
        }
        if (!ack->stop.order_id.empty()) {
            mOrders->RememberOrder(ack->stop.order_id, norm);
        }
        const types::Timestamp now = mClock();
        const std::pair<const types::OrderAcknowledgement*, types::OrderType>
            legs[] = {{&ack->limit, types::OrderType::kLimit},
                      {&ack->stop, types::OrderType::kStop}};
        OrderCallback on_order;
        {
            std::lock_guard lock(mMutex);
            const std::uint64_t oco_group = ++mNextOcoGroup;
            const std::uint64_t placement_seq = ++mNextPlacementSeq;
            for (const auto& [leg, type] : legs) {
                if (leg->order_id.empty()) {
                    continue;
                }
                const std::string key = OrderKey(norm, leg->order_id);
                RememberKnownLocked(key, norm, request.quantity, now);
                OrderMeta meta;
                meta.order_id = leg->order_id;
                meta.client_order_id = leg->client_order_id;
                meta.symbol = norm;
                meta.side = request.side;
                meta.type = type;
                meta.time_in_force = types::TimeInForce::kGtc;
                meta.quantity = request.quantity;
                if (type == types::OrderType::kLimit) {
                    meta.limit_price = request.limit_price;
                } else {
                    meta.stop_price = request.stop_price;
                }
                meta.oco_reserve_price = oco_reserve;
                meta.oco_group = oco_group;
                meta.placement_seq = placement_seq;
                meta.created_time =
                    leg->time != types::Timestamp{} ? leg->time : now;
                NoteMetaInProgressLocked(meta, leg->state, Decimal());
                if (types::IsActive(leg->state)) {
                    mActive[key] =
                        Seen{leg->order_id,  norm, leg->state, Decimal(),
                             false,          0,    0,          false,
                             std::move(meta)};
                    SyncSeenFromProgressLocked(mActive[key]);
                } else if (leg->state == types::OrderState::kFilled) {
                    const RecentFills recent =
                        RecentFillsLocked(norm, leg->order_id);
                    const bool fulfilled =
                        recent.complete ||
                        (request.quantity.Sign() <= 0
                             ? recent.quantity.Sign() > 0
                             : recent.quantity >= request.quantity);
                    if (!fulfilled) {
                        mAwaitingFill.try_emplace(
                            key,
                            AwaitingFill{leg->order_id, norm, request.quantity,
                                         recent.quantity, recent.ids, 0, false,
                                         std::move(meta)});
                    }
                }
            }
            on_order = mOnOrder;
        }
        if (on_order) {
            const std::string venue_name(mVenue->Name());
            for (const auto& [leg, type] : legs) {
                if (leg->order_id.empty()) {
                    continue;
                }
                types::RecordedOrder recorded;
                recorded.venue = venue_name;
                recorded.order_id = leg->order_id;
                recorded.client_order_id = leg->client_order_id;
                recorded.symbol = norm;
                recorded.side = request.side;
                recorded.type = type;
                recorded.placed_at =
                    leg->time != types::Timestamp{} ? leg->time : now;
                on_order(recorded);
            }
        }
        return ack;
    }
    types::Result<trading::CancelOutcome> CancelOrder(
        const std::string& order_id) override {
        auto res = mVenue->CancelOrder(order_id);
        if (res && (*res == trading::CancelOutcome::kCancelled ||
                    *res == trading::CancelOutcome::kAlreadyClosed ||
                    *res == trading::CancelOutcome::kAlreadyFilled)) {
            std::lock_guard lock(mMutex);
            MarkVenueClosedLocked(order_id);
        }
        return res;
    }
    types::Result<std::vector<std::string>> CancelAll() override {
        auto res = mVenue->CancelAll();
        if (res) {
            std::lock_guard lock(mMutex);
            // Only what the venue says it cancelled: an order it skipped or
            // failed to cancel still rests and keeps its reserve until an
            // update or poll closes it.
            for (const auto& id : *res) {
                MarkVenueClosedLocked(id);
            }
        }
        return res;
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
    types::Result<std::vector<types::Position>> GetPositions() override {
        return mVenue->GetPositions();
    }
    types::Result<std::vector<types::Balance>> GetBalances() override {
        return mVenue->GetBalances();
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        trading::ExecutionCallback callback) override {
        return mVenue->StreamExecutions(std::move(callback));
    }
    bool HasSharedAccountFills() const override {
        return mVenue->HasSharedAccountFills();
    }
    std::string ClientOrderIdPrefix() const override {
        return mVenue->ClientOrderIdPrefix();
    }
    bool OwnsClientOrderId(std::string_view client_order_id) const override {
        if (mVenue->OwnsClientOrderId(client_order_id)) {
            return true;
        }
        if (client_order_id.empty()) {
            return false;
        }
        std::lock_guard lock(mMutex);
        return std::ranges::any_of(
            mOwnedPrefixes, [client_order_id](const std::string& prefix) {
                return client_order_id.starts_with(prefix);
            });
    }
    bool ReportsPendingPlacements() const override { return true; }
    std::optional<trading::PendingPlacement> LastPendingPlacement()
        const override {
        return trading::GetLastPendingPlacement(this);
    }
    types::Result<trading::PendingLookupResult> LookupUnansweredForPoll(
        const trading::PendingPlacement& pending) {
        const std::size_t expected_legs =
            std::max<std::size_t>(pending.legs.size(), 1);
        if (pending.id != 0) {
            const auto claimed = mOrders->FindClaimedByPlacement(pending.id);
            if (claimed.size() >= expected_legs) {
                return LookupClaimedLegs(claimed);
            }
        }
        return mVenue->LookupPendingPlacement(pending);
    }
    types::Result<trading::PendingLookupResult> LookupPendingPlacement(
        const trading::PendingPlacement& pending) override {
        if (pending.id == 0) {
            return mVenue->LookupPendingPlacement(pending);
        }
        const std::size_t expected_legs =
            std::max<std::size_t>(pending.legs.size(), 1);
        const auto already_claimed =
            mOrders->FindClaimedByPlacement(pending.id);
        if (already_claimed.size() >= expected_legs) {
            auto res = LookupClaimedLegs(already_claimed);
            if (res && !res->found.empty()) {
                std::vector<std::pair<types::Symbol, std::uint64_t>> releases;
                ReleaseHoldCallback on_release;
                {
                    std::lock_guard lock(mMutex);
                    mUnanswered.erase(pending.id);
                    DrainPlacementHoldLocked(pending.id, pending.symbol,
                                             releases);
                    on_release = mOnReleaseHold;
                }
                if (on_release) {
                    for (const auto& [sym, pid] : releases) {
                        on_release(sym, pid);
                    }
                }
            }
            return res;
        }
        auto res = mVenue->LookupPendingPlacement(pending);
        if (!res || res->found.empty()) {
            return res;
        }
        std::vector<types::RecordedOrder> to_record;
        OrderCallback on_order;
        std::vector<std::pair<types::Symbol, std::uint64_t>> releases;
        ReleaseHoldCallback on_release;
        LogContext log_copy;
        types::Symbol hold_sym;
        std::string summary;
        bool logged = false;
        const std::string venue_name(mVenue->Name());
        {
            std::lock_guard lock(mMutex);
            auto u_it = mUnanswered.find(pending.id);
            if (u_it != mUnanswered.end()) {
                hold_sym = u_it->second.pending.symbol;
                bool claimed_any = false;
                bool any_filled = false;
                for (std::size_t i = 0; i < res->found.size(); ++i) {
                    types::OrderStatus& status = res->found[i];
                    if (status.order_id.empty()) {
                        continue;
                    }
                    std::size_t leg_idx = i;
                    if (u_it->second.legs.size() == 2) {
                        if (status.type == types::OrderType::kStop) {
                            leg_idx = 1;
                        } else if (status.type == types::OrderType::kLimit) {
                            leg_idx = 0;
                        }
                    }
                    if (leg_idx >= u_it->second.legs.size()) {
                        leg_idx = 0;
                    }
                    auto& leg = u_it->second.legs[leg_idx];
                    const types::Symbol norm = !status.symbol.empty()
                                                   ? NormSymbol(status.symbol)
                                                   : leg.meta.symbol;
                    status.symbol = norm;
                    if (status.client_order_id.empty() &&
                        !leg.meta.client_order_id.empty()) {
                        status.client_order_id = leg.meta.client_order_id;
                    }
                    if (leg.resolved) {
                        continue;
                    }
                    leg.resolved = true;
                    claimed_any = true;
                    if (status.state == types::OrderState::kFilled) {
                        any_filled = true;
                    }
                    mOrders->ClaimPending(pending.id, leg_idx, status.order_id,
                                          norm);
                    MergeStatusIntoMeta(leg.meta, status);
                    const std::string key = OrderKey(norm, status.order_id);
                    RememberKnownLocked(key, norm, leg.meta.quantity,
                                        u_it->second.pending.placed_at);
                    if (mOnOrder) {
                        types::RecordedOrder rec;
                        rec.venue = venue_name;
                        rec.order_id = status.order_id;
                        rec.client_order_id = leg.meta.client_order_id;
                        rec.symbol = norm;
                        rec.side = leg.meta.side;
                        rec.type = leg.meta.type;
                        rec.placed_at =
                            leg.meta.created_time != types::Timestamp{}
                                ? leg.meta.created_time
                                : mClock();
                        to_record.push_back(std::move(rec));
                    }
                    NoteMetaInProgressLocked(leg.meta, status.state,
                                             status.filled_quantity);
                    if (types::IsActive(status.state)) {
                        AssignActivePreservingVenueLocked(
                            key, Seen{status.order_id, norm, status.state,
                                      status.filled_quantity, false, 0, 0,
                                      false, leg.meta});
                    } else if (status.state == types::OrderState::kFilled) {
                        const RecentFills recent =
                            RecentFillsLocked(norm, status.order_id);
                        const Decimal expected_qty =
                            status.filled_quantity.Sign() > 0
                                ? status.filled_quantity
                                : leg.meta.quantity;
                        const bool fulfilled =
                            recent.complete ||
                            (expected_qty.Sign() <= 0
                                 ? recent.quantity.Sign() > 0
                                 : recent.quantity >= expected_qty);
                        if (!fulfilled) {
                            mAwaitingFill.try_emplace(
                                key,
                                AwaitingFill{status.order_id, norm,
                                             expected_qty, recent.quantity,
                                             recent.ids, 0, false, leg.meta});
                        }
                    }
                    if (!summary.empty()) {
                        summary += ", ";
                    }
                    summary += status.order_id + " (" +
                               std::string(types::ToString(status.state)) + ")";
                }
                const bool all_resolved = std::ranges::all_of(
                    u_it->second.legs,
                    [](const UnansweredLeg& l) { return l.resolved; });
                const bool done =
                    all_resolved || (u_it->second.pending.is_oco && any_filled);
                if (claimed_any) {
                    on_order = mOnOrder;
                    log_copy = mLog;
                    logged = done;
                }
                if (done) {
                    on_release = mOnReleaseHold;
                    mUnanswered.erase(u_it);
                    DrainPlacementHoldLocked(pending.id, hold_sym, releases);
                }
            } else if (mOrders->FindClaimedByPlacement(pending.id).size() >=
                       expected_legs) {
                DrainPlacementHoldLocked(pending.id, pending.symbol, releases);
                on_release = mOnReleaseHold;
            }
        }
        if (logged) {
            log_copy.Warn(
                "unanswered order on {} found on the venue: {}; releasing "
                "entry hold",
                hold_sym, summary);
        }
        if (on_order) {
            for (const auto& rec : to_record) {
                on_order(rec);
            }
        }
        if (on_release) {
            for (const auto& [sym, pid] : releases) {
                on_release(sym, pid);
            }
        }
        return res;
    }
    void ClaimPendingOrder(const std::string& order_id,
                           const std::string& client_order_id = {},
                           const std::string& oco_id = {}) override {
        mVenue->ClaimPendingOrder(order_id, client_order_id, oco_id);
    }
    bool ClosingPosition(const types::Symbol& symbol) const override {
        return mVenue->ClosingPosition(symbol);
    }

    // Enqueues a real polled `status` when it is ahead of what was last seen
    // for an active tracked order; updates `Seen` on delivery in TakePolled.
    bool QueuePolled(const types::OrderStatus& status, PollGuard& guard) {
        std::lock_guard lock(mMutex);
        auto it = FindOrder(mActive, status.symbol, status.order_id);
        if (it == mActive.end() || it->second.synthetic_id != 0 ||
            !Ahead(it->second, status)) {
            return false;
        }
        NoteMetaInProgressLocked(it->second.meta, status.state,
                                 status.filled_quantity);
        SyncSeenFromProgressLocked(it->second);
        mQueuedPolled[it->first].push_back(0);
        guard.mEntries.push_back(RollbackEntry{it->first, 0, std::nullopt});
        return true;
    }
    // The orders last seen active, keyed by `(symbol, order_id)`.
    std::map<std::string, Seen> Active() const {
        std::lock_guard lock(mMutex);
        std::map<std::string, Seen> out;
        for (const auto& [key, seen] : mActive) {
            if (seen.synthetic_id == 0 &&
                (types::IsActive(seen.state) || !seen.pending_initial)) {
                out.emplace(key, seen);
            }
        }
        return out;
    }
    bool HasAwaitingFill() const {
        std::lock_guard lock(mMutex);
        return !mAwaitingFill.empty() || !mUnanswered.empty();
    }
    std::vector<UnansweredPollItem> PendingUnanswered() const {
        std::lock_guard lock(mMutex);
        std::vector<UnansweredPollItem> out;
        for (const auto& [id, entry] : mUnanswered) {
            (void)id;
            if (entry.synthetic_id == 0) {
                out.push_back(UnansweredPollItem{entry.pending, entry.polls});
            }
        }
        return out;
    }
    bool ResolveUnanswered(std::uint64_t placement_id,
                           const std::vector<types::OrderStatus>& found_legs,
                           PollGuard& guard,
                           std::vector<types::OrderStatus>& changed) {
        const bool any_valid = std::ranges::any_of(
            found_legs,
            [](const types::OrderStatus& s) { return !s.order_id.empty(); });
        if (!any_valid) {
            return false;
        }
        std::vector<types::RecordedOrder> to_record;
        OrderCallback on_order;
        const std::string venue_name(mVenue->Name());
        {
            std::lock_guard lock(mMutex);
            auto u_it = mUnanswered.find(placement_id);
            if (u_it == mUnanswered.end() || u_it->second.synthetic_id != 0) {
                return false;
            }
            UnansweredEntry saved_entry = u_it->second;
            types::Symbol hold_sym = u_it->second.pending.symbol;
            std::string last_new_key;
            bool any_filled = false;
            for (std::size_t i = 0; i < found_legs.size(); ++i) {
                types::OrderStatus status = found_legs[i];
                if (status.order_id.empty()) {
                    continue;
                }
                std::size_t leg_idx = i;
                if (u_it->second.legs.size() == 2) {
                    if (status.type == types::OrderType::kStop) {
                        leg_idx = 1;
                    } else if (status.type == types::OrderType::kLimit) {
                        leg_idx = 0;
                    }
                }
                if (leg_idx >= u_it->second.legs.size()) {
                    leg_idx = 0;
                }
                auto& leg = u_it->second.legs[leg_idx];
                if (leg.resolved) {
                    continue;
                }
                leg.resolved = true;
                if (status.state == types::OrderState::kFilled) {
                    any_filled = true;
                }
                const types::Symbol norm = !status.symbol.empty()
                                               ? NormSymbol(status.symbol)
                                               : leg.meta.symbol;
                status.symbol = norm;
                if (status.client_order_id.empty() &&
                    !leg.meta.client_order_id.empty()) {
                    status.client_order_id = leg.meta.client_order_id;
                }
                mOrders->ClaimPending(placement_id, leg_idx, status.order_id,
                                      norm);
                MergeStatusIntoMeta(leg.meta, status);
                const std::string key = OrderKey(norm, status.order_id);
                const bool had_active = mActive.contains(key);
                const bool had_awaiting = mAwaitingFill.contains(key);
                RememberKnownLocked(key, norm, leg.meta.quantity,
                                    u_it->second.pending.placed_at);
                if (mOnOrder) {
                    types::RecordedOrder rec;
                    rec.venue = venue_name;
                    rec.order_id = status.order_id;
                    rec.client_order_id = leg.meta.client_order_id;
                    rec.symbol = norm;
                    rec.side = leg.meta.side;
                    rec.type = leg.meta.type;
                    rec.placed_at = leg.meta.created_time != types::Timestamp{}
                                        ? leg.meta.created_time
                                        : mClock();
                    to_record.push_back(std::move(rec));
                }
                if (status.state == types::OrderState::kFilled) {
                    const RecentFills recent =
                        RecentFillsLocked(norm, status.order_id);
                    const Decimal expected_qty =
                        status.filled_quantity.Sign() > 0
                            ? status.filled_quantity
                            : leg.meta.quantity;
                    const bool fulfilled =
                        recent.complete ||
                        (expected_qty.Sign() <= 0
                             ? recent.quantity.Sign() > 0
                             : recent.quantity >= expected_qty);
                    if (!fulfilled) {
                        mAwaitingFill.try_emplace(
                            key, AwaitingFill{status.order_id, norm,
                                              expected_qty, recent.quantity,
                                              recent.ids, 0, false, leg.meta});
                    }
                }
                const bool added_awaiting =
                    !had_awaiting && mAwaitingFill.contains(key);
                NoteMetaInProgressLocked(leg.meta, status.state,
                                         status.filled_quantity);
                AssignActivePreservingVenueLocked(
                    key, Seen{status.order_id, norm, types::OrderState::kNew,
                              Decimal(), true, 0, 0, false, leg.meta,
                              !types::IsActive(status.state),
                              status.filled_quantity});
                mQueuedPolled[key].push_back(0);
                RollbackEntry rb;
                rb.key = key;
                rb.added_active = !had_active;
                rb.added_awaiting = added_awaiting;
                guard.mEntries.push_back(std::move(rb));
                last_new_key = key;
                changed.push_back(std::move(status));
            }
            if (last_new_key.empty()) {
                return false;
            }
            on_order = mOnOrder;
            guard.mEntries.back().saved_unanswered = std::move(saved_entry);
            const bool all_resolved = std::ranges::all_of(
                u_it->second.legs,
                [](const UnansweredLeg& l) { return l.resolved; });
            if (all_resolved || (u_it->second.pending.is_oco && any_filled)) {
                mUnanswered.erase(u_it);
                mHoldReleaseOnDelivery[last_new_key].emplace_back(hold_sym,
                                                                  placement_id);
                guard.mEntries.back().attached_hold =
                    std::make_pair(std::move(hold_sym), placement_id);
            }
        }
        if (on_order) {
            for (const auto& rec : to_record) {
                on_order(rec);
            }
        }
        return true;
    }
    std::optional<UnansweredStep> NoteUnansweredNotFound(
        std::uint64_t placement_id, std::size_t threshold, PollGuard& guard,
        types::OrderState terminal_state = types::OrderState::kExpired,
        const std::string& reason =
            "unanswered order was not found on the venue") {
        const std::size_t limit = std::max<std::size_t>(threshold, 1);
        std::lock_guard lock(mMutex);
        auto it = mUnanswered.find(placement_id);
        if (it == mUnanswered.end() || it->second.synthetic_id != 0) {
            return std::nullopt;
        }
        const std::size_t polls = ++it->second.polls;
        if (polls < limit) {
            return UnansweredStep{polls, {}};
        }
        const std::uint64_t tag = ++mNextSyntheticId;
        it->second.synthetic_id = tag;
        UnansweredStep out{polls, {}};
        std::vector<std::size_t> unresolved_indices;
        for (std::size_t i = 0; i < it->second.legs.size(); ++i) {
            if (!it->second.legs[i].resolved) {
                unresolved_indices.push_back(i);
            }
        }
        if (unresolved_indices.empty() && !it->second.legs.empty()) {
            unresolved_indices.push_back(0);
        }
        for (std::size_t idx = 0; idx < unresolved_indices.size(); ++idx) {
            const std::size_t leg_i = unresolved_indices[idx];
            types::OrderStatus terminal =
                SynthesizeExpiredLocked(it->second.legs[leg_i].meta, reason);
            terminal.state = terminal_state;
            terminal.order_id.clear();
            const bool is_last = idx + 1 == unresolved_indices.size();
            mQueuedUnanswered.push_back(
                QueuedUnanswered{placement_id, leg_i, tag, is_last});
            guard.mEntries.push_back(
                RollbackEntry{{}, tag, std::nullopt, placement_id});
            out.terminals.push_back(std::move(terminal));
        }
        return out;
    }
    void NoteFound(const types::Symbol& symbol, const std::string& order_id,
                   const types::OrderStatus& status) {
        std::lock_guard lock(mMutex);
        if (auto it = FindOrder(mActive, symbol, order_id);
            it != mActive.end() && it->second.synthetic_id == 0) {
            it->second.not_found_polls = 0;
            MergeStatusIntoMeta(it->second.meta, status);
        }
    }
    std::optional<MissingOrder> NoteNotFound(const types::Symbol& symbol,
                                             const std::string& order_id,
                                             std::size_t threshold,
                                             PollGuard& guard) {
        const std::size_t limit = std::max<std::size_t>(threshold, 1);
        std::lock_guard lock(mMutex);
        auto it = FindOrder(mActive, symbol, order_id);
        if (it == mActive.end() || it->second.synthetic_id != 0) {
            return std::nullopt;
        }
        const std::size_t polls = ++it->second.not_found_polls;
        if (polls < limit) {
            return MissingOrder{polls, std::nullopt};
        }
        const std::uint64_t tag = ++mNextSyntheticId;
        it->second.synthetic_id = tag;
        it->second.from_overdue_fill = false;
        mQueuedPolled[it->first].push_back(tag);
        guard.mEntries.push_back(RollbackEntry{it->first, tag, std::nullopt});
        return MissingOrder{
            polls, SynthesizeExpiredLocked(it->second.meta,
                                           "venue answered not found")};
    }
    // Records a pushed `status` for a tracked order and returns whether it is
    // ahead of what was last seen; a closed order is forgotten. A status
    // behind the last one seen is ignored, so the strategy never sees an order
    // go back.
    bool Note(const types::OrderStatus& status) {
        std::optional<types::RecordedOrder> to_record;
        OrderCallback on_order;
        std::vector<std::pair<types::Symbol, std::uint64_t>> releases;
        ReleaseHoldCallback on_release;
        bool notify = false;
        {
            std::unique_lock lock(mMutex);
            auto it = FindOrder(mActive, status.symbol, status.order_id);
            if (it == mActive.end() && !status.order_id.empty() &&
                !mUnanswered.empty()) {
                lock.unlock();
                const auto claimed = mOrders->TryClaimStatus(status, *mVenue);
                lock.lock();
                it = FindOrder(mActive, status.symbol, status.order_id);
                if (it == mActive.end()) {
                    std::optional<std::pair<std::uint64_t, std::size_t>> match;
                    if (claimed) {
                        match.emplace(claimed->placement_id,
                                      claimed->leg_index);
                    } else if (!mVenue->HasSharedAccountFills()) {
                        match = MatchUnansweredLocked(
                            NormSymbol(status.symbol), status.side,
                            status.client_order_id, status.order_id);
                    }
                    if (match) {
                        auto u_it = mUnanswered.find(match->first);
                        if (u_it != mUnanswered.end() &&
                            match->second < u_it->second.legs.size()) {
                            auto& leg = u_it->second.legs[match->second];
                            const types::Symbol norm =
                                !status.symbol.empty()
                                    ? NormSymbol(status.symbol)
                                    : leg.meta.symbol;
                            mOrders->ClaimPending(match->first, match->second,
                                                  status.order_id, norm);
                            MergeStatusIntoMeta(leg.meta, status);
                            const std::string key =
                                OrderKey(norm, status.order_id);
                            RememberKnownLocked(key, norm, leg.meta.quantity,
                                                u_it->second.pending.placed_at);
                            if (mOnOrder) {
                                types::RecordedOrder rec;
                                rec.venue = std::string(mVenue->Name());
                                rec.order_id = status.order_id;
                                rec.client_order_id = leg.meta.client_order_id;
                                rec.symbol = norm;
                                rec.side = leg.meta.side;
                                rec.type = leg.meta.type;
                                rec.placed_at =
                                    leg.meta.created_time != types::Timestamp{}
                                        ? leg.meta.created_time
                                        : mClock();
                                to_record = std::move(rec);
                                on_order = mOnOrder;
                            }
                            if (status.state == types::OrderState::kFilled) {
                                const RecentFills recent =
                                    RecentFillsLocked(norm, status.order_id);
                                const Decimal expected_qty =
                                    status.filled_quantity.Sign() > 0
                                        ? status.filled_quantity
                                        : leg.meta.quantity;
                                const bool fulfilled =
                                    recent.complete ||
                                    (expected_qty.Sign() <= 0
                                         ? recent.quantity.Sign() > 0
                                         : recent.quantity >= expected_qty);
                                if (!fulfilled) {
                                    mAwaitingFill.try_emplace(
                                        key, AwaitingFill{status.order_id, norm,
                                                          expected_qty,
                                                          recent.quantity,
                                                          recent.ids, 0, false,
                                                          leg.meta});
                                }
                            }
                            NoteMetaInProgressLocked(leg.meta, status.state,
                                                     status.filled_quantity);
                            AssignActivePreservingVenueLocked(
                                key, Seen{status.order_id, norm,
                                          types::OrderState::kNew, Decimal(),
                                          true, 0, 0, false, leg.meta});
                            leg.resolved = true;
                            const bool all_resolved = std::ranges::all_of(
                                u_it->second.legs, [](const UnansweredLeg& l) {
                                    return l.resolved;
                                });
                            if (all_resolved ||
                                status.state == types::OrderState::kFilled) {
                                const types::Symbol hold_sym =
                                    u_it->second.pending.symbol;
                                const std::uint64_t pid = match->first;
                                mUnanswered.erase(u_it);
                                ReleaseHoldLocked(hold_sym, pid);
                                releases.emplace_back(hold_sym, pid);
                                on_release = mOnReleaseHold;
                            }
                            it = mActive.find(key);
                        }
                    }
                }
            }
            if (it != mActive.end()) {
                if (it->second.from_overdue_fill &&
                    status.state == types::OrderState::kFilled) {
                    MergeStatusIntoMeta(it->second.meta, status);
                } else {
                    it->second.not_found_polls = 0;
                    MergeStatusIntoMeta(it->second.meta, status);
                    if (types::IsActive(status.state)) {
                        it->second.synthetic_id = 0;
                        it->second.from_overdue_fill = false;
                    }
                    if (Ahead(it->second, status)) {
                        NoteMetaInProgressLocked(it->second.meta, status.state,
                                                 status.filled_quantity);
                        if (types::IsActive(status.state)) {
                            const types::Symbol sym =
                                it->second.symbol.empty()
                                    ? NormSymbol(status.symbol)
                                    : it->second.symbol;
                            it->second.symbol = sym;
                            it->second.meta.symbol = sym;
                            it->second.state = status.state;
                            it->second.filled = status.filled_quantity;
                            it->second.pending_initial = false;
                            SyncSeenFromProgressLocked(it->second);
                        } else {
                            ReleaseCloseHoldsToVecLocked(it->first, releases);
                            on_release = mOnReleaseHold;
                            mActive.erase(it);
                        }
                        notify = true;
                    }
                }
            }
        }
        if (on_order && to_record) {
            on_order(*to_record);
        }
        if (on_release) {
            for (const auto& [sym, pid] : releases) {
                on_release(sym, pid);
            }
        }
        return notify;
    }
    // Records a polled `status` on delivery, refreshing `filled_quantity` from
    // delivered fills when ending a lost or overdue order.
    std::optional<types::OrderStatus> TakePolled(types::OrderStatus status) {
        std::vector<std::pair<types::Symbol, std::uint64_t>> releases;
        ReleaseHoldCallback on_release;
        std::optional<types::OrderStatus> delivered_out;
        {
            std::lock_guard lock(mMutex);
            on_release = mOnReleaseHold;
            if (status.order_id.empty()) {
                if (mQueuedUnanswered.empty()) {
                    return std::nullopt;
                }
                const QueuedUnanswered qu = mQueuedUnanswered.front();
                mQueuedUnanswered.pop_front();
                auto u_it = mUnanswered.find(qu.placement_id);
                const auto claimed_legs =
                    mOrders->FindClaimedByPlacement(qu.placement_id);
                const bool leg_claimed = std::ranges::any_of(
                    claimed_legs,
                    [&](const auto& c) { return c.leg_index == qu.leg_index; });
                if (u_it == mUnanswered.end() ||
                    u_it->second.synthetic_id != qu.tag || leg_claimed) {
                    if (u_it != mUnanswered.end() && qu.last_leg &&
                        u_it->second.synthetic_id == qu.tag) {
                        const types::Symbol sym = u_it->second.pending.symbol;
                        mUnanswered.erase(u_it);
                        ReleaseHoldLocked(sym, qu.placement_id);
                        releases.emplace_back(sym, qu.placement_id);
                    }
                    delivered_out = std::nullopt;
                } else {
                    if (qu.last_leg) {
                        const types::Symbol sym = u_it->second.pending.symbol;
                        mUnanswered.erase(u_it);
                        ReleaseHoldLocked(sym, qu.placement_id);
                        releases.emplace_back(sym, qu.placement_id);
                    }
                    delivered_out = std::move(status);
                }
            } else {
                const std::string key =
                    OrderKey(status.symbol, status.order_id);
                if (auto hr = mHoldReleaseOnDelivery.find(key);
                    hr != mHoldReleaseOnDelivery.end()) {
                    for (const auto& [sym, pid] : hr->second) {
                        ReleaseHoldLocked(sym, pid);
                        releases.emplace_back(sym, pid);
                    }
                    mHoldReleaseOnDelivery.erase(hr);
                }
                std::uint64_t tag = 0;
                if (auto q = FindOrder(mQueuedPolled, status.symbol,
                                       status.order_id);
                    q != mQueuedPolled.end() && !q->second.empty()) {
                    tag = q->second.front();
                    q->second.pop_front();
                    if (q->second.empty()) {
                        mQueuedPolled.erase(q);
                    }
                }
                auto it = FindOrder(mActive, status.symbol, status.order_id);
                if (it != mActive.end()) {
                    if (tag != 0) {
                        if (it->second.synthetic_id == tag) {
                            const Decimal deliv = DeliveredFilledLocked(
                                it->second.symbol, it->second.order_id);
                            const bool full_overdue =
                                it->second.from_overdue_fill &&
                                it->second.meta.quantity.Sign() > 0 &&
                                deliv >= it->second.meta.quantity;
                            ReleaseCloseHoldsToVecLocked(it->first, releases);
                            mActive.erase(it);
                            if (!full_overdue) {
                                status.filled_quantity = deliv;
                                delivered_out = std::move(status);
                            }
                        }
                    } else if (Ahead(it->second, status)) {
                        MergeStatusIntoMeta(it->second.meta, status);
                        NoteMetaInProgressLocked(it->second.meta, status.state,
                                                 status.filled_quantity);
                        if (types::IsActive(status.state)) {
                            const types::Symbol sym =
                                it->second.symbol.empty()
                                    ? NormSymbol(status.symbol)
                                    : it->second.symbol;
                            it->second.symbol = sym;
                            it->second.meta.symbol = sym;
                            it->second.state = status.state;
                            it->second.filled = status.filled_quantity;
                            it->second.pending_initial = false;
                            SyncSeenFromProgressLocked(it->second);
                        } else {
                            ReleaseCloseHoldsToVecLocked(it->first, releases);
                            mActive.erase(it);
                        }
                        delivered_out = std::move(status);
                    }
                }
            }
        }
        if (on_release) {
            for (const auto& [sym, pid] : releases) {
                on_release(sym, pid);
            }
        }
        return delivered_out;
    }
    void Track(const types::OrderStatus& status) {
        if (status.order_id.empty()) {
            return;
        }
        const types::Symbol norm = NormSymbol(status.symbol);
        const std::optional<Decimal> ref_price =
            (types::IsActive(status.state) && status.side == types::Side::kBuy)
                ? LookupPrice(norm)
                : std::nullopt;
        mOrders->RememberOrder(status.order_id, norm);
        if (!status.client_order_id.empty()) {
            mOrders->RememberClientId(status.client_order_id);
        }
        const std::string key = OrderKey(norm, status.order_id);
        const types::Timestamp created_at =
            status.created_time != types::Timestamp{} ? status.created_time
                                                      : mClock();
        std::lock_guard lock(mMutex);
        if (status.quantity.Sign() > 0) {
            RememberKnownLocked(key, norm, status.quantity, types::Timestamp{});
        }
        if (types::IsActive(status.state)) {
            OrderMeta meta;
            meta.order_id = status.order_id;
            meta.client_order_id = status.client_order_id;
            meta.oco_id = status.oco_id;
            meta.symbol = norm;
            meta.side = status.side;
            meta.type = status.type;
            meta.time_in_force = status.time_in_force;
            meta.quantity = status.quantity;
            meta.limit_price = status.limit_price;
            meta.stop_price = status.stop_price;
            meta.average_fill_price = status.average_fill_price;
            meta.reference_price = ref_price;
            meta.placement_seq = ++mNextPlacementSeq;
            meta.created_time = created_at;
            NoteMetaInProgressLocked(meta, status.state,
                                     status.filled_quantity);
            VenueProgress& prog =
                TouchVenueProgressLocked(norm, status.order_id);
            if (status.filled_quantity.Sign() > 0 &&
                prog.adopted_filled.IsZero() && prog.fill_ids.empty()) {
                prog.adopted_filled = status.filled_quantity;
                prog.adopted_at = status.updated_time;
            }
            auto [it, inserted] = mActive.try_emplace(
                key, Seen{status.order_id, norm, status.state,
                          status.filled_quantity, false, 0, 0, false,
                          std::move(meta)});
            (void)inserted;
            SyncSeenFromProgressLocked(it->second);
        }
    }

    // Called on each successful GetFills poll: records fills against kFilled
    // orders and increments the wait counter on those with no new fill.
    void NoteFillPoll(const std::vector<types::Fill>& fills) {
        std::lock_guard lock(mMutex);
        std::set<std::string> progressed;
        for (const auto& fill : fills) {
            if (!fill.order_id.empty() && fill.price.Sign() > 0 &&
                fill.quantity.Sign() >= 0 && fill.fee.Sign() >= 0) {
                const types::Symbol norm = NormSymbol(fill.symbol);
                RememberFillLocked(norm, fill, &progressed);
                if (!fill.fill_id.empty() && fill.quantity.Sign() > 0) {
                    const types::Symbol resolved_norm =
                        ResolveOrderSymbolLocked(norm, fill.order_id);
                    VenueProgress& prog =
                        TouchVenueProgressLocked(resolved_norm, fill.order_id);
                    prog.side = fill.side;
                    prog.side_known = true;
                    NoteProgressFillLocked(prog, fill);
                    if (auto it =
                            FindOrder(mActive, resolved_norm, fill.order_id);
                        it != mActive.end()) {
                        prog.owned = true;
                        prog.side = it->second.meta.side;
                        if (it->second.meta.quantity.Sign() > 0) {
                            prog.order_qty = std::max(prog.order_qty,
                                                      it->second.meta.quantity);
                        }
                        SyncSeenFromProgressLocked(it->second);
                    } else if (FindOrder(mKnown, resolved_norm,
                                         fill.order_id) != mKnown.end() ||
                               FindOrder(mAwaitingFill, resolved_norm,
                                         fill.order_id) !=
                                   mAwaitingFill.end()) {
                        prog.owned = true;
                    } else if (!mUnanswered.empty()) {
                        BindUnansweredVenueOrderLocked(resolved_norm, fill.side,
                                                       fill.client_order_id,
                                                       fill.order_id, prog);
                    }
                }
            }
        }
        for (auto& [key, awaiting] : mAwaitingFill) {
            if (!progressed.contains(key)) {
                ++awaiting.polls;
            }
        }
    }

    std::vector<OverdueOrder> TakeOverdueFilled(std::size_t threshold) {
        std::vector<OverdueOrder> out;
        if (threshold == 0) {
            return out;
        }
        std::lock_guard lock(mMutex);
        for (auto& [key, awaiting] : mAwaitingFill) {
            (void)key;
            if (awaiting.polls >= threshold && !awaiting.confirmed) {
                const bool first = !awaiting.warned;
                awaiting.warned = true;
                out.push_back(OverdueOrder{
                    awaiting.order_id, awaiting.symbol, awaiting.quantity,
                    awaiting.seen_quantity, awaiting.polls, first});
            }
        }
        return out;
    }

    // The venue confirmed an overdue order filled: keep waiting for its fills
    // rather than end it, since the strategy would then take a late fill for
    // an order it was told ended. True the first time.
    bool ConfirmOverdueFilled(const types::Symbol& symbol,
                              const std::string& order_id) {
        std::lock_guard lock(mMutex);
        auto it = FindOrder(mAwaitingFill, symbol, order_id);
        if (it == mAwaitingFill.end() || it->second.confirmed) {
            return false;
        }
        it->second.confirmed = true;
        return true;
    }

    bool ResolveOverdueFilled(const types::Symbol& symbol,
                              const std::string& order_id,
                              std::size_t threshold,
                              const types::OrderStatus& status) {
        std::lock_guard lock(mMutex);
        auto it = FindOrder(mAwaitingFill, symbol, order_id);
        if (it == mAwaitingFill.end() || it->second.polls < threshold) {
            return false;
        }
        OrderMeta meta = std::move(it->second.meta);
        mAwaitingFill.erase(it);
        MergeStatusIntoMeta(meta, status);
        const types::Symbol norm =
            symbol.empty() ? NormSymbol(status.symbol) : NormSymbol(symbol);
        meta.symbol = norm;
        if (meta.order_id.empty()) {
            meta.order_id = order_id;
        }
        const std::string key = OrderKey(norm, order_id);
        VenueProgress& prog = TouchVenueProgressLocked(norm, order_id);
        prog.owned = true;
        prog.side = meta.side;
        prog.side_known = true;
        if (meta.quantity.Sign() > 0) {
            prog.order_qty = std::max(prog.order_qty, meta.quantity);
        }
        prog.closed = !types::IsActive(status.state);
        prog.closed_full = status.state == types::OrderState::kFilled;
        prog.status_filled = std::max(Decimal(), status.filled_quantity);
        mActive[key] =
            Seen{order_id, norm, status.state, status.filled_quantity, true,
                 0,        0,    false,        std::move(meta)};
        SyncSeenFromProgressLocked(mActive[key]);
        return true;
    }

    std::optional<types::OrderStatus> EndOverdueFilled(
        const types::Symbol& symbol, const std::string& order_id,
        std::size_t threshold, std::string reason,
        const types::OrderStatus* looked, PollGuard& guard) {
        std::lock_guard lock(mMutex);
        auto it = FindOrder(mAwaitingFill, symbol, order_id);
        if (it == mAwaitingFill.end() || it->second.polls < threshold) {
            return std::nullopt;
        }
        AwaitingFill saved = it->second;
        OrderMeta meta = std::move(it->second.meta);
        mAwaitingFill.erase(it);
        if (looked) {
            MergeStatusIntoMeta(meta, *looked);
        }
        const types::Symbol norm =
            meta.symbol.empty() ? NormSymbol(symbol) : meta.symbol;
        const std::string resolved_id =
            meta.order_id.empty() ? order_id : meta.order_id;
        meta.symbol = norm;
        meta.order_id = resolved_id;
        types::OrderStatus terminal =
            SynthesizeExpiredLocked(meta, std::move(reason));
        const std::string key = OrderKey(norm, resolved_id);
        VenueProgress& prog = TouchVenueProgressLocked(norm, resolved_id);
        prog.closed = true;
        prog.closed_full = false;
        prog.status_filled = DeliveredFilledLocked(norm, resolved_id);
        const std::uint64_t tag = ++mNextSyntheticId;
        mActive[key] =
            Seen{resolved_id, norm, types::OrderState::kNew, Decimal(), true, 0,
                 tag,         true, std::move(meta)};
        mQueuedPolled[key].push_back(tag);
        guard.mEntries.push_back(RollbackEntry{key, tag, std::move(saved)});
        return terminal;
    }

    // Records a delivered fill against its known order; returns
    // (cumulative_filled, requested) once if cumulative fills exceed requested.
    std::optional<std::pair<Decimal, Decimal>> NoteDeliveredFill(
        const types::Fill& fill) {
        if (fill.order_id.empty()) {
            return std::nullopt;
        }
        const types::Symbol norm = NormSymbol(fill.symbol);
        const std::string base = BaseAsset(norm);
        std::optional<types::RecordedOrder> to_record;
        OrderCallback on_order;
        std::vector<std::pair<types::Symbol, std::uint64_t>> releases;
        ReleaseHoldCallback on_release;
        std::optional<std::pair<Decimal, Decimal>> overfill;
        {
            std::lock_guard lock(mMutex);
            if (fill.quantity.Sign() > 0) {
                const Decimal delta =
                    fill.side == types::Side::kBuy
                        ? ReceivedOnBuy(fill, base)
                        : -(fill.quantity +
                            (FeeInBase(fill, base) ? fill.fee : Decimal()));
                mDeliveredHeld[norm] += delta;
            }
            RememberFillLocked(norm, fill, nullptr);
            auto it = FindOrder(mKnown, norm, fill.order_id);
            if (it == mKnown.end()) {
                auto claimed = mOrders->FindClaimedByOrder(fill.order_id, norm);
                std::optional<std::pair<std::uint64_t, std::size_t>> match;
                if (claimed) {
                    match.emplace(claimed->placement_id, claimed->leg_index);
                } else {
                    match = MatchUnansweredLocked(
                        norm, fill.side, fill.client_order_id, fill.order_id);
                    if (match) {
                        mOrders->ClaimPending(match->first, match->second,
                                              fill.order_id, norm);
                        claimed =
                            mOrders->FindClaimedByOrder(fill.order_id, norm);
                    }
                }
                if (claimed) {
                    const std::string key = OrderKey(norm, fill.order_id);
                    const types::Timestamp local_placed =
                        claimed->placed_at != types::Timestamp{}
                            ? claimed->placed_at
                            : mClock();
                    RememberKnownLocked(key, norm, claimed->request.quantity,
                                        local_placed);
                    it = mKnown.find(key);
                    if (mOnOrder) {
                        types::RecordedOrder rec;
                        rec.venue = std::string(mVenue->Name());
                        rec.order_id = fill.order_id;
                        rec.client_order_id = !fill.client_order_id.empty()
                                                  ? fill.client_order_id
                                                  : claimed->client_order_id;
                        rec.symbol = norm;
                        rec.side = claimed->request.side;
                        rec.type = claimed->request.type;
                        rec.placed_at = claimed->placed_at != types::Timestamp{}
                                            ? claimed->placed_at
                                            : mClock();
                        to_record = std::move(rec);
                        on_order = mOnOrder;
                    }
                    OrderMeta meta;
                    meta.order_id = fill.order_id;
                    meta.client_order_id = !fill.client_order_id.empty()
                                               ? fill.client_order_id
                                               : claimed->client_order_id;
                    meta.symbol = norm;
                    meta.side = claimed->request.side;
                    meta.type = claimed->request.type;
                    meta.time_in_force = claimed->request.time_in_force;
                    meta.quantity = claimed->request.quantity;
                    meta.limit_price = claimed->request.limit_price;
                    meta.stop_price = claimed->request.stop_price;
                    meta.placement_seq = ++mNextPlacementSeq;
                    meta.created_time = claimed->placed_at;

                    const Decimal after_fill = fill.quantity;
                    const bool full = claimed->request.quantity.Sign() <= 0 ||
                                      after_fill >= claimed->request.quantity;
                    if (auto u_it = mUnanswered.find(claimed->placement_id);
                        u_it != mUnanswered.end()) {
                        const types::Symbol hold_sym =
                            u_it->second.pending.symbol;
                        const std::uint64_t pid = claimed->placement_id;
                        if (claimed->leg_index < u_it->second.legs.size()) {
                            auto& u_leg = u_it->second.legs[claimed->leg_index];
                            u_leg.resolved = true;
                            u_leg.meta.order_id = fill.order_id;
                            meta.reference_price = u_leg.meta.reference_price;
                            meta.oco_reserve_price =
                                u_leg.meta.oco_reserve_price;
                            meta.oco_group = u_leg.meta.oco_group;
                            if (u_leg.meta.placement_seq != 0) {
                                meta.placement_seq = u_leg.meta.placement_seq;
                            }
                        }
                        const bool all_resolved = std::ranges::all_of(
                            u_it->second.legs,
                            [](const UnansweredLeg& l) { return l.resolved; });
                        if (all_resolved ||
                            (u_it->second.pending.is_oco && full)) {
                            mUnanswered.erase(u_it);
                            if (full) {
                                ReleaseHoldLocked(hold_sym, pid);
                                releases.emplace_back(hold_sym, pid);
                                on_release = mOnReleaseHold;
                            } else {
                                mHoldReleaseOnClose[key].emplace_back(hold_sym,
                                                                      pid);
                            }
                        }
                    }
                    if (!full && FindOrder(mActive, norm, fill.order_id) ==
                                     mActive.end()) {
                        mActive[key] = Seen{fill.order_id,
                                            norm,
                                            types::OrderState::kPartiallyFilled,
                                            after_fill,
                                            false,
                                            0,
                                            0,
                                            false,
                                            std::move(meta)};
                        SyncSeenFromProgressLocked(mActive[key]);
                    }
                }
            } else if (fill.quantity.Sign() > 0) {
                // Already known (e.g. partial fill arrived earlier): if its
                // unanswered hold was still active waiting for full fill, check
                // whether cumulative fills now cover it.
                if (it->second.filled + fill.quantity >= it->second.requested) {
                    ReleaseCloseHoldsToVecLocked(it->first, releases);
                    if (!releases.empty()) {
                        on_release = mOnReleaseHold;
                    }
                }
            }
            if (it != mKnown.end() && fill.quantity.Sign() > 0) {
                it->second.filled += fill.quantity;
                if (it->second.filled > it->second.requested &&
                    !it->second.overfill_logged) {
                    it->second.overfill_logged = true;
                    overfill =
                        std::make_pair(it->second.filled, it->second.requested);
                }
            }
            if (fill.quantity.Sign() > 0 && fill.price.Sign() > 0 &&
                fill.fee.Sign() >= 0) {
                const types::Symbol resolved_norm =
                    ResolveOrderSymbolLocked(norm, fill.order_id);
                VenueProgress& prog =
                    TouchVenueProgressLocked(resolved_norm, fill.order_id);
                if (it != mKnown.end()) {
                    prog.owned = true;
                    if (it->second.requested.Sign() > 0) {
                        prog.order_qty =
                            std::max(prog.order_qty, it->second.requested);
                    }
                }
                prog.side = fill.side;
                prog.side_known = true;
                NoteProgressFillLocked(prog, fill);
                if (auto act = FindOrder(mActive, resolved_norm, fill.order_id);
                    act != mActive.end()) {
                    prog.owned = true;
                    prog.side = act->second.meta.side;
                    SyncSeenFromProgressLocked(act->second);
                }
            }
        }
        if (on_order && to_record) {
            on_order(*to_record);
        }
        if (on_release) {
            for (const auto& [sym, pid] : releases) {
                on_release(sym, pid);
            }
        }
        return overfill;
    }

    std::optional<types::Timestamp> LocalPlacedAt(
        std::string_view symbol, const std::string& order_id) const {
        std::lock_guard lock(mMutex);
        const auto it = FindOrder(mKnown, symbol, order_id);
        if (it == mKnown.end() ||
            it->second.local_placed_at <= types::Timestamp{}) {
            return std::nullopt;
        }
        return it->second.local_placed_at;
    }

   private:
    std::optional<Decimal> LookupPrice(const types::Symbol& norm) const {
        PriceLookup fn;
        {
            std::lock_guard lock(mMutex);
            fn = mPriceLookup;
        }
        return fn ? fn(norm) : std::nullopt;
    }

    void BeforeOrder() {
        std::function<void()> before;
        {
            std::lock_guard lock(mMutex);
            before = mBeforeOrder;
        }
        if (before) {
            before();
        }
    }

    struct KnownOrder {
        types::Symbol symbol;
        Decimal requested;
        Decimal filled;
        bool overfill_logged = false;
        types::Timestamp local_placed_at{};
    };
    struct RecentFills {
        Decimal quantity;
        std::set<std::string> ids;
        bool complete = false;
    };

    types::Result<trading::PendingLookupResult> LookupClaimedLegs(
        const std::vector<trading::OwnedOrders::ClaimedPending>& claimed) {
        trading::PendingLookupResult out;
        for (const auto& leg : claimed) {
            auto st = mVenue->GetOrder(leg.request.symbol, leg.order_id);
            if (!st) {
                if (st.error().category == ErrorCategory::kNotFound) {
                    continue;
                }
                return std::unexpected(st.error());
            }
            if (st->order_id.empty()) {
                st->order_id = leg.order_id;
            }
            if (st->symbol.empty()) {
                st->symbol = leg.request.symbol;
            }
            if (st->client_order_id.empty() && !leg.client_order_id.empty()) {
                st->client_order_id = leg.client_order_id;
            }
            out.found.push_back(std::move(*st));
        }
        return out;
    }

    void DrainPlacementHoldLocked(
        std::uint64_t placement_id, const types::Symbol& hint_sym,
        std::vector<std::pair<types::Symbol, std::uint64_t>>& releases) {
        if (placement_id == 0) {
            return;
        }
        const types::Symbol norm = NormSymbol(hint_sym);
        if (!norm.empty()) {
            if (auto it = mHeldEntries.find(norm);
                it != mHeldEntries.end() &&
                it->second.erase(placement_id) > 0) {
                releases.emplace_back(norm, placement_id);
                if (it->second.empty()) {
                    mHeldEntries.erase(it);
                }
            }
        }
        for (auto it = mHeldEntries.begin(); it != mHeldEntries.end();) {
            if (it->second.erase(placement_id) > 0) {
                releases.emplace_back(it->first, placement_id);
                if (it->second.empty()) {
                    it = mHeldEntries.erase(it);
                    continue;
                }
            }
            ++it;
        }
        for (auto hr = mHoldReleaseOnDelivery.begin();
             hr != mHoldReleaseOnDelivery.end();) {
            std::erase_if(hr->second, [placement_id](const auto& item) {
                return item.second == placement_id;
            });
            if (hr->second.empty()) {
                hr = mHoldReleaseOnDelivery.erase(hr);
            } else {
                ++hr;
            }
        }
        for (auto hc = mHoldReleaseOnClose.begin();
             hc != mHoldReleaseOnClose.end();) {
            std::erase_if(hc->second, [placement_id](const auto& item) {
                return item.second == placement_id;
            });
            if (hc->second.empty()) {
                hc = mHoldReleaseOnClose.erase(hc);
            } else {
                ++hc;
            }
        }
    }

    void RollbackPolled(std::vector<RollbackEntry>& entries) {
        std::lock_guard lock(mMutex);
        for (auto r = entries.rbegin(); r != entries.rend(); ++r) {
            if (r->unanswered_id != 0) {
                if (!mQueuedUnanswered.empty() &&
                    mQueuedUnanswered.back().placement_id == r->unanswered_id &&
                    mQueuedUnanswered.back().tag == r->tag) {
                    mQueuedUnanswered.pop_back();
                }
                if (auto u = mUnanswered.find(r->unanswered_id);
                    u != mUnanswered.end() &&
                    u->second.synthetic_id == r->tag) {
                    u->second.synthetic_id = 0;
                    if (u->second.polls > 0) {
                        --u->second.polls;
                    }
                }
                continue;
            }
            if (auto q = mQueuedPolled.find(r->key);
                q != mQueuedPolled.end() && !q->second.empty() &&
                q->second.back() == r->tag) {
                q->second.pop_back();
                if (q->second.empty()) {
                    mQueuedPolled.erase(q);
                }
            }
            if (r->attached_hold) {
                if (auto hr = mHoldReleaseOnDelivery.find(r->key);
                    hr != mHoldReleaseOnDelivery.end()) {
                    if (!hr->second.empty() &&
                        hr->second.back() == *r->attached_hold) {
                        hr->second.pop_back();
                    } else {
                        std::erase_if(hr->second, [&](const auto& item) {
                            return item == *r->attached_hold;
                        });
                    }
                    if (hr->second.empty()) {
                        mHoldReleaseOnDelivery.erase(hr);
                    }
                }
            }
            if (r->tag == 0) {
                if (r->added_active) {
                    mActive.erase(r->key);
                }
                if (r->added_awaiting) {
                    mAwaitingFill.erase(r->key);
                }
                if (r->saved_unanswered) {
                    const std::uint64_t pid = r->saved_unanswered->pending.id;
                    mUnanswered.insert_or_assign(
                        pid, std::move(*r->saved_unanswered));
                }
                continue;
            }
            auto it = mActive.find(r->key);
            if (it == mActive.end() || it->second.synthetic_id != r->tag) {
                continue;
            }
            if (r->awaiting) {
                mActive.erase(it);
                mAwaitingFill.try_emplace(r->key, std::move(*r->awaiting));
            } else {
                it->second.synthetic_id = 0;
                if (it->second.not_found_polls > 0) {
                    --it->second.not_found_polls;
                }
            }
        }
    }

    types::Result<void> CheckEntryHold(const types::Symbol& norm,
                                       types::Side side,
                                       const Decimal& quantity) {
        Decimal delivered_net;
        {
            std::lock_guard lock(mMutex);
            const auto it = mHeldEntries.find(norm);
            if (it == mHeldEntries.end() || it->second.empty()) {
                return {};
            }
            if (const auto d = mDeliveredHeld.find(norm);
                d != mDeliveredHeld.end()) {
                delivered_net = d->second;
            }
        }
        Decimal long_held =
            delivered_net.Sign() > 0 ? delivered_net : Decimal();
        Decimal short_held =
            delivered_net.Sign() < 0 ? -delivered_net : Decimal();
        const bool already_reduces = side == types::Side::kSell
                                         ? quantity <= long_held
                                         : quantity <= short_held;
        if (already_reduces) {
            return {};
        }

        auto positions = mVenue->GetPositions();
        if (positions) {
            for (const auto& pos : *positions) {
                if (NormSymbol(pos.symbol) == norm) {
                    if (pos.quantity.Sign() > 0) {
                        long_held = std::max(long_held, pos.quantity);
                    } else if (pos.quantity.Sign() < 0) {
                        short_held = std::max(short_held, -pos.quantity);
                    }
                }
            }
        }
        if (side == types::Side::kSell && quantity > long_held &&
            !mAllowShort && short_held.IsZero()) {
            if (const auto parts = types::SplitSymbol(norm);
                parts && parts->quote.has_value()) {
                if (auto balances = mVenue->GetBalances()) {
                    for (const auto& bal : *balances) {
                        if (bal.asset == parts->base && bal.total.Sign() > 0) {
                            long_held = std::max(long_held, bal.total);
                        }
                    }
                } else {
                    return MakeError(
                        ErrorCategory::kRejected,
                        "unanswered order on " + norm +
                            " has not settled yet (could not read holdings: " +
                            balances.error().ToString() + ")");
                }
            }
        }
        if (!positions &&
            (side == types::Side::kSell ? quantity > long_held
                                        : quantity > short_held)) {
            return MakeError(
                ErrorCategory::kRejected,
                "unanswered order on " + norm +
                    " has not settled yet (could not read positions: " +
                    positions.error().ToString() + ")");
        }
        const bool reduces = side == types::Side::kSell
                                 ? quantity <= long_held
                                 : quantity <= short_held;
        if (reduces) {
            return {};
        }
        std::lock_guard lock(mMutex);
        const auto it = mHeldEntries.find(norm);
        if (it == mHeldEntries.end() || it->second.empty()) {
            return {};
        }
        return MakeError(
            ErrorCategory::kRejected,
            "unanswered order on " + norm + " has not settled yet");
    }

    void RecordUnanswered(trading::PendingPlacement pending,
                          const types::Error& err, bool is_oco,
                          const std::optional<Decimal>& ref_price,
                          const std::optional<Decimal>& oco_reserve) {
        const types::Symbol norm = NormSymbol(pending.symbol);
        pending.symbol = norm;
        if (pending.placed_at == types::Timestamp{}) {
            pending.placed_at = mClock();
        }
        if (pending.id == 0) {
            mOrders->RememberPending(pending);
        }
        const std::uint64_t id = pending.id;
        UnansweredEntry entry;
        entry.pending = pending;
        for (const auto& leg : pending.legs) {
            OrderMeta meta;
            meta.client_order_id = leg.client_order_id;
            meta.symbol = norm;
            meta.side = leg.request.side;
            meta.type = leg.request.type;
            meta.time_in_force = leg.request.time_in_force;
            meta.quantity = leg.request.quantity;
            meta.limit_price = leg.request.limit_price;
            meta.stop_price = leg.request.stop_price;
            meta.reference_price = ref_price;
            meta.oco_reserve_price = oco_reserve;
            meta.created_time = pending.placed_at;
            entry.legs.push_back(UnansweredLeg{std::move(meta), false, {}});
        }
        LogContext log_copy;
        Decimal qty;
        types::Side side = types::Side::kBuy;
        if (!pending.legs.empty()) {
            qty = pending.legs[0].request.quantity;
            side = pending.legs[0].request.side;
        }
        {
            std::lock_guard lock(mMutex);
            const std::uint64_t placement_seq = ++mNextPlacementSeq;
            for (auto& leg : entry.legs) {
                leg.meta.placement_seq = placement_seq;
            }
            if (is_oco && !entry.legs.empty()) {
                const std::uint64_t oco_group = ++mNextOcoGroup;
                for (auto& leg : entry.legs) {
                    leg.meta.oco_group = oco_group;
                }
            }
            mHeldEntries[norm].insert(id);
            mUnanswered[id] = std::move(entry);
            log_copy = mLog;
        }
        trading::SetLastPendingPlacement(this, std::move(pending));
        if (is_oco) {
            log_copy.Error(
                "placing {} OCO {} {} ended without an answer ({}); holding "
                "new entries on {} while checking the venue",
                types::ToString(side), qty.ToString(), norm, err.ToString(),
                norm);
        } else {
            log_copy.Error(
                "placing {} {} {} ended without an answer ({}); holding new "
                "entries on {} while checking the venue",
                types::ToString(side), qty.ToString(), norm, err.ToString(),
                norm);
        }
    }

    types::Symbol ResolveOrderSymbolLocked(std::string_view symbol,
                                           const std::string& order_id) const {
        if (!symbol.empty()) {
            return NormSymbol(symbol);
        }
        if (const auto it = FindOrder(mActive, {}, order_id);
            it != mActive.end() && !it->second.symbol.empty()) {
            return it->second.symbol;
        }
        if (const auto it = FindOrder(mKnown, {}, order_id);
            it != mKnown.end() && !it->second.symbol.empty()) {
            return it->second.symbol;
        }
        if (const auto it = FindOrder(mAwaitingFill, {}, order_id);
            it != mAwaitingFill.end() && !it->second.symbol.empty()) {
            return it->second.symbol;
        }
        if (const auto it = FindOrder(mVenueProgress, {}, order_id);
            it != mVenueProgress.end() && !it->second.symbol.empty()) {
            return it->second.symbol;
        }
        return {};
    }

    VenueProgress& TouchVenueProgressLocked(const types::Symbol& norm,
                                            const std::string& order_id) {
        const std::string key = OrderKey(norm, order_id);
        auto [it, inserted] = mVenueProgress.try_emplace(key);
        if (inserted) {
            it->second.symbol = norm;
            it->second.order_id = order_id;
            if (!norm.empty()) {
                const std::string empty_key = OrderKey({}, order_id);
                if (const auto empty_it = mVenueProgress.find(empty_key);
                    empty_it != mVenueProgress.end()) {
                    VenueProgress& dst = it->second;
                    const VenueProgress& src = empty_it->second;
                    if (src.side_known) {
                        dst.side = src.side;
                        dst.side_known = true;
                    }
                    dst.owned = dst.owned || src.owned;
                    dst.order_qty = std::max(dst.order_qty, src.order_qty);
                    dst.status_filled =
                        std::max(dst.status_filled, src.status_filled);
                    dst.adopted_filled =
                        std::max(dst.adopted_filled, src.adopted_filled);
                    if (dst.adopted_at == types::Timestamp{}) {
                        dst.adopted_at = src.adopted_at;
                    }
                    dst.fill_qty = src.fill_qty;
                    dst.post_adopt_fill_qty = src.post_adopt_fill_qty;
                    dst.fill_ids = src.fill_ids;
                    dst.closed = dst.closed || src.closed;
                    dst.closed_full = dst.closed_full || src.closed_full;
                    mVenueProgress.erase(empty_it);
                    std::erase(mVenueProgressOrder, empty_key);
                }
            }
            mVenueProgressOrder.push_back(key);
            while (mVenueProgressOrder.size() > kMaxRecentFillOrders) {
                mVenueProgress.erase(mVenueProgressOrder.front());
                mVenueProgressOrder.pop_front();
            }
        } else if (it->second.symbol.empty() && !norm.empty()) {
            it->second.symbol = norm;
        }
        return it->second;
    }

    static void NoteProgressFillLocked(VenueProgress& prog,
                                       const types::Fill& fill) {
        if (fill.quantity.Sign() <= 0) {
            return;
        }
        if (fill.fill_id.empty()) {
            prog.status_filled = std::max(prog.status_filled, fill.quantity);
            return;
        }
        if (prog.fill_ids.insert(fill.fill_id).second) {
            prog.fill_qty += fill.quantity;
            if (prog.adopted_at == types::Timestamp{} ||
                fill.time == types::Timestamp{} ||
                fill.time > prog.adopted_at) {
                prog.post_adopt_fill_qty += fill.quantity;
            }
        }
    }

    void NoteMetaInProgressLocked(const OrderMeta& meta,
                                  types::OrderState state,
                                  const Decimal& filled_qty) {
        if (meta.order_id.empty()) {
            return;
        }
        const types::Symbol norm =
            ResolveOrderSymbolLocked(meta.symbol, meta.order_id);
        VenueProgress& prog = TouchVenueProgressLocked(norm, meta.order_id);
        prog.owned = true;
        prog.side = meta.side;
        prog.side_known = true;
        if (meta.quantity.Sign() > 0) {
            prog.order_qty = std::max(prog.order_qty, meta.quantity);
        }
        if (filled_qty.Sign() > 0) {
            prog.status_filled = std::max(prog.status_filled, filled_qty);
        }
        if (state == types::OrderState::kFilled) {
            prog.closed = true;
            prog.closed_full = true;
        } else if (!types::IsActive(state)) {
            prog.closed = true;
        }
    }

    void SyncSeenFromProgressLocked(Seen& seen) {
        if (seen.order_id.empty()) {
            return;
        }
        const auto vp = FindOrder(mVenueProgress, seen.symbol, seen.order_id);
        if (vp == mVenueProgress.end()) {
            return;
        }
        const Decimal known = vp->second.KnownFilled();
        seen.venue_filled = std::max(seen.venue_filled, known);
        seen.venue_fill_qty =
            std::max(seen.venue_fill_qty, vp->second.fill_qty);
        const Decimal qty = seen.meta.quantity;
        if (vp->second.closed_full ||
            (qty.Sign() > 0 &&
             std::max(seen.venue_filled, seen.venue_fill_qty) >= qty)) {
            MarkVenueClosedLocked(seen.symbol, seen.order_id);
        } else if (vp->second.closed) {
            seen.venue_closed = true;
        }
    }

    void AssignActivePreservingVenueLocked(const std::string& key, Seen next) {
        if (const auto prev = mActive.find(key); prev != mActive.end()) {
            next.venue_closed = next.venue_closed || prev->second.venue_closed;
            next.venue_filled =
                std::max(next.venue_filled, prev->second.venue_filled);
            next.venue_fill_qty =
                std::max(next.venue_fill_qty, prev->second.venue_fill_qty);
        }
        auto [it, inserted] = mActive.insert_or_assign(key, std::move(next));
        (void)inserted;
        SyncSeenFromProgressLocked(it->second);
    }

    void BindUnansweredVenueOrderLocked(const types::Symbol& norm,
                                        types::Side side,
                                        std::string_view client_order_id,
                                        const std::string& order_id,
                                        VenueProgress& prog) {
        if (FindOrder(mKnown, norm, order_id) != mKnown.end()) {
            return;
        }
        for (auto& [id, entry] : mUnanswered) {
            (void)id;
            for (auto& leg : entry.legs) {
                if (leg.resolved) {
                    continue;
                }
                if (leg.venue_order_id == order_id) {
                    prog.owned = true;
                    prog.side = leg.meta.side;
                    prog.side_known = true;
                    if (leg.meta.quantity.Sign() > 0) {
                        prog.order_qty =
                            std::max(prog.order_qty, leg.meta.quantity);
                    }
                    return;
                }
                if (!leg.venue_order_id.empty()) {
                    continue;
                }
                bool matched = false;
                if (!client_order_id.empty()) {
                    matched = !leg.meta.client_order_id.empty() &&
                              leg.meta.client_order_id == client_order_id;
                } else if (!mVenue->HasSharedAccountFills()) {
                    matched = entry.pending.symbol == norm &&
                              leg.meta.side == side &&
                              !entry.pending.known_before.contains(order_id);
                }
                if (matched) {
                    leg.venue_order_id = order_id;
                    prog.owned = true;
                    prog.side = leg.meta.side;
                    prog.side_known = true;
                    if (leg.meta.quantity.Sign() > 0) {
                        prog.order_qty =
                            std::max(prog.order_qty, leg.meta.quantity);
                    }
                    return;
                }
            }
        }
    }

    void MarkVenueClosedLocked(std::string_view symbol,
                               const std::string& order_id) {
        if (order_id.empty()) {
            return;
        }
        const types::Symbol norm = NormSymbol(symbol);
        std::set<std::uint64_t> oco_groups;
        std::set<std::pair<types::Symbol, std::string>> oco_ids;
        for (auto& [key, seen] : mActive) {
            (void)key;
            if (seen.order_id == order_id &&
                (norm.empty() || seen.symbol.empty() || seen.symbol == norm)) {
                seen.venue_closed = true;
                if (seen.meta.oco_group != 0) {
                    oco_groups.insert(seen.meta.oco_group);
                }
                if (!seen.meta.oco_id.empty()) {
                    oco_ids.emplace(seen.symbol, seen.meta.oco_id);
                }
            }
        }
        if (!norm.empty()) {
            TouchVenueProgressLocked(norm, order_id).closed = true;
        }
        if (oco_groups.empty() && oco_ids.empty()) {
            return;
        }
        for (auto& [key, seen] : mActive) {
            (void)key;
            if ((seen.meta.oco_group != 0 &&
                 oco_groups.contains(seen.meta.oco_group)) ||
                (!seen.meta.oco_id.empty() &&
                 oco_ids.contains({seen.symbol, seen.meta.oco_id}))) {
                seen.venue_closed = true;
            }
        }
    }

    void MarkVenueClosedLocked(const std::string& order_id) {
        MarkVenueClosedLocked({}, order_id);
    }

    void ReleaseHoldLocked(const types::Symbol& norm,
                           std::uint64_t placement_id) {
        auto it = mHeldEntries.find(norm);
        if (it == mHeldEntries.end()) {
            return;
        }
        if (placement_id == 0) {
            mHeldEntries.erase(it);
            return;
        }
        it->second.erase(placement_id);
        if (it->second.empty()) {
            mHeldEntries.erase(it);
        }
    }

    void ReleaseCloseHoldsToVecLocked(
        const std::string& key,
        std::vector<std::pair<types::Symbol, std::uint64_t>>& releases) {
        auto it = mHoldReleaseOnClose.find(key);
        if (it == mHoldReleaseOnClose.end()) {
            return;
        }
        for (const auto& [sym, pid] : it->second) {
            ReleaseHoldLocked(sym, pid);
            releases.emplace_back(sym, pid);
        }
        mHoldReleaseOnClose.erase(it);
    }

    std::optional<std::pair<std::uint64_t, std::size_t>> MatchUnansweredLocked(
        const types::Symbol& norm, types::Side side,
        std::string_view client_order_id, const std::string& order_id) const {
        if (FindOrder(mKnown, norm, order_id) != mKnown.end()) {
            return std::nullopt;
        }
        for (const auto& [id, entry] : mUnanswered) {
            for (std::size_t i = 0; i < entry.legs.size(); ++i) {
                const auto& leg = entry.legs[i];
                if (leg.resolved) {
                    continue;
                }
                if (!client_order_id.empty()) {
                    if (!leg.meta.client_order_id.empty() &&
                        leg.meta.client_order_id == client_order_id) {
                        return std::make_pair(id, i);
                    }
                    continue;
                }
                if (!mVenue->HasSharedAccountFills() &&
                    entry.pending.symbol == norm && leg.meta.side == side &&
                    !entry.pending.known_before.contains(order_id)) {
                    return std::make_pair(id, i);
                }
            }
        }
        return std::nullopt;
    }

    static void MergeStatusIntoMeta(OrderMeta& meta,
                                    const types::OrderStatus& status) {
        if (meta.order_id.empty()) {
            meta.order_id = status.order_id;
        }
        if (!status.client_order_id.empty()) {
            meta.client_order_id = status.client_order_id;
        }
        if (!status.oco_id.empty()) {
            meta.oco_id = status.oco_id;
        }
        if (!status.symbol.empty()) {
            meta.symbol = NormSymbol(status.symbol);
        }
        if (status.quantity.Sign() > 0) {
            meta.quantity = status.quantity;
        }
        if (status.limit_price) {
            meta.limit_price = status.limit_price;
        }
        if (status.stop_price) {
            meta.stop_price = status.stop_price;
        }
        if (status.average_fill_price) {
            meta.average_fill_price = status.average_fill_price;
        }
        if (meta.created_time == types::Timestamp{} &&
            status.created_time != types::Timestamp{}) {
            meta.created_time = status.created_time;
        }
    }

    Decimal DeliveredFilledLocked(std::string_view symbol,
                                  const std::string& order_id) const {
        const auto it = FindOrder(mKnown, symbol, order_id);
        return it != mKnown.end() ? it->second.filled : Decimal();
    }

    types::OrderStatus SynthesizeExpiredLocked(const OrderMeta& meta,
                                               std::string reason) const {
        types::OrderStatus out;
        out.order_id = meta.order_id;
        out.client_order_id = meta.client_order_id;
        out.oco_id = meta.oco_id;
        out.symbol = meta.symbol;
        out.side = meta.side;
        out.type = meta.type;
        out.time_in_force = meta.time_in_force;
        out.quantity = meta.quantity;
        out.filled_quantity = DeliveredFilledLocked(meta.symbol, meta.order_id);
        out.limit_price = meta.limit_price;
        out.stop_price = meta.stop_price;
        out.average_fill_price = meta.average_fill_price;
        out.state = types::OrderState::kExpired;
        out.created_time = meta.created_time;
        out.updated_time = mClock();
        out.reason = std::move(reason);
        return out;
    }

    RecentFills RecentFillsLocked(std::string_view symbol,
                                  const std::string& order_id) const {
        if (auto it = FindOrder(mRecentFillOrders, symbol, order_id);
            it != mRecentFillOrders.end()) {
            return it->second;
        }
        return {};
    }

    void RememberKnownLocked(const std::string& key,
                             const types::Symbol& symbol,
                             const Decimal& requested,
                             types::Timestamp local_placed_at) {
        if (key.empty() || requested.Sign() <= 0) {
            return;
        }
        auto [it, inserted] = mKnown.try_emplace(
            key,
            KnownOrder{symbol, requested, Decimal(), false, local_placed_at});
        if (!inserted) {
            if (it->second.local_placed_at == types::Timestamp{} &&
                local_placed_at > types::Timestamp{}) {
                it->second.local_placed_at = local_placed_at;
            }
            return;
        }
        mKnownOrder.push_back(key);
        while (mKnown.size() > kMaxKnownOrders && !mKnownOrder.empty()) {
            mKnown.erase(mKnownOrder.front());
            mKnownOrder.pop_front();
        }
    }

    void RememberFillLocked(const types::Symbol& norm, const types::Fill& fill,
                            std::set<std::string>* progressed) {
        const std::string key = OrderKey(norm, fill.order_id);
        if (!key.empty()) {
            auto [rit, inserted] = mRecentFillOrders.try_emplace(key);
            if (inserted) {
                mRecentFillOrderQueue.push_back(key);
                while (mRecentFillOrders.size() > kMaxRecentFillOrders &&
                       !mRecentFillOrderQueue.empty()) {
                    mRecentFillOrders.erase(mRecentFillOrderQueue.front());
                    mRecentFillOrderQueue.pop_front();
                }
            }
            if (fill.quantity.Sign() == 0) {
                rit->second.complete = true;
            } else if (rit->second.ids.insert(fill.fill_id).second) {
                rit->second.quantity += fill.quantity;
            }
        }
        if (auto aw = FindOrder(mAwaitingFill, norm, fill.order_id);
            aw != mAwaitingFill.end()) {
            if (fill.quantity.Sign() == 0) {
                mAwaitingFill.erase(aw);
            } else if (aw->second.seen_fill_ids.insert(fill.fill_id).second) {
                aw->second.seen_quantity += fill.quantity;
                aw->second.polls = 0;
                aw->second.warned = false;
                if (aw->second.quantity.Sign() <= 0 ||
                    aw->second.seen_quantity >= aw->second.quantity) {
                    mAwaitingFill.erase(aw);
                } else if (progressed) {
                    progressed->insert(aw->first);
                }
            }
        }
    }

    // An order only moves forward: more filled, or from new to partially
    // filled, or closed. A closed status is always ahead (it is final, and a
    // closed order is no longer tracked).
    static bool Ahead(const Seen& seen, const types::OrderStatus& status) {
        if (seen.pending_initial || !types::IsActive(status.state)) {
            return true;
        }
        if (status.filled_quantity != seen.filled) {
            return status.filled_quantity > seen.filled;
        }
        return status.state == types::OrderState::kPartiallyFilled &&
               seen.state == types::OrderState::kNew;
    }

    const std::shared_ptr<trading::TradingVenue> mVenue;
    const std::shared_ptr<trading::OwnedOrders> mOrders;
    const std::function<types::Timestamp()> mClock;
    const bool mAllowShort = false;
    mutable std::mutex mMutex;
    LogContext mLog;
    OrderCallback mOnOrder;
    ReleaseHoldCallback mOnReleaseHold;
    std::function<void()> mBeforeOrder;
    std::map<std::string, Seen> mActive;
    std::uint64_t mNextSyntheticId = 0;
    std::map<std::string, std::deque<std::uint64_t>> mQueuedPolled;
    std::deque<QueuedUnanswered> mQueuedUnanswered;
    std::map<std::uint64_t, UnansweredEntry> mUnanswered;
    std::map<types::Symbol, std::set<std::uint64_t>> mHeldEntries;
    std::map<std::string, std::vector<std::pair<types::Symbol, std::uint64_t>>>
        mHoldReleaseOnDelivery;
    std::map<std::string, std::vector<std::pair<types::Symbol, std::uint64_t>>>
        mHoldReleaseOnClose;
    std::map<types::Symbol, Decimal> mDeliveredHeld;
    std::map<types::Symbol, Decimal> mStartingHeld;
    std::string mDefaultQuoteAsset = "USD";
    PriceLookup mPriceLookup;
    std::uint64_t mNextOcoGroup = 0;
    std::uint64_t mNextPlacementSeq = 0;
    std::set<std::string> mOwnedPrefixes;
    std::map<std::string, KnownOrder> mKnown;
    std::deque<std::string> mKnownOrder;
    std::map<std::string, AwaitingFill> mAwaitingFill;
    std::map<std::string, RecentFills> mRecentFillOrders;
    std::deque<std::string> mRecentFillOrderQueue;
    std::map<std::string, VenueProgress> mVenueProgress;
    std::deque<std::string> mVenueProgressOrder;
};

class Runner::ScopedVenue final : public trading::TradingVenue {
   public:
    ScopedVenue(std::shared_ptr<OrderTracker> tracker, std::string label,
                bool multi_slot, bool venue_stamps_run_id,
                std::optional<std::int64_t> run_id, std::string tag4,
                std::shared_ptr<std::atomic<std::uint64_t>> next_seq)
        : mTracker(std::move(tracker)),
          mLabel(std::move(label)),
          mMultiSlot(multi_slot),
          mVenueStampsRunId(venue_stamps_run_id),
          mRunId(run_id),
          mTag4(std::move(tag4)),
          mNextSeq(std::move(next_seq)) {}

    void SetNormSymbols(std::set<types::Symbol> norm_symbols) {
        std::lock_guard lock(mSymbolsMutex);
        mNormSymbols = std::move(norm_symbols);
    }

    // Refuses every new order from here on (cancels still go through): the
    // slot's strategy threw, so its state can no longer be trusted. Works with
    // or without a risk gate.
    void Halt(std::string reason) {
        std::lock_guard lock(mSymbolsMutex);
        if (!mHaltReason) {
            mHaltReason = std::move(reason);
        }
    }

    std::string_view Name() const override { return mTracker->Name(); }

    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        if (auto ok = CheckPlacement(request.symbol); !ok) {
            return std::unexpected(ok.error());
        }
        // Multi-slot only: each slot's own run_id on venues that do not stamp
        // it themselves. A single strategy's IDs are left as they were.
        if (mMultiSlot && request.client_order_id.empty() && mRunId &&
            *mRunId > 0 && mNextSeq && !mVenueStampsRunId) {
            types::OrderRequest stamped = request;
            const std::uint64_t seq =
                mNextSeq->fetch_add(1, std::memory_order_relaxed);
            stamped.client_order_id =
                trading::FormatRunClientOrderIdPrefix(*mRunId, mTag4) +
                std::to_string(seq);
            return mTracker->PlaceOrder(stamped);
        }
        return mTracker->PlaceOrder(request);
    }

    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override {
        if (auto ok = CheckPlacement(request.symbol); !ok) {
            return std::unexpected(ok.error());
        }
        return mTracker->PlaceOco(request);
    }

    // In a multi-slot session a slot cannot cancel an order the runner knows
    // to be on another slot's symbol. An order the runner does not know goes
    // through: the venue answers for it.
    types::Result<trading::CancelOutcome> CancelOrder(
        const std::string& order_id) override {
        if (mMultiSlot) {
            if (const auto symbol = mTracker->KnownSymbolOf(order_id);
                symbol && !OwnsSymbol(*symbol)) {
                return NotThisSlots(order_id);
            }
        }
        return mTracker->CancelOrder(order_id);
    }

    types::Result<std::vector<std::string>> CancelAll() override {
        if (!mMultiSlot) {
            return mTracker->CancelAll();
        }
        auto open = mTracker->GetOpenOrders();
        if (!open) {
            return std::unexpected(open.error());
        }
        std::vector<std::string> cancelled;
        std::optional<types::Error> first_error;
        for (const auto& order : *open) {
            if (!OwnsSymbol(order.symbol)) {
                continue;
            }
            auto res = mTracker->CancelOrder(order.order_id);
            if (!res) {
                if (res.error().category == ErrorCategory::kNotFound) {
                    continue;
                }
                if (!first_error) {
                    first_error = res.error();
                }
                continue;
            }
            if (*res == trading::CancelOutcome::kCancelled) {
                cancelled.push_back(order.order_id);
            }
        }
        if (first_error) {
            return std::unexpected(std::move(*first_error));
        }
        return cancelled;
    }

    types::Result<std::vector<types::OrderStatus>> GetOpenOrders() override {
        auto open = mTracker->GetOpenOrders();
        if (!open || !mMultiSlot) {
            return open;
        }
        std::erase_if(*open, [this](const types::OrderStatus& order) {
            return !OwnsSymbol(order.symbol);
        });
        return open;
    }

    // Reads, in a multi-slot session, see only this slot's symbols: another
    // slot's order is kNotFound, and its fills and positions are left out.
    types::Result<types::OrderStatus> GetOrder(
        const std::string& order_id) override {
        auto order = mTracker->GetOrder(order_id);
        if (order && mMultiSlot && !OwnsSymbol(order->symbol)) {
            return NotThisSlots(order_id);
        }
        return order;
    }

    types::Result<types::OrderStatus> GetOrder(
        std::string_view symbol, std::string_view order_id) override {
        if (mMultiSlot && !OwnsSymbol(symbol)) {
            return NotThisSlots(std::string(order_id));
        }
        return mTracker->GetOrder(symbol, order_id);
    }

    types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) override {
        return OwnFills(mTracker->GetFills(since));
    }

    types::Result<std::vector<types::Fill>> GetFillsUntilStopped(
        types::Timestamp since, const std::stop_token& stop) override {
        return OwnFills(mTracker->GetFillsUntilStopped(since, stop));
    }

    types::Result<std::vector<types::Fill>> GetFillsForSymbols(
        std::span<const types::Symbol> symbols, types::Timestamp since,
        const std::stop_token& stop = {}) override {
        return OwnFills(mTracker->GetFillsForSymbols(symbols, since, stop));
    }

    types::Result<std::vector<types::Position>> GetPositions() override {
        auto positions = mTracker->GetPositions();
        if (positions && mMultiSlot) {
            std::erase_if(*positions, [this](const types::Position& p) {
                return !OwnsSymbol(p.symbol);
            });
        }
        return positions;
    }

    types::Result<std::vector<types::Balance>> GetBalances() override {
        return mTracker->GetEffectiveBalances();
    }

    // Liveness and catch-up updates name no symbol and always pass.
    types::Result<std::unique_ptr<data::Subscription>> StreamExecutions(
        trading::ExecutionCallback callback) override {
        if (!mMultiSlot) {
            return mTracker->StreamExecutions(std::move(callback));
        }
        return mTracker->StreamExecutions(
            [this, callback = std::move(callback)](
                const trading::ExecutionUpdate& update) {
                if ((update.fill && !OwnsSymbol(update.fill->symbol)) ||
                    (update.order && !OwnsSymbol(update.order->symbol))) {
                    return;
                }
                callback(update);
            });
    }

    bool HasSharedAccountFills() const override {
        return mTracker->HasSharedAccountFills();
    }

    std::string ClientOrderIdPrefix() const override {
        if (mMultiSlot && mRunId && *mRunId > 0 && !mVenueStampsRunId) {
            return trading::FormatRunClientOrderIdPrefix(*mRunId, mTag4);
        }
        return mTracker->ClientOrderIdPrefix();
    }

    bool OwnsClientOrderId(std::string_view client_order_id) const override {
        return mTracker->OwnsClientOrderId(client_order_id);
    }

    bool ReportsPendingPlacements() const override {
        return mTracker->ReportsPendingPlacements();
    }

    std::optional<trading::PendingPlacement> LastPendingPlacement()
        const override {
        return mTracker->LastPendingPlacement();
    }

    types::Result<trading::PendingLookupResult> LookupPendingPlacement(
        const trading::PendingPlacement& pending) override {
        return mTracker->LookupPendingPlacement(pending);
    }

    void ClaimPendingOrder(const std::string& order_id,
                           const std::string& client_order_id = {},
                           const std::string& oco_id = {}) override {
        mTracker->ClaimPendingOrder(order_id, client_order_id, oco_id);
    }

    bool ClosingPosition(const types::Symbol& symbol) const override {
        return mTracker->ClosingPosition(symbol);
    }

   private:
    bool OwnsSymbol(std::string_view symbol) const {
        if (symbol.empty()) {
            return false;
        }
        const types::Symbol norm = OrderTracker::NormSymbol(symbol);
        std::lock_guard lock(mSymbolsMutex);
        return mNormSymbols.contains(norm);
    }

    // A halted slot places nothing; in a multi-slot session a slot places
    // only on its own symbols, whatever the risk gate allows.
    types::Result<void> CheckPlacement(std::string_view symbol) const {
        {
            std::lock_guard lock(mSymbolsMutex);
            if (mHaltReason) {
                return MakeError(
                    ErrorCategory::kRejected,
                    "slot '" + mLabel + "' is halted: " + *mHaltReason);
            }
        }
        if (mMultiSlot && !OwnsSymbol(symbol)) {
            return MakeError(
                ErrorCategory::kRejected,
                "slot '" + mLabel + "' does not trade " + std::string(symbol));
        }
        return {};
    }

    std::unexpected<types::Error> NotThisSlots(
        const std::string& order_id) const {
        return std::unexpected(
            MakeError(ErrorCategory::kNotFound,
                      "order " + order_id + " is not slot '" + mLabel + "''s")
                .error());
    }

    types::Result<std::vector<types::Fill>> OwnFills(
        types::Result<std::vector<types::Fill>> fills) const {
        if (fills && mMultiSlot) {
            std::erase_if(*fills, [this](const types::Fill& f) {
                return !OwnsSymbol(f.symbol);
            });
        }
        return fills;
    }

    const std::shared_ptr<OrderTracker> mTracker;
    const std::string mLabel;
    const bool mMultiSlot;
    const bool mVenueStampsRunId;
    const std::optional<std::int64_t> mRunId;
    const std::string mTag4;
    const std::shared_ptr<std::atomic<std::uint64_t>> mNextSeq;
    mutable std::mutex mSymbolsMutex;
    std::set<types::Symbol> mNormSymbols;
    std::optional<std::string> mHaltReason;  // under mSymbolsMutex
};

class Runner::SlotContext final : public Context {
   public:
    SlotContext(Runner& runner, StrategySlot& slot)
        : mRunner(runner), mSlot(slot) {}

    types::Timestamp Now() const override { return mRunner.Now(); }
    trading::TradingVenue& Venue() override { return *mSlot.venue; }
    types::Result<types::SymbolInfo> SymbolInfo(
        const types::Symbol& symbol) override {
        return mRunner.SymbolInfo(symbol);
    }
    std::span<const types::Bar> Bars(
        const types::Symbol& symbol,
        types::Timeframe timeframe) const override {
        const auto all = mRunner.Bars(symbol, timeframe);
        const std::size_t cap =
            std::max<std::size_t>(mSlot.needs.warmup_bars, 1);
        return all.size() <= cap ? all : all.subspan(all.size() - cap);
    }
    bool MarketOpen() const override { return mRunner.MarketOpen(); }
    StateStore* State() override { return mSlot.state.get(); }
    StateStore* AccountState() override { return mSlot.account_state.get(); }
    const trading::PaperAccountState* ResumedAccount() const override {
        return mRunner.ResumedAccount();
    }
    std::optional<types::Quote> PaperQuote(
        const types::Symbol& symbol) const override {
        return mRunner.PaperQuote(symbol);
    }
    std::optional<types::MarketHours::Session> CurrentOrNextSession()
        const override {
        return mRunner.CurrentOrNextSession();
    }
    std::shared_ptr<const types::MarketHours> Hours() const override {
        return mRunner.Hours();
    }
    std::string Contract(const types::Symbol& symbol) const override {
        return mRunner.Contract(symbol);
    }
    void TrackOrder(const types::OrderStatus& order) override {
        mRunner.TrackOrder(order);
    }
    const LogContext& Log() const override { return mSlot.log; }
    // R_i(Q): the overlay's reserve for this slot's symbols alone.
    types::Result<types::Decimal> OwnBuyReserve(
        const std::string& quote_asset) override {
        const auto reserved =
            mRunner.mTracker->ReservedQuoteCash(&mSlot.norm_symbols);
        if (reserved.unpriced.contains(quote_asset)) {
            return MakeError(ErrorCategory::kNotFound,
                             "an open " + quote_asset + " buy has no price");
        }
        const auto it = reserved.amounts.find(quote_asset);
        return it == reserved.amounts.end() ? Decimal() : it->second;
    }
    Decimal VenueFilled(const types::Symbol& symbol,
                        const std::string& order_id) override {
        return mRunner.mTracker->VenueFilled(symbol, order_id);
    }

   private:
    Runner& mRunner;
    StrategySlot& mSlot;
};

struct Runner::RecorderRouter {
    struct Target {
        std::weak_ptr<RunRecorder> recorder;
        std::optional<std::int64_t> run_id;
    };

    std::mutex mutex;
    std::map<types::Symbol, Target> by_symbol;
    Target fallback;

    void Route(const types::RecordedOrder& order) {
        std::shared_ptr<RunRecorder> rec;
        std::optional<std::int64_t> run_id;
        {
            std::lock_guard lock(mutex);
            const types::Symbol norm = OrderTracker::NormSymbol(order.symbol);
            if (const auto it = by_symbol.find(norm); it != by_symbol.end()) {
                rec = it->second.recorder.lock();
                run_id = it->second.run_id;
            } else {
                rec = fallback.recorder.lock();
                run_id = fallback.run_id;
            }
        }
        if (rec) {
            types::RecordedOrder copy = order;
            if (!copy.run_id && run_id) {
                copy.run_id = run_id;
            }
            rec->NoteOrder(copy);
        }
    }
};

Runner::Runner(std::shared_ptr<data::DataSource> data_source,
               std::shared_ptr<trading::TradingVenue> venue,
               std::unique_ptr<Strategy> strategy, RunnerOptions options,
               std::function<types::Timestamp()> clock)
    : mData(std::move(data_source)),
      mHours(mData->Hours()),
      mClientTag4(RandomTag4()),
      mNextClientSeq(std::make_shared<std::atomic<std::uint64_t>>(1)),
      mOptions(std::move(options)),
      mOnLoopTurn(mOptions.on_loop_turn),
      mMaxIdleSleep(mOptions.max_idle_sleep),
      mClock(std::move(clock)),
      mLog(mOptions.log.Strategy().empty() && strategy
               ? mOptions.log.WithStrategy(strategy->Name())
               : mOptions.log) {
    StrategySlot slot;
    slot.label = strategy ? std::string(strategy->Name()) : std::string();
    slot.strategy = std::move(strategy);
    slot.trade_log = mOptions.trade_log;
    slot.log = mLog;
    mSlots.push_back(std::move(slot));
    InitVenuesAndSlots(std::move(venue));
}

Runner::Runner(std::shared_ptr<data::DataSource> data_source,
               std::shared_ptr<trading::TradingVenue> venue,
               std::vector<RunnerSlot> slots, RunnerOptions options,
               std::function<types::Timestamp()> clock)
    : mData(std::move(data_source)),
      mHours(mData->Hours()),
      mMultiSlot(true),
      mClientTag4(RandomTag4()),
      mNextClientSeq(std::make_shared<std::atomic<std::uint64_t>>(1)),
      mOptions(std::move(options)),
      mOnLoopTurn(mOptions.on_loop_turn),
      mMaxIdleSleep(mOptions.max_idle_sleep),
      mClock(std::move(clock)),
      mLog(mOptions.log) {
    mSlots.reserve(slots.size());
    for (auto& in : slots) {
        StrategySlot slot;
        slot.label = !in.label.empty()
                         ? std::move(in.label)
                         : (in.strategy ? std::string(in.strategy->Name())
                                        : std::string());
        slot.strategy = std::move(in.strategy);
        slot.risk_overrides = std::move(in.risk_overrides);
        slot.trade_log = std::move(in.trade_log);
        slot.log = slot.label.empty() ? mOptions.log
                                      : mOptions.log.WithStrategy(slot.label);
        mSlots.push_back(std::move(slot));
    }
    if (mLog.Strategy().empty()) {
        if (mSlots.size() == 1 && !mSlots[0].label.empty()) {
            mLog = mLog.WithStrategy(mSlots[0].label);
        } else {
            mLog = mLog.WithStrategy("runner");
        }
    }
    if (mSlots.size() == 1 && !mSlots[0].trade_log && mOptions.trade_log) {
        mSlots[0].trade_log = mOptions.trade_log;
    }
    InitVenuesAndSlots(std::move(venue));
}

void Runner::InitVenuesAndSlots(
    std::shared_ptr<trading::TradingVenue> raw_venue) {
    mRawVenue = raw_venue;
    mVenue = std::move(raw_venue);
    mPaper = std::dynamic_pointer_cast<trading::PaperTradingVenue>(mVenue);
    const bool is_paper = mPaper != nullptr || mVenue->Name() == "paper";
    if (!is_paper) {
        mOrderLatency = std::make_shared<trading::OrderLatencyStats>();
        mLiveSkewSampling = std::make_shared<std::atomic<bool>>(false);
    }

    if (!mOptions.default_quote_asset.empty()) {
        mDefaultQuoteAsset = mOptions.default_quote_asset;
    } else if (mOptions.risk && !mOptions.risk->default_quote_asset.empty()) {
        mDefaultQuoteAsset = mOptions.risk->default_quote_asset;
    } else if (mPaper && !mPaper->DefaultQuoteAsset().empty()) {
        mDefaultQuoteAsset = mPaper->DefaultQuoteAsset();
    } else {
        mDefaultQuoteAsset = "USD";
    }

    const bool any_slot_risk =
        std::ranges::any_of(mSlots, [](const StrategySlot& s) {
            return HasAnyRiskOverride(s.risk_overrides);
        });
    const bool any_trade_log = std::ranges::any_of(
        mSlots, [](const StrategySlot& s) { return s.trade_log != nullptr; });
    const bool build_gate = mOptions.risk.has_value() || any_slot_risk;

    const auto fee_prices = (build_gate || any_trade_log)
                                ? std::make_shared<FeePriceCache>(mData, mClock)
                                : nullptr;
    const auto fee_notices =
        (build_gate || any_trade_log)
            ? std::make_shared<trading::PnlTracker::UnpricedFeeNotices>()
            : nullptr;

    if (build_gate) {
        if (mOrderLatency) {
            mVenue = std::make_shared<TimedVenue>(
                mVenue, mOrderLatency, mLiveSkewSampling, mOptions.steady_clock,
                mClock, /*wraps_risk_gate=*/false);
        }
        trading::RiskLimits base_risk =
            mOptions.risk.value_or(trading::RiskLimits{});
        if (!mOptions.risk) {
            base_risk.default_quote_asset = mDefaultQuoteAsset;
            if (mPaper && mPaper->AllowsShort()) {
                base_risk.shorts = true;
            }
        }
        if (mMultiSlot || any_slot_risk) {
            std::vector<trading::SlotRiskConfig> slot_configs;
            slot_configs.reserve(mSlots.size());
            for (auto& slot : mSlots) {
                std::vector<types::Symbol> syms;
                if (slot.strategy) {
                    syms = slot.strategy->Needs().symbols;
                }
                slot_configs.push_back(trading::SlotRiskConfig{
                    slot.label, std::move(syms), slot.risk_overrides});
            }
            mGate = std::make_shared<trading::RiskGatedVenue>(
                mVenue, std::move(base_risk), std::move(slot_configs), mClock,
                mHours);
        } else {
            mGate = std::make_shared<trading::RiskGatedVenue>(
                mVenue, std::move(base_risk), mClock, mHours);
        }
        mGate->SetSymbolInfo([data = mData](const types::Symbol& symbol) {
            return data->GetSymbolInfo(symbol);
        });
        mGate->SetFeePriceLookup(
            [fee_prices](const types::Symbol& symbol) {
                return fee_prices->Lookup(symbol);
            },
            fee_notices);
        mVenue = mGate;
    } else {
        mGate = std::dynamic_pointer_cast<trading::RiskGatedVenue>(mVenue);
        if (mOrderLatency) {
            mVenue = std::make_shared<TimedVenue>(
                mVenue, mOrderLatency, mLiveSkewSampling, mOptions.steady_clock,
                mClock, /*wraps_risk_gate=*/mGate != nullptr);
        }
    }
    if (!mHours->IsAlwaysOpen()) {
        mVenue = std::make_shared<trading::SessionGatedVenue>(mVenue, mHours,
                                                              mClock);
    }
    const bool allow_short = (mOptions.risk && mOptions.risk->shorts) ||
                             (mGate && mGate->AllowsShort()) ||
                             (mPaper && mPaper->AllowsShort());
    mTracker = std::make_shared<OrderTracker>(
        mVenue, mGate ? mGate->Orders() : nullptr, mClock, allow_short, mLog);
    mTracker->SetDefaultQuoteAsset(mDefaultQuoteAsset);
    mTracker->SetPriceLookup([this](const types::Symbol& symbol) {
        return CurrentPriceFor(symbol);
    });
    if (mGate) {
        const std::weak_ptr<trading::RiskGatedVenue> weak_gate = mGate;
        mTracker->SetReleaseHoldCallback(
            [weak_gate](const types::Symbol& sym, std::uint64_t id) {
                if (auto gate = weak_gate.lock()) {
                    gate->ReleaseEntryHold(sym, id);
                }
            });
    }
    mVenue = mTracker;

    const bool venue_stamps_run_id =
        dynamic_cast<trading::BinanceUSTradingVenue*>(mRawVenue.get()) !=
            nullptr ||
        dynamic_cast<trading::KrakenTradingVenue*>(mRawVenue.get()) != nullptr;

    if (any_trade_log) {
        mRecorderRouter = std::make_shared<RecorderRouter>();
    }
    for (auto& slot : mSlots) {
        if (slot.trade_log) {
            slot.run_id = slot.trade_log->RunId();
            if (slot.run_id && *slot.run_id > 0) {
                mTracker->AddOwnedClientIdPrefix(
                    trading::FormatRunClientOrderIdPrefix(*slot.run_id,
                                                          mClientTag4));
            }
            slot.recorder = std::make_shared<RunRecorder>(
                slot.trade_log, mOptions.pnl_interval, slot.log, allow_short);
            slot.recorder->SetDefaultQuoteAsset(mDefaultQuoteAsset);
            slot.recorder->SetPriceLookup(
                [fee_prices](const types::Symbol& symbol) {
                    return fee_prices->Lookup(symbol);
                },
                fee_notices);
            if (!mRecorder) {
                mRecorder = slot.recorder;
                mRecorder->RecordLatency(mOptions.latency_interval,
                                         mOptions.latency_source);
                if (mOrderLatency || mOptions.order_latency_source) {
                    const auto stats = mOrderLatency;
                    mRecorder->RecordOrderLatency(
                        mOptions.latency_interval,
                        mOptions.order_latency_source
                            ? mOptions.order_latency_source
                            : [stats] { return stats->TakeWindow(); });
                }
                mRecorder->SyncAccountFills(mOptions.account_sync_interval,
                                            mOptions.account_sync);
            }
            if (!mMultiSlot && mRecorderRouter) {
                mRecorderRouter->fallback = {slot.recorder, slot.run_id};
            }
        }
        slot.venue = std::make_shared<ScopedVenue>(
            mTracker, slot.label, mMultiSlot, venue_stamps_run_id, slot.run_id,
            mClientTag4, mNextClientSeq);
        slot.context = std::make_unique<SlotContext>(*this, slot);
    }
    if (mRecorderRouter) {
        const std::weak_ptr<RecorderRouter> weak_router = mRecorderRouter;
        auto note_order = [weak_router](const types::RecordedOrder& order) {
            if (auto router = weak_router.lock()) {
                router->Route(order);
            }
        };
        mTracker->SetOrderCallback(note_order);
        if (mGate) {
            mGate->SetCloseCallback(std::move(note_order));
        }
    }
}

Runner::~Runner() {
    StopPoller();
    if (mTracker) {
        mTracker->SetPriceLookup(nullptr);
        mTracker->SetBeforeOrderCallback(nullptr);
    }
}

Runner::StrategySlot* Runner::FindSlot(std::string_view symbol) {
    if (!symbol.empty()) {
        const types::Symbol norm = OrderTracker::NormSymbol(symbol);
        if (const auto it = mSymbolToSlot.find(norm);
            it != mSymbolToSlot.end()) {
            return &mSlots[it->second];
        }
    }
    if (!mMultiSlot && mSlots.size() == 1) {
        return &mSlots[0];
    }
    return nullptr;
}

const Runner::StrategySlot* Runner::FindSlot(std::string_view symbol) const {
    if (!symbol.empty()) {
        const types::Symbol norm = OrderTracker::NormSymbol(symbol);
        if (const auto it = mSymbolToSlot.find(norm);
            it != mSymbolToSlot.end()) {
            return &mSlots[it->second];
        }
    }
    if (!mMultiSlot && mSlots.size() == 1) {
        return &mSlots[0];
    }
    return nullptr;
}

Runner::StrategySlot* Runner::FindSlotForOrder(std::string_view symbol,
                                               const std::string& order_id) {
    if (!symbol.empty()) {
        if (auto* slot = FindSlot(symbol)) {
            return slot;
        }
    }
    if (const auto looked = mTracker->SymbolForOrder(order_id)) {
        if (auto* slot = FindSlot(*looked)) {
            return slot;
        }
    }
    if (!mMultiSlot && mSlots.size() == 1) {
        return &mSlots[0];
    }
    return nullptr;
}

bool Runner::AnyMayAdopt() const {
    return std::ranges::any_of(mSlots, [](const StrategySlot& s) {
        return s.strategy && s.strategy->MayAdopt();
    });
}

bool Runner::AnyRecorder() const {
    return std::ranges::any_of(
        mSlots, [](const StrategySlot& s) { return s.recorder != nullptr; });
}

std::optional<types::Quote> Runner::PaperQuote(
    const types::Symbol& symbol) const {
    return mPaper ? mPaper->LastQuote(symbol) : std::nullopt;
}

std::optional<Decimal> Runner::ResumedMark(const types::Symbol& symbol) const {
    if (auto price = CurrentPriceFor(symbol)) {
        return price;
    }
    const types::Bar* newest = nullptr;
    for (const auto& [series, bars] : mBars) {
        if (types::NormalizeSymbol(series.first).value_or(series.first) ==
                symbol &&
            !bars.empty() &&
            (!newest || bars.back().open_time > newest->open_time)) {
            newest = &bars.back();
        }
    }
    return newest ? std::optional(newest->close) : std::nullopt;
}

void Runner::TakeResumedAccount() {
    mResumedAccount.reset();
    if (!mOptions.account_resumed || !mPaper) {
        return;
    }
    mResumedAccount = mPaper->Account();
    if (!mHours->IsOpen(mClock())) {
        return;  // nothing fills before the open, when quotes come anyway
    }
    constexpr std::chrono::milliseconds kPoll{20};
    auto left = mOptions.resume_quote_wait;
    for (const auto& slot : mSlots) {
        for (const auto& symbol : slot.symbols) {
            while (!mPaper->LastQuote(symbol) &&
                   left > std::chrono::milliseconds::zero()) {
                std::this_thread::sleep_for(kPoll);
                left -= kPoll;
            }
            if (!mPaper->LastQuote(symbol)) {
                mLog.Warn(
                    "no quote for {} yet: an exit due since the last run "
                    "waits for the next bar, and an entry is dropped",
                    symbol);
            }
        }
    }
    // Again: those quotes may have called a short's margin.
    mResumedAccount = mPaper->Account();
}

types::Result<void> Runner::ResumeCounters(
    const std::vector<types::Position>& positions) {
    if (!mGate || !mOptions.account_state) {
        return {};
    }
    if (mResumedAccount) {
        auto saved = mOptions.account_state->Load(kCountersKey);
        if (!saved) {
            types::Error error = saved.error();
            error.message = "the saved risk counters: " + error.message;
            return std::unexpected(std::move(error));
        }
        if (*saved) {
            if (auto ok = mGate->ResumeCounters(**saved, positions,
                                                mResumedAccount->recent_fills);
                !ok) {
                return ok;
            }
        } else {
            mLog.Info(
                "the saved account has no risk counters: the limits count "
                "from now");
        }
    }
    return {};
}

void Runner::SaveCounters(bool now) {
    if (!mGate || !mOptions.account_state) {
        return;
    }
    const types::Timestamp time = mClock();
    if (!now && time >= mCountersSaved &&
        time - mCountersSaved < kCountersInterval) {
        return;
    }
    mCountersSaved = time;
    std::string counters = mGate->SaveCounters();
    if (counters == mSavedCounters) {
        return;
    }
    if (auto saved = mOptions.account_state->Save(kCountersKey, counters);
        !saved) {
        if (!mCountersFailing) {
            mLog.Warn("cannot save the risk counters, will retry: {}",
                      saved.error().ToString());
        }
        mCountersFailing = true;
        return;
    }
    mCountersFailing = false;
    mSavedCounters = std::move(counters);
}

void Runner::KeepAccount() {
    if (!mPaper) {
        return;
    }
    const types::Timestamp time = mClock();
    if (time >= mAccountKept && time - mAccountKept < kAccountKeepInterval) {
        return;
    }
    mAccountKept = time;
    mPaper->KeepAccount();
}

void Runner::FlushRecorders() {
    KeepAccount();
    SaveCounters();
    for (auto& slot : mSlots) {
        if (slot.recorder) {
            slot.recorder->Flush();
        }
    }
}

std::optional<types::Timestamp> Runner::NextTimer() const {
    std::optional<types::Timestamp> earliest;
    for (const auto& slot : mSlots) {
        if (slot.faulted || !slot.next_timer) {
            continue;
        }
        earliest =
            earliest ? std::min(*earliest, *slot.next_timer) : *slot.next_timer;
    }
    return earliest;
}

void Runner::RunHook(StrategySlot& slot, const char* hook,
                     const std::function<void()>& call) {
    if (slot.faulted || (mOptions.fail_on_hook_exception && mHookError)) {
        return;
    }
    try {
        call();
    } catch (const std::exception& e) {
        slot.log.Error("{} threw: {}", hook, e.what());
        if (mOptions.fail_on_hook_exception) {
            if (!mHookError) {
                mHookError = MakeError(ErrorCategory::kInternal,
                                       "slot '" + slot.label + "' " + hook +
                                           " threw: " + e.what())
                                 .error();
            }
        } else {
            FaultSlot(slot, hook, e.what());
        }
    } catch (...) {
        slot.log.Error("{} threw a non-standard exception", hook);
        if (mOptions.fail_on_hook_exception) {
            if (!mHookError) {
                mHookError = MakeError(ErrorCategory::kInternal,
                                       "slot '" + slot.label + "' " + hook +
                                           " threw a non-standard exception")
                                 .error();
            }
        } else {
            FaultSlot(slot, hook, "non-standard exception");
        }
    }
}

void Runner::FaultSlot(StrategySlot& slot, const char* hook,
                       const std::string& detail) {
    slot.faulted = true;
    slot.next_timer.reset();
    const std::string reason =
        "slot '" + slot.label + "' " + hook + " threw: " + detail;
    // The slot's own venue refuses new orders whether or not a risk gate is
    // configured; the gate's halt also stops them at the account level.
    if (slot.venue) {
        slot.venue->Halt(reason);
    }
    if (mGate) {
        for (const auto& sym : slot.symbols) {
            mGate->HaltSymbol(sym, reason);
        }
    }
    try {
        CancelEntriesForSymbols(slot.symbols, slot.log,
                                /*record_stop_dust=*/false);
    } catch (const std::exception& e) {
        slot.log.Error("entry cancel on faulted slot threw: {}", e.what());
    } catch (...) {
        slot.log.Error(
            "entry cancel on faulted slot threw a non-standard exception");
    }
}

void Runner::TrackOrder(const types::OrderStatus& order) {
    // An order the strategy takes over in OnStart that this run did not
    // place is adopted: a fill of it stamped before the start is in the
    // starting balances already, so the lead must not count it again.
    const bool adopted =
        mInOnStart && !order.order_id.empty() &&
        !mTracker->Orders()->KnowsOrder(order.order_id, order.symbol);
    mTracker->Track(order);
    if (adopted) {
        mTracker->Orders()->NoteAdopted(order.order_id, order.symbol);
    }
}

void Runner::Push(Event event) {
    {
        std::lock_guard lock(mMutex);
        mEvents.push_back(std::move(event));
    }
    mWake.notify_one();
}

void Runner::PushQuote(const types::Quote& quote) {
    const types::Timestamp received = quote.received_time > types::Timestamp{}
                                          ? quote.received_time
                                          : mClock();
    const std::optional<types::Timestamp> valid_exch =
        quote.exchange_time && *quote.exchange_time > types::Timestamp{}
            ? quote.exchange_time
            : std::nullopt;
    {
        std::lock_guard lock(mMutex);
        const std::uint64_t reconnects =
            mQuoteSub ? mQuoteSub->ReconnectCount() : 0;
        auto [it, inserted] = mPendingQuotes.try_emplace(
            quote.symbol,
            PendingQuote{quote, valid_exch,
                         valid_exch ? received : types::Timestamp{}, reconnects,
                         false});
        if (!inserted) {
            if (reconnects != it->second.reconnects) {
                it->second.reconnects = reconnects;
                it->second.skew_exchange_time = valid_exch;
                it->second.skew_received =
                    valid_exch ? received : types::Timestamp{};
                it->second.skew_advanced = false;
            } else if (valid_exch &&
                       (!it->second.skew_exchange_time ||
                        *valid_exch > *it->second.skew_exchange_time)) {
                it->second.skew_advanced =
                    it->second.skew_advanced ||
                    it->second.skew_exchange_time.has_value();
                it->second.skew_exchange_time = valid_exch;
                it->second.skew_received = received;
            }
            it->second.quote.MergeFrom(quote);
            ++mConflated;
            return;  // the queued event will carry the merged quote
        }
        mEvents.push_back(QuoteEvent{quote.symbol, {}, {}, {}, 0, false});
    }
    mWake.notify_one();
}

void Runner::PushBar(BarEvent event) {
    std::size_t recovered = 0;
    bool dropped = false;
    bool first_drop = false;
    {
        std::lock_guard lock(mMutex);
        if (mOptions.max_queued_bars > 0 &&
            mQueuedBars >= mOptions.max_queued_bars) {
            ++mDroppedBars;
            dropped = true;
            first_drop = mDropping++ == 0;
        } else {
            recovered = std::exchange(mDropping, 0);
            mEvents.push_back(std::move(event));
            ++mQueuedBars;
        }
    }
    // Logged outside the lock, which the strategy thread waits on.
    if (dropped) {
        if (first_drop) {
            mLog.Warn(
                "{} bars queued, the limit: dropping new ones until it "
                "catches up (the gap is backfilled)",
                mOptions.max_queued_bars);
        }
        return;
    }
    if (recovered > 0) {
        mLog.Info("bar queue has room again after dropping {}", recovered);
    }
    mWake.notify_one();
}

std::size_t Runner::DroppedBars() const {
    std::lock_guard lock(mMutex);
    return mDroppedBars;
}

std::uint64_t Runner::CountActiveReconnectsLocked() const {
    std::vector<std::pair<const void*, std::uint64_t>> by_stream;
    by_stream.reserve(mActiveStreams.size());
    for (const data::Subscription* sub : mActiveStreams) {
        const void* id = sub->StreamIdentity();
        const std::uint64_t count = sub->ReconnectCount();
        const auto it = std::ranges::find_if(
            by_stream, [id](const auto& entry) { return entry.first == id; });
        if (it == by_stream.end()) {
            by_stream.emplace_back(id, count);
        } else {
            it->second = std::max(it->second, count);
        }
    }
    std::uint64_t total = 0;
    for (const auto& [id, count] : by_stream) {
        (void)id;
        total += count;
    }
    return total;
}

std::uint64_t Runner::StreamReconnects() const {
    std::lock_guard lock(mMutex);
    if (!mActiveStreams.empty()) {
        return CountActiveReconnectsLocked();
    }
    return mFinishedStreamReconnects;
}

std::vector<types::OrderLatency> Runner::OrderLatencySummary(bool reset) const {
    return mOrderLatency ? mOrderLatency->Summarize(reset)
                         : std::vector<types::OrderLatency>{};
}

Runner::Event Runner::TakeFront() {
    Event event = std::move(mEvents.front());
    mEvents.pop_front();
    if (std::holds_alternative<BarEvent>(event)) {
        --mQueuedBars;
    }
    if (auto* quote = std::get_if<QuoteEvent>(&event)) {
        auto pending = mPendingQuotes.extract(quote->symbol);
        quote->skew_exchange_time = pending.mapped().skew_exchange_time;
        quote->skew_received = pending.mapped().skew_received;
        quote->reconnects = pending.mapped().reconnects;
        quote->skew_advanced = pending.mapped().skew_advanced;
        quote->quote = std::move(pending.mapped().quote);
    }
    return event;
}

std::size_t Runner::ConflatedQuotes() const {
    std::lock_guard lock(mMutex);
    return mConflated;
}

std::optional<Runner::Event> Runner::Pop(std::optional<SteadyTime> deadline) {
    std::unique_lock lock(mMutex);
    auto ready = [this] { return !mEvents.empty(); };
    if (deadline) {
        mWake.wait_until(lock, *deadline, ready);
    } else {
        mWake.wait(lock, ready);
    }
    if (mEvents.empty()) {
        return std::nullopt;
    }
    return TakeFront();
}

std::optional<Runner::Event> Runner::TryPop() {
    std::lock_guard lock(mMutex);
    if (mEvents.empty()) {
        return std::nullopt;
    }
    return TakeFront();
}

void Runner::Stop() { Push(StopEvent{}); }

std::span<const types::Bar> Runner::Bars(const types::Symbol& symbol,
                                         types::Timeframe timeframe) const {
    auto it = mBars.find({symbol, timeframe});
    if (it == mBars.end()) {
        const types::Symbol norm =
            types::NormalizeSymbol(symbol).value_or(symbol);
        if (norm != symbol) {
            it = mBars.find({norm, timeframe});
        }
    }
    if (it == mBars.end()) {
        return {};
    }
    return it->second;
}

void Runner::Guarded(const char* hook, const std::function<void()>& call) {
    try {
        call();
    } catch (const std::exception& e) {
        mLog.Error("{} threw: {}", hook, e.what());
    } catch (...) {
        mLog.Error("{} threw a non-standard exception", hook);
    }
}

types::Result<void> Runner::Begin() {
    mHookError.reset();
    if (mSlots.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "runner requires at least one strategy slot");
    }

    mSymbols.clear();
    mSymbolToSlot.clear();
    mBars.clear();
    mSeriesWindow.clear();
    mLateBars.clear();
    mLastQuote.clear();
    mQuotedAt.clear();
    {
        std::lock_guard lock(mMutex);
        mQuoteArrivals.clear();
    }
    mStaleQuotes.clear();
    mGateStale.clear();
    mState.reset();
    mStrategyQuotes = false;
    mWindowSize = 1;

    std::set<std::string> seen_labels;
    std::set<types::Symbol> seen_run_symbols;
    std::map<std::string, std::size_t> base_owners;
    std::vector<types::Timeframe> timeframes;
    std::map<types::Timeframe, std::vector<types::Symbol>> tf_symbols;

    for (std::size_t i = 0; i < mSlots.size(); ++i) {
        StrategySlot& slot = mSlots[i];
        slot.faulted = false;
        slot.gate_adopted = false;
        slot.next_timer.reset();
        if (!slot.strategy) {
            return MakeError(
                ErrorCategory::kInvalidArgument,
                "strategy slot '" + slot.label + "' has a null strategy");
        }
        if (slot.label.empty()) {
            slot.label = std::string(slot.strategy->Name());
        }
        if (mMultiSlot) {
            if (slot.label.empty()) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "strategy slot has an empty label");
            }
            if (!seen_labels.insert(slot.label).second) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "duplicate strategy slot label '" + slot.label + "'");
            }
        }
        slot.needs = slot.strategy->Needs();
        slot.symbols = slot.needs.symbols;
        slot.norm_symbols.clear();

        if (slot.symbols.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "strategy " + slot.label + " needs no symbols");
        }
        if (!slot.needs.quotes && slot.needs.bar_timeframes.empty()) {
            return MakeError(ErrorCategory::kInvalidArgument,
                             "strategy " + slot.label +
                                 " subscribes to neither quotes nor bars");
        }

        for (const auto& raw_sym : slot.symbols) {
            const types::Symbol norm =
                types::NormalizeSymbol(raw_sym).value_or(raw_sym);
            slot.norm_symbols.insert(norm);
            if (const auto [it, inserted] = mSymbolToSlot.try_emplace(norm, i);
                !inserted && it->second != i) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "symbol " + norm +
                                     " is shared by strategy slots '" +
                                     mSlots[it->second].label + "' and '" +
                                     slot.label + "'");
            }
            if (const auto parts = types::SplitSymbol(norm)) {
                if (const auto [bit, binserted] =
                        base_owners.try_emplace(parts->base, i);
                    !binserted && bit->second != i) {
                    return MakeError(ErrorCategory::kInvalidArgument,
                                     "base asset " + parts->base +
                                         " is shared by strategy slots '" +
                                         mSlots[bit->second].label + "' and '" +
                                         slot.label + "'");
                }
            }
            if (seen_run_symbols.insert(norm).second) {
                mSymbols.push_back(raw_sym);
            }
        }
    }
    // One slot's quote asset may not be another's base (ETH/BTC beside
    // BTC/USD): that asset would be one slot's cash and the other's position
    // at once, which neither the reserved-cash overlay nor CheckHoldings can
    // tell apart.
    for (std::size_t i = 0; mMultiSlot && i < mSlots.size(); ++i) {
        for (const auto& norm : mSlots[i].norm_symbols) {
            const auto parts = types::SplitSymbol(norm);
            if (!parts) {
                continue;
            }
            // A bare symbol (an equity) trades in the default quote asset.
            const std::string quote = parts->quote.value_or(mDefaultQuoteAsset);
            if (quote.empty()) {
                continue;
            }
            if (const auto it = base_owners.find(quote);
                it != base_owners.end() && it->second != i) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "strategy slot '" + mSlots[i].label +
                                     "' quotes in " + quote + ", which slot '" +
                                     mSlots[it->second].label +
                                     "' trades as a base asset");
            }
        }
    }

    auto* binance_raw =
        dynamic_cast<trading::BinanceUSTradingVenue*>(mRawVenue.get());
    auto* kraken_raw =
        dynamic_cast<trading::KrakenTradingVenue*>(mRawVenue.get());

    if (mRecorderRouter) {
        std::lock_guard lock(mRecorderRouter->mutex);
        mRecorderRouter->by_symbol.clear();
    }

    for (std::size_t i = 0; i < mSlots.size(); ++i) {
        StrategySlot& slot = mSlots[i];
        if (slot.symbols.size() == 1 && !slot.log.Has("symbol")) {
            slot.log = slot.log.With("symbol", slot.symbols.front());
        }
        if (!mMultiSlot && i == 0) {
            mLog = slot.log;
            mTracker->SetLog(mLog);
        }
        if (slot.recorder) {
            slot.recorder->SetLog(slot.log);
        }
        if (slot.needs.state && mOptions.state_store) {
            if (mMultiSlot) {
                slot.state = std::make_shared<ScopedStateStore>(
                    mOptions.state_store, "slot/" + slot.label + "/");
            } else {
                slot.state = mOptions.state_store;
            }
        } else {
            slot.state.reset();
        }
        if (!mMultiSlot && i == 0) {
            mState = slot.state;
        }
        slot.account_state = mOptions.account_state;
        if (mMultiSlot && slot.account_state) {
            slot.account_state = std::make_shared<ScopedStateStore>(
                mOptions.account_state, "slot/" + slot.label + "/");
        }

        slot.venue->SetNormSymbols(slot.norm_symbols);
        if (slot.run_id && *slot.run_id > 0) {
            for (const auto& sym : slot.symbols) {
                if (mPaper) {
                    mPaper->SetSymbolRunId(sym, *slot.run_id);
                }
                if (binance_raw) {
                    binance_raw->SetSymbolRunId(sym, *slot.run_id);
                }
                if (kraken_raw) {
                    kraken_raw->SetSymbolRunId(sym, *slot.run_id);
                }
            }
        }
        if (mRecorderRouter && slot.recorder) {
            std::lock_guard lock(mRecorderRouter->mutex);
            for (const auto& norm : slot.norm_symbols) {
                mRecorderRouter->by_symbol[norm] = {slot.recorder, slot.run_id};
            }
        }

        if (slot.needs.quotes) {
            mStrategyQuotes = true;
        }
        // A strategy on bars alone still trades at the quotes: with
        // max_quote_age they are watched for it too.
        const types::Timestamp watched_from = mClock();
        for (const auto& symbol : slot.norm_symbols) {
            const auto max_age =
                mGate ? mGate->MaxQuoteAgeFor(symbol) : std::nullopt;
            if (slot.needs.quotes || max_age) {
                const QuoteTimes times{watched_from, watched_from};
                mLastQuote[symbol] = times;
                std::lock_guard lock(mMutex);
                mQuoteArrivals[symbol] = QuoteArrival{times, max_age};
            }
        }

        const std::size_t slot_win =
            std::max<std::size_t>(slot.needs.warmup_bars, 1);
        mWindowSize = std::max(mWindowSize, slot_win);
        for (types::Timeframe tf : slot.needs.bar_timeframes) {
            if (std::ranges::find(timeframes, tf) == timeframes.end()) {
                timeframes.push_back(tf);
            }
            auto& syms = tf_symbols[tf];
            for (const auto& sym : slot.symbols) {
                if (std::ranges::find(syms, sym) == syms.end()) {
                    syms.push_back(sym);
                }
                const types::Symbol norm =
                    types::NormalizeSymbol(sym).value_or(sym);
                mSeriesWindow[{sym, tf}] =
                    std::max(mSeriesWindow[{sym, tf}], slot_win);
                mSeriesWindow[{norm, tf}] =
                    std::max(mSeriesWindow[{norm, tf}], slot_win);
            }
        }
    }
    if (mMultiSlot) {
        mTracker->SetLog(mLog);
    }

    // Each symbol's info, now rather than at its first order: an unknown
    // symbol stops the run before it starts (its bars and quotes would just
    // never come), and the orders do not wait on the request. Another
    // failure (a timeout, say) only warns; the first order asks again.
    mSymbolInfos.clear();
    mStopDust.clear();
    for (const auto& slot : mSlots) {
        for (const auto& symbol : slot.symbols) {
            auto info = mData->GetSymbolInfo(symbol);
            if (!info && info.error().category == ErrorCategory::kNotFound) {
                types::Error error = info.error();
                error.message = "strategy " + slot.label + ": " + symbol +
                                ": " + error.message;
                return std::unexpected(std::move(error));
            }
            if (!info) {
                slot.log.Warn("no symbol info for {} yet: {}", symbol,
                              info.error().ToString());
            } else {
                mSymbolInfos[types::NormalizeSymbol(symbol).value_or(symbol)] =
                    *info;
            }
        }
    }

    // Orders left by an earlier run, or placed by hand, would hold funds and
    // could fill without the strategy or the risk gate knowing: the runner
    // starts from an account with nothing open.
    auto cancelled = mVenue->CancelAll();
    if (!cancelled) {
        types::Error error = cancelled.error();
        error.message =
            "cannot start with orders possibly left open: " + error.message;
        return std::unexpected(std::move(error));
    }
    if (!cancelled->empty()) {
        std::string ids;
        for (const auto& id : *cancelled) {
            ids += ' ' + id;
        }
        mLog.Warn("cancelled {} order(s) already open:{}", cancelled->size(),
                  ids);
    }

    {
        std::lock_guard lock(mMutex);
        mQuoteSub = nullptr;
        mActiveStreams.clear();
        mFinishedStreamReconnects = 0;
        mLastPrices.clear();
    }
    mReportedReconnects = 0;
    mLastQuoteExchangeTime.clear();
    mSkewedSymbols.clear();
    mExecSkewed = false;
    mLastExecSkewReceived = {};
    mWarnedSkewSign = 0;
    const auto clear_subscriptions = [this] {
        for (auto& sub : mSubscriptions) {
            sub->Stop();
        }
        {
            std::lock_guard lock(mMutex);
            mQuoteSub = nullptr;
            mActiveStreams.clear();
        }
        mSubscriptions.clear();
    };

    // Subscribe before the warmup fetch so a bar that closes in between is
    // queued rather than lost; DeliverBar drops the overlap.
    for (types::Timeframe timeframe : timeframes) {
        auto sub = mData->StreamBars(
            tf_symbols[timeframe], timeframe,
            [this](const types::Symbol& symbol, types::Timeframe tf,
                   const types::Bar& bar) {
                PushBar(BarEvent{symbol, tf, bar});
            });
        if (!sub) {
            clear_subscriptions();
            return std::unexpected(sub.error());
        }
        {
            std::lock_guard lock(mMutex);
            mActiveStreams.push_back(sub->get());
        }
        mSubscriptions.push_back(std::move(*sub));
    }
    // For the strategy, or else for the paper venue, the risk gate and the
    // recorder: with only bar closes, a paper order would have no book to
    // trade against, and a loss limit and the recorded marks would be up to a
    // bar behind the market.
    const bool quote_stream =
        mStrategyQuotes || mPaper || mGate || AnyRecorder();
    if (quote_stream) {
        if (mOptions.quote_stream_down > std::chrono::milliseconds::zero()) {
            mQuoteFeed = std::make_unique<data::FeedWatch>(
                mOptions.quote_stream_down,
                std::make_shared<const types::MarketHours>(mHours->Regular()));
        }
        auto sub =
            mData->StreamQuotes(mSymbols, [this](const types::Quote& quote) {
                if (mQuoteFeed) {
                    if (const auto lasted = mQuoteFeed->Note(mClock())) {
                        mLog.Info(
                            "quotes again, after {} s of open market without "
                            "any",
                            std::chrono::duration_cast<std::chrono::seconds>(
                                *lasted)
                                .count());
                    }
                }
                if (const auto price = QuotePrice(quote)) {
                    NoteLastPrice(quote.symbol, *price);
                }
                NoteQuoteArrival(quote);
                if (mPaper) {
                    mPaper->OnQuote(quote);
                }
                if (mStrategyQuotes || mGate || AnyRecorder() ||
                    mOrderLatency ||
                    mOptions.clock_skew_warning >
                        std::chrono::milliseconds::zero()) {
                    PushQuote(quote);
                }
            });
        if (!sub) {
            clear_subscriptions();
            types::Error error = sub.error();
            if (!mStrategyQuotes) {
                error.message = std::string("quotes for ") +
                                (mGate           ? "the risk gate"
                                 : AnyRecorder() ? "the recorded P&L"
                                                 : "the paper venue") +
                                ": " + error.message;
            }
            return std::unexpected(std::move(error));
        }
        {
            std::lock_guard lock(mMutex);
            mQuoteSub = sub->get();
            mActiveStreams.push_back(sub->get());
        }
        mSubscriptions.push_back(std::move(*sub));
    }

    auto ready = Warmup();
    if (!ready) {
        clear_subscriptions();
        return ready;
    }

    TakeResumedAccount();
    auto basis = LoadStartingBasis(quote_stream);
    if (!basis) {
        clear_subscriptions();
        return std::unexpected(basis.error());
    }
    if (basis->venue_positions_loaded) {
        mTracker->SetStartingPositions(basis->venue_positions);
    } else if (mTracker->AllowsShort()) {
        if (auto pos = mVenue->GetPositions()) {
            mTracker->SetStartingPositions(*pos);
        } else {
            mTracker->SetStartingPositions({});
        }
    } else {
        mTracker->SetStartingPositions({});
    }

    if (mGate) {
        mGate->ResetDailyBaseline(basis->venue_positions, basis->since,
                                  basis->seen_fill_ids, kFillStartLead);
        if (auto resumed = ResumeCounters(basis->venue_positions); !resumed) {
            clear_subscriptions();
            return resumed;
        }
    }
    // Last of what can fail: a run that does not start leaves the account to
    // the one before it.
    if (mPaper) {
        if (auto claimed = mPaper->ClaimAccount(); !claimed) {
            clear_subscriptions();
            return claimed;
        }
        mAccountKept = mClock();
    }
    SaveCounters(/*now=*/true);
    mPendingAdoption.reset();
    if (mGate) {
        mPendingAdoption = PrepareAdoption(*basis, quote_stream);
    }
    if (AnyRecorder()) {
        for (const auto& [sym, mark] : basis->marks) {
            if (mark.fresh) {
                if (auto* slot = FindSlot(sym); slot && slot->recorder) {
                    slot->recorder->NotePrice(sym, mark.price);
                }
            }
        }
    }

    mRunStart = basis->since;
    mFillWindowStart = mFillCursor = mMaxFillTime = mRunStart - kFillStartLead;
    mPublishedCursor = mFillCursor.time_since_epoch().count();
    mPendingUnverified.reset();
    mHeldPushedFills.clear();
    {
        std::lock_guard lock(mPollerMutex);
        mHasPendingUnverified.store(false);
        mPendingPreStart = false;
        mPendingPreStartGen = 0;
    }
    mLastFillPollSeq = 0;
    mSeenFills.clear();
    for (const std::string& id : basis->seen_fill_ids) {
        mSeenFills.emplace(id, basis->since);
    }
    mBaseAssets.clear();
    mBaseToSlot.clear();
    mBaseHasHeld.clear();
    mHoldingsStart.clear();
    mUnadoptedBase.clear();
    mNetBaseFills.clear();
    mHoldingsDriftStrikes.clear();
    mLastHoldingsCheck.reset();
    mHoldingsBaselineReady = false;
    for (std::size_t i = 0; i < mSlots.size(); ++i) {
        for (const auto& raw : mSlots[i].symbols) {
            const types::Symbol sym = types::NormalizeSymbol(raw).value_or(raw);
            if (const auto parts = types::SplitSymbol(sym)) {
                auto& entry = mBaseAssets[parts->base];
                if (std::ranges::find(entry.symbols, sym) ==
                    entry.symbols.end()) {
                    entry.symbols.push_back(sym);
                }
                entry.is_pair = entry.is_pair || parts->quote.has_value();
                mBaseToSlot[parts->base] = i;
            }
        }
    }
    bool pre_start_ok = false;
    if (mReconcileHoldings) {
        const bool need_shorts =
            (mOptions.risk && mOptions.risk->shorts) ||
            (mGate && mGate->AllowsShort()) ||
            std::ranges::any_of(
                mBaseAssets, [](const auto& kv) { return !kv.second.is_pair; });
        std::optional<std::vector<types::Balance>> start_balances =
            basis->balances;
        if (!start_balances && !basis->balances_failed) {
            if (auto fetched = mVenue->GetBalances()) {
                start_balances = std::move(*fetched);
            } else {
                mLog.Warn("holdings check could not read starting balances: {}",
                          fetched.error().ToString());
            }
        }
        if (start_balances) {
            for (const auto& bal : *start_balances) {
                mHoldingsStart[bal.asset] = bal.total;
            }
            const auto apply_shorts =
                [this](const std::vector<types::Position>& pos_list) {
                    for (const auto& pos : pos_list) {
                        if (pos.quantity.Sign() < 0) {
                            const types::Symbol sym =
                                types::NormalizeSymbol(pos.symbol)
                                    .value_or(pos.symbol);
                            if (const auto parts = types::SplitSymbol(sym)) {
                                mHoldingsStart[parts->base] = pos.quantity;
                            }
                        }
                    }
                };
            if (!need_shorts) {
                pre_start_ok = true;
            } else if (basis->venue_positions_loaded) {
                apply_shorts(basis->venue_positions);
                pre_start_ok = true;
            } else if (auto positions = mVenue->GetPositions()) {
                apply_shorts(*positions);
                pre_start_ok = true;
            } else {
                mHoldingsStart.clear();
                mLog.Warn(
                    "holdings check could not read starting positions: {}",
                    positions.error().ToString());
            }
        }
    }
    SubscribeExecutions();
    if (mOrderLatency) {
        // Pre-run startup calls (CancelAll) belong to no window or summary.
        mOrderLatency->Reset();
    }
    const types::Timestamp rec_start = mClock();
    for (auto& slot : mSlots) {
        if (!slot.recorder) {
            continue;
        }
        // A saved account's are all its symbols', the flat ones' realized
        // P&L included.
        const bool keep_realized = mResumedAccount.has_value();
        const auto& starting =
            keep_realized ? mResumedAccount->positions : basis->positions;
        if (!mMultiSlot) {
            slot.recorder->Start(starting, rec_start, keep_realized);
        } else {
            std::vector<types::Position> slot_positions;
            for (const auto& pos : starting) {
                const types::Symbol norm =
                    types::NormalizeSymbol(pos.symbol).value_or(pos.symbol);
                if (slot.norm_symbols.contains(norm)) {
                    slot_positions.push_back(pos);
                }
            }
            slot.recorder->Start(slot_positions, rec_start, keep_realized);
        }
        if (keep_realized) {
            // Until a quote comes, over a weekend say, what is held is worth
            // the last close, not nothing.
            for (const auto& pos : starting) {
                if (const auto price = ResumedMark(pos.symbol);
                    price && !pos.quantity.IsZero()) {
                    slot.recorder->NotePrice(pos.symbol, *price);
                }
            }
        }
    }

    mBegun = true;
    if (mPendingAdoption) {
        mTracker->SetBeforeOrderCallback([this] {
            if (mCurrentOnStartSlot) {
                AdoptForGateSlot(*mCurrentOnStartSlot);
            }
        });
    }
    mInOnStart = true;
    for (std::size_t i = 0; i < mSlots.size(); ++i) {
        StrategySlot& slot = mSlots[i];
        mCurrentOnStartSlot = i;
        std::optional<std::string> thrown;
        try {
            slot.strategy->OnStart(*slot.context);
        } catch (const std::exception& e) {
            slot.log.Error("OnStart threw: {}", e.what());
            thrown = e.what();
        } catch (...) {
            slot.log.Error("OnStart threw a non-standard exception");
            thrown = "non-standard exception";
        }
        if (thrown) {
            for (std::size_t j = i; j < mSlots.size(); ++j) {
                mSlots[j].faulted = true;
            }
            mInOnStart = false;
            mCurrentOnStartSlot.reset();
            mTracker->SetBeforeOrderCallback(nullptr);
            mPendingAdoption.reset();
            Guarded("the entry cancel", [this] {
                CancelEntriesForSymbols(mSymbols, mLog,
                                        /*record_stop_dust=*/false);
            });
            if (AnyRecorder()) {
                PollFills();
            }
            {
                std::lock_guard lock(mPollerMutex);
                mStoppingExecutions = true;
            }
            clear_subscriptions();
            {
                std::lock_guard lock(mPollerMutex);
                mSubscribingExecutions = false;
                mStreamLive = false;
                mLastStreamLive = {};
                mLastStreamDown = {};
                mLiveTransitionCatchUp = false;
                mVenueCatchUp = false;
            }
            if (mLiveSkewSampling) {
                mLiveSkewSampling->store(false, std::memory_order_relaxed);
            }
            const types::Timestamp fail_now = mClock();
            for (auto& s : mSlots) {
                if (s.recorder) {
                    s.recorder->Finish(fail_now);
                }
            }
            mBegun = false;
            return MakeError(
                ErrorCategory::kInternal,
                "slot '" + slot.label + "' OnStart threw: " + *thrown);
        }
        if (mGate) {
            AdoptForGateSlot(i);
        }
    }
    mInOnStart = false;
    mCurrentOnStartSlot.reset();
    if (mGate) {
        mTracker->SetBeforeOrderCallback(nullptr);
        AdoptForGate();
    }

    if (mReconcileHoldings && pre_start_ok) {
        for (std::size_t i = 0; i < mSlots.size(); ++i) {
            if (const auto held = mSlots[i].strategy->HeldPositions()) {
                std::map<std::string, Decimal> adopted;
                for (const auto& [raw_sym, qty] : *held) {
                    const types::Symbol sym =
                        types::NormalizeSymbol(raw_sym).value_or(raw_sym);
                    if (const auto parts = types::SplitSymbol(sym)) {
                        adopted[parts->base] += qty;
                    }
                }
                for (const auto& [base, owner] : mBaseToSlot) {
                    if (owner == i) {
                        mUnadoptedBase[base] =
                            mHoldingsStart[base] - adopted[base];
                        mBaseHasHeld.insert(base);
                    }
                }
            }
        }
        mHoldingsBaselineReady = true;
    }
    StartSessions(mClock());
    const types::Timestamp timer_now = mClock();
    for (auto& slot : mSlots) {
        slot.timer_interval = slot.needs.timer_interval;
        if (slot.timer_interval > std::chrono::milliseconds::zero()) {
            slot.next_timer = timer_now + slot.timer_interval;
        } else {
            slot.next_timer.reset();
        }
    }
    return {};
}

void Runner::CheckTimer(types::Timestamp now) {
    for (auto& slot : mSlots) {
        if (mOptions.fail_on_hook_exception && mHookError) {
            return;
        }
        if (slot.faulted || !slot.next_timer) {
            continue;
        }
        if (*slot.next_timer - now > slot.timer_interval) {
            // The clock stepped back (NTP, a resumed VM): due an interval from
            // now, not when the clock catches up.
            slot.next_timer = now + slot.timer_interval;
        }
        if (now < *slot.next_timer) {
            continue;
        }
        RunHook(slot, "OnTimer",
                [&] { slot.strategy->OnTimer(*slot.context); });
        if (!slot.faulted) {
            slot.next_timer = mClock() + slot.timer_interval;
        }
    }
}

void Runner::StartSessions(types::Timestamp now) {
    if (mHours->IsAlwaysOpen()) {
        return;
    }
    mSession = mHours->CurrentOrNext(now);
    mOpenCalled = mSession && now >= mSession->start;
    mClosingCalled = false;
    CheckSession(now);  // in the closing window already: OnSessionClosing
}

void Runner::RefreshSession(types::Timestamp now) {
    if (!mSession || now >= mSession->end) {
        return;
    }
    // The calendar can learn of a restriction after the session was read
    // (Schwab's answer lands after the rules': an unscheduled early close, a
    // delayed open, a closed day). Answers only ever restrict, so adopt them.
    const auto fresh = mHours->CurrentOrNext(now);
    if (fresh && fresh->start < mSession->end) {
        // The same session (sessions never overlap), perhaps shorter.
        if (!mOpenCalled) {
            mSession->start = std::max(mSession->start, fresh->start);
        }
        mSession->end = std::min(mSession->end, fresh->end);
    } else {
        // It is gone, or already over: move on below.
        mSession->end = now;
    }
}

void Runner::CheckSession(types::Timestamp now) {
    if (mGate) {
        // Before the strategy hears of an open. Asked each time, not only at
        // the open: with extended hours the gate's market orders wait for
        // the regular session, which opens after this one.
        mGate->SendPendingClose();
    }
    RefreshSession(now);
    while (mSession) {
        if (now >= mSession->end) {
            // Over (a session the runner slept through gets no hooks).
            mSession = mHours->CurrentOrNext(mSession->end);
            mOpenCalled = false;
            mClosingCalled = false;
            continue;
        }
        if (!mOpenCalled && now >= mSession->start) {
            mOpenCalled = true;
            for (auto& slot : mSlots) {
                if (mOptions.fail_on_hook_exception && mHookError) {
                    return;
                }
                if (!slot.faulted) {
                    RunHook(slot, "OnSessionOpen", [&] {
                        slot.strategy->OnSessionOpen(*slot.context);
                    });
                }
            }
        }
        if (mOpenCalled && !mClosingCalled && now >= mSession->end - Lead()) {
            mClosingCalled = true;
            const auto close = mSession->end;
            for (auto& slot : mSlots) {
                if (mOptions.fail_on_hook_exception && mHookError) {
                    return;
                }
                if (!slot.faulted) {
                    RunHook(slot, "OnSessionClosing", [&] {
                        slot.strategy->OnSessionClosing(*slot.context, close);
                    });
                }
            }
        }
        return;
    }
}

void Runner::NoteQuoteArrival(const types::Quote& quote) {
    const types::Timestamp now = mClock();
    std::lock_guard lock(mMutex);
    auto it = mQuoteArrivals.find(quote.symbol);
    if (it == mQuoteArrivals.end()) {
        it = mQuoteArrivals.find(
            types::NormalizeSymbol(quote.symbol).value_or(quote.symbol));
        if (it == mQuoteArrivals.end()) {
            return;
        }
    }
    QuoteArrival& arrival = it->second;
    // Open time is at most the time passed, which is cheaper to work out.
    if (arrival.max_age && now - arrival.times.seen >= *arrival.max_age &&
        mHours->OpenDuration(arrival.times.seen, now) >= *arrival.max_age) {
        arrival.buy = arrival.sell = false;
    }
    const auto priced = [&quote](types::Side side) {
        const auto price = quote.PriceFor(side);
        return price && price->Sign() > 0;
    };
    // A side missing from the whole book is gone; from a partial update, only
    // unchanged.
    const bool whole = quote.full_book;
    arrival.buy = priced(types::Side::kBuy) || (arrival.buy && !whole);
    arrival.sell = priced(types::Side::kSell) || (arrival.sell && !whole);
    arrival.times.seen = now;
    if (arrival.buy && arrival.sell) {
        arrival.times.usable = now;
    }
}

void Runner::NoteQuoteClockSkew(const QuoteEvent& event) {
    if (!mWatchingStreams || !event.skew_exchange_time ||
        *event.skew_exchange_time <= types::Timestamp{}) {
        return;
    }
    const types::Timestamp rx = event.skew_received > types::Timestamp{}
                                    ? event.skew_received
                                    : mClock();
    const types::Timestamp exch = *event.skew_exchange_time;
    const bool warn =
        mOptions.clock_skew_warning > std::chrono::milliseconds::zero();
    const auto [it, inserted] = mLastQuoteExchangeTime.try_emplace(
        event.symbol, QuoteSkewBaseline{exch, event.reconnects});
    if (!inserted && event.reconnects < it->second.reconnects) {
        return;
    }
    if (inserted || event.reconnects > it->second.reconnects) {
        it->second = QuoteSkewBaseline{exch, event.reconnects};
        // Initial snapshot on this connection: an old resting quote is normal
        // on a quiet symbol unless exchange_time already advanced across
        // conflated frames on the same connection, whereas a venue timestamp in
        // our future is always clock skew.
        if (event.skew_advanced || exch > rx) {
            if (mOrderLatency) {
                mOrderLatency->RecordOffset(trading::kClockSkewMetric,
                                            exch - rx);
            }
            if (warn) {
                RecordClockSkewSample(event.symbol, exch, rx, true);
            }
            return;
        }
        if (warn && rx - exch <= mOptions.clock_skew_warning) {
            RecordClockSkewSample(event.symbol, exch, rx, true);
        }
        return;
    }
    if (exch <= it->second.exchange_time) {
        // Carried-forward or older exchange timestamp (e.g. a size-only or
        // bookTicker update): neither a new live clock sample nor recovery.
        return;
    }
    it->second.exchange_time = exch;
    if (mOrderLatency) {
        mOrderLatency->RecordOffset(trading::kClockSkewMetric, exch - rx);
    }
    if (warn) {
        RecordClockSkewSample(event.symbol, exch, rx, true);
    }
}

void Runner::NoteExecutionClockSkew(const types::Fill& fill,
                                    types::Timestamp received) {
    if (!mWatchingStreams || mPaper || mVenue->Name() == "paper") {
        return;
    }
    if (fill.time <= types::Timestamp{} || fill.price.Sign() <= 0 ||
        fill.quantity.Sign() <= 0 || fill.fee.Sign() < 0) {
        return;
    }
    const types::Timestamp rx =
        received > types::Timestamp{} ? received : mClock();
    if (mOrderLatency) {
        mOrderLatency->RecordOffset(trading::kClockSkewMetric, fill.time - rx);
    }
    if (mOptions.clock_skew_warning <= std::chrono::milliseconds::zero()) {
        return;
    }
    const std::string_view source = fill.symbol.empty()
                                        ? std::string_view("executions")
                                        : std::string_view(fill.symbol);
    RecordClockSkewSample(source, fill.time, rx, false);
}

void Runner::RecordClockSkewSample(std::string_view source,
                                   types::Timestamp exchange_time,
                                   types::Timestamp received, bool is_quote) {
    const auto format_skew = [](types::Timestamp::duration d) -> std::string {
        const auto ms =
            std::chrono::duration_cast<std::chrono::milliseconds>(d).count();
        if (ms >= 1000 && ms % 1000 == 0) {
            return std::to_string(ms / 1000) + " s";
        }
        if (ms >= 1000) {
            const auto whole = ms / 1000;
            auto frac = std::to_string(ms % 1000);
            frac.insert(0, 3 - frac.size(), '0');
            while (!frac.empty() && frac.back() == '0') {
                frac.pop_back();
            }
            return std::to_string(whole) + "." + frac + " s";
        }
        return std::to_string(ms) + " ms";
    };

    const auto threshold = mOptions.clock_skew_warning;
    if (received > exchange_time && received - exchange_time > threshold) {
        const auto ahead = received - exchange_time;
        if (is_quote) {
            mSkewedSymbols.emplace(source);
        } else {
            mExecSkewed = true;
            mLastExecSkewReceived = received;
        }
        if (mWarnedSkewSign != 1) {
            mWarnedSkewSign = 1;
            mLog.Warn(
                "clock skew on {}: local clock is {} ahead of the venue "
                "(received {}, venue {}); fills stamped before startup or the "
                "loss baseline can be missed",
                source, format_skew(ahead), types::FormatIso8601(received),
                types::FormatIso8601(exchange_time));
        }
        return;
    }
    if (exchange_time > received && exchange_time - received > threshold) {
        const auto behind = exchange_time - received;
        if (is_quote) {
            mSkewedSymbols.emplace(source);
        } else {
            mExecSkewed = true;
            mLastExecSkewReceived = received;
        }
        if (mWarnedSkewSign != -1) {
            mWarnedSkewSign = -1;
            mLog.Warn(
                "clock skew on {}: local clock is {} behind the venue "
                "(received {}, venue {})",
                source, format_skew(behind), types::FormatIso8601(received),
                types::FormatIso8601(exchange_time));
        }
        return;
    }

    bool changed = false;
    if (is_quote) {
        if (auto it = mSkewedSymbols.find(source); it != mSkewedSymbols.end()) {
            mSkewedSymbols.erase(it);
            changed = true;
        }
        if (mExecSkewed && received > mLastExecSkewReceived) {
            mExecSkewed = false;
            changed = true;
        }
    } else {
        if (mExecSkewed) {
            mExecSkewed = false;
            changed = true;
        }
        if (!source.empty()) {
            if (auto it = mSkewedSymbols.find(source);
                it != mSkewedSymbols.end()) {
                mSkewedSymbols.erase(it);
                changed = true;
            }
        }
    }
    if (changed && mSkewedSymbols.empty() && !mExecSkewed &&
        mWarnedSkewSign != 0) {
        mWarnedSkewSign = 0;
        mLog.Info("clock skew cleared (venue timestamp within {})",
                  format_skew(threshold));
    }
}

void Runner::CheckQuoteFeeds(types::Timestamp now) {
    const bool warn =
        mOptions.stale_quote_warning > std::chrono::milliseconds::zero();
    // The gate's limits: a venue passed in already gated has no
    // mOptions.risk.
    const bool any_pause = mGate && mGate->HasMaxQuoteAge();
    const auto log_for = [this](const types::Symbol& symbol) -> const auto& {
        const auto* slot = mMultiSlot ? FindSlot(symbol) : nullptr;
        return slot ? slot->log : mLog;
    };
    const auto seconds = [](types::Timestamp::duration d) {
        return std::chrono::duration_cast<std::chrono::seconds>(d).count();
    };
    // The quotes that came since the last check, whatever the market's hours.
    // This runs before every event, so what ends a gap is only noted under
    // the lock, and the calendar is asked only when a limit may have passed.
    struct Back {
        types::Symbol symbol;
        QuoteTimes before;
        QuoteTimes now;
    };
    std::vector<Back> back;
    {
        std::lock_guard lock(mMutex);
        for (auto& [symbol, last] : mLastQuote) {
            const QuoteTimes arrived = mQuoteArrivals.at(symbol).times;
            if ((arrived.usable > last.usable && mGateStale.contains(symbol)) ||
                (arrived.seen > last.seen && mStaleQuotes.contains(symbol))) {
                back.push_back({symbol, last, arrived});
            }
            last = arrived;
        }
    }
    for (const auto& [symbol, before, arrived] : back) {
        const LogContext& log = log_for(symbol);
        if (arrived.usable > before.usable && mGateStale.erase(symbol) > 0) {
            mGate->SetQuotesStale(symbol, false);
            log.Info("quotes for {} again; entries allowed", symbol);
        }
        if (arrived.seen > before.seen && mStaleQuotes.erase(symbol) > 0) {
            log.Info("quotes for {} again, after {} s of open market", symbol,
                     seconds(mHours->OpenDuration(before.seen, arrived.seen)));
        }
    }
    if (!warn && !any_pause) {
        return;
    }
    // Only open time counts: quiet from the close to the open is normal. It
    // is at most the time passed, which is cheaper to work out.
    const auto open_for = [&](types::Timestamp since,
                              std::chrono::milliseconds limit)
        -> std::optional<types::Timestamp::duration> {
        if (now - since < limit || !mHours->IsOpen(now)) {
            return std::nullopt;
        }
        const auto open = mHours->OpenDuration(since, now);
        return open >= limit ? std::optional(open) : std::nullopt;
    };
    for (const auto& [symbol, last] : mLastQuote) {
        if (any_pause && !mGateStale.contains(symbol)) {
            const auto pause = mGate->MaxQuoteAgeFor(symbol);
            const auto unusable =
                pause ? open_for(last.usable, *pause) : std::nullopt;
            if (unusable) {
                mGateStale.insert(symbol);
                mGate->SetQuotesStale(symbol, true);
                log_for(symbol).Warn(
                    "no {} for {} for {} s of open market; the risk gate "
                    "refuses new positions in it until quotes return",
                    last.seen > last.usable ? "quote with both a bid and an ask"
                                            : "quote",
                    symbol, seconds(*unusable));
            }
        }
        if (warn && !mStaleQuotes.contains(symbol)) {
            const auto quiet =
                open_for(last.seen, mOptions.stale_quote_warning);
            if (!quiet) {
                continue;
            }
            // For a strategy that takes quotes; max_quote_age says the rest.
            const auto* slot = FindSlot(symbol);
            if (slot ? slot->needs.quotes : mStrategyQuotes) {
                mStaleQuotes.insert(symbol);
                log_for(symbol).Warn(
                    "no quote for {} for {} s of open market; the feed may be "
                    "stale",
                    symbol, seconds(*quiet));
            }
        }
    }
}

std::optional<types::Timestamp> Runner::BarDue(
    const types::Bar& last, types::Timeframe timeframe) const {
    const auto step = types::FixedDuration(timeframe);
    if (mOptions.late_bar_error <= std::chrono::milliseconds::zero() || !step ||
        *step < std::chrono::days(1)) {
        return std::nullopt;
    }
    // Daily bars are taken to open at 00:00 UTC (SchwabDataSource's, the
    // crypto exchanges'), with each regular session inside one UTC day; a
    // market whose session crosses midnight UTC would need its trading date.
    // The next bar with a regular session in it: in winter after-hours runs
    // to 01:00 UTC the next day, which does not give Saturday or a holiday a
    // daily candle (see SchwabDataSource's DailyBarPoller).
    const types::MarketHours regular = mHours->Regular();
    auto open = last.open_time + *step;
    for (int i = 0; i < 30; ++i, open += *step) {
        if (regular.AnyOpen(open, open + *step)) {
            return open + *step + mOptions.late_bar_error;
        }
    }
    return std::nullopt;
}

std::optional<types::Timestamp> Runner::NextBarDue() const {
    std::optional<types::Timestamp> next;
    for (const auto& [series, window] : mBars) {
        if (window.empty() || mLateBars.contains(series)) {
            continue;
        }
        if (const auto due = BarDue(window.back(), series.second)) {
            next = next ? std::min(*next, *due) : *due;
        }
    }
    return next;
}

void Runner::CheckBarFeeds(types::Timestamp now) {
    for (const auto& [series, window] : mBars) {
        if (window.empty() || mLateBars.contains(series)) {
            continue;
        }
        const auto due = BarDue(window.back(), series.second);
        if (!due || now < *due) {
            continue;
        }
        mLateBars.insert(series);
        const auto close = *due - mOptions.late_bar_error;
        mLog.Error(
            "no {} bar for {} {} min after it closed at {}; the bar stream "
            "may be down",
            types::ToString(series.second), series.first,
            std::chrono::duration_cast<std::chrono::minutes>(now - close)
                .count(),
            types::FormatIso8601(close));
    }
}

void Runner::CheckStreams(types::Timestamp now) {
    // Once a second at most, as it runs after every event; a clock that
    // stepped back checks again.
    if (mLastStreamCheck && now >= *mLastStreamCheck &&
        now - *mLastStreamCheck < std::chrono::seconds(1)) {
        return;
    }
    mLastStreamCheck = now;
    if (mQuoteFeed) {
        if (const auto quiet = mQuoteFeed->Check(now)) {
            mLog.Error(
                "no quotes for any symbol for {} s of open market; the quote "
                "stream may be down",
                std::chrono::duration_cast<std::chrono::seconds>(*quiet)
                    .count());
        }
    }
    // Only once a bar is due: DeliverBar keeps mNextBarDue current otherwise.
    if (mNextBarDue && now >= *mNextBarDue) {
        CheckBarFeeds(now);
        mNextBarDue = NextBarDue();
    }
    const std::uint64_t reconnects = StreamReconnects();
    if (reconnects > mReportedReconnects) {
        const std::uint64_t delta = reconnects - mReportedReconnects;
        mReportedReconnects = reconnects;
        mLog.Info("stream reconnected ({} new, {} total)", delta, reconnects);
    }
}

std::optional<types::Timestamp> Runner::NextSessionEvent() const {
    if (!mSession) {
        return std::nullopt;
    }
    if (!mOpenCalled) {
        return mSession->start;
    }
    if (!mClosingCalled) {
        return std::max(mSession->start, mSession->end - Lead());
    }
    return mSession->end;  // then the next session is found
}

EntryCancels EntriesToCancel(
    const std::vector<types::OrderStatus>& open,
    const std::vector<types::Symbol>& symbols,
    const std::optional<std::vector<types::Position>>& positions,
    const std::optional<std::vector<types::Balance>>& balances) {
    EntryCancels result;
    std::map<std::string, Decimal> base_remaining;
    if (positions && balances) {
        for (const auto& balance : *balances) {
            if (balance.total.Sign() > 0) {
                base_remaining[balance.asset] += balance.total;
            }
        }
        for (const auto& position : *positions) {
            if (position.quantity.Sign() > 0) {
                if (const auto parts = types::SplitSymbol(position.symbol)) {
                    if (const auto it = base_remaining.find(parts->base);
                        it != base_remaining.end()) {
                        it->second =
                            std::max(Decimal(), it->second - position.quantity);
                    }
                }
            }
        }
    }
    std::vector<std::pair<std::string, types::Symbol>> balance_bases;
    std::set<std::string> seen_bases;
    std::map<std::string, Decimal> kept_for_base;
    std::vector<types::Symbol> seen;
    for (const types::Symbol& symbol : symbols) {
        const types::Symbol norm_sym =
            types::NormalizeSymbol(symbol).value_or(symbol);
        if (std::ranges::find(seen, norm_sym) != seen.end()) {
            continue;
        }
        seen.push_back(norm_sym);
        std::vector<const types::OrderStatus*> orders;
        for (const auto& order : open) {
            const types::Symbol order_norm =
                types::NormalizeSymbol(order.symbol).value_or(order.symbol);
            if (order_norm == norm_sym) {
                orders.push_back(&order);
            }
        }
        // Held: the venue's position, or else the remaining base asset held.
        std::optional<Decimal> held;
        bool from_balance = false;
        std::string base_asset;
        if (positions && balances) {
            held = Decimal();
            bool found = false;
            for (const auto& position : *positions) {
                const types::Symbol pos_norm =
                    types::NormalizeSymbol(position.symbol)
                        .value_or(position.symbol);
                if (pos_norm == norm_sym) {
                    held = position.quantity;
                    found = true;
                }
            }
            if (!found) {
                if (const auto parts = types::SplitSymbol(norm_sym)) {
                    base_asset = parts->base;
                    from_balance = true;
                    if (const auto it = base_remaining.find(base_asset);
                        it != base_remaining.end()) {
                        held = it->second;
                    }
                    if (seen_bases.insert(base_asset).second) {
                        balance_bases.emplace_back(base_asset, symbol);
                    }
                } else {
                    held.reset();  // unknown, not flat
                }
            }
        }
        // Legs of one OCO (`oco_id`) stand or fall together (cancelling one on
        // the venue cancels the other) and can fill at most once between them.
        struct OrderGroup {
            std::vector<const types::OrderStatus*> legs;
            bool has_stop = false;
            types::Timestamp created_time{};
        };
        std::vector<OrderGroup> groups;
        std::map<std::string, std::size_t> by_oco;
        for (const types::OrderStatus* order : orders) {
            const bool is_stop = order->type == types::OrderType::kStop;
            if (order->oco_id.empty()) {
                groups.push_back(
                    OrderGroup{{order}, is_stop, order->created_time});
                continue;
            }
            const auto [it, inserted] =
                by_oco.try_emplace(order->oco_id, groups.size());
            if (inserted) {
                groups.push_back(
                    OrderGroup{{order}, is_stop, order->created_time});
            } else {
                OrderGroup& g = groups[it->second];
                g.legs.push_back(order);
                g.has_stop = g.has_stop || is_stop;
                g.created_time = std::min(g.created_time, order->created_time);
            }
        }
        // Stops first (the protection), then oldest first.
        std::ranges::stable_sort(groups, [](const OrderGroup& a,
                                            const OrderGroup& b) {
            return a.has_stop != b.has_stop ? a.has_stop
                                            : a.created_time < b.created_time;
        });
        Decimal room = held ? held->Abs() : Decimal();
        const auto reducing = !held              ? types::Side::kSell
                              : held->Sign() < 0 ? types::Side::kBuy
                                                 : types::Side::kSell;
        bool closing = false;
        for (const OrderGroup& group : groups) {
            bool all_reducing = !held || held->Sign() != 0;
            Decimal remaining;
            for (const types::OrderStatus* leg : group.legs) {
                if (leg->side != reducing) {
                    all_reducing = false;
                }
                remaining = std::max(
                    remaining,
                    std::max(Decimal(), leg->quantity - leg->filled_quantity));
            }
            bool keep = false;
            if (all_reducing) {
                if (!held) {
                    keep = true;
                } else if (remaining <= room) {
                    keep = true;
                    room = room - remaining;
                }
            }
            if (keep) {
                closing = true;
            } else {
                for (const types::OrderStatus* leg : group.legs) {
                    result.ids.push_back(leg->order_id);
                }
            }
        }
        if (from_balance && held && held->Sign() > 0) {
            const Decimal kept = *held - room;
            kept_for_base[base_asset] += kept;
            base_remaining[base_asset] =
                std::max(Decimal(), base_remaining[base_asset] - kept);
        }
        if (!from_balance && held && held->Sign() != 0 && !closing) {
            result.unprotected.push_back(symbol);
            result.unprotected_quantities[symbol] = *held;
        }
    }
    for (const auto& [base, first_symbol] : balance_bases) {
        if (base_remaining[base].Sign() > 0 && kept_for_base[base].IsZero()) {
            result.unprotected.push_back(first_symbol);
            result.unprotected_quantities[first_symbol] = base_remaining[base];
        }
    }
    return result;
}

void Runner::CancelEntries() {
    CancelEntriesForSymbols(mSymbols, mLog, /*record_stop_dust=*/true);
}

void Runner::CancelEntriesForSymbols(const std::vector<types::Symbol>& symbols,
                                     const LogContext& log,
                                     bool record_stop_dust) {
    auto open = mVenue->GetOpenOrders();
    if (!open) {
        log.Error(
            "could not read open orders to cancel entries on stop; any left "
            "open stay open: {}",
            open.error().ToString());
        return;
    }
    std::optional<std::vector<types::Position>> positions;
    std::optional<std::vector<types::Balance>> balances;
    auto fetched_positions = mVenue->GetPositions();
    auto fetched_balances = mVenue->GetBalances();
    if (fetched_positions && fetched_balances) {
        positions = std::move(*fetched_positions);
        balances = std::move(*fetched_balances);
    } else {
        log.Warn(
            "could not read holdings on stop; keeping open sells and "
            "cancelling open buys: {}",
            (fetched_positions ? fetched_balances.error()
                               : fetched_positions.error())
                .ToString());
    }
    const auto plan = EntriesToCancel(*open, symbols, positions, balances);
    const auto& ids = plan.ids;
    std::set<types::Symbol> norm_targets;
    for (const auto& sym : symbols) {
        norm_targets.insert(types::NormalizeSymbol(sym).value_or(sym));
    }
    std::size_t kept = 0;
    for (const auto& order : *open) {
        const types::Symbol order_norm =
            types::NormalizeSymbol(order.symbol).value_or(order.symbol);
        if (norm_targets.contains(order_norm) &&
            std::ranges::find(ids, order.order_id) == ids.end()) {
            ++kept;
            log.Info("left open on stop: {} {} {} {}", order.order_id,
                     order.symbol,
                     order.side == types::Side::kBuy ? "buy" : "sell",
                     (order.quantity - order.filled_quantity).ToString());
        }
    }
    std::size_t cancelled = 0;
    for (const auto& id : ids) {
        if (auto outcome = mVenue->CancelOrder(id); !outcome) {
            log.Error("could not cancel order {} on stop: {}", id,
                      outcome.error().ToString());
        } else if (*outcome == trading::CancelOutcome::kCancelled) {
            ++cancelled;
        } else if (*outcome == trading::CancelOutcome::kAlreadyFilled) {
            log.Warn(
                "order {} filled before it could be cancelled on stop; the "
                "strategy hears of the fill before it stops",
                id);
        }
    }
    for (const auto& symbol : plan.unprotected) {
        const auto qty_it = plan.unprotected_quantities.find(symbol);
        const Decimal qty = qty_it != plan.unprotected_quantities.end()
                                ? qty_it->second
                                : Decimal();
        types::Symbol warn_symbol = symbol;
        std::optional<types::SymbolInfo::Dust> dust;
        if (qty.Sign() > 0) {
            if (const auto info = mData->GetSymbolInfo(symbol)) {
                dust = info->CheckDust(qty, CurrentPriceFor(symbol));
            }
            if (dust) {
                const types::Symbol norm_sym =
                    types::NormalizeSymbol(symbol).value_or(symbol);
                const bool from_position =
                    positions &&
                    std::ranges::any_of(*positions, [&](const auto& pos) {
                        return types::NormalizeSymbol(pos.symbol)
                                   .value_or(pos.symbol) == norm_sym;
                    });
                if (!from_position) {
                    if (const auto parts = types::SplitSymbol(norm_sym)) {
                        for (const auto& other : symbols) {
                            const types::Symbol other_norm =
                                types::NormalizeSymbol(other).value_or(other);
                            if (other_norm == norm_sym) {
                                continue;
                            }
                            const auto other_parts =
                                types::SplitSymbol(other_norm);
                            if (!other_parts ||
                                other_parts->base != parts->base) {
                                continue;
                            }
                            const auto other_info = mData->GetSymbolInfo(other);
                            if (!other_info ||
                                !other_info->IsDust(qty,
                                                    CurrentPriceFor(other))) {
                                if (other_info) {
                                    warn_symbol = other;
                                }
                                dust.reset();
                                break;
                            }
                        }
                    }
                }
            }
        }
        if (dust) {
            if (record_stop_dust) {
                mStopDust.push_back("dust: " +
                                    types::FormatDust(symbol, qty, *dust));
            }
        } else {
            log.Warn("{} is held with no order left open to close it",
                     warn_symbol);
        }
    }
    if (cancelled > 0 || kept > 0) {
        log.Info(
            "on stop, cancelled {} entry order(s), left {} closing order(s) "
            "open",
            cancelled, kept);
    }
}

void Runner::End() {
    if (!mBegun) {
        return;
    }
    mBegun = false;
    // Nothing is queued by the poller from here on. A poll it queued behind
    // the StopEvent is never handled: its fills are found again by the poll
    // below (only with a recorder or the entry cancel), its order changes
    // are dropped, since the strategy is stopping.
    StopPoller();
    {
        std::lock_guard lock(mPollerMutex);
        mStoppingExecutions = true;
    }
    // Entries are cancelled before the last poll, so an entry that filled
    // first still reaches OnFill, where a strategy places its protective
    // stop.
    if (mOptions.cancel_entries_on_stop) {
        Guarded("the entry cancel", [this] { CancelEntries(); });
    }
    if (AnyRecorder() || mOptions.cancel_entries_on_stop) {
        PollFills();  // fills that landed since the last poll
    }
    // Stop the streams first so nothing is enqueued after the last hook.
    for (auto& sub : mSubscriptions) {
        sub->Stop();
    }
    std::uint64_t final_reconnects = 0;
    std::size_t conflated = 0;
    std::size_t dropped = 0;
    {
        std::lock_guard lock(mMutex);
        final_reconnects = CountActiveReconnectsLocked();
        mFinishedStreamReconnects = final_reconnects;
        mQuoteSub = nullptr;
        mActiveStreams.clear();
        conflated = mConflated;
        dropped = mDroppedBars;
    }
    const bool watched = std::exchange(mWatchingStreams, false);
    mSubscriptions.clear();
    if (watched || final_reconnects > 0 || conflated > 0 || dropped > 0) {
        mLog.Info(
            "stream summary: {} reconnect(s), {} conflated quote(s), {} "
            "dropped bar(s)",
            final_reconnects, conflated, dropped);
    }
    for (const std::string& dust : mStopDust) {
        mLog.Info("{}", dust);
    }
    mStopDust.clear();
    {
        std::lock_guard lock(mPollerMutex);
        mSubscribingExecutions = false;
        mStreamLive = false;
        mLastStreamLive = {};
        mLastStreamDown = {};
        mLiveTransitionCatchUp = false;
        mVenueCatchUp = false;
    }
    for (auto& slot : mSlots) {
        if (slot.faulted || !slot.strategy) {
            continue;
        }
        try {
            slot.strategy->OnStop(*slot.context);
        } catch (const std::exception& e) {
            slot.log.Error("OnStop threw: {}", e.what());
            if (mOptions.fail_on_hook_exception && !mHookError) {
                mHookError = MakeError(ErrorCategory::kInternal,
                                       "slot '" + slot.label +
                                           "' OnStop threw: " + e.what())
                                 .error();
            }
        } catch (...) {
            slot.log.Error("OnStop threw a non-standard exception");
            if (mOptions.fail_on_hook_exception && !mHookError) {
                mHookError =
                    MakeError(ErrorCategory::kInternal,
                              "slot '" + slot.label +
                                  "' OnStop threw a non-standard exception")
                        .error();
            }
        }
    }
    if (mLiveSkewSampling) {
        mLiveSkewSampling->store(false, std::memory_order_relaxed);
    }
    SaveCounters(/*now=*/true);
    const types::Timestamp finish_now = mClock();
    for (auto& slot : mSlots) {
        if (slot.recorder) {
            slot.recorder->Finish(finish_now);
        }
    }
}

void Runner::SetLoopCallback(std::function<void()> callback,
                             std::chrono::milliseconds max_idle_sleep) {
    mOnLoopTurn = std::move(callback);
    mMaxIdleSleep = max_idle_sleep;
}

types::Result<void> Runner::Run() {
    mReconcileHoldings =
        mOptions.holdings_check_interval > std::chrono::milliseconds::zero();
    if (mLiveSkewSampling) {
        mLiveSkewSampling->store(true, std::memory_order_relaxed);
    }
    if (auto begun = Begin(); !begun) {
        if (mLiveSkewSampling) {
            mLiveSkewSampling->store(false, std::memory_order_relaxed);
        }
        mReconcileHoldings = false;
        return begun;
    }

    if (mPushed ||
        mOptions.fill_poll_interval > std::chrono::milliseconds::zero()) {
        StartPoller();
    }
    if (mQuoteFeed) {
        mQuoteFeed->Start(mClock());
    }
    if (mPaper) {
        std::lock_guard lock(mMutex);
        for (const auto& [symbol, arrival] : mQuoteArrivals) {
            if (arrival.max_age) {
                mPaper->SetMaxQuoteAge(symbol, *arrival.max_age);
            }
        }
    }
    mWatchingStreams = true;
    mNextBarDue = NextBarDue();
    if (mReconcileHoldings) {
        mLastHoldingsCheck = mClock();
    }
    if (mOnLoopTurn) {
        mOnLoopTurn();
    }
    for (bool running = true; running;) {
        // The deadline paces the recorder's ticks when nothing arrives, and
        // wakes the loop for the next session hook.
        const auto steady = std::chrono::steady_clock::now();
        std::optional<SteadyTime> deadline;
        if (const auto interval = CurrentPollInterval();
            interval > std::chrono::milliseconds::zero()) {
            deadline = steady + interval;
        }
        if (mOnLoopTurn && mMaxIdleSleep > std::chrono::milliseconds::zero()) {
            const SteadyTime idle = steady + mMaxIdleSleep;
            deadline = deadline ? std::min(*deadline, idle) : idle;
        }
        if (!mSubscriptions.empty() || mQuoteFeed ||
            (!mLastQuote.empty() && (mOptions.stale_quote_warning >
                                         std::chrono::milliseconds::zero() ||
                                     (mGate && mGate->HasMaxQuoteAge())))) {
            // Often enough to notice a feed gone quiet with nothing else
            // arriving.
            const SteadyTime check = steady + std::chrono::seconds(10);
            deadline = deadline ? std::min(*deadline, check) : check;
        }
        if (const auto due = NextSessionEvent()) {
            // At least every minute, so a session the calendar shortens
            // meanwhile is seen (CheckSession re-reads it).
            const auto wait = std::clamp<types::Timestamp::duration>(
                *due - mClock(), types::Timestamp::duration::zero(),
                std::chrono::minutes(1));
            const SteadyTime at = steady + wait;
            deadline = deadline ? std::min(*deadline, at) : at;
        }
        if (mNextBarDue) {
            // At most a minute, like the session events; at least a second,
            // as CheckStreams runs at most once a second.
            const auto wait = std::clamp<types::Timestamp::duration>(
                *mNextBarDue - mClock(), std::chrono::seconds(1),
                std::chrono::minutes(1));
            const SteadyTime at = steady + wait;
            deadline = deadline ? std::min(*deadline, at) : at;
        }
        for (const auto& slot : mSlots) {
            if (slot.faulted || !slot.next_timer) {
                continue;
            }
            // At most an interval, so a clock that steps back cannot stall
            // the timer (CheckTimer re-arms it).
            const auto wait = std::clamp<types::Timestamp::duration>(
                *slot.next_timer - mClock(), types::Timestamp::duration::zero(),
                slot.timer_interval);
            const SteadyTime at = steady + wait;
            deadline = deadline ? std::min(*deadline, at) : at;
        }
        if (mReconcileHoldings && mLastHoldingsCheck) {
            const auto due =
                *mLastHoldingsCheck + mOptions.holdings_check_interval;
            const auto wait = std::clamp<types::Timestamp::duration>(
                due - mClock(), types::Timestamp::duration::zero(),
                mOptions.holdings_check_interval);
            const SteadyTime at = steady + wait;
            deadline = deadline ? std::min(*deadline, at) : at;
        }
        const bool any_queued_orders =
            std::ranges::any_of(mSlots, [](const StrategySlot& s) {
                return s.recorder && s.recorder->HasQueuedOrders();
            });
        if (any_queued_orders) {
            const SteadyTime flush = steady + RunRecorder::kOrderFlushInterval;
            deadline = deadline ? std::min(*deadline, flush) : flush;
        }
        if (const auto due = mRecorder ? mRecorder->AccountSyncDue(mClock())
                                       : std::nullopt) {
            // The account sync starts (and is logged) on time even when
            // nothing else wakes the loop. At most a minute, like the session
            // events.
            const auto wait = std::clamp<types::Timestamp::duration>(
                *due - mClock(), types::Timestamp::duration::zero(),
                std::chrono::minutes(1));
            const SteadyTime at = steady + wait;
            deadline = deadline ? std::min(*deadline, at) : at;
        }
        auto event = Pop(deadline);
        CheckSession(mClock());
        if (mOptions.fail_on_hook_exception && mHookError) {
            break;
        }
        CheckQuoteFeeds(mClock());
        CheckTimer(mClock());
        if (mOptions.fail_on_hook_exception && mHookError) {
            break;
        }
        if (event) {
            running = Handle(*event);
        }
        if (mOptions.fail_on_hook_exception && mHookError) {
            break;
        }
        if (running && mReconcileHoldings) {
            CheckHoldings(mClock());
        }
        // After the event: a bar that was waiting in the queue counts.
        CheckStreams(mClock());
        const types::Timestamp tick_now = mClock();
        for (auto& slot : mSlots) {
            if (slot.recorder) {
                slot.recorder->Tick(tick_now);
            }
        }
        KeepAccount();
        SaveCounters();
        if (running && mOnLoopTurn) {
            mOnLoopTurn();
        }
    }

    End();
    if (mOptions.fail_on_hook_exception && mHookError) {
        return std::unexpected(*mHookError);
    }
    return {};
}

bool Runner::Drain() {
    if (mHookError) {
        return false;
    }
    CheckSession(mClock());
    if (mHookError) {
        return false;
    }
    CheckTimer(mClock());
    if (mHookError) {
        return false;
    }
    do {
        while (auto event = TryPop()) {
            if (!Handle(*event) || mHookError) {
                return false;
            }
        }
        if (mHookError) {
            return false;
        }
    } while (Poll() > 0 && !mHookError);
    return !mHookError;
}

void Runner::SubscribeExecutions() {
    mPushed = false;
    {
        std::lock_guard lock(mPollerMutex);
        mStoppingExecutions = false;
        mSubscribingExecutions = true;
        mStreamLive = false;
        mLastStreamLive = {};
        mLastStreamDown = {};
        mLiveTransitionCatchUp = false;
        mVenueCatchUp = false;
    }
    auto sub = mVenue->StreamExecutions(
        [this](const trading::ExecutionUpdate& update) {
            if (update.live || update.catch_up) {
                NoteStreamExecution(update);
            }
            if (update.fill || update.order) {
                mTracker->NoteVenueExecution(update);
                const types::Timestamp rx = mClock();
                bool stream_live = false;
                types::Timestamp last_live{};
                types::Timestamp last_down{};
                {
                    std::lock_guard lock(mPollerMutex);
                    stream_live = mStreamLive;
                    last_live = mLastStreamLive;
                    last_down = mLastStreamDown;
                }
                Push(ExecutionEvent{update, rx, stream_live, last_live,
                                    last_down});
            }
        });
    {
        std::lock_guard lock(mPollerMutex);
        mSubscribingExecutions = false;
        if (!sub) {
            mStoppingExecutions = true;
            mStreamLive = false;
            mLastStreamLive = {};
            mLastStreamDown = {};
            mLiveTransitionCatchUp = false;
            mVenueCatchUp = false;
        }
    }
    if (!sub) {
        if (sub.error().category != ErrorCategory::kNotImplemented) {
            mLog.Warn("no pushed executions, polling: {}",
                      sub.error().ToString());
        }
        return;
    }
    {
        std::lock_guard lock(mMutex);
        mActiveStreams.push_back(sub->get());
    }
    mPushed = true;
    mSubscriptions.push_back(std::move(*sub));
}

void Runner::NoteStreamExecution(const trading::ExecutionUpdate& update) {
    bool log_down = false;
    bool wake = false;
    const types::Timestamp now = mClock();
    {
        std::lock_guard lock(mPollerMutex);
        if (mStoppingExecutions) {
            return;
        }
        if (update.live) {
            if (*update.live) {
                if (mStreamLive && !mSubscribingExecutions) {
                    mLastStreamDown = now;
                }
                mStreamLive = true;
                mLastStreamLive = now;
                // A synchronous `live = true` inside StreamExecutions
                // (PaperTradingVenue) precedes OnStart, so no order is out yet;
                // every later `live = true` (even without an intervening
                // `live = false`) catches up over REST.
                if (!mSubscribingExecutions) {
                    mLiveTransitionCatchUp = true;
                    wake = true;
                }
            } else if (mStreamLive) {
                mStreamLive = false;
                mLastStreamDown = now;
                log_down = true;
                wake = true;
            }
        }
        if (update.catch_up) {
            mVenueCatchUp = true;
            wake = true;
        }
    }
    if (log_down) {
        mLog.Warn("execution stream is down; falling back to REST polling");
    }
    if (wake) {
        mPollerWake.notify_one();
    }
}

std::chrono::milliseconds Runner::CurrentPollInterval() {
    if (!mPushed) {
        return mOptions.fill_poll_interval;
    }
    std::lock_guard lock(mPollerMutex);
    return mStreamLive ? mOptions.fill_backstop_interval
                       : mOptions.fill_poll_interval;
}

void Runner::HandleExecution(const ExecutionEvent& event) {
    const trading::ExecutionUpdate& update = event.update;
    const types::Timestamp received = event.received;
    if (update.fill) {
        const types::Fill& fill = *update.fill;
        const bool was_seen =
            !fill.fill_id.empty() && mSeenFills.contains(fill.fill_id);
        const types::Timestamp horizon = mFillCursor - kSeenFillHorizon;
        std::optional<types::Timestamp> pushed_unverified;
        const bool delivered = DeliverFill(fill, &pushed_unverified);
        if (delivered ||
            (!was_seen && fill.time < horizon &&
             (mTracker->Orders()->KnowsOrder(fill.order_id, fill.symbol) ||
              (!fill.client_order_id.empty() &&
               mVenue->OwnsClientOrderId(fill.client_order_id))))) {
            NoteExecutionClockSkew(fill, received);
        }
        if (pushed_unverified) {
            mPendingUnverified =
                mPendingUnverified
                    ? std::min(*mPendingUnverified, *pushed_unverified)
                    : *pushed_unverified;
            if (!fill.fill_id.empty() &&
                std::ranges::find(mHeldPushedFills, fill.fill_id,
                                  &types::Fill::fill_id) ==
                    mHeldPushedFills.end()) {
                mHeldPushedFills.push_back(fill);
            }
            mLastFillPollSeq = mNextFillPollSeq.fetch_add(1);
            {
                std::lock_guard lock(mPollerMutex);
                mHasPendingUnverified.store(true);
                mPendingPreStart = *mPendingUnverified < mRunStart;
                if (mPendingPreStart) {
                    ++mPendingPreStartGen;
                }
            }
            mPollerWake.notify_one();
        }
        CommitFillCursor(mPendingUnverified);
        FlushRecorders();
    }
    if (mOptions.fail_on_hook_exception && mHookError) {
        return;
    }
    if (update.order && mTracker->Note(*update.order)) {
        if (!update.fill && mWatchingStreams && mOrderLatency &&
            event.stream_live) {
            const types::Timestamp rx =
                received > types::Timestamp{} ? received : mClock();
            const auto local_placed_at = mTracker->LocalPlacedAt(
                update.order->symbol, update.order->order_id);
            const bool unbroken_session =
                local_placed_at && event.last_stream_live <= *local_placed_at &&
                event.last_stream_down < *local_placed_at;
            const bool just_placed =
                unbroken_session && rx >= *local_placed_at &&
                rx - *local_placed_at <= std::chrono::seconds(1) &&
                (update.order->state != types::OrderState::kPartiallyFilled ||
                 update.order->updated_time > update.order->created_time);
            const bool after_any_outage =
                event.last_stream_down > types::Timestamp{}
                    ? (update.order->updated_time > event.last_stream_down &&
                       update.order->updated_time > event.last_stream_live)
                    : (update.order->updated_time + std::chrono::minutes(1) >=
                       mRunStart);
            const bool fresh_terminal =
                !types::IsActive(update.order->state) &&
                update.order->updated_time > types::Timestamp{} &&
                after_any_outage &&
                (update.order->created_time == types::Timestamp{} ||
                 update.order->updated_time > update.order->created_time ||
                 just_placed);
            const types::Timestamp venue_ts =
                update.order->updated_time > types::Timestamp{}
                    ? update.order->updated_time
                : update.order->state == types::OrderState::kNew
                    ? update.order->created_time
                    : types::Timestamp{};
            if ((fresh_terminal ||
                 (types::IsActive(update.order->state) && just_placed)) &&
                venue_ts > types::Timestamp{}) {
                mOrderLatency->RecordOffset(trading::kClockSkewMetric,
                                            venue_ts - rx);
            }
        }
        if (auto* slot =
                FindSlotForOrder(update.order->symbol, update.order->order_id);
            slot && !slot->faulted) {
            RunHook(*slot, "OnOrderUpdate", [&] {
                slot->strategy->OnOrderUpdate(*slot->context, *update.order);
            });
        }
    }
}

bool Runner::Handle(const Event& event) {
    if (const auto* bar = std::get_if<BarEvent>(&event)) {
        HandleBar(*bar);
    } else if (const auto* execution = std::get_if<ExecutionEvent>(&event)) {
        HandleExecution(*execution);
    } else if (const auto* polled = std::get_if<PolledEvent>(&event)) {
        DeliverPolled(*polled);
    } else if (const auto* quote = std::get_if<QuoteEvent>(&event)) {
        NoteQuoteClockSkew(*quote);
        if (mHours->IsOpen(mClock()) && QuotePrice(quote->quote)) {
            mQuotedAt[quote->quote.symbol] =
                quote->quote.received_time > types::Timestamp{}
                    ? quote->quote.received_time
                    : mClock();
        }
        auto* slot = FindSlot(quote->quote.symbol);
        if (auto price = QuotePrice(quote->quote)) {
            NoteLastPrice(quote->quote.symbol, *price);
            if (mGate || AnyRecorder()) {
                // The runner's own quotes reach the gate only in the hours
                // the strategy's bars cover: a pre-market or after-hours
                // print would otherwise pause or halt on a price the
                // strategy never trades at.
                const bool takes_quotes =
                    slot ? slot->needs.quotes : mStrategyQuotes;
                if (mGate && (takes_quotes || mHours->IsOpen(mClock()))) {
                    mGate->NoteReferencePrice(quote->quote.symbol, *price);
                }
                if (slot && slot->recorder) {
                    slot->recorder->NotePrice(quote->quote.symbol, *price);
                }
            }
        }
        if (slot && slot->needs.quotes && !slot->faulted) {
            RunHook(*slot, "OnQuote", [&] {
                slot->strategy->OnQuote(*slot->context, quote->quote);
            });
        }
    } else {
        return false;
    }
    return true;
}

types::Result<void> Runner::Warmup() {
    const types::Timestamp now = mClock();
    for (auto& slot : mSlots) {
        const LogContext& warn_log = mMultiSlot ? slot.log : mLog;
        for (types::Timeframe timeframe : slot.needs.bar_timeframes) {
            for (const types::Symbol& symbol : slot.symbols) {
                auto& window = mBars[{symbol, timeframe}];
                if (slot.needs.warmup_bars == 0) {
                    continue;
                }
                if (window.size() >= slot.needs.warmup_bars) {
                    continue;
                }
                // The newest bars, however much closed time lies between them.
                auto bars = data::RecentBars(*mData, symbol, timeframe,
                                             slot.needs.warmup_bars, now);
                if (!bars) {
                    return std::unexpected(bars.error());
                }
                window.assign(bars->begin(), bars->end());
                if (window.size() < slot.needs.warmup_bars) {
                    warn_log.Warn(
                        "warmup for {} {} has {} of the {} bars asked for",
                        symbol, types::ToString(timeframe), window.size(),
                        slot.needs.warmup_bars);
                }
                if (!window.empty()) {
                    NoteLastPrice(symbol, window.back().close);
                    if (mGate) {
                        mGate->NoteReferencePrice(symbol, window.back().close);
                    }
                    if (slot.recorder &&
                        BarCloseTime(window.back(), timeframe) >=
                            now - kFreshBarAge) {
                        slot.recorder->NotePrice(symbol, window.back().close);
                    }
                }
            }
        }
    }
    return {};
}

types::Result<Runner::StartingBasis> Runner::LoadStartingBasis(
    bool quote_stream) {
    StartingBasis basis;
    basis.since = mClock();
    if (!mGate && !AnyRecorder()) {
        return basis;
    }
    auto positions = mVenue->GetPositions();
    if (!positions) {
        if (mGate) {
            // Fails closed: the gate's limits need the positions.
            return std::unexpected(positions.error());
        }
        mLog.Warn("recording P&L without the starting positions: {}",
                  positions.error().ToString());
        return basis;
    }
    // Counted from after the positions were read: a fill landing during the
    // read is in them and must not be polled again (no strategy order is
    // open yet, so nothing of the run's own can fill in the gap).
    basis.since = mClock();
    basis.venue_positions = *positions;
    basis.venue_positions_loaded = true;
    basis.positions = std::move(*positions);
    // The reconciled cost basis is the recorder's, and the gate's for what
    // the strategy adopts (AdoptForGate), so nothing below can stop the run:
    // a failure records P&L from no starting holdings, and the gate counts
    // what is adopted at the startup price.
    if (!basis.positions.empty() || mPaper || !mOptions.starting_fills ||
        (!AnyRecorder() && !AnyMayAdopt())) {
        return basis;
    }
    // `starting_fills` stamps `since` after its sync returns, so a fill the
    // sync fetched is in the starting history (and `seen_fill_ids`) and not
    // polled again. A fill after the sync's fetch but before `since` is in
    // neither the history nor the polls, only in GetBalances(): it is valued
    // as excess at the startup price, never counted twice. CancelAll() above
    // cleared open orders on `mSymbols`, so any such fill is from outside the
    // run; one landing during the GetBalances() round trip after `since`
    // could still appear in both the wallet balance and GetFills(since).
    auto starting = mOptions.starting_fills(*mVenue, mClock);
    if (!starting) {
        basis.since = mClock();
        mLog.Warn("starting cost basis without stored account fills: {}",
                  starting.error().ToString());
        return basis;
    }
    basis.since = starting->since;
    const types::Timestamp keep = basis.since - std::chrono::hours(2);
    for (const types::Fill& fill : starting->fills) {
        if (fill.time >= keep && !fill.fill_id.empty()) {
            basis.seen_fill_ids.push_back(fill.fill_id);
        }
    }
    auto balances = mVenue->GetBalances();
    if (!balances) {
        basis.balances_failed = true;
        mLog.Warn("starting cost basis without the starting balances: {}",
                  balances.error().ToString());
        return basis;
    }
    basis.balances = *balances;
    std::set<types::Symbol> run_symbols;
    std::set<std::string> run_bases;
    std::vector<types::Symbol> reconcile_symbols;
    for (const auto& raw : mSymbols) {
        const types::Symbol sym = types::NormalizeSymbol(raw).value_or(raw);
        if (run_symbols.insert(sym).second) {
            reconcile_symbols.push_back(sym);
            if (const auto parts = types::SplitSymbol(sym)) {
                run_bases.insert(parts->base);
            }
        }
    }
    std::set<types::Symbol> seen_reconcile = run_symbols;
    for (const auto& raw : mOptions.account_symbols) {
        const types::Symbol sym = types::NormalizeSymbol(raw).value_or(raw);
        const auto parts = types::SplitSymbol(sym);
        if (parts && run_bases.contains(parts->base) &&
            seen_reconcile.insert(sym).second) {
            reconcile_symbols.push_back(sym);
        }
    }
    std::map<types::Symbol, std::optional<StartupMark>> cached_marks;
    auto reconciled = trading::ReconcileStartingPositions(
        reconcile_symbols, starting->fills, *balances,
        [&](const types::Symbol& sym) -> std::optional<Decimal> {
            if (!run_symbols.contains(sym)) {
                return std::nullopt;
            }
            auto [it, inserted] = cached_marks.try_emplace(sym);
            if (inserted) {
                it->second =
                    StartupReferencePrice(sym, basis.since, quote_stream);
                if (it->second) {
                    NoteLastPrice(sym, it->second->price);
                    basis.marks.emplace_back(sym, *it->second);
                } else {
                    basis.unpriceable_marks.insert(sym);
                }
            }
            return it->second ? std::optional<Decimal>(it->second->price)
                              : std::nullopt;
        },
        &basis.reconciled_excess);
    basis.positions.clear();
    for (auto& pos : reconciled) {
        if (run_symbols.contains(pos.symbol)) {
            basis.positions.push_back(std::move(pos));
        }
    }
    basis.replayed = true;
    return basis;
}

Runner::PendingAdoption Runner::PrepareAdoption(StartingBasis& basis,
                                                bool quote_stream) {
    PendingAdoption pending;
    pending.replayed = basis.replayed;
    for (const auto& pos : basis.venue_positions) {
        pending
            .covered[types::NormalizeSymbol(pos.symbol).value_or(pos.symbol)] +=
            pos.quantity;
    }
    if (basis.replayed) {
        for (const auto& pos : basis.positions) {
            if (pos.quantity.Sign() <= 0 || pos.average_price.Sign() <= 0) {
                continue;
            }
            const types::Symbol sym =
                types::NormalizeSymbol(pos.symbol).value_or(pos.symbol);
            AdoptedCost entry;
            entry.cost = pos.average_price;
            entry.history_quantity = pos.quantity;
            if (const auto ex = basis.reconciled_excess.find(sym);
                ex != basis.reconciled_excess.end()) {
                entry.history_quantity = ex->second.history_quantity;
                if (ex->second.reference_price) {
                    entry.startup_priced_quantity = ex->second.excess_quantity;
                    entry.startup_price = ex->second.reference_price;
                } else {
                    entry.has_unpriced_excess =
                        ex->second.excess_quantity.Sign() > 0;
                }
            }
            pending.cost[sym] = entry;
        }
    }
    // The startup price for a symbol the history does not price, worked out
    // here so the adoption, which can run inside the strategy's first order,
    // makes no venue or data call. Only for a strategy that may adopt, and
    // only a coin the account holds beyond the venue's position can be
    // adopted, so only those are priced.
    if (!AnyMayAdopt()) {
        return pending;
    }
    if (!basis.balances && !basis.balances_failed) {
        if (auto fetched = mVenue->GetBalances()) {
            basis.balances = std::move(*fetched);
        } else {
            basis.balances_failed = true;
            mLog.Warn(
                "could not read the starting balances (for the risk gate's "
                "startup prices and the holdings check): {}",
                fetched.error().ToString());
        }
    }
    if (!basis.balances) {
        return pending;
    }
    std::map<std::string, Decimal> held_assets;
    for (const auto& balance : *basis.balances) {
        if (balance.total.Sign() > 0) {
            held_assets[balance.asset] += balance.total;
        }
    }
    for (const auto& raw : mSymbols) {
        const types::Symbol sym = types::NormalizeSymbol(raw).value_or(raw);
        const auto parts = types::SplitSymbol(sym);
        if (!parts || pending.cost.contains(sym) ||
            pending.price.contains(sym) ||
            basis.unpriceable_marks.contains(sym)) {
            continue;
        }
        const auto held = held_assets.find(parts->base);
        const auto covered = pending.covered.find(sym);
        if (held == held_assets.end() || (covered != pending.covered.end() &&
                                          held->second <= covered->second)) {
            continue;
        }
        const auto marked = std::ranges::find(
            basis.marks, sym, [](const auto& entry) { return entry.first; });
        if (marked != basis.marks.end()) {
            pending.price[sym] = marked->second.price;
        } else if (const auto mark =
                       StartupReferencePrice(sym, basis.since, quote_stream)) {
            NoteLastPrice(sym, mark->price);
            pending.price[sym] = mark->price;
        } else {
            basis.unpriceable_marks.insert(sym);
        }
    }
    return pending;
}

void Runner::AdoptForGate() {
    if (!mPendingAdoption) {
        return;
    }
    for (std::size_t i = 0; i < mSlots.size(); ++i) {
        AdoptForGateSlot(i);
    }
    mPendingAdoption.reset();
}

void Runner::AdoptForGateSlot(std::size_t slot_index) {
    if (!mPendingAdoption || slot_index >= mSlots.size()) {
        return;
    }
    StrategySlot& slot = mSlots[slot_index];
    if (slot.gate_adopted || !slot.strategy) {
        return;
    }
    slot.gate_adopted = true;
    PendingAdoption& pending = *mPendingAdoption;
    const LogContext& log = mMultiSlot ? slot.log : mLog;

    std::map<types::Symbol, Decimal> taken;
    for (const auto& [raw, quantity] : slot.strategy->AdoptedPositions()) {
        taken[types::NormalizeSymbol(raw).value_or(raw)] += quantity;
    }
    std::vector<types::Position> adopted;
    for (const auto& [sym, quantity] : taken) {
        const auto covered_it = pending.covered.find(sym);
        const Decimal covered = covered_it != pending.covered.end()
                                    ? covered_it->second
                                    : Decimal();
        // A spot venue reports no positions; one that does (Schwab, the
        // paper venue) counts its own, so only what is beyond them is new
        // to the gate. Shorts are the venue's to report.
        if (covered.IsNegative()) {
            continue;
        }
        const Decimal beyond = quantity - covered;
        if (beyond.Sign() <= 0) {
            continue;
        }
        pending.covered[sym] = covered + beyond;
        std::optional<Decimal> mark = CurrentPriceFor(sym);
        if (!mark) {
            if (const auto price_it = pending.price.find(sym);
                price_it != pending.price.end() &&
                price_it->second.Sign() > 0) {
                mark = price_it->second;
            } else if (const auto cost_it = pending.cost.find(sym);
                       cost_it != pending.cost.end()) {
                if (cost_it->second.startup_price &&
                    cost_it->second.startup_price->Sign() > 0) {
                    mark = *cost_it->second.startup_price;
                } else if (cost_it->second.cost.Sign() > 0) {
                    mark = cost_it->second.cost;
                }
            }
        }
        const auto info_it = mSymbolInfos.find(sym);
        if (info_it != mSymbolInfos.end() &&
            info_it->second.IsDust(beyond, mark)) {
            continue;
        }
        const std::string amount = beyond.Normalized().ToString();
        Decimal cost;
        if (const auto it = pending.cost.find(sym); it != pending.cost.end()) {
            const AdoptedCost& entry = it->second;
            cost = entry.cost;
            if (entry.has_unpriced_excess && beyond > entry.history_quantity) {
                const Decimal counted = entry.history_quantity;
                const Decimal unpriced = beyond - counted;
                const auto counted_mark =
                    mark ? mark
                         : (cost.Sign() > 0 ? std::optional<Decimal>(cost)
                                            : std::nullopt);
                if (counted.Sign() <= 0 ||
                    (info_it != mSymbolInfos.end() &&
                     info_it->second.IsDust(counted, counted_mark))) {
                    log.Warn(
                        "risk gate: fill history explains only {} of the {} {} "
                        "the strategy took over at its start, and there is no "
                        "startup price for the rest: the gate does not count "
                        "them, close them, or let them be sold while it is "
                        "halted",
                        counted.Normalized().ToString(), amount, sym);
                    continue;
                }
                log.Warn(
                    "risk gate: fill history explains only {} of the {} {} the "
                    "strategy took over at its start, and there is no startup "
                    "price for the rest: counting {} {} at {} and leaving the "
                    "unpriced {} out",
                    counted.Normalized().ToString(), amount, sym,
                    counted.Normalized().ToString(), sym,
                    cost.Normalized().ToString(),
                    unpriced.Normalized().ToString());
                adopted.push_back({sym, counted, cost, Decimal()});
                continue;
            }
            if (entry.history_quantity.Sign() == 0) {
                log.Warn(
                    "risk gate: no fill history for the {} {} the strategy "
                    "took over at its start; counting them at the startup "
                    "price, {}, so a loss on them before this start is not "
                    "counted",
                    amount, sym, cost.Normalized().ToString());
            } else if (entry.startup_priced_quantity.Sign() > 0) {
                const Decimal total =
                    entry.history_quantity + entry.startup_priced_quantity;
                log.Warn(
                    "risk gate: fill history explains only {} of {} {} ({} "
                    "valued at the startup price, {}); counting the {} {} the "
                    "strategy took over at its start at their blended cost, "
                    "{}, so a loss before this start on the unexplained part "
                    "is not counted",
                    entry.history_quantity.Normalized().ToString(),
                    total.Normalized().ToString(), sym,
                    entry.startup_priced_quantity.Normalized().ToString(),
                    entry.startup_price->Normalized().ToString(), amount, sym,
                    cost.Normalized().ToString());
            } else {
                log.Info(
                    "risk gate: counting the {} {} the strategy took over at "
                    "its start at their cost from the fill history, {}",
                    amount, sym, cost.Normalized().ToString());
            }
        } else if (const auto price = pending.price.find(sym);
                   price != pending.price.end()) {
            cost = price->second;
            if (!pending.replayed) {
                log.Warn(
                    "risk gate: no fill history for the {} {} the strategy "
                    "took over at its start (it is replayed only with a "
                    "[database], on a live spot venue); counting them at the "
                    "startup price, {}, so a loss on them before this start "
                    "is not counted",
                    amount, sym, cost.Normalized().ToString());
            } else {
                log.Warn(
                    "risk gate: no fill history for the {} {} the strategy "
                    "took over at its start; counting them at the startup "
                    "price, {}, so a loss on them before this start is not "
                    "counted",
                    amount, sym, cost.Normalized().ToString());
            }
        } else {
            log.Warn(
                "risk gate: no fill history and no price for the {} {} the "
                "strategy took over at its start: the gate does not count "
                "them, close them, or let them be sold while it is halted",
                amount, sym);
            continue;
        }
        adopted.push_back({sym, beyond, cost, Decimal()});
    }
    if (adopted.empty()) {
        return;
    }
    if (auto counted = mGate->AdoptPositions(adopted); !counted) {
        log.Error(
            "risk gate: could not count the holdings the strategy took over "
            "at its start: {}",
            counted.error().ToString());
    }
    if (std::ranges::all_of(
            mSlots, [](const StrategySlot& s) { return s.gate_adopted; })) {
        mPendingAdoption.reset();
    }
}

void Runner::NoteLastPrice(const types::Symbol& symbol,
                           const types::Decimal& price) {
    if (price.Sign() <= 0) {
        return;
    }
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mMutex);
    mLastPrices[norm] = price;
}

std::optional<types::Decimal> Runner::CurrentPriceFor(
    const types::Symbol& symbol) const {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    {
        std::lock_guard lock(mMutex);
        for (const types::Symbol* candidate : {&symbol, &norm}) {
            if (const auto pq = mPendingQuotes.find(*candidate);
                pq != mPendingQuotes.end()) {
                if (const auto price = QuotePrice(pq->second.quote);
                    price && price->Sign() > 0) {
                    return price;
                }
            }
        }
        if (const auto it = mLastPrices.find(norm);
            it != mLastPrices.end() && it->second.Sign() > 0) {
            return it->second;
        }
    }
    std::optional<std::pair<types::Timestamp, Decimal>> newest;
    for (const auto& [series, window] : mBars) {
        if ((series.first != symbol && series.first != norm) ||
            window.empty() || window.back().close.Sign() <= 0) {
            continue;
        }
        const auto close_time = BarCloseTime(window.back(), series.second);
        if (!newest || close_time >= newest->first) {
            newest.emplace(close_time, window.back().close);
        }
    }
    if (newest) {
        return newest->second;
    }
    return std::nullopt;
}

std::optional<Runner::StartupMark> Runner::StartupReferencePrice(
    const types::Symbol& symbol, types::Timestamp now, bool quote_stream) {
    const auto pending_quote_price = [&]() -> std::optional<Decimal> {
        std::lock_guard lock(mMutex);
        const auto it = mPendingQuotes.find(symbol);
        if (it == mPendingQuotes.end()) {
            return std::nullopt;
        }
        const auto price = QuotePrice(it->second.quote);
        return price && price->Sign() > 0 ? price : std::nullopt;
    };
    if (const auto price = pending_quote_price()) {
        return StartupMark{*price, true};
    }
    const auto newest_close =
        [&](const std::vector<types::Bar>& bars,
            types::Timeframe timeframe) -> std::optional<StartupMark> {
        if (bars.empty() || bars.back().close.Sign() <= 0) {
            return std::nullopt;
        }
        const bool fresh =
            BarCloseTime(bars.back(), timeframe) >= now - kFreshBarAge;
        return StartupMark{bars.back().close, fresh};
    };

    std::optional<std::pair<types::Timestamp, Decimal>> newest_bar;
    for (const auto& [series, window] : mBars) {
        if (series.first != symbol || window.empty() ||
            window.back().close.Sign() <= 0) {
            continue;
        }
        const auto close_time = BarCloseTime(window.back(), series.second);
        if (!newest_bar || close_time >= newest_bar->first) {
            newest_bar.emplace(close_time, window.back().close);
        }
    }
    if (newest_bar && newest_bar->first >= now - kFreshBarAge) {
        return StartupMark{newest_bar->second, true};
    }

    if (auto bars = mData->GetBars(symbol, types::Timeframe::kM1,
                                   now - kFreshBarAge, now)) {
        if (auto mark = newest_close(*bars, types::Timeframe::kM1)) {
            return mark;
        }
    }

    if (quote_stream) {
        std::unique_lock lock(mMutex);
        mWake.wait_for(lock, std::chrono::milliseconds(200), [&] {
            const auto it = mPendingQuotes.find(symbol);
            if (it == mPendingQuotes.end()) {
                return false;
            }
            const auto p = QuotePrice(it->second.quote);
            return p && p->Sign() > 0;
        });
        if (const auto it = mPendingQuotes.find(symbol);
            it != mPendingQuotes.end()) {
            if (const auto price = QuotePrice(it->second.quote);
                price && price->Sign() > 0) {
                return StartupMark{*price, true};
            }
        }
    }

    // Up to a day old: good enough for a cost basis, but not fresh enough
    // (unless it closed in the last 15 minutes) to mark the recorder with.
    if (auto bars = mData->GetBars(symbol, types::Timeframe::kH1,
                                   now - std::chrono::hours(24), now)) {
        return newest_close(*bars, types::Timeframe::kH1);
    }
    return std::nullopt;
}

void Runner::HandleBar(const BarEvent& event) {
    const auto step = types::FixedDuration(event.timeframe);
    const auto& window = mBars[{event.symbol, event.timeframe}];
    if (step && !window.empty()) {
        const types::Timestamp expected = window.back().open_time + *step;
        // A gap that is all closed time (a night, a weekend, a holiday) has
        // no bars to fetch; daily bars exist only on regular-session days.
        const bool had_session =
            *step >= std::chrono::days(1)
                ? mHours->Regular().AnyOpen(expected, event.bar.open_time)
                : mHours->AnyOpen(expected, event.bar.open_time);
        if (event.bar.open_time > expected && had_session) {
            // Bars that closed while the stream was down are not replayed.
            auto gap = mData->GetBars(event.symbol, event.timeframe, expected,
                                      event.bar.open_time);
            if (gap) {
                for (const types::Bar& bar : *gap) {
                    if (mOptions.fail_on_hook_exception && mHookError) {
                        return;
                    }
                    DeliverBar(event.symbol, event.timeframe, bar, false);
                }
            } else {
                mLog.Warn("could not backfill {} {} bars: {}", event.symbol,
                          types::ToString(event.timeframe),
                          gap.error().ToString());
            }
        }
    }
    if (mOptions.fail_on_hook_exception && mHookError) {
        return;
    }
    DeliverBar(event.symbol, event.timeframe, event.bar, true);
}

void Runner::DeliverBar(const types::Symbol& symbol, types::Timeframe timeframe,
                        const types::Bar& bar, bool newest) {
    auto& window = mBars[{symbol, timeframe}];
    if (!window.empty() && bar.open_time <= window.back().open_time) {
        return;
    }
    window.push_back(bar);
    const auto win_it = mSeriesWindow.find({symbol, timeframe});
    const std::size_t max_bars =
        win_it != mSeriesWindow.end() ? win_it->second : mWindowSize;
    if (window.size() > max_bars) {
        window.erase(window.begin(),
                     window.begin() +
                         static_cast<std::ptrdiff_t>(window.size() - max_bars));
    }
    const auto step = types::FixedDuration(timeframe);
    if (step && *step >= std::chrono::days(1)) {
        if (mLateBars.erase({symbol, timeframe}) > 0) {
            mLog.Info("{} bars for {} again", types::ToString(timeframe),
                      symbol);
        }
        if (mWatchingStreams) {  // not in a backtest, which never Run()s
            mNextBarDue = NextBarDue();
        }
    }
    // A bar missed in a disconnect comes late: its close must not stand in
    // for the market's price now, which a loss limit would act on.
    const auto closed = BarCloseTime(bar, timeframe);
    const auto quoted = mQuotedAt.find(symbol);
    const bool current =
        newest && (!step || mClock() < closed + *step) &&
        (quoted == mQuotedAt.end() || quoted->second <= closed);
    auto* slot = FindSlot(symbol);
    if (current) {
        NoteLastPrice(symbol, bar.close);
        if (mGate) {
            mGate->NoteReferencePrice(symbol, bar.close);
        }
        if (slot && slot->recorder) {
            slot->recorder->NotePrice(symbol, bar.close);
        }
    }
    if (slot && !slot->faulted &&
        (!mMultiSlot ||
         std::ranges::find(slot->needs.bar_timeframes, timeframe) !=
             slot->needs.bar_timeframes.end())) {
        RunHook(*slot, "OnBar", [&] {
            slot->strategy->OnBar(*slot->context, symbol, timeframe, bar);
        });
    }
}

std::size_t Runner::Poll() {
    bool live_catch_up = false;
    bool venue_catch_up = false;
    bool stream_live = false;
    {
        std::lock_guard lock(mPollerMutex);
        live_catch_up = std::exchange(mLiveTransitionCatchUp, false);
        venue_catch_up = std::exchange(mVenueCatchUp, false);
        stream_live = mStreamLive;
    }
    if (live_catch_up && stream_live) {
        mLog.Info("execution stream is live; catching up fills and orders");
    } else if (venue_catch_up) {
        mLog.Info(
            "execution stream requested catch-up; polling fills and "
            "orders");
    }
    const std::size_t fills = PollFills();
    return fills + DeliverPolled(PolledEvent{{}, FetchOrders(), false});
}

std::size_t Runner::PollFills() {
    auto fetched = FetchFills();
    return DeliverPolled(PolledEvent{std::move(fetched.fills),
                                     {},
                                     fetched.ok,
                                     fetched.seq,
                                     fetched.polled_at});
}

void Runner::StartPoller() {
    {
        std::lock_guard lock(mPollerMutex);
        mPollerStop = false;
    }
    mPoller = std::thread([this] {
        SteadyTime last_poll = std::chrono::steady_clock::now();
        types::Timestamp last_poll_clock{};
        // When the last poll that read the fills started: one that failed
        // delivers nothing, so it cannot have dropped a held-back fill.
        types::Timestamp last_ok_poll_clock{};
        std::uint64_t last_poll_gen = 0;
        std::unique_lock lock(mPollerMutex);
        for (;;) {
            while (!mPollerStop && !mLiveTransitionCatchUp) {
                const SteadyTime now = std::chrono::steady_clock::now();
                const auto active_interval =
                    mPushed && mStreamLive ? mOptions.fill_backstop_interval
                                           : mOptions.fill_poll_interval;
                std::optional<SteadyTime> due;
                if (active_interval > std::chrono::milliseconds::zero()) {
                    due = last_poll + active_interval;
                }
                if (mVenueCatchUp) {
                    // A venue's catch-up polls no sooner than
                    // fill_poll_interval after the last poll: the rate the
                    // venue is polled at without a stream, so a stream that
                    // keeps dropping events cannot spend the venue's request
                    // budget faster than polling would.
                    const SteadyTime catch_up_due =
                        mOptions.fill_poll_interval >
                                std::chrono::milliseconds::zero()
                            ? last_poll + mOptions.fill_poll_interval
                            : now;
                    due = due ? std::min(*due, catch_up_due) : catch_up_due;
                }
                const types::Timestamp lead_end = mRunStart + kFillStartLead;
                if (mPendingPreStart && (last_poll_gen != mPendingPreStartGen ||
                                         last_poll_clock < lead_end)) {
                    // A held-back pre-start fill either gets its order claimed
                    // or is dropped once kFillStartLead has passed after
                    // mRunStart, even when fill_backstop_interval is off or
                    // longer than what remains of the lead.
                    const types::Timestamp clock_now = mClock();
                    const SteadyTime lead_due =
                        clock_now >= lead_end ? now
                                              : now + (lead_end - clock_now);
                    due = due ? std::min(*due, lead_due) : lead_due;
                }
                // Until a poll from the end of the lead on has read the fills
                // (and so dropped it), look again at the rate polling runs
                // without a stream. Only for a fill stamped before the start,
                // which the lead bounds: one after it stays unverified as
                // long as its ownership cannot be checked (the venue down or
                // limiting us), and is retried at the usual polls.
                if (mPendingPreStart && last_ok_poll_clock < lead_end) {
                    if (mOptions.fill_poll_interval >
                        std::chrono::milliseconds::zero()) {
                        const SteadyTime retry_due =
                            last_poll + mOptions.fill_poll_interval;
                        due = due ? std::min(*due, retry_due) : retry_due;
                    } else if (!due) {
                        due = last_poll + std::chrono::seconds(1);
                    }
                }
                if (!due) {
                    mPollerWake.wait(lock);
                    continue;
                }
                if (now >= *due) {
                    break;
                }
                mPollerWake.wait_until(lock, *due);
            }
            if (mPollerStop) {
                break;
            }
            // Cleared before unlocking so a transition or catch-up arriving
            // while this poll is in flight latches a follow-up pass instead of
            // being lost.
            const bool live_catch_up =
                std::exchange(mLiveTransitionCatchUp, false);
            const bool venue_catch_up = std::exchange(mVenueCatchUp, false);
            const bool stream_live = mStreamLive;
            const std::uint64_t poll_gen = mPendingPreStartGen;
            lock.unlock();
            const types::Timestamp poll_clock = mClock();
            bool fills_read = false;
            // Venues return errors rather than throw, but an exception here
            // would end the process: log it and poll again next time.
            try {
                if (live_catch_up && stream_live) {
                    mLog.Info(
                        "execution stream is live; catching up fills and "
                        "orders");
                } else if (venue_catch_up) {
                    mLog.Info(
                        "execution stream requested catch-up; polling fills "
                        "and orders");
                }
                auto fetched = FetchFills();
                fills_read = fetched.ok;
                PolledEvent polled{std::move(fetched.fills), FetchOrders(),
                                   fetched.ok, fetched.seq, fetched.polled_at};
                if (!polled.fills.empty() || !polled.orders.empty() ||
                    (polled.fill_poll_ok && mHasPendingUnverified.load())) {
                    Push(std::move(polled));
                }
            } catch (const std::exception& e) {
                mLog.Error("poll threw: {}", e.what());
            } catch (...) {
                mLog.Error("poll threw a non-standard exception");
            }
            last_poll = std::chrono::steady_clock::now();
            lock.lock();
            last_poll_clock = poll_clock;
            if (fills_read) {
                last_ok_poll_clock = poll_clock;
            }
            last_poll_gen = poll_gen;
        }
    });
}

void Runner::StopPoller() {
    if (!mPoller.joinable()) {
        return;
    }
    {
        std::lock_guard lock(mPollerMutex);
        mPollerStop = true;
    }
    mPollerWake.notify_one();
    mPoller.join();  // waits out a poll in flight
}

std::vector<types::OrderStatus> Runner::FetchOrders() {
    const auto tracked = mTracker->Active();
    const auto overdue =
        mTracker->TakeOverdueFilled(mOptions.overdue_fill_polls);
    const auto unanswered = mTracker->PendingUnanswered();
    if (tracked.empty() && overdue.empty() && unanswered.empty()) {
        return {};
    }

    const std::size_t max_missing =
        std::max<std::size_t>(mOptions.missing_order_polls, 1);
    const std::size_t max_unanswered =
        std::max<std::size_t>(mOptions.unanswered_order_polls, 1);
    OrderTracker::PollGuard poll_guard(*mTracker);
    std::vector<types::OrderStatus> changed;
    if (!tracked.empty()) {
        auto open = mVenue->GetOpenOrders();
        if (!open) {
            mLog.Warn("could not read open orders: {}",
                      open.error().ToString());
        } else {
            std::map<std::string, const types::OrderStatus*> open_by_key;
            std::map<std::string, const types::OrderStatus*> open_by_id;
            for (const types::OrderStatus& status : *open) {
                open_by_key[OrderTracker::OrderKey(status.symbol,
                                                   status.order_id)] = &status;
                if (status.symbol.empty()) {
                    open_by_id[status.order_id] = &status;
                }
            }
            for (const auto& [key, seen] : tracked) {
                types::OrderStatus status;
                auto it = open_by_key.find(key);
                if (it == open_by_key.end() && seen.symbol.empty()) {
                    for (auto m = open_by_key.begin(); m != open_by_key.end();
                         ++m) {
                        if (m->first.ends_with('\n' + seen.order_id)) {
                            it = m;
                            break;
                        }
                    }
                }
                if (it != open_by_key.end()) {
                    status = *it->second;
                    mTracker->NoteFound(seen.symbol, seen.order_id, status);
                } else if (auto id_it = open_by_id.find(seen.order_id);
                           id_it != open_by_id.end()) {
                    status = *id_it->second;
                    mTracker->NoteFound(seen.symbol, seen.order_id, status);
                } else {
                    // Not open any more: ask what became of it.
                    auto closed = mVenue->GetOrder(seen.symbol, seen.order_id);
                    if (!closed) {
                        if (closed.error().category ==
                            ErrorCategory::kNotFound) {
                            auto missing = mTracker->NoteNotFound(
                                seen.symbol, seen.order_id, max_missing,
                                poll_guard);
                            if (!missing) {
                                continue;
                            }
                            if (missing->terminal) {
                                mLog.Error(
                                    "order {} ({}) was not found on the venue "
                                    "after {} poll(s) ({}); ending it",
                                    seen.order_id, seen.symbol, missing->polls,
                                    closed.error().ToString());
                                changed.push_back(
                                    std::move(*missing->terminal));
                            } else {
                                mLog.Warn(
                                    "could not look up order {}: {} ({}/{})",
                                    seen.order_id, closed.error().ToString(),
                                    missing->polls, max_missing);
                            }
                        } else {
                            mLog.Warn("could not look up order {}: {}",
                                      seen.order_id, closed.error().ToString());
                        }
                        continue;
                    }
                    status = std::move(*closed);
                    mTracker->NoteFound(seen.symbol, seen.order_id, status);
                }
                // Checked again on delivery, where the tracker is updated.
                if (mTracker->QueuePolled(status, poll_guard)) {
                    changed.push_back(std::move(status));
                }
            }
        }
    }

    for (const auto& item : overdue) {
        if (item.first_warning) {
            if (item.seen_quantity.Sign() > 0) {
                mLog.Warn(
                    "order {} ({}) was acknowledged as filled, but only {} of "
                    "{} has arrived after {} poll(s); looking it up",
                    item.order_id, item.symbol, item.seen_quantity.ToString(),
                    item.quantity.ToString(), item.polls);
            } else {
                mLog.Warn(
                    "order {} ({}) was acknowledged as filled, but no fill has "
                    "arrived after {} poll(s); looking it up",
                    item.order_id, item.symbol, item.polls);
            }
        }
        auto looked = mVenue->GetOrder(item.symbol, item.order_id);
        if (!looked) {
            if (looked.error().category == ErrorCategory::kNotFound) {
                if (auto expired = mTracker->EndOverdueFilled(
                        item.symbol, item.order_id, mOptions.overdue_fill_polls,
                        "venue answered not found", nullptr, poll_guard)) {
                    if (item.seen_quantity.Sign() > 0) {
                        mLog.Error(
                            "order {} ({}) was acknowledged as filled, but "
                            "the venue reports it not found after only {} of "
                            "{} arrived; ending it",
                            item.order_id, item.symbol,
                            item.seen_quantity.ToString(),
                            item.quantity.ToString());
                    } else {
                        mLog.Error(
                            "order {} ({}) was acknowledged as filled, but "
                            "the venue reports it not found and no fill "
                            "arrived; ending it",
                            item.order_id, item.symbol);
                    }
                    changed.push_back(std::move(*expired));
                }
            } else {
                mLog.Warn("could not look up overdue filled order {}: {}",
                          item.order_id, looked.error().ToString());
            }
            continue;
        }
        if (looked->order_id.empty()) {
            looked->order_id = item.order_id;
        }
        if (looked->state != types::OrderState::kFilled) {
            if (mTracker->ResolveOverdueFilled(item.symbol, item.order_id,
                                               mOptions.overdue_fill_polls,
                                               *looked)) {
                mLog.Error(
                    "order {} ({}) was acknowledged as filled, but the venue "
                    "now reports {} (filled {} of {})",
                    item.order_id, item.symbol, types::ToString(looked->state),
                    looked->filled_quantity.ToString(),
                    looked->quantity.ToString());
                if (mTracker->QueuePolled(*looked, poll_guard)) {
                    changed.push_back(std::move(*looked));
                }
            }
            continue;
        }
        if (looked->filled_quantity.Sign() > 0 &&
            item.seen_quantity >= looked->filled_quantity) {
            if (mTracker->ResolveOverdueFilled(item.symbol, item.order_id,
                                               mOptions.overdue_fill_polls,
                                               *looked) &&
                mTracker->QueuePolled(*looked, poll_guard)) {
                changed.push_back(std::move(*looked));
            }
            continue;
        }
        // Confirmed filled: its fills are late, not lost. Ending it here
        // would tell the strategy it ended with only what has arrived, and
        // the late fill would then come for an order it gave up on (a
        // breakout entry would leave a position without its stop). Alert
        // once and keep waiting; the holdings check catches a fill that
        // never comes.
        if (mTracker->ConfirmOverdueFilled(item.symbol, item.order_id)) {
            mLog.Error(
                "order {} ({}) is confirmed filled on the venue (filled {}), "
                "but only {} has appeared in GetFills after {} poll(s); "
                "waiting for its fills",
                item.order_id, item.symbol, looked->filled_quantity.ToString(),
                item.seen_quantity.ToString(), item.polls);
        }
    }

    for (const auto& item : unanswered) {
        auto looked = mTracker->LookupUnansweredForPoll(item.pending);
        if (!looked) {
            if (trading::IsAckMismatch(looked.error())) {
                mLog.Error(
                    "unanswered order on {} failed acknowledgement check: {}",
                    item.pending.symbol, looked.error().ToString());
                if (mGate) {
                    mGate->HaltSymbol(item.pending.symbol,
                                      looked.error().message);
                }
                if (auto ended = mTracker->NoteUnansweredNotFound(
                        item.pending.id, 1, poll_guard,
                        types::OrderState::kRejected, looked.error().message)) {
                    for (auto& st : ended->terminals) {
                        changed.push_back(std::move(st));
                    }
                }
            } else {
                mLog.Warn("could not look up unanswered order on {}: {}",
                          item.pending.symbol, looked.error().ToString());
            }
            continue;
        }
        if (!looked->found.empty()) {
            std::string summary;
            for (const auto& st : looked->found) {
                if (!summary.empty()) {
                    summary += ", ";
                }
                summary += st.order_id + " (" +
                           std::string(types::ToString(st.state)) + ")";
            }
            if (mTracker->ResolveUnanswered(item.pending.id, looked->found,
                                            poll_guard, changed)) {
                mLog.Warn(
                    "unanswered order on {} found on the venue: {}; "
                    "releasing entry hold",
                    item.pending.symbol, summary);
                continue;
            }
        }
        auto step = mTracker->NoteUnansweredNotFound(
            item.pending.id, max_unanswered, poll_guard);
        if (!step) {
            continue;
        }
        if (!step->terminals.empty()) {
            mLog.Error(
                "unanswered order on {} was not found on the venue after {} "
                "poll(s); releasing entry hold",
                item.pending.symbol, step->polls);
            for (auto& st : step->terminals) {
                changed.push_back(std::move(st));
            }
        } else {
            mLog.Warn("unanswered order on {} not found yet ({}/{})",
                      item.pending.symbol, step->polls, max_unanswered);
        }
    }
    poll_guard.Commit();
    return changed;
}

Runner::FetchedFills Runner::FetchFills() {
    // Stamp sequence BEFORE GetFills(since) so an older background poll queued
    // behind FetchOrders() cannot overwrite mPendingUnverified set by a newer
    // CheckHoldings poll or pushed execution on the Run() thread.
    const std::uint64_t seq = mNextFillPollSeq.fetch_add(1);
    // A pushed fill moves the cursor on, so a fill the push missed can be
    // older than it: with pushes, look back as far as the duplicate check
    // reaches.
    const types::Timestamp cursor{
        std::chrono::milliseconds(mPublishedCursor.load())};
    const types::Timestamp since =
        mPushed ? std::max(mFillWindowStart, cursor - kSeenFillHorizon)
                : cursor;
    auto fills = mVenue->GetFills(since);
    if (!fills) {
        mLog.Warn("could not read fills: {}", fills.error().ToString());
        return {{}, false, seq, {}};
    }
    const types::Timestamp polled_at = mClock();
    const auto by_time = [](const types::Fill& a, const types::Fill& b) {
        return a.time < b.time;
    };
    // Venues return fills oldest first, so this is usually a no-op (and a
    // sort allocates a buffer on every poll).
    if (!std::ranges::is_sorted(*fills, by_time)) {
        std::stable_sort(fills->begin(), fills->end(), by_time);
    }
    mTracker->NoteFillPoll(*fills);
    return {std::move(*fills), true, seq, polled_at};
}

std::size_t Runner::DeliverPolled(const PolledEvent& polled) {
    std::size_t delivered = 0;
    std::optional<types::Timestamp> earliest_unverified;
    std::set<std::string> polled_ids;
    bool aborted = false;
    for (const types::Fill& fill : polled.fills) {
        if (mOptions.fail_on_hook_exception && mHookError) {
            aborted = true;
            break;
        }
        if (!fill.fill_id.empty()) {
            polled_ids.insert(fill.fill_id);
        }
        // GetFills includes fills at exactly the cursor, so the last poll's
        // newest fills come back every time; pushed ones come back too.
        if (DeliverFill(fill, &earliest_unverified)) {
            if (mOrderLatency && polled.polled_at > types::Timestamp{} &&
                fill.time > types::Timestamp{}) {
                const bool placed_this_run =
                    mTracker->LocalPlacedAt(fill.symbol, fill.order_id)
                        .has_value() ||
                    (!fill.client_order_id.empty() &&
                     mVenue->OwnsClientOrderId(fill.client_order_id));
                if (fill.time >= mRunStart ||
                    (placed_this_run &&
                     fill.time + std::chrono::minutes(1) >= mRunStart)) {
                    mOrderLatency->RecordOffset(trading::kFillVisibilityMetric,
                                                polled.polled_at - fill.time);
                }
            }
            ++delivered;
        }
    }
    if (!aborted && !(mOptions.fail_on_hook_exception && mHookError) &&
        polled.fill_poll_ok && !mHeldPushedFills.empty()) {
        std::vector<types::Fill> held = std::move(mHeldPushedFills);
        mHeldPushedFills.clear();
        for (std::size_t idx = 0; idx < held.size(); ++idx) {
            if (mOptions.fail_on_hook_exception && mHookError) {
                aborted = true;
                mHeldPushedFills.insert(
                    mHeldPushedFills.end(),
                    held.begin() + static_cast<std::ptrdiff_t>(idx),
                    held.end());
                break;
            }
            const types::Fill& fill = held[idx];
            if (mSeenFills.contains(fill.fill_id)) {
                continue;
            }
            if (polled_ids.contains(fill.fill_id)) {
                mHeldPushedFills.push_back(fill);
                continue;
            }
            std::optional<types::Timestamp> still_unverified;
            if (DeliverFill(fill, &still_unverified)) {
                ++delivered;
            } else if (still_unverified) {
                mHeldPushedFills.push_back(fill);
                earliest_unverified =
                    earliest_unverified
                        ? std::min(*earliest_unverified, *still_unverified)
                        : *still_unverified;
            }
        }
    }
    if (!aborted && !(mOptions.fail_on_hook_exception && mHookError) &&
        polled.fill_poll_ok && polled.fill_poll_seq > mLastFillPollSeq) {
        mLastFillPollSeq = polled.fill_poll_seq;
        mPendingUnverified = earliest_unverified;
        bool wake_poller = false;
        {
            std::lock_guard lock(mPollerMutex);
            mHasPendingUnverified.store(mPendingUnverified.has_value());
            const bool pre_start =
                mPendingUnverified && *mPendingUnverified < mRunStart;
            if (pre_start && !mPendingPreStart) {
                ++mPendingPreStartGen;
                wake_poller = true;
            } else if (mPendingUnverified) {
                wake_poller = true;
            }
            mPendingPreStart = pre_start;
        }
        if (wake_poller) {
            mPollerWake.notify_one();
        }
        CommitFillCursor(mPendingUnverified);
    } else if (!polled.fills.empty() || earliest_unverified) {
        if (earliest_unverified) {
            mPendingUnverified =
                mPendingUnverified
                    ? std::min(*mPendingUnverified, *earliest_unverified)
                    : *earliest_unverified;
            {
                std::lock_guard lock(mPollerMutex);
                mHasPendingUnverified.store(true);
                const bool pre_start = *mPendingUnverified < mRunStart;
                if (pre_start && !mPendingPreStart) {
                    ++mPendingPreStartGen;
                }
                mPendingPreStart = pre_start;
            }
            mPollerWake.notify_one();
        }
        CommitFillCursor(mPendingUnverified);
    }
    FlushRecorders();
    for (const types::OrderStatus& status : polled.orders) {
        if (mOptions.fail_on_hook_exception && mHookError) {
            break;
        }
        if (auto next = mTracker->TakePolled(status)) {
            ++delivered;
            if (auto* slot = FindSlotForOrder(next->symbol, next->order_id);
                slot && !slot->faulted) {
                RunHook(*slot, "OnOrderUpdate", [&] {
                    slot->strategy->OnOrderUpdate(*slot->context, *next);
                });
            }
        }
    }
    return delivered;
}

void Runner::NoteFillTime(types::Timestamp fill_time) {
    if (fill_time > mMaxFillTime) {
        mMaxFillTime = fill_time;
    }
}

void Runner::CommitFillCursor(
    const std::optional<types::Timestamp>& earliest_unverified) {
    const types::Timestamp target =
        earliest_unverified ? std::min(mMaxFillTime, *earliest_unverified)
                            : mMaxFillTime;
    if (target != mFillCursor) {
        mFillCursor = target;
        mPublishedCursor = mFillCursor.time_since_epoch().count();
        const types::Timestamp keep = mFillCursor - kSeenFillHorizon;
        std::erase_if(mSeenFills,
                      [keep](const auto& seen) { return seen.second < keep; });
    }
}

void Runner::RecordBaseFill(const types::Fill& fill) {
    const types::Symbol sym =
        types::NormalizeSymbol(fill.symbol).value_or(fill.symbol);
    const auto parts = types::SplitSymbol(sym);
    if (!parts) {
        return;
    }
    const Decimal base_fee =
        fill.fee_asset == parts->base ? fill.fee : Decimal();
    if (fill.side == types::Side::kBuy) {
        mNetBaseFills[parts->base] += fill.quantity - base_fee;
    } else {
        mNetBaseFills[parts->base] -= fill.quantity + base_fee;
    }
}

bool Runner::DeliverFill(const types::Fill& fill,
                         std::optional<types::Timestamp>* earliest_unverified) {
    if (!fill.fill_id.empty() && mSeenFills.contains(fill.fill_id)) {
        return false;
    }
    if (fill.price.Sign() <= 0 || fill.quantity.Sign() < 0 ||
        fill.fee.Sign() < 0) {
        if (!fill.fill_id.empty()) {
            mSeenFills.emplace(fill.fill_id, fill.time);
            NoteFillTime(fill.time);
        }
        mLog.Error(
            "dropping fill '{}' (order '{}', symbol '{}') with impossible "
            "values: price={}, quantity={}, fee={}",
            fill.fill_id, fill.order_id, fill.symbol, fill.price.ToString(),
            fill.quantity.ToString(), fill.fee.ToString());
        return false;
    }
    const types::Timestamp horizon = mFillCursor - kSeenFillHorizon;
    if (fill.time < horizon) {
        mLog.Warn(
            "dropping fill {} from {}, older than the duplicate check reaches",
            fill.fill_id, types::FormatIso8601(fill.time));
        return false;
    }

    const auto verdict = mTracker->Orders()->Classify(fill, *mTracker);
    const bool pre_start = fill.time < mRunStart;
    const bool lead_over = mClock() >= mRunStart + kFillStartLead;
    // A fill stamped before the start that is not the run's (an earlier
    // run's or a manual order's, which a venue that does not share its fills
    // still reports as ours; one the strategy adopted, whose fill is in the
    // starting balances), or whose ownership still cannot be checked once the
    // lead has passed after the start.
    const auto drop_pre_start = [&] {
        if (!fill.fill_id.empty()) {
            mSeenFills.emplace(fill.fill_id, fill.time);
        }
        if (mTracker->Orders()->NoteForeignFillWarned(fill.fill_id)) {
            mLog.Info(
                "ignoring fill '{}' on {} stamped before the start, of order "
                "'{}' this run did not place or could not check",
                fill.fill_id, fill.symbol, fill.order_id);
        }
        NoteFillTime(fill.time);
        return false;
    };
    if (verdict.ownership == trading::FillOwnership::kUnverified) {
        if (pre_start && lead_over) {
            return drop_pre_start();
        }
        mLog.Warn(
            "could not verify whether fill '{}' (order '{}') belongs to this "
            "run: {}; retrying on next poll",
            fill.fill_id, fill.order_id, verdict.detail);
        if (earliest_unverified) {
            *earliest_unverified =
                *earliest_unverified
                    ? std::min(**earliest_unverified, fill.time)
                    : fill.time;
        }
        return false;
    }
    if (verdict.ownership == trading::FillOwnership::kForeign) {
        if (!fill.fill_id.empty()) {
            mSeenFills.emplace(fill.fill_id, fill.time);
        }
        if (mTracker->Orders()->NoteForeignFillWarned(fill.fill_id)) {
            mLog.Warn("ignoring fill '{}' on {} for foreign order '{}' ({})",
                      fill.fill_id, fill.symbol, fill.order_id, verdict.detail);
        }
        NoteFillTime(fill.time);
        return false;
    }
    if (pre_start &&
        !mTracker->Orders()->PlacedOrder(fill.order_id, fill.symbol)) {
        if (!lead_over &&
            !mTracker->Orders()->KnowsOrder(fill.order_id, fill.symbol)) {
            // Its order may be the run's and not known yet (an unanswered
            // placement not claimed yet): look again at the next poll, until
            // the lead has passed after the start too. One known but adopted
            // never becomes the run's: dropped at once.
            if (earliest_unverified) {
                *earliest_unverified =
                    *earliest_unverified
                        ? std::min(**earliest_unverified, fill.time)
                        : fill.time;
            }
            return false;
        }
        return drop_pre_start();
    }

    if (!mSeenFills.emplace(fill.fill_id, fill.time).second) {
        return false;
    }
    NoteFillTime(fill.time);
    if (const auto overfill = mTracker->NoteDeliveredFill(fill)) {
        mLog.Error(
            "order '{}' on {} overfilled: cumulative fills {} exceed requested "
            "quantity {}",
            fill.order_id, fill.symbol, overfill->first.ToString(),
            overfill->second.ToString());
    }
    NoteLastPrice(fill.symbol, fill.price);
    RecordBaseFill(fill);
    auto* slot = FindSlotForOrder(fill.symbol, fill.order_id);
    if (slot && slot->recorder) {
        slot->recorder->NoteFill(fill);
    }
    if (slot && !slot->faulted) {
        RunHook(*slot, "OnFill",
                [&] { slot->strategy->OnFill(*slot->context, fill); });
    }
    return true;
}

bool Runner::HasQueuedExecutions() const {
    std::lock_guard lock(mMutex);
    return std::ranges::any_of(mEvents, [](const Event& ev) {
        return std::holds_alternative<ExecutionEvent>(ev) ||
               std::holds_alternative<PolledEvent>(ev);
    });
}

types::Result<std::map<std::string, Decimal>> Runner::ReadAccountHoldings(
    bool include_shorts) {
    auto balances = mVenue->GetBalances();
    if (!balances) {
        return std::unexpected(balances.error());
    }
    std::map<std::string, Decimal> out;
    for (const auto& bal : *balances) {
        out[bal.asset] = bal.total;
    }
    if (include_shorts) {
        auto positions = mVenue->GetPositions();
        if (!positions) {
            return std::unexpected(positions.error());
        }
        for (const auto& pos : *positions) {
            if (pos.quantity.Sign() < 0) {
                const types::Symbol sym =
                    types::NormalizeSymbol(pos.symbol).value_or(pos.symbol);
                if (const auto parts = types::SplitSymbol(sym)) {
                    out[parts->base] = pos.quantity;
                }
            }
        }
    }
    return out;
}

void Runner::CheckHoldings(types::Timestamp now) {
    if (!mReconcileHoldings || mBaseAssets.empty() ||
        mOptions.holdings_check_interval <= std::chrono::milliseconds::zero()) {
        return;
    }
    if (mLastHoldingsCheck && now >= *mLastHoldingsCheck &&
        now - *mLastHoldingsCheck < mOptions.holdings_check_interval) {
        return;
    }
    const auto schedule_retry = [&] {
        const auto retry = std::min<std::chrono::milliseconds>(
            mOptions.holdings_check_interval, std::chrono::seconds(5));
        mLastHoldingsCheck = now - mOptions.holdings_check_interval + retry;
    };
    const bool any_busy =
        std::ranges::any_of(mSlots, [](const StrategySlot& s) {
            return !s.faulted && s.strategy && s.strategy->BusyWithOrders();
        });
    if (mTracker->HasAwaitingFill() || any_busy || HasQueuedExecutions()) {
        // Defer without busy-spinning Pop(): try again in a fraction of the
        // interval (at most 5 s).
        schedule_retry();
        return;
    }
    mLastHoldingsCheck = now;

    if (!mHoldingsBaselineReady && !mNetBaseFills.empty()) {
        mLog.Warn(
            "disabling holdings reconciliation for the rest of the run: fills "
            "arrived before starting balances could be read");
        mReconcileHoldings = false;
        return;
    }

    std::vector<std::optional<std::map<types::Symbol, Decimal>>> slot_held(
        mSlots.size());
    bool include_shorts = (mOptions.risk && mOptions.risk->shorts) ||
                          (mGate && mGate->AllowsShort());
    for (const auto& [base, info] : mBaseAssets) {
        (void)base;
        if (!info.is_pair) {
            include_shorts = true;
        }
    }
    for (std::size_t i = 0; i < mSlots.size(); ++i) {
        if (!mSlots[i].faulted && mSlots[i].strategy) {
            slot_held[i] = mSlots[i].strategy->HeldPositions();
            if (slot_held[i]) {
                for (const auto& [sym, qty] : *slot_held[i]) {
                    (void)sym;
                    if (qty.Sign() < 0) {
                        include_shorts = true;
                    }
                }
            }
        }
    }

    auto actual = ReadAccountHoldings(include_shorts);
    if (!actual) {
        mLog.Warn("holdings check could not read account holdings: {}",
                  actual.error().ToString());
        return;
    }
    if (HasQueuedExecutions()) {
        schedule_retry();
        return;
    }

    if (!mHoldingsBaselineReady) {
        mHoldingsStart = *actual;
        for (std::size_t i = 0; i < mSlots.size(); ++i) {
            if (!slot_held[i]) {
                continue;
            }
            std::map<std::string, Decimal> adopted;
            for (const auto& [raw_sym, qty] : *slot_held[i]) {
                const types::Symbol sym =
                    types::NormalizeSymbol(raw_sym).value_or(raw_sym);
                if (const auto parts = types::SplitSymbol(sym)) {
                    adopted[parts->base] += qty;
                }
            }
            for (const auto& [base, owner] : mBaseToSlot) {
                if (owner == i) {
                    mUnadoptedBase[base] = mHoldingsStart[base] - adopted[base];
                    mBaseHasHeld.insert(base);
                }
            }
        }
        mHoldingsBaselineReady = true;
    }

    std::vector<std::map<types::Symbol, Decimal>> normalized_held(
        mSlots.size());
    for (std::size_t i = 0; i < mSlots.size(); ++i) {
        if (slot_held[i]) {
            for (const auto& [raw_sym, qty] : *slot_held[i]) {
                const types::Symbol sym =
                    types::NormalizeSymbol(raw_sym).value_or(raw_sym);
                normalized_held[i][sym] += qty;
            }
        }
    }

    struct BaseCheck {
        std::string base;
        Decimal expected;
        Decimal on_account;
        Decimal drift;
        Decimal tolerance;
    };
    std::vector<BaseCheck> checks;
    checks.reserve(mBaseAssets.size());
    bool any_drift = false;

    for (const auto& [base, info] : mBaseAssets) {
        const auto owner_it = mBaseToSlot.find(base);
        const std::size_t owner =
            owner_it != mBaseToSlot.end() ? owner_it->second : 0;
        const bool use_slot_held =
            owner < mSlots.size() && !mSlots[owner].faulted &&
            slot_held[owner].has_value() && mBaseHasHeld.contains(base);

        Decimal expected;
        if (use_slot_held) {
            expected = mUnadoptedBase[base];
            for (const auto& sym : info.symbols) {
                expected += normalized_held[owner][sym];
            }
        } else {
            expected = mHoldingsStart[base] + mNetBaseFills[base];
        }
        const Decimal on_account = (*actual)[base];
        Decimal drift = (on_account - expected).Abs();

        Decimal lot;
        const Decimal excess = on_account - expected;
        bool own_dust =
            use_slot_held && excess.Sign() > 0 && !info.symbols.empty();
        for (const auto& sym : info.symbols) {
            if (auto sym_info = mData->GetSymbolInfo(sym)) {
                if (sym_info->lot_size > lot) {
                    lot = sym_info->lot_size;
                }
                if (own_dust &&
                    !sym_info->IsDust(excess, CurrentPriceFor(sym))) {
                    own_dust = false;
                }
            } else {
                own_dust = false;
            }
        }
        Decimal fee_slack;
        if (info.is_pair && mOptions.holdings_fee_slack_bps.Sign() > 0) {
            const Decimal scale_qty =
                std::max(expected.Abs(), on_account.Abs());
            if (scale_qty.Sign() > 0) {
                fee_slack = Decimal::Divide(
                    scale_qty * mOptions.holdings_fee_slack_bps,
                    Decimal::FromInt(10'000), 8, types::Rounding::kUp);
            }
        }
        const Decimal tolerance = lot + fee_slack;
        if (own_dust &&
            (on_account - (mHoldingsStart[base] + mNetBaseFills[base])).Abs() <=
                tolerance) {
            drift = Decimal();
        }
        if (drift > tolerance) {
            any_drift = true;
        }
        checks.push_back(
            BaseCheck{base, expected, on_account, drift, tolerance});
    }

    // Resting quotes (market_maker) do not set BusyWithOrders(), so a quote can
    // fill between the last GetFills and GetBalances() above. Whenever a drift
    // exceeds tolerance, poll fills once right away and skip the strike if any
    // fill arrived (or if the fill check itself could not complete).
    if (any_drift) {
        auto fetched = FetchFills();
        const std::size_t delivered =
            DeliverPolled(PolledEvent{std::move(fetched.fills),
                                      {},
                                      fetched.ok,
                                      fetched.seq,
                                      fetched.polled_at});
        if (!fetched.ok || delivered > 0 || mPendingUnverified.has_value() ||
            HasQueuedExecutions()) {
            schedule_retry();
            return;
        }
    }

    for (const auto& c : checks) {
        const auto owner_it = mBaseToSlot.find(c.base);
        const std::size_t owner =
            owner_it != mBaseToSlot.end() ? owner_it->second : 0;
        const LogContext& log =
            (mMultiSlot && owner < mSlots.size()) ? mSlots[owner].log : mLog;
        const std::string notice_name =
            owner < mSlots.size() ? mSlots[owner].label : std::string("runner");

        if (c.drift > c.tolerance) {
            const std::size_t strikes = ++mHoldingsDriftStrikes[c.base];
            if (strikes == 1) {
                log.Warn(
                    "holdings mismatch on {}: strategy expects {} (unadopted "
                    "{}), account has {} (drift {}, tolerance {}); "
                    "re-checking next pass",
                    c.base, c.expected.Normalized().ToString(),
                    mUnadoptedBase[c.base].Normalized().ToString(),
                    c.on_account.Normalized().ToString(),
                    c.drift.Normalized().ToString(),
                    c.tolerance.Normalized().ToString());
            } else if (strikes == 2) {
                const std::string msg =
                    "holdings mismatch persisted on " + c.base +
                    ": strategy expects " + c.expected.Normalized().ToString() +
                    ", account has " + c.on_account.Normalized().ToString() +
                    " (drift " + c.drift.Normalized().ToString() +
                    " > tolerance " + c.tolerance.Normalized().ToString() + ")";
                log.Error("{}", msg);
                std::string notice = notice_name;
                notice += ": ";
                notice += msg;
                util::Notice(notice);
            }
        } else if (auto it = mHoldingsDriftStrikes.find(c.base);
                   it != mHoldingsDriftStrikes.end() && it->second > 0) {
            log.Info(
                "holdings for {} match the account again (expected {}, "
                "account {})",
                c.base, c.expected.Normalized().ToString(),
                c.on_account.Normalized().ToString());
            mHoldingsDriftStrikes.erase(it);
        }
    }
}

}  // namespace kestrel::strategy
