#include "kestrel/trading/paper_trading_venue.hpp"

#include <spdlog/spdlog.h>

#include <algorithm>
#include <cstdio>
#include <stdexcept>
#include <utility>

#include "kestrel/data/guarded_callback.hpp"
#include "kestrel/trading/order_rules.hpp"
#include "kestrel/util/notice.hpp"

namespace kestrel::trading {

using types::Decimal;
using types::ErrorCategory;
using types::Liquidity;
using types::MakeError;
using types::OrderState;
using types::OrderType;
using types::Result;
using types::Rounding;
using types::Side;

namespace {

// How long after a failed Save of the account to try again.
constexpr std::chrono::seconds kSaveRetry{5};
// How often borrow fees alone save the account.
constexpr std::chrono::minutes kBorrowSaveInterval{1};
constexpr const char* kAccountLost =
    "another process has taken over the paper account; this one no longer "
    "trades it";

constexpr int kBookScale =
    8;  // balances, fees and reserves are kept to 8 places

Decimal ToBookScale(const Decimal& d, Rounding mode) {
    return d.Rescale(kBookScale, mode);
}

std::optional<Decimal> QuoteMark(const types::Quote& q) {
    if (q.bid && q.ask && q.bid->Sign() > 0 && q.ask->Sign() > 0) {
        return (*q.bid + *q.ask) * Decimal(5, 1);
    }
    if (q.last && q.last->Sign() > 0) {
        return q.last;
    }
    if (q.ask && q.ask->Sign() > 0) {
        return q.ask;
    }
    if (q.bid && q.bid->Sign() > 0) {
        return q.bid;
    }
    return std::nullopt;
}

constexpr std::int64_t kMsPerYear = 365LL * 24 * 60 * 60 * 1000;

// The borrow fee on a short of `short_qty` at `mark` held for `elapsed`, at
// `annual_rate` a 365-day year. The rate is turned into the year's fraction
// first, so the product stays near the short's value, and that fraction is
// rounded up, as fees are: rounded down, the many short accruals of a quote
// stream would book less than the whole.
Decimal BorrowFee(const Decimal& short_qty, const Decimal& mark,
                  const Decimal& annual_rate,
                  types::Timestamp::duration elapsed) {
    const std::int64_t ms =
        std::chrono::duration_cast<std::chrono::milliseconds>(elapsed).count();
    if (ms <= 0 || annual_rate.Sign() <= 0 || short_qty.Sign() <= 0 ||
        mark.Sign() <= 0) {
        return Decimal();
    }
    const Decimal rate_for_elapsed = Decimal::Divide(
        annual_rate * Decimal::FromInt(ms), Decimal::FromInt(kMsPerYear),
        Decimal::kMaxScale, Rounding::kUp);
    return short_qty * mark * rate_for_elapsed;
}

// The highest price, in whole ticks (8 places without one), at which
// `collateral` still covers a short of `short_qty` at `maintenance` times its
// value; nullopt past any price a Decimal holds. A margin call is due at any
// price above it, so the check and the price it is probed at agree.
std::optional<Decimal> CoveredPrice(const Decimal& collateral,
                                    const Decimal& short_qty,
                                    const Decimal& maintenance,
                                    const Decimal& tick) {
    const Decimal step = tick.Sign() > 0 ? tick : Decimal(1, kBookScale);
    try {
        return Decimal::Divide(collateral, short_qty * maintenance,
                               step.Scale(), Rounding::kDown)
            .RoundToIncrement(step, Rounding::kDown);
    } catch (const std::overflow_error&) {
        return std::nullopt;
    }
}

// Whether a trade whose taker was `taker` took liquidity from resting orders on
// `side`: a seller hitting bids, a buyer lifting asks. A trade with no side
// might have.
bool TakesFrom(const std::optional<Side>& taker, Side side) {
    return !taker || *taker != side;
}

std::optional<Decimal> TouchSize(const types::Quote& q, Side side) {
    return side == Side::kBuy ? q.ask_size : q.bid_size;
}

types::Timestamp NextDayEnd(types::Timestamp t) {
    return std::chrono::floor<std::chrono::days>(t) + std::chrono::days(1);
}

// Advances `from` across `delay` of open market time (`from + delay` on a
// market that never closes). A delay that uses up the rest of a session lands
// at the next session's open rather than the closed boundary.
types::Timestamp AddOpenDuration(const types::MarketHours& hours,
                                 types::Timestamp from,
                                 std::chrono::milliseconds delay) {
    if (delay <= std::chrono::milliseconds::zero()) {
        return from;
    }
    if (hours.IsAlwaysOpen()) {
        return from + delay;
    }
    auto remaining = types::Timestamp::duration{delay};
    auto t = from;
    for (;;) {
        const auto session = hours.CurrentOrNext(t);
        if (!session) {
            return t + remaining;
        }
        const auto start = std::max(t, session->start);
        const auto open_left = session->end - start;
        if (open_left <= types::Timestamp::duration::zero()) {
            t = std::max(t, session->end) + types::Timestamp::duration{1};
            continue;
        }
        if (remaining < open_left) {
            return start + remaining;
        }
        remaining -= open_left;
        t = session->end;
    }
}

}  // namespace

struct PaperTradingVenue::Order {
    types::OrderStatus status;
    types::SymbolInfo info;
    std::string base_asset;
    std::string quote_asset;
    std::string reserve_asset;
    Decimal reserve_unit;     // reserved amount per unit of remaining quantity
    Decimal notional_filled;  // sum of price*quantity over fills
    bool triggered = false;   // stop orders only
    std::optional<types::Timestamp> expires;
    // LimitFillModel::kConservative, resting limits only: size queued ahead of
    // this order at its price, or unknown.
    std::optional<Decimal> queue_ahead;
    // order_latency: whether the order has reached the book, and whether a
    // cancel is on its way to it.
    bool arrived = true;
    bool cancelling = false;
    bool post_only = false;
    // The other order of a one-cancels-other pair, if any.
    std::string linked;
    // PaperOptions::allow_short. A sell of more than the free base asset: its
    // reserve is the quote asset its sale adds to the short's collateral. A
    // buy of no more than the short not yet covered by other orders: its
    // reserve is that much of the short (mCovering), and the collateral pays.
    bool short_sale = false;
    bool cover = false;
    // One-cancels-other: its partner holds the pair's reserve (reserve_unit
    // is zero until it takes it over).
    bool shares_reserve = false;
    // SetDeferMatching: placed while set, the order enters the book (is
    // checked and matched as it would be on placement) at the next quote.
    bool deferred = false;
    // Placed while matching is deferred with a deferred_fill_delay: held
    // until it is up, whatever its time in force (an immediate-or-cancel or
    // fill-or-kill order is then decided at the first quote at or after its
    // due time, like a deferred one).
    bool held = false;

    Decimal Remaining() const {
        return status.quantity - status.filled_quantity;
    }
};

struct PaperTradingVenue::Candidate {
    Decimal price;
    Decimal quantity;
    Liquidity liquidity = Liquidity::kTaker;
    bool triggers_stop = false;
};

PaperTradingVenue::PaperTradingVenue(
    std::shared_ptr<data::DataSource> data_source, PaperOptions options,
    std::function<types::Timestamp()> clock)
    : mDataSource(std::move(data_source)),
      mHours(mDataSource ? mDataSource->Hours()
                         : types::MarketHours::AlwaysOpen()),
      mOptions(std::move(options)),
      mClock(std::move(clock)),
      mPnl(mOptions.allow_short) {
    if (mOptions.short_margin < Decimal::FromInt(1)) {
        throw std::invalid_argument("paper: short_margin must be at least 1");
    }
    if (mOptions.short_maintenance_margin < Decimal::FromInt(1)) {
        throw std::invalid_argument(
            "paper: short_maintenance_margin must be at least 1");
    }
    if (mOptions.short_maintenance_margin > mOptions.short_margin) {
        throw std::invalid_argument(
            "paper: short_maintenance_margin cannot exceed short_margin");
    }
    if (mOptions.short_borrow_rate.IsNegative()) {
        throw std::invalid_argument(
            "paper: short_borrow_rate cannot be negative");
    }
    for (const auto& [asset, amount] : mOptions.initial_balances) {
        mTotal[asset] = ToBookScale(amount, Rounding::kNearest);
    }
}

PaperTradingVenue::~PaperTradingVenue() {
    Stop();
    SaveAccount(/*now_or_never=*/true);
}

Result<void> PaperTradingVenue::UseAccount(
    std::shared_ptr<PaperAccountStore> store,
    const PaperAccountState* resumed) {
    if (!store || mAccount) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "paper: UseAccount needs a store, once");
    }
    std::map<std::string, ShortPosition> shorts;
    if (resumed) {
        for (const auto& saved : resumed->shorts) {
            const auto held = resumed->balances.find(saved.base_asset);
            if (!mOptions.allow_short || held == resumed->balances.end() ||
                !held->second.IsNegative()) {
                return MakeError(
                    ErrorCategory::kInvalidArgument,
                    "paper: the saved account's short of " + saved.symbol +
                        (mOptions.allow_short ? " has no negative balance"
                                              : " needs allow_short"));
            }
            if (!mDataSource) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "paper venue has no data source");
            }
            auto info = mDataSource->GetSymbolInfo(saved.symbol);
            if (!info) {
                return std::unexpected(info.error());
            }
            shorts[saved.base_asset] =
                ShortPosition{saved.symbol,           *info,
                              saved.quote_asset,      saved.collateral,
                              saved.unsettled_borrow, saved.borrow_carry,
                              saved.last_accrual,     saved.last_mark};
        }
        for (const auto& position : resumed->positions) {
            const auto parts = types::SplitSymbol(position.symbol);
            if (position.quantity.IsNegative() &&
                (!parts || !shorts.contains(parts->base))) {
                return MakeError(ErrorCategory::kInvalidArgument,
                                 "paper: the saved account is short of " +
                                     position.symbol + " with no collateral");
            }
        }
    }
    {
        std::lock_guard lock(mMutex);
        if (resumed) {
            mTotal = resumed->balances;
            mLocked.clear();
            mShorts = std::move(shorts);
            for (const auto& [base, pos] : mShorts) {
                Adjust(mLocked, pos.quote_asset, pos.collateral);
            }
            mPnl.Restore(resumed->positions);
            mRecentFills.assign(resumed->recent_fills.begin(),
                                resumed->recent_fills.end());
            mNextOrder = resumed->next_order;
            mNextOco = resumed->next_oco;
            mNextFill = resumed->next_fill;
        }
        mLastSave = mClock();
    }
    mAccount = std::move(store);
    return {};
}

Result<void> PaperTradingVenue::ClaimAccount() {
    if (!mAccount) {
        return {};
    }
    std::uint64_t version = 0;
    {
        std::lock_guard lock(mMutex);
        version = ++mAccountVersion;
    }
    SaveAccount(/*now_or_never=*/true, /*claiming=*/true);
    if (mSavedVersion < version) {
        // Not tried again, by a quote or the destructor: the run is over.
        if (mAccountLost.exchange(true)) {
            return MakeError(ErrorCategory::kRejected, kAccountLost);
        }
        std::lock_guard save(mSaveMutex);
        return MakeError(ErrorCategory::kRejected,
                         "cannot save the paper account: " + mSaveError);
    }
    return {};
}

void PaperTradingVenue::KeepAccount() {
    if (!mAccount || mAccountLost || mSavedVersion == 0) {
        return;
    }
    std::lock_guard save(mSaveMutex);
    if (mAccountLost) {
        return;  // found out while this waited
    }
    if (const auto kept = mAccount->Keep(); !kept) {
        if (!mKeepFailing) {
            spdlog::warn("paper: cannot check the account, will retry: {}",
                         kept.error().ToString());
        }
        mKeepFailing = true;
        return;
    }
    mKeepFailing = false;
    if (mAccount->Lost()) {
        mAccountLost = true;
        util::Notice(std::string("paper: ") + kAccountLost);
    }
}

PaperAccountState PaperTradingVenue::Account() const {
    std::lock_guard lock(mMutex);
    return AccountLocked();
}

std::optional<types::Quote> PaperTradingVenue::LastQuote(
    const types::Symbol& symbol) const {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mMutex);
    const auto it = mQuotes.find(norm);
    if (it == mQuotes.end()) {
        return std::nullopt;
    }
    // Feeds send the bid and the ask apart: one side fills only one way.
    for (const Side side : {Side::kBuy, Side::kSell}) {
        const auto price = it->second.PriceFor(side);
        if (!price || price->Sign() <= 0) {
            return std::nullopt;
        }
    }
    return it->second;
}

PaperAccountState PaperTradingVenue::AccountLocked() const {
    PaperAccountState state;
    state.balances = mTotal;
    for (const auto& [base, pos] : mShorts) {
        const auto held = mTotal.find(base);
        if (held == mTotal.end() || !held->second.IsNegative()) {
            continue;  // covered; AccrueShorts drops it
        }
        state.shorts.push_back({base, pos.symbol, pos.quote_asset,
                                pos.collateral, pos.unsettled_borrow,
                                pos.borrow_carry, pos.last_accrual,
                                pos.last_mark});
    }
    state.positions = mPnl.Positions();
    state.recent_fills.assign(mRecentFills.begin(), mRecentFills.end());
    state.next_order = mNextOrder;
    state.next_oco = mNextOco;
    state.next_fill = mNextFill;
    return state;
}

void PaperTradingVenue::KeepFill(types::Fill fill) {
    if (mAccount) {
        mRecentFills.push_back(fill);
        if (mRecentFills.size() > PaperAccountState::kRecentFills) {
            mRecentFills.pop_front();
        }
        mUnsavedFills.push_back({fill, RunIdForLocked(fill.symbol)});
        ++mAccountVersion;
    }
    mFills.push_back(std::move(fill));
    if (mOptions.max_fills > 0 && mFills.size() > mOptions.max_fills) {
        mFills.pop_front();
    }
}

void PaperTradingVenue::SaveAccount(bool now_or_never, bool claiming) {
    if (!mAccount || mAccountLost ||
        (mSavedVersion == mAccountVersion && !mBorrowUnsaved)) {
        return;
    }
    std::lock_guard save(mSaveMutex);
    if (mAccountLost) {
        return;  // found out while this waited
    }
    PaperAccountState state;
    std::vector<PaperAccountStore::NewFill> fills;
    std::uint64_t version = 0;
    {
        std::lock_guard lock(mMutex);
        const auto now = mClock();
        version = mAccountVersion;
        const bool due =
            version != mSavedVersion ||
            // Not before this run has made the account its own.
            (mBorrowUnsaved && mSavedVersion > 0 &&
             (now_or_never || now - mLastSave >= kBorrowSaveInterval));
        if (!due || (!now_or_never && mSaveRetry && now < *mSaveRetry)) {
            return;
        }
        state = AccountLocked();
        fills = mUnsavedFills;
        mBorrowUnsaved = false;
    }
    // Called from destructors: nothing may be thrown.
    Result<void> saved;
    try {
        saved = mAccount->Save(state, fills);
    } catch (const std::exception& e) {
        saved = MakeError(ErrorCategory::kInternal, e.what());
    }
    bool first_failure = false;
    bool recovered = false;
    {
        std::lock_guard lock(mMutex);
        const auto now = mClock();
        if (saved) {
            mSavedVersion = version;
            mLastSave = now;
            recovered = mSaveRetry.has_value();
            mSaveRetry.reset();
            mUnsavedFills.erase(mUnsavedFills.begin(),
                                mUnsavedFills.begin() +
                                    static_cast<std::ptrdiff_t>(fills.size()));
        } else {
            // A claim that fails is ClaimAccount's to tell.
            first_failure = !mSaveRetry && !claiming;
            mSaveError = saved.error().ToString();
            mSaveRetry = now + kSaveRetry;
            mBorrowUnsaved = true;
            mAccountLost = mAccount->Lost();
        }
    }
    if (mAccountLost) {
        util::Notice(std::string("paper: ") + kAccountLost);
    } else if (first_failure) {
        util::Notice(
            "paper: cannot save the account, trying again; a restart before "
            "it is saved would undo the trades since: " +
            saved.error().ToString());
    } else if (recovered) {
        spdlog::info("paper: the account is being saved again");
    }
}

PaperTradingVenue::FeeRates PaperTradingVenue::FeesAt(
    const types::Symbol& symbol, types::Timestamp now) const {
    const PaperFeeChange* latest = nullptr;
    for (const auto& change : mOptions.fee_changes) {
        if (change.from > now || (!change.symbols.empty() &&
                                  std::ranges::find(change.symbols, symbol) ==
                                      change.symbols.end())) {
            continue;
        }
        if (!latest || change.from > latest->from ||
            (change.from == latest->from && latest->symbols.empty())) {
            latest = &change;
        }
    }
    return latest ? FeeRates{latest->maker_fee_rate, latest->taker_fee_rate}
                  : FeeRates{mOptions.maker_fee_rate, mOptions.taker_fee_rate};
}

Result<void> PaperTradingVenue::Start(const std::vector<std::string>& symbols) {
    if (!mDataSource) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "paper venue has no data source");
    }
    auto sub = mDataSource->StreamQuotes(
        symbols, [this](const types::Quote& q) { OnQuote(q); });
    if (!sub) {
        return std::unexpected(sub.error());
    }
    mSubscription = std::move(*sub);
    return {};
}

void PaperTradingVenue::Stop() {
    // Stopping joins the stream thread, so it must happen without holding
    // mMutex (OnQuote takes it).
    if (mSubscription) {
        mSubscription->Stop();
        mSubscription.reset();
    }
}

void PaperTradingVenue::Adjust(std::map<std::string, Decimal>& book,
                               const std::string& asset, const Decimal& delta) {
    auto& slot = book[asset];  // default-constructed Decimal is zero
    slot = ToBookScale(slot + delta, Rounding::kNearest);
}

Decimal PaperTradingVenue::Reserve(const Order& order,
                                   const Decimal& remaining) const {
    return ToBookScale(order.reserve_unit * remaining, Rounding::kUp);
}

namespace {

// Venues currently delivering ExecutionUpdates on this thread, so re-entrant
// venue calls inside a callback defer their own Deliver() to the outer loop on
// the same thread while calls on other threads wait for synchronous delivery.
thread_local std::vector<const PaperTradingVenue*> gDeliveringOnThread;

struct ScopedThreadDelivery {
    explicit ScopedThreadDelivery(const PaperTradingVenue* v) {
        gDeliveringOnThread.push_back(v);
    }
    ~ScopedThreadDelivery() { gDeliveringOnThread.pop_back(); }
    ScopedThreadDelivery(const ScopedThreadDelivery&) = delete;
    ScopedThreadDelivery& operator=(const ScopedThreadDelivery&) = delete;
};

bool IsDeliveringOnThisThread(const PaperTradingVenue* venue) {
    return std::find(gDeliveringOnThread.begin(), gDeliveringOnThread.end(),
                     venue) != gDeliveringOnThread.end();
}

}  // namespace

class PaperTradingVenue::ExecutionSubscription final
    : public data::Subscription {
   public:
    ExecutionSubscription(std::weak_ptr<Listeners> listeners,
                          std::weak_ptr<Listener> entry, std::uint64_t id)
        : mListeners(std::move(listeners)),
          mEntry(std::move(entry)),
          mId(id) {}
    ~ExecutionSubscription() override { Stop(); }
    void Stop() override {
        auto listeners = mListeners.lock();
        if (!listeners) {
            return;
        }
        ExecutionCallback stale;
        {
            std::unique_lock lock(listeners->mutex);
            auto entry = mEntry.lock();
            if (!entry) {
                return;
            }
            if (entry->active) {
                entry->active = false;
                --listeners->count;
            }
            const auto self = std::this_thread::get_id();
            listeners->done_cv.wait(lock, [&] {
                return std::find(entry->active_threads.begin(),
                                 entry->active_threads.end(),
                                 self) != entry->active_threads.end() ||
                       entry->active_calls == 0;
            });
            if (!entry->active && entry->active_calls == 0) {
                stale = std::move(entry->callback);
                listeners->entries.erase(mId);
            }
        }
    }

   private:
    std::weak_ptr<Listeners> mListeners;
    std::weak_ptr<Listener> mEntry;
    std::uint64_t mId;
};

Result<std::unique_ptr<data::Subscription>> PaperTradingVenue::StreamExecutions(
    ExecutionCallback callback) {
    if (!callback) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "StreamExecutions: no callback");
    }
    DeliverOnExit deliver{*this};
    const bool outer = !IsDeliveringOnThisThread(this);
    std::unique_lock<std::mutex> delivery;
    std::optional<ScopedThreadDelivery> on_thread;
    if (outer) {
        delivery = std::unique_lock<std::mutex>(mDeliveryMutex);
        on_thread.emplace(this);
    }

    const auto self = std::this_thread::get_id();
    std::uint64_t id = 0;
    std::shared_ptr<Listener> entry;
    {
        std::lock_guard lock(mListeners->mutex);
        id = mListeners->next++;
        entry = std::make_shared<Listener>();
        entry->callback = std::move(callback);
        ++entry->active_calls;
        entry->active_threads.push_back(self);
        mListeners->entries.emplace(id, entry);
        ++mListeners->count;
    }
    auto sub = std::unique_ptr<data::Subscription>(
        std::make_unique<ExecutionSubscription>(mListeners, entry, id));
    {
        struct CallFinish {
            Listeners& listeners;
            std::uint64_t id;
            std::shared_ptr<Listener> entry;
            std::thread::id self;
            ~CallFinish() {
                ExecutionCallback stale;
                {
                    std::lock_guard lock(listeners.mutex);
                    const auto it = std::find(entry->active_threads.begin(),
                                              entry->active_threads.end(),
                                              self);
                    if (it != entry->active_threads.end()) {
                        entry->active_threads.erase(it);
                    }
                    --entry->active_calls;
                    if (entry->active_calls == 0) {
                        if (!entry->active) {
                            stale = std::move(entry->callback);
                            listeners.entries.erase(id);
                        }
                        listeners.done_cv.notify_all();
                    }
                }
            }
        } call_finish{*mListeners, id, entry, self};
        data::CallGuarded("paper: execution callback", entry->callback,
                          ExecutionUpdate{.live = true});
    }
    return sub;
}

void PaperTradingVenue::Notice(const Order& order,
                               const std::optional<types::Fill>& fill) {
    if (mListeners->count == 0) {
        return;  // nobody to tell; do not let the queue grow
    }
    mNotices.emplace_back(mClock() + mOptions.report_latency,
                          ExecutionUpdate{fill, order.status});
    mUndeliveredNotices.fetch_add(1, std::memory_order_release);
}

void PaperTradingVenue::Deliver() {
    if (mUndeliveredNotices.load(std::memory_order_acquire) == 0) {
        return;
    }
    if (IsDeliveringOnThisThread(this)) {
        return;  // outer Deliver() on this thread drains re-entrant notices
    }

    std::lock_guard delivery(mDeliveryMutex);
    ScopedThreadDelivery on_thread(this);

    const auto self = std::this_thread::get_id();
    for (;;) {
        std::vector<ExecutionUpdate> batch;
        {
            std::lock_guard lock(mMutex);
            const auto now = mClock();
            while (!mNotices.empty() && mNotices.front().first <= now) {
                batch.push_back(std::move(mNotices.front().second));
                mNotices.pop_front();
            }
            if (batch.empty()) {
                return;
            }
        }
        // Queued by another thread, perhaps, that has not saved it yet.
        SaveAccount();

        // Decrements mUndeliveredNotices only after every callback for `batch`
        // finishes, so no caller on another thread can observe 0 and return
        // before its own notice has been delivered.
        struct BatchDone {
            std::atomic<std::size_t>& undelivered;
            std::size_t count;
            ~BatchDone() {
                undelivered.fetch_sub(count, std::memory_order_release);
            }
        } batch_done{mUndeliveredNotices, batch.size()};

        for (const ExecutionUpdate& update : batch) {
            std::vector<std::pair<std::uint64_t, std::shared_ptr<Listener>>>
                snapshot;
            {
                std::lock_guard lock(mListeners->mutex);
                snapshot.reserve(mListeners->entries.size());
                for (const auto& [id, entry] : mListeners->entries) {
                    if (entry->active) {
                        snapshot.emplace_back(id, entry);
                    }
                }
            }
            for (const auto& [id, entry] : snapshot) {
                {
                    std::lock_guard lock(mListeners->mutex);
                    if (!entry->active) {
                        continue;
                    }
                    ++entry->active_calls;
                    entry->active_threads.push_back(self);
                }
                struct CallFinish {
                    Listeners& listeners;
                    std::uint64_t id;
                    std::shared_ptr<Listener> entry;
                    std::thread::id self;
                    ~CallFinish() {
                        ExecutionCallback stale;
                        {
                            std::lock_guard lock(listeners.mutex);
                            const auto it = std::find(
                                entry->active_threads.begin(),
                                entry->active_threads.end(), self);
                            if (it != entry->active_threads.end()) {
                                entry->active_threads.erase(it);
                            }
                            --entry->active_calls;
                            if (entry->active_calls == 0) {
                                if (!entry->active) {
                                    stale = std::move(entry->callback);
                                    listeners.entries.erase(id);
                                }
                                listeners.done_cv.notify_all();
                            }
                        }
                    }
                } call_finish{*mListeners, id, entry, self};
                data::CallGuarded("paper: execution callback", entry->callback,
                                  update);
            }
        }
    }
}

void PaperTradingVenue::Close(Order& order, OrderState state,
                              std::string reason) {
    Adjust(Locks(order), order.reserve_asset,
           -Reserve(order, order.Remaining()));
    order.status.state = state;
    order.status.updated_time = mClock();
    if (!reason.empty()) {
        order.status.reason = std::move(reason);
    }
    Notice(order, std::nullopt);
    // Its one-cancels-other partner goes with it: cancelled or rejected
    // alike, otherwise expired.
    CloseLinked(
        order, state == OrderState::kCancelled || state == OrderState::kRejected
                   ? state
                   : OrderState::kExpired);
}

void PaperTradingVenue::CloseLinked(Order& order, OrderState state) {
    if (order.linked.empty()) {
        return;
    }
    // Unlinked first, so the partner's close does not come back to this one
    // (a part-filled limit stays open when its stop closes).
    const auto it = mOrders.find(std::exchange(order.linked, {}));
    if (it == mOrders.end()) {
        return;
    }
    it->second.linked.clear();
    if (types::IsActive(it->second.status.state)) {
        Close(it->second, state,
              "one-cancels-other: " + order.status.order_id + " " +
                  std::string(types::ToString(order.status.state)));
    }
}

std::optional<PaperTradingVenue::Candidate> PaperTradingVenue::Evaluate(
    const Order& order, const types::Quote& quote, bool placing) const {
    if (!mHours->IsOpen(mClock())) {
        return std::nullopt;  // nothing trades while the market is closed
    }
    const Side side = order.status.side;
    const auto ref = quote.PriceFor(side);
    if (!ref || ref->Sign() <= 0) {
        return std::nullopt;
    }

    Candidate c;
    c.quantity = order.Remaining();
    const bool market_like =
        order.status.type == OrderType::kMarket ||
        (order.status.type == OrderType::kStop && (order.triggered || [&] {
             const Decimal& stop = *order.status.stop_price;
             return side == Side::kBuy ? *ref >= stop : *ref <= stop;
         }()));
    if (order.status.type == OrderType::kStop && !order.triggered &&
        market_like) {
        c.triggers_stop = true;
    }

    if (market_like) {
        const Decimal one(1, 0);
        c.liquidity = Liquidity::kTaker;
        if (side == Side::kBuy) {
            c.price =
                (*ref * (one + mOptions.slippage))
                    .RoundToIncrement(order.info.tick_size, Rounding::kUp);
        } else {
            c.price =
                (*ref * (one - mOptions.slippage))
                    .RoundToIncrement(order.info.tick_size, Rounding::kDown);
            if (c.price.Sign() <= 0) {
                return std::nullopt;
            }
        }
        return c;
    }

    if (order.status.type == OrderType::kLimit) {
        const Decimal& limit = *order.status.limit_price;
        const bool crosses = side == Side::kBuy ? *ref <= limit : *ref >= limit;
        if (!crosses) {
            return std::nullopt;
        }
        if (placing) {
            c.price = *ref;  // marketable on arrival: take the touch
            c.liquidity = Liquidity::kTaker;
        } else {
            c.price = limit;  // resting order gets its own price
            c.liquidity = Liquidity::kMaker;
        }
        if (mOptions.cap_limit_fills_at_quote_size) {
            if (const auto size = TouchSize(quote, side)) {
                if (size->Sign() <= 0) {
                    return std::nullopt;
                }
                c.quantity = std::min(c.quantity, *size);
            }
        }
        return c;
    }
    return std::nullopt;  // untriggered stop
}

void PaperTradingVenue::UpdateQueue(Order& order,
                                    const types::Quote& quote) const {
    const bool buy = order.status.side == Side::kBuy;
    const Decimal& limit = *order.status.limit_price;
    const auto& own = buy ? quote.bid : quote.ask;
    if (!own) {
        return;
    }
    if (buy ? *own < limit : *own > limit) {
        order.queue_ahead = Decimal();  // nobody else is at our price
    } else if (*own == limit && !order.queue_ahead) {
        order.queue_ahead = buy ? quote.bid_size : quote.ask_size;
    }
}

std::optional<PaperTradingVenue::Candidate> PaperTradingVenue::EvaluateQueued(
    Order& order, const types::Quote& quote,
    std::optional<Trade>& trade) const {
    if (!mHours->IsOpen(mClock())) {
        return std::nullopt;
    }
    const bool buy = order.status.side == Side::kBuy;
    const Decimal& limit = *order.status.limit_price;
    Decimal fillable;

    if (trade) {
        if (buy ? trade->price < limit : trade->price > limit) {
            fillable = order.Remaining();
        } else if (trade->price == limit && trade->size && order.queue_ahead &&
                   TakesFrom(trade->taker_side, order.status.side)) {
            const Decimal used = std::min(*order.queue_ahead, *trade->size);
            *order.queue_ahead -= used;
            fillable = std::min(order.Remaining(), *trade->size - used);
            *trade->size -= used + fillable;
        }
    }

    const auto& opposite = buy ? quote.ask : quote.bid;
    if (opposite && (buy ? *opposite < limit : *opposite > limit)) {
        Decimal crossed = order.Remaining();
        if (mOptions.cap_limit_fills_at_quote_size) {
            if (const auto size = TouchSize(quote, order.status.side)) {
                crossed = std::min(crossed, std::max(*size, Decimal()));
            }
        }
        fillable = std::max(fillable, crossed);
    }

    UpdateQueue(order, quote);
    if (fillable.Sign() <= 0) {
        return std::nullopt;
    }
    Candidate c;
    c.price = limit;
    c.quantity = fillable;
    c.liquidity = Liquidity::kMaker;
    return c;
}

bool PaperTradingVenue::Execute(Order& order, const Candidate& candidate,
                                Liquidity liquidity) {
    const auto now = mClock();
    AccrueShorts(now);
    Candidate c = candidate;
    bool gap_partial = false;
    const Side side = order.status.side;
    const FeeRates fees = FeesAt(order.status.symbol, now);
    const Decimal& rate =
        liquidity == Liquidity::kMaker ? fees.maker : fees.taker;

    // Shorting: the collateral a sale adds to the short (if it opens or
    // deepens one), and what a buy releases (if it covers one), pro rata.
    const Decimal held = mTotal[order.base_asset];
    const Decimal short_before = std::max(-held, Decimal());
    const auto short_it = mShorts.find(order.base_asset);
    const bool same_quote_short =
        short_it != mShorts.end() &&
        short_it->second.quote_asset == order.quote_asset;
    const Decimal collateral =
        short_it == mShorts.end() ? Decimal() : short_it->second.collateral;
    const auto release_for = [&](const Decimal& qty) -> Decimal {
        if (short_before.Sign() <= 0 || collateral.Sign() <= 0) {
            return Decimal();
        }
        const Decimal covered = std::min(qty, short_before);
        return covered == short_before
                   ? collateral
                   : ToBookScale(
                         Decimal::Divide(collateral * covered, short_before,
                                         kBookScale, Rounding::kDown),
                         Rounding::kDown);
    };
    Decimal margin_added;
    Decimal margin_released;
    if (side == Side::kSell) {
        const Decimal deeper =
            std::max(c.quantity - held, Decimal()) - short_before;
        if (deeper.Sign() > 0) {
            if (short_it != mShorts.end() &&
                short_it->second.symbol != order.status.symbol) {
                Close(order, OrderState::kCancelled,
                      order.base_asset + " is already short on " +
                          short_it->second.symbol);
                return false;
            }
            margin_added = ToBookScale(c.price * deeper * mOptions.short_margin,
                                       Rounding::kUp);
        }
    } else if (short_before.Sign() > 0) {
        margin_released = release_for(c.quantity);
    }

    // Funds already set aside for this order (or held for it by its
    // one-cancels-other partner) count towards what it may spend.
    Decimal base_spendable =
        mTotal[order.quote_asset] - mLocked[order.quote_asset];
    // (A plain sell's reserve and a cover's are in the base asset.)
    if (order.reserve_asset == order.quote_asset && !order.cover) {
        // A buy may spend all of its own; a short sale what this fill frees.
        base_spendable +=
            side == Side::kBuy
                ? Reserve(order, order.Remaining())
                : Reserve(order, order.Remaining()) -
                      Reserve(order, order.Remaining() - c.quantity);
        if (const auto partner = mOrders.find(order.linked);
            !order.linked.empty() && partner != mOrders.end() &&
            types::IsActive(partner->second.status.state) &&
            partner->second.reserve_asset == order.quote_asset &&
            !partner->second.cover) {
            base_spendable +=
                Reserve(partner->second, partner->second.Remaining());
        }
    }
    const Decimal quote_short = same_quote_short ? short_before : Decimal();
    Decimal spendable =
        base_spendable + (same_quote_short ? margin_released : Decimal());
    Decimal notional = c.price * c.quantity;
    Decimal fee = ToBookScale(notional * rate, Rounding::kUp);
    // A cover that fills past the short (another buy covered some first)
    // buys the rest as an ordinary buy: it is checked like one.
    if (side == Side::kBuy && (!order.cover || c.quantity > quote_short)) {
        const Decimal cost = ToBookScale(notional, Rounding::kUp) + fee;
        if (cost > spendable) {
            // When a buy-stop gaps above its reserved stop*(1+slippage) so
            // free cash cannot cover the full quantity, fill as many whole
            // lots as cash covers (provided >= min_order_size and
            // >= min_notional) and close the unfillable remainder.
            bool resized = false;
            if (order.status.type == OrderType::kStop) {
                const Decimal raw_reserved =
                    *order.status.stop_price *
                    (Decimal(1, 0) + mOptions.slippage);
                const Decimal reserved_price =
                    order.info.tick_size.Sign() > 0
                        ? raw_reserved.RoundToIncrement(order.info.tick_size,
                                                        Rounding::kUp)
                        : raw_reserved;
                if (c.price > reserved_price) {
                    const Decimal lot = order.info.lot_size.Sign() > 0
                                            ? order.info.lot_size
                                            : Decimal(1, kBookScale);
                    const auto deficit_for = [&](const Decimal& q) {
                        if (order.cover && q <= quote_short) {
                            return Decimal();
                        }
                        const Decimal n = c.price * q;
                        const Decimal q_cost =
                            ToBookScale(n, Rounding::kUp) +
                            ToBookScale(n * rate, Rounding::kUp);
                        const Decimal q_rel =
                            same_quote_short ? release_for(q) : Decimal();
                        return q_cost - (base_spendable + q_rel);
                    };
                    const auto floor_lots = [&](const Decimal& cash,
                                                const Decimal& per_unit,
                                                const Decimal& cap) {
                        if (cap.Sign() <= 0) {
                            return Decimal();
                        }
                        if (per_unit.Sign() <= 0) {
                            return cash.Sign() >= 0
                                       ? cap.RoundToIncrement(lot,
                                                              Rounding::kDown)
                                       : Decimal();
                        }
                        if (cash.Sign() <= 0) {
                            return Decimal();
                        }
                        if (cash >= cap * per_unit) {
                            return cap.RoundToIncrement(lot, Rounding::kDown);
                        }
                        return Decimal::Divide(cash, per_unit, lot.Scale(),
                                               Rounding::kDown)
                            .RoundToIncrement(lot, Rounding::kDown);
                    };
                    const Decimal unit_cost = c.price * (Decimal(1, 0) + rate);
                    Decimal qty =
                        floor_lots(spendable, unit_cost, c.quantity);
                    if (quote_short.Sign() > 0 && qty < quote_short) {
                        const Decimal short_cap =
                            std::min(c.quantity, quote_short);
                        qty = order.cover
                                  ? short_cap.RoundToIncrement(lot,
                                                               Rounding::kDown)
                                  : floor_lots(
                                        base_spendable,
                                        unit_cost -
                                            Decimal::Divide(collateral,
                                                            quote_short,
                                                            kBookScale,
                                                            Rounding::kDown),
                                        short_cap);
                    }
                    for (Decimal deficit = deficit_for(qty);
                         qty.Sign() > 0 && deficit.Sign() > 0;
                         deficit = deficit_for(qty)) {
                        const Decimal step_unit =
                            quote_short.Sign() > 0 && qty <= quote_short
                                ? unit_cost -
                                      Decimal::Divide(collateral, quote_short,
                                                      kBookScale,
                                                      Rounding::kUp)
                                : unit_cost;
                        Decimal drop = lot;
                        if (step_unit.Sign() > 0) {
                            if (deficit >= qty * step_unit) {
                                qty = Decimal();
                                break;
                            }
                            drop = std::max(
                                lot, Decimal::Divide(deficit, step_unit,
                                                     lot.Scale(),
                                                     Rounding::kUp)
                                         .RoundToIncrement(lot, Rounding::kUp));
                        } else if (deficit > Decimal(2, kBookScale)) {
                            qty = Decimal();
                            break;
                        }
                        qty = qty > drop ? qty - drop : Decimal();
                    }
                    if (qty.Sign() > 0 && qty >= order.info.min_order_size &&
                        (order.info.min_notional.Sign() <= 0 ||
                         c.price * qty >= order.info.min_notional)) {
                        c.quantity = qty;
                        margin_released = release_for(c.quantity);
                        spendable =
                            base_spendable +
                            (same_quote_short ? margin_released : Decimal());
                        notional = c.price * c.quantity;
                        fee = ToBookScale(notional * rate, Rounding::kUp);
                        gap_partial = c.quantity < order.Remaining();
                        resized = true;
                    }
                }
            }
            if (!resized) {
                Close(order, OrderState::kCancelled,
                      "insufficient funds at fill time");
                return false;
            }
        }
    } else if (side == Side::kSell && margin_added.Sign() > 0 &&
               margin_added >
                   spendable + ToBookScale(notional, Rounding::kDown) - fee) {
        Close(order, OrderState::kCancelled,
              "insufficient margin at fill time");
        return false;
    }
    // Settled borrow fee was already deducted from mTotal and eroded from
    // collateral as time advanced; attribute the covered share to Fill::fee
    // without debiting mTotal a second time.
    Decimal borrow_settled;
    if (side == Side::kBuy && same_quote_short && short_before.Sign() > 0 &&
        short_it->second.unsettled_borrow.Sign() > 0) {
        const Decimal covered = std::min(c.quantity, short_before);
        borrow_settled =
            covered == short_before
                ? short_it->second.unsettled_borrow
                : ToBookScale(
                      Decimal::Divide(
                          short_it->second.unsettled_borrow * covered,
                          short_before, kBookScale, Rounding::kDown),
                      Rounding::kDown);
    }
    if (margin_added.Sign() > 0) {
        Adjust(mLocked, order.quote_asset, margin_added);
    }
    if (margin_released.Sign() > 0 && short_it != mShorts.end()) {
        Adjust(mLocked, short_it->second.quote_asset, -margin_released);
    }

    // Release the reserve for the quantity being filled (telescoping, so the
    // lock is exactly zero once the order is done).
    const Decimal before = Reserve(order, order.Remaining());
    order.status.filled_quantity += c.quantity;
    const Decimal after = Reserve(order, order.Remaining());
    Adjust(Locks(order), order.reserve_asset, after - before);

    if (side == Side::kBuy) {
        Adjust(mTotal, order.quote_asset,
               -(ToBookScale(notional, Rounding::kUp) + fee));
        Adjust(mTotal, order.base_asset, c.quantity);
    } else {
        Adjust(mTotal, order.base_asset, -c.quantity);
        Adjust(mTotal, order.quote_asset,
               ToBookScale(notional, Rounding::kDown) - fee);
    }

    const Decimal short_after = std::max(-mTotal[order.base_asset], Decimal());
    if (short_after.Sign() <= 0) {
        mShorts.erase(order.base_asset);
    } else {
        ShortPosition& sp = mShorts[order.base_asset];
        const bool newly_opened = short_before.Sign() <= 0;
        if (newly_opened) {
            sp.symbol = order.status.symbol;
            sp.info = order.info;
            sp.quote_asset = order.quote_asset;
        }
        sp.collateral = collateral + margin_added - margin_released;
        sp.unsettled_borrow -= borrow_settled;
        if (side == Side::kBuy && same_quote_short && short_before.Sign() > 0 &&
            sp.borrow_carry.Sign() > 0) {
            sp.borrow_carry =
                Decimal::Divide(sp.borrow_carry * short_after, short_before,
                                Decimal::kMaxScale, Rounding::kDown);
        }
        sp.last_accrual = now;
        if (newly_opened || sp.last_mark.Sign() <= 0) {
            const auto q_it = mQuotes.find(sp.symbol);
            const auto q_mark =
                q_it != mQuotes.end() ? QuoteMark(q_it->second) : std::nullopt;
            sp.last_mark = q_mark && q_mark->Sign() > 0 ? *q_mark : c.price;
        }
    }

    order.notional_filled += notional;
    order.status.average_fill_price =
        Decimal::Divide(order.notional_filled, order.status.filled_quantity,
                        kBookScale, Rounding::kNearest);
    order.status.updated_time = now;
    order.status.state = order.Remaining().IsZero()
                             ? OrderState::kFilled
                             : OrderState::kPartiallyFilled;

    types::Fill fill;
    char id[32];
    std::snprintf(id, sizeof id, "PAPER-F%06llu",
                  static_cast<unsigned long long>(mNextFill++));
    fill.fill_id = id;
    fill.order_id = order.status.order_id;
    fill.client_order_id = order.status.client_order_id;
    fill.symbol = order.status.symbol;
    fill.side = side;
    fill.quantity = c.quantity;
    fill.price = c.price;
    fill.fee = fee + borrow_settled;
    fill.fee_asset = order.quote_asset;
    fill.liquidity = liquidity;
    fill.time = order.status.updated_time;
    mPnl.Apply(fill);
    Notice(order, fill);
    // Any fill closes a partner. If the partner held the pair's reserve, this
    // order takes over what its remainder needs first.
    if (const auto partner = mOrders.find(order.linked);
        !order.linked.empty() && partner != mOrders.end() &&
        types::IsActive(order.status.state) && order.shares_reserve &&
        types::IsActive(partner->second.status.state)) {
        order.reserve_unit = partner->second.reserve_unit;
        order.shares_reserve = false;
        Adjust(Locks(order), order.reserve_asset,
               Reserve(order, order.Remaining()));
    }
    CloseLinked(order, OrderState::kExpired);
    KeepFill(std::move(fill));
    if (gap_partial && types::IsActive(order.status.state)) {
        Close(order, OrderState::kCancelled, "insufficient funds at fill time");
    }
    return true;
}

void PaperTradingVenue::TryMatch(Order& order, types::Quote& quote,
                                 bool placing, std::optional<Trade>& trade) {
    if (!types::IsActive(order.status.state)) {
        return;
    }
    const bool queued =
        !placing && order.status.type == OrderType::kLimit &&
        mOptions.limit_fill_model == LimitFillModel::kConservative;
    const auto candidate = queued ? EvaluateQueued(order, quote, trade)
                                  : Evaluate(order, quote, placing);
    if (!candidate) {
        return;
    }
    if (candidate->triggers_stop) {
        order.triggered = true;
    }
    if (Execute(order, *candidate, candidate->liquidity) &&
        order.status.type == OrderType::kLimit &&
        mOptions.cap_limit_fills_at_quote_size) {
        auto& touch =
            order.status.side == Side::kBuy ? quote.ask_size : quote.bid_size;
        if (touch) {
            *touch = std::max(*touch - candidate->quantity, Decimal());
        }
    }
}

void PaperTradingVenue::ExpireDayOrders() {
    const auto now = mClock();
    std::erase_if(mActive, [&](Order* order) {
        if (types::IsActive(order->status.state) && !order->held &&
            order->expires && now >= *order->expires) {
            Close(*order, OrderState::kExpired,
                  "day order expired at end of UTC day");
        }
        if (types::IsActive(order->status.state)) {
            return false;
        }
        if (mOptions.max_closed_orders > 0) {
            mClosed.push_back(order->status.order_id);
        }
        return true;
    });
    // Only closed orders, out of mActive, are forgotten; an order or cancel
    // still in flight for one finds it gone and skips it, as for a closed
    // one.
    while (mOptions.max_closed_orders > 0 &&
           mClosed.size() > mOptions.max_closed_orders) {
        mOrders.erase(mClosed.front());
        mClosed.pop_front();
    }
}

void PaperTradingVenue::AccrueShorts(types::Timestamp now) {
    if (mShorts.empty()) {
        return;
    }
    for (auto it = mShorts.begin(); it != mShorts.end();) {
        const auto held_it = mTotal.find(it->first);
        if (held_it == mTotal.end() || !held_it->second.IsNegative()) {
            it = mShorts.erase(it);
            continue;
        }
        ShortPosition& pos = it->second;
        if (now > pos.last_accrual) {
            // Booked to the book's 8 places; the rest is carried to the next
            // accrual rather than lost.
            const Decimal owed =
                pos.borrow_carry + BorrowFee(-held_it->second, pos.last_mark,
                                             mOptions.short_borrow_rate,
                                             now - pos.last_accrual);
            const Decimal booked = ToBookScale(owed, Rounding::kDown);
            pos.borrow_carry = owed - booked;
            pos.last_accrual = now;
            if (booked.Sign() > 0) {
                // Paid from the quote asset, out of the collateral first.
                Adjust(mTotal, pos.quote_asset, -booked);
                const Decimal eroded = std::min(booked, pos.collateral);
                if (eroded.Sign() > 0) {
                    pos.collateral -= eroded;
                    Adjust(mLocked, pos.quote_asset, -eroded);
                }
                pos.unsettled_borrow += booked;
                mBorrowUnsaved = true;
            }
        }
        ++it;
    }
}

void PaperTradingVenue::UpdateShortMark(const types::Symbol& symbol,
                                        const types::Quote& quote) {
    if (mShorts.empty()) {
        return;
    }
    const auto mark = QuoteMark(quote);
    if (!mark || mark->Sign() <= 0) {
        return;
    }
    for (auto& [base, pos] : mShorts) {
        if (pos.symbol == symbol) {
            pos.last_mark = *mark;
        }
    }
}

std::optional<Decimal> PaperTradingVenue::MarginCallTrigger(
    const std::string& base, const ShortPosition& pos,
    types::Timestamp now) const {
    const auto held_it = mTotal.find(base);
    if (held_it == mTotal.end() || !held_it->second.IsNegative()) {
        return std::nullopt;
    }
    const Decimal short_qty = -held_it->second;
    // The collateral as the fee due by `now` will leave it.
    const Decimal pending = ToBookScale(
        pos.borrow_carry + BorrowFee(short_qty, pos.last_mark,
                                     mOptions.short_borrow_rate,
                                     now - pos.last_accrual),
        Rounding::kDown);
    const auto covered = CoveredPrice(
        std::max(pos.collateral - pending, Decimal()), short_qty,
        mOptions.short_maintenance_margin, pos.info.tick_size);
    if (!covered) {
        return std::nullopt;
    }
    return *covered + (pos.info.tick_size.Sign() > 0 ? pos.info.tick_size
                                                     : Decimal(1, kBookScale));
}

void PaperTradingVenue::CheckMarginCall(const types::Symbol& symbol,
                                        const types::Quote& quote) {
    if (!mOptions.allow_short || mShorts.empty()) {
        return;
    }
    const auto now = mClock();
    if (!mHours->IsOpen(now)) {
        return;
    }
    AccrueShorts(now);
    const auto ref = quote.PriceFor(Side::kBuy);
    if (!ref || ref->Sign() <= 0) {
        return;
    }
    std::string target_base;
    for (const auto& [base, pos] : mShorts) {
        if (pos.symbol != symbol) {
            continue;
        }
        const auto held_it = mTotal.find(base);
        if (held_it == mTotal.end() || !held_it->second.IsNegative()) {
            continue;
        }
        const auto covered =
            CoveredPrice(pos.collateral, -held_it->second,
                         mOptions.short_maintenance_margin, pos.info.tick_size);
        if (covered && *ref > *covered) {
            target_base = base;
            break;
        }
    }
    if (target_base.empty()) {
        return;
    }

    // Book the forced cover and queue its fill notice before cancelling active
    // orders on the symbol (and any covering buys sharing the base asset), so
    // listeners receive the cover fill and see a flat position when they hear
    // their resting orders were cancelled.
    const auto pos_it = mShorts.find(target_base);
    const auto held_it = mTotal.find(target_base);
    if (pos_it == mShorts.end() || held_it == mTotal.end() ||
        !held_it->second.IsNegative()) {
        return;
    }
    const ShortPosition pos = pos_it->second;
    const Decimal quantity = -held_it->second;
    Decimal fill_price = *ref * (Decimal(1, 0) + mOptions.slippage);
    if (pos.info.tick_size.Sign() > 0) {
        fill_price =
            fill_price.RoundToIncrement(pos.info.tick_size, Rounding::kUp);
    }
    const Decimal notional = fill_price * quantity;
    const Decimal trade_fee =
        ToBookScale(notional * FeesAt(pos.symbol, now).taker, Rounding::kUp);
    const Decimal borrow_settled = pos.unsettled_borrow;
    spdlog::warn(
        "paper: margin call on {}: covering a short of {} at {}, its {} {} of "
        "collateral under {}x its value",
        pos.symbol, quantity.ToString(), fill_price.ToString(),
        pos.collateral.ToString(), pos.quote_asset,
        mOptions.short_maintenance_margin.ToString());

    if (pos.collateral.Sign() > 0) {
        Adjust(mLocked, pos.quote_asset, -pos.collateral);
    }
    mShorts.erase(pos_it);

    Adjust(mTotal, pos.quote_asset,
           -(ToBookScale(notional, Rounding::kUp) + trade_fee));
    Adjust(mTotal, target_base, quantity);

    Order forced;
    forced.info = pos.info;
    forced.base_asset = target_base;
    forced.quote_asset = pos.quote_asset;
    forced.cover = true;
    forced.notional_filled = notional;
    forced.status.order_id = NextOrderId(pos.symbol);
    forced.status.symbol = pos.symbol;
    forced.status.side = Side::kBuy;
    forced.status.type = OrderType::kMarket;
    forced.status.time_in_force = types::TimeInForce::kGtc;
    forced.status.quantity = quantity;
    forced.status.filled_quantity = quantity;
    forced.status.average_fill_price =
        Decimal::Divide(notional, quantity, kBookScale, Rounding::kNearest);
    forced.status.state = OrderState::kFilled;
    forced.status.reason = "margin call";
    forced.status.created_time = forced.status.updated_time = now;

    std::string forced_id = forced.status.order_id;
    const auto [order_it, _] = mOrders.emplace(forced_id, std::move(forced));

    types::Fill fill;
    char id[32];
    std::snprintf(id, sizeof id, "PAPER-F%06llu",
                  static_cast<unsigned long long>(mNextFill++));
    fill.fill_id = id;
    fill.order_id = order_it->first;
    fill.symbol = pos.symbol;
    fill.side = Side::kBuy;
    fill.quantity = quantity;
    fill.price = fill_price;
    fill.fee = trade_fee + borrow_settled;
    fill.fee_asset = pos.quote_asset;
    fill.liquidity = Liquidity::kTaker;
    fill.time = now;
    mPnl.Apply(fill);
    Notice(order_it->second, fill);
    KeepFill(std::move(fill));
    if (mOptions.max_closed_orders > 0) {
        mClosed.push_back(std::move(forced_id));
        while (mClosed.size() > mOptions.max_closed_orders) {
            mOrders.erase(mClosed.front());
            mClosed.pop_front();
        }
    }

    std::vector<Order*> to_cancel;
    for (Order* order : mActive) {
        if (types::IsActive(order->status.state) &&
            (order->status.symbol == symbol ||
             (order->cover && order->base_asset == target_base))) {
            to_cancel.push_back(order);
        }
    }
    for (Order* order : to_cancel) {
        if (types::IsActive(order->status.state)) {
            Close(*order, OrderState::kCancelled, "margin call");
        }
    }
}

void PaperTradingVenue::ProcessPending() {
    if (mAccountLost) {
        mInFlight.clear();  // the process that has the account trades it now
        return;
    }
    const auto now = mClock();
    while (!mInFlight.empty() && mInFlight.front().due <= now) {
        const InFlight action = std::move(mInFlight.front());
        mInFlight.pop_front();
        const auto it = mOrders.find(action.order_id);
        if (it == mOrders.end() || !types::IsActive(it->second.status.state)) {
            continue;  // filled (or closed) before this reached it
        }
        if (action.cancel) {
            Close(it->second, OrderState::kCancelled, "cancelled by user");
        } else {
            Arrive(it->second, action.due);
        }
    }
}

void PaperTradingVenue::Arrive(Order& order, types::Timestamp due) {
    order.arrived = true;
    // A held order (deferred_fill_delay) of any time in force is decided at
    // the quote that finds it due, like a deferred one, not against the book
    // before that quote.
    const auto quote_it = mQuotes.find(order.status.symbol);
    const types::Quote* quote =
        quote_it == mQuotes.end() ? nullptr : &quote_it->second;
    order.deferred =
        order.deferred || order.held ||
        AwaitsQuote(order.status.symbol, order.status.side, quote, due);
    if (order.deferred) {
        return;  // checked and entered at the next quote, in OnQuote
    }
    if (WouldTake(order, quote)) {
        Close(order, OrderState::kRejected,
              "post-only order would take liquidity at " +
                  order.status.limit_price->ToString());
        return;
    }
    if (order.status.time_in_force == types::TimeInForce::kFok) {
        const auto c =
            quote ? Evaluate(order, *quote, /*placing=*/true) : std::nullopt;
        if (!c || c->quantity < order.Remaining()) {
            Close(order, OrderState::kExpired,
                  "fill-or-kill order could not be filled in full");
            return;
        }
    }
    Enter(order);
}

void PaperTradingVenue::Enter(Order& order, types::Quote* book) {
    if (order.deferred) {
        return;  // OnQuote enters it at the next open quote
    }
    const auto quote_it = mQuotes.find(order.status.symbol);
    std::optional<types::Quote> copy;  // as in OnQuote
    if (!book && quote_it != mQuotes.end()) {
        book = mOptions.cap_limit_fills_at_quote_size
                   ? &copy.emplace(quote_it->second)
                   : &quote_it->second;
    }
    if (book) {
        std::optional<Trade> no_trade;
        TryMatch(order, *book, /*placing=*/true, no_trade);
        if (types::IsActive(order.status.state) &&
            order.status.type == OrderType::kLimit &&
            mOptions.limit_fill_model == LimitFillModel::kConservative &&
            quote_it != mQuotes.end()) {
            UpdateQueue(order,
                        quote_it->second);  // joins the back of the queue
        }
    }
    if (types::IsActive(order.status.state) &&
        order.status.time_in_force == types::TimeInForce::kIoc) {
        Close(order, OrderState::kExpired,
              "immediate-or-cancel remainder cancelled");
    }
}

void PaperTradingVenue::OnQuote(const types::Quote& quote) {
    DeliverOnExit deliver{*this};
    std::lock_guard lock(mMutex);
    if (mAccountLost) {
        return;  // another process trades the account now
    }
    AccrueShorts(mClock());
    // What arrived before this quote met the book as it was.
    ProcessPending();
    const auto now = mClock();
    if (QuoteStale(quote.symbol, now)) {
        // Start again from this quote: it may carry one side only, and the
        // other side and the last trade are from before the feed stopped.
        mQuotes.erase(quote.symbol);
    }
    mQuoteTime[quote.symbol] = now;
    const bool seen_before = mQuotes.contains(quote.symbol);
    types::Quote& latest = mQuotes[quote.symbol];
    // Only the trade fields are compared, so keep those, not a copy of the
    // whole quote (its strings would be allocated for every update).
    const auto before_last = latest.last;
    const auto before_last_size = latest.last_size;
    const auto before_taker_side = latest.last_taker_side;
    const auto before_time = latest.exchange_time;
    latest.MergeFrom(quote);
    UpdateShortMark(quote.symbol, latest);

    // Streams repeat the last trade on every book update, so a trade is new
    // only if its price, size, side or time changed. The first quote for a
    // symbol has nothing to compare with.
    std::optional<Trade> trade;
    if (seen_before && latest.last &&
        (before_last != latest.last || before_last_size != latest.last_size ||
         before_taker_side != latest.last_taker_side ||
         before_time != latest.exchange_time)) {
        trade = Trade{*latest.last, latest.last_size, latest.last_taker_side};
    }

    ExpireDayOrders();
    // With fills capped at the quote's size, the fills on this quote share
    // it: they take it off a copy, so the next quote starts from the book.
    std::optional<types::Quote> copy;
    types::Quote& book =
        mOptions.cap_limit_fills_at_quote_size ? copy.emplace(latest) : latest;
    const bool market_open = mHours->IsOpen(mClock());
    for (Order* order : mActive) {
        if (order->status.symbol != quote.symbol || !order->arrived ||
            !types::IsActive(order->status.state)) {
            continue;
        }
        if (order->deferred) {
            const auto price = latest.PriceFor(order->status.side);
            if (!market_open || !price || price->Sign() <= 0) {
                // Waits for a quote while the market is open, with its side:
                // feeds send the bid and the ask apart.
                continue;
            }
            // Its first open quote: checked and matched as on placement, so a
            // marketable limit takes the touch, and a post-only order that
            // would take is refused.
            if (order->held &&
                order->status.time_in_force == types::TimeInForce::kDay) {
                order->expires = NextDayEnd(mClock());
            }
            order->deferred = false;
            order->held = false;
            if (WouldTake(*order, &latest)) {
                Close(*order, OrderState::kRejected,
                      "post-only order would take liquidity at " +
                          order->status.limit_price->ToString());
                continue;
            }
            if (order->status.time_in_force == types::TimeInForce::kFok) {
                // Only a held one, or one placed on a stale quote, gets
                // here (others are decided on placement or arrival).
                const auto c = Evaluate(*order, book, /*placing=*/true);
                if (!c || c->quantity < order->Remaining()) {
                    Close(*order, OrderState::kExpired,
                          "fill-or-kill order could not be filled in full");
                    continue;
                }
            }
            Enter(*order, &book);
            continue;
        }
        TryMatch(*order, book, /*placing=*/false, trade);
    }
    if (market_open) {
        CheckMarginCall(quote.symbol, latest);
    }
}

void PaperTradingVenue::SetDeferMatching(bool defer) {
    std::lock_guard lock(mMutex);
    mDeferMatching = defer;
}

void PaperTradingVenue::SetMaxQuoteAge(const types::Symbol& symbol,
                                       std::chrono::milliseconds max_age) {
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mMutex);
    mMaxQuoteAge[norm] = max_age;
}

bool PaperTradingVenue::QuoteStale(const types::Symbol& symbol,
                                   types::Timestamp now) const {
    const auto limit = mMaxQuoteAge.find(symbol);
    const auto last = mQuoteTime.find(symbol);
    // Open time is at most the time passed, which is cheaper to work out.
    return limit != mMaxQuoteAge.end() && last != mQuoteTime.end() &&
           now - last->second >= limit->second &&
           mHours->OpenDuration(last->second, now) >= limit->second;
}

bool PaperTradingVenue::AwaitsQuote(const types::Symbol& symbol, Side side,
                                    const types::Quote* quote,
                                    types::Timestamp now) const {
    return QuoteStale(symbol, now) ||
           (quote && mMaxQuoteAge.contains(symbol) && !quote->PriceFor(side));
}

std::vector<Decimal> PaperTradingVenue::RestingPrices(
    const types::Symbol& symbol) const {
    std::lock_guard lock(mMutex);
    const auto now = mClock();
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::vector<Decimal> prices;
    for (const Order* order : mActive) {
        if (order->status.symbol != norm ||
            !types::IsActive(order->status.state)) {
            continue;
        }
        if (order->expires && now >= *order->expires) {
            continue;
        }
        bool arrived = order->arrived;
        bool cancelled = false;
        if (!arrived || order->cancelling) {
            for (const InFlight& action : mInFlight) {
                if (action.order_id == order->status.order_id &&
                    action.due <= now) {
                    if (action.cancel) {
                        cancelled = true;
                    } else {
                        arrived = true;
                    }
                }
            }
        }
        if (!arrived || cancelled || order->deferred || order->held) {
            continue;
        }
        if (order->status.type == OrderType::kLimit) {
            prices.push_back(*order->status.limit_price);
        } else if (order->status.type == OrderType::kStop &&
                   !order->triggered) {
            prices.push_back(*order->status.stop_price);
        }
    }
    if (mOptions.allow_short && !mShorts.empty() && mHours->IsOpen(now)) {
        for (const auto& [base, pos] : mShorts) {
            if (pos.symbol == norm) {
                if (const auto trigger = MarginCallTrigger(base, pos, now)) {
                    prices.push_back(*trigger);
                }
            }
        }
    }
    return prices;
}

Result<PaperTradingVenue::Prepared> PaperTradingVenue::Prepare(
    const types::OrderRequest& raw) const {
    auto symbol = types::NormalizeSymbol(raw.symbol);
    if (!symbol) {
        return std::unexpected(symbol.error());
    }
    if (!mDataSource) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "paper venue has no data source");
    }

    // Network access (cached after the first call) happens before taking the
    // lock.
    auto info = mDataSource->GetSymbolInfo(*symbol);
    if (!info) {
        return std::unexpected(info.error());
    }
    types::OrderRequest request = raw;
    request.symbol = *symbol;
    auto rules = ApplySymbolRules(request, *info);
    if (!rules) {
        return std::unexpected(rules.error());
    }

    if (rules->type == OrderType::kStop &&
        rules->time_in_force != types::TimeInForce::kGtc &&
        rules->time_in_force != types::TimeInForce::kDay) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "stop orders support only GTC and DAY");
    }
    const auto parts = types::SplitSymbol(*symbol);
    if (!parts) {
        return std::unexpected(parts.error());
    }
    return Prepared{*rules, *info, parts->base,
                    parts->quote.value_or(mOptions.default_quote_asset)};
}

Result<PaperTradingVenue::Order> PaperTradingVenue::Build(
    const Prepared& prepared, const types::Quote* quote,
    types::Timestamp now) const {
    const types::OrderRequest& request = prepared.request;
    Order order;
    order.post_only = request.post_only;
    order.deferred =
        AwaitsQuote(request.symbol, request.side, quote, now) ||
        (mDeferMatching && request.time_in_force != types::TimeInForce::kIoc &&
         request.time_in_force != types::TimeInForce::kFok);
    order.held = mDeferMatching && mOptions.deferred_fill_delay.count() > 0;
    order.info = prepared.info;
    order.base_asset = prepared.base_asset;
    order.quote_asset = prepared.quote_asset;
    order.status.symbol = request.symbol;
    order.status.side = request.side;
    order.status.type = request.type;
    order.status.time_in_force = request.time_in_force;
    order.status.quantity = request.quantity;
    order.status.limit_price = request.limit_price;
    order.status.stop_price = request.stop_price;
    order.status.client_order_id = request.client_order_id;
    order.status.created_time = order.status.updated_time = now;
    if (!order.held && request.time_in_force == types::TimeInForce::kDay) {
        order.expires = NextDayEnd(now);
    }

    const Decimal one(1, 0);
    // The price per unit to reserve against: a buy's worst case, a short
    // sale's expected one (selling lower needs less collateral).
    const auto ref_price = [&]() -> Result<Decimal> {
        const bool buy = request.side == Side::kBuy;
        if (request.type == OrderType::kLimit) {
            return *request.limit_price;
        }
        const Decimal slip = buy ? one + mOptions.slippage : one;
        if (request.type == OrderType::kStop) {
            const Decimal raw = *request.stop_price * slip;
            return buy && prepared.info.tick_size.Sign() > 0
                       ? raw.RoundToIncrement(prepared.info.tick_size,
                                              Rounding::kUp)
                       : raw;
        }
        const auto ref = quote ? quote->PriceFor(request.side) : std::nullopt;
        if (!ref) {
            return MakeError(ErrorCategory::kNotFound,
                             "no quote available yet for " + request.symbol);
        }
        const Decimal raw = *ref * slip;
        return buy && prepared.info.tick_size.Sign() > 0
                   ? raw.RoundToIncrement(prepared.info.tick_size,
                                          Rounding::kUp)
                   : raw;
    };
    const FeeRates fees = FeesAt(request.symbol, now);
    const Decimal fee_rate = request.type == OrderType::kLimit
                                 ? std::max(fees.maker, fees.taker)
                                 : fees.taker;
    const auto held = [](const std::map<std::string, Decimal>& book,
                         const std::string& asset) {
        const auto it = book.find(asset);
        return it == book.end() ? Decimal() : it->second;
    };
    const Decimal total = held(mTotal, order.base_asset);
    const auto short_it = mShorts.find(order.base_asset);
    // How much to set aside per unit: quote asset for buys (price plus the
    // worst-case fee), base asset for sells. Shorting: a short sale sets
    // aside the collateral its proceeds do not cover, and a buy covering a
    // short in its quote asset sets aside that much of the short.
    if (request.side == Side::kSell) {
        order.reserve_asset = order.base_asset;
        order.reserve_unit = one;
        if (mOptions.allow_short &&
            request.quantity > total - held(mLocked, order.base_asset)) {
            if (short_it != mShorts.end() &&
                short_it->second.symbol != request.symbol) {
                return MakeError(
                    ErrorCategory::kRejected,
                    order.base_asset + " is already short on " +
                        short_it->second.symbol);
            }
            auto price = ref_price();
            if (!price) {
                return std::unexpected(price.error());
            }
            order.short_sale = true;
            order.reserve_asset = order.quote_asset;
            order.reserve_unit =
                *price * (mOptions.short_margin - one + fee_rate);
        }
    } else if (mOptions.allow_short && total.IsNegative() &&
               short_it != mShorts.end() &&
               short_it->second.quote_asset == order.quote_asset &&
               request.quantity <= -total - held(mCovering, order.base_asset)) {
        order.cover = true;
        order.reserve_asset = order.base_asset;
        order.reserve_unit = one;
    } else {
        auto price = ref_price();
        if (!price) {
            return std::unexpected(price.error());
        }
        order.reserve_asset = order.quote_asset;
        order.reserve_unit = *price * (one + fee_rate);
    }
    if (request.type != OrderType::kLimit && request.type != OrderType::kStop &&
        !quote) {
        return MakeError(ErrorCategory::kNotFound,
                         "no quote available yet for " + request.symbol);
    }
    return order;
}

bool PaperTradingVenue::WouldTake(const Order& order,
                                  const types::Quote* quote) const {
    const auto& limit = order.status.limit_price;
    if (!order.post_only || !limit || !quote) {
        return false;
    }
    const auto ref = quote->PriceFor(order.status.side);
    if (!ref) {
        return false;
    }
    return order.status.side == Side::kBuy ? *limit >= *ref : *limit <= *ref;
}

std::map<std::string, Decimal>& PaperTradingVenue::Locks(const Order& order) {
    return order.cover ? mCovering : mLocked;
}

Decimal PaperTradingVenue::Free(const Order& order) const {
    const auto amount = [](const auto& book, const std::string& asset) {
        const auto it = book.find(asset);
        return it == book.end() ? Decimal() : it->second;
    };
    if (order.cover) {
        return -amount(mTotal, order.base_asset) -
               amount(mCovering, order.base_asset);
    }
    return amount(mTotal, order.reserve_asset) -
           amount(mLocked, order.reserve_asset);
}

Result<void> PaperTradingVenue::CheckFunds(const Order& order,
                                           const Decimal& needed) {
    const Decimal available = Free(order);
    const std::string& asset = order.reserve_asset;
    if (needed > available) {
        return MakeError(ErrorCategory::kInsufficientFunds,
                         "need " + needed.ToString() + " " + asset +
                             (order.cover ? " of the short" : "") +
                             " but only " + available.ToString() +
                             " is available");
    }
    return {};
}

void PaperTradingVenue::SetRunId(std::int64_t run_id) {
    std::lock_guard lock(mMutex);
    mRunId = run_id > 0 ? run_id : 0;
}

void PaperTradingVenue::SetSymbolRunId(const types::Symbol& symbol,
                                       std::int64_t run_id) {
    if (symbol.empty()) {
        return;
    }
    const types::Symbol norm = types::NormalizeSymbol(symbol).value_or(symbol);
    std::lock_guard lock(mMutex);
    if (run_id > 0) {
        mSymbolRunIds[norm] = run_id;
    } else {
        mSymbolRunIds.erase(norm);
    }
}

std::int64_t PaperTradingVenue::RunIdForLocked(
    const types::Symbol& symbol) const {
    if (!symbol.empty()) {
        const auto it = mSymbolRunIds.find(symbol);
        if (it != mSymbolRunIds.end() && it->second > 0) {
            return it->second;
        }
    }
    return mRunId;
}

std::string PaperTradingVenue::NextOrderId(const types::Symbol& symbol) {
    char id[64];
    const std::int64_t run_id = RunIdForLocked(symbol);
    if (run_id > 0) {
        std::snprintf(id, sizeof id, "PAPER-%lld-O%06llu",
                      static_cast<long long>(run_id),
                      static_cast<unsigned long long>(mNextOrder++));
    } else {
        std::snprintf(id, sizeof id, "PAPER-O%06llu",
                      static_cast<unsigned long long>(mNextOrder++));
    }
    return id;
}

std::string PaperTradingVenue::NextOcoId(const types::Symbol& symbol) {
    char id[64];
    const std::int64_t run_id = RunIdForLocked(symbol);
    if (run_id > 0) {
        std::snprintf(id, sizeof id, "PAPER-%lld-OCO%06llu",
                      static_cast<long long>(run_id),
                      static_cast<unsigned long long>(mNextOco++));
    } else {
        std::snprintf(id, sizeof id, "PAPER-OCO%06llu",
                      static_cast<unsigned long long>(mNextOco++));
    }
    return id;
}

PaperTradingVenue::Order& PaperTradingVenue::Book(Order order) {
    Adjust(Locks(order), order.reserve_asset,
           Reserve(order, order.Remaining()));
    std::string id = order.status.order_id;
    const auto [it, _] = mOrders.emplace(std::move(id), std::move(order));
    Order& placed = it->second;
    mActive.push_back(&placed);
    const bool held = placed.held;
    if (mOptions.order_latency.count() > 0 || held) {
        placed.arrived = false;
        const types::Timestamp base =
            held ? AddOpenDuration(*mHours, mClock(),
                                   mOptions.deferred_fill_delay)
                 : mClock();
        Schedule({base + mOptions.order_latency, placed.status.order_id});
    }
    return placed;
}

void PaperTradingVenue::Schedule(InFlight action) {
    const auto at = std::upper_bound(
        mInFlight.begin(), mInFlight.end(), action.due,
        [](types::Timestamp due, const InFlight& a) { return due < a.due; });
    mInFlight.insert(at, std::move(action));
}

// Acquires mMutex, settles due borrow, in-flight actions and expired day
// orders, and delivers queued execution notices once mMutex is released.
class PaperTradingVenue::Prologue {
   public:
    explicit Prologue(PaperTradingVenue& venue)
        : mDeliver{venue}, mLock(venue.mMutex) {
        venue.AccrueShorts(venue.mClock());
        venue.ProcessPending();
        venue.ExpireDayOrders();
    }
    Prologue(const Prologue&) = delete;
    Prologue& operator=(const Prologue&) = delete;

   private:
    DeliverOnExit mDeliver;  // declared before mLock so it runs after unlock
    std::lock_guard<std::mutex> mLock;
};

Result<types::OrderAcknowledgement> PaperTradingVenue::PlaceOrder(
    const types::OrderRequest& raw) {
    if (mAccountLost) {
        return MakeError(ErrorCategory::kRejected, kAccountLost);
    }
    auto prepared = Prepare(raw);
    if (!prepared) {
        return std::unexpected(prepared.error());
    }

    Prologue prologue(*this);
    const auto now = mClock();
    const bool delayed = mOptions.order_latency.count() > 0 ||
                         (mDeferMatching &&
                          mOptions.deferred_fill_delay.count() > 0);
    const auto quote_it = mQuotes.find(prepared->request.symbol);
    const types::Quote* quote =
        quote_it == mQuotes.end() ? nullptr : &quote_it->second;

    auto built = Build(*prepared, quote, now);
    if (!built) {
        return std::unexpected(built.error());
    }
    Order& order = *built;
    // Delayed, the post-only check is made against the book the order
    // arrives at (Arrive); deferred, against the next quote (OnQuote).
    if (!delayed && !order.deferred && WouldTake(order, quote)) {
        return MakeError(ErrorCategory::kWouldTake,
                         "post-only order would take liquidity at " +
                             order.status.limit_price->ToString());
    }
    if (auto funds = CheckFunds(order, Reserve(order, order.Remaining()));
        !funds) {
        return std::unexpected(funds.error());
    }
    order.status.order_id = NextOrderId(order.status.symbol);

    // Fill-or-kill: all or nothing, decided before anything is booked (or,
    // delayed, when it arrives; on a stale quote, at the next one).
    if (!delayed && !order.deferred &&
        order.status.time_in_force == types::TimeInForce::kFok) {
        const auto c =
            quote ? Evaluate(order, *quote, /*placing=*/true) : std::nullopt;
        if (!c || c->quantity < order.Remaining()) {
            order.status.state = OrderState::kExpired;
            order.status.reason =
                "fill-or-kill order could not be filled in full";
            const auto [it, _] =
                mOrders.emplace(order.status.order_id, std::move(order));
            if (mOptions.max_closed_orders > 0) {
                mClosed.push_back(it->first);  // closed already
            }
            Notice(it->second, std::nullopt);
            return types::OrderAcknowledgement{
                it->first, it->second.status.client_order_id,
                it->second.status.state, now};
        }
    }

    Order& placed = Book(std::move(order));
    if (!delayed) {
        Enter(placed);
    }
    spdlog::debug("paper: order {} {} {} {} -> {}", placed.status.order_id,
                  types::ToString(placed.status.side),
                  placed.status.quantity.ToString(), placed.status.symbol,
                  types::ToString(placed.status.state));
    return types::OrderAcknowledgement{placed.status.order_id,
                                       placed.status.client_order_id,
                                       placed.status.state, now};
}

Result<types::OcoAcknowledgement> PaperTradingVenue::PlaceOco(
    const types::OcoRequest& raw) {
    if (mAccountLost) {
        return MakeError(ErrorCategory::kRejected, kAccountLost);
    }
    const bool sell = raw.side == Side::kSell;
    if (raw.limit_price.Sign() <= 0 || raw.stop_price.Sign() <= 0 ||
        (sell ? raw.limit_price <= raw.stop_price
              : raw.limit_price >= raw.stop_price)) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         sell ? "a sell OCO's limit must be above its stop"
                              : "a buy OCO's limit must be below its stop");
    }
    types::OrderRequest limit_leg;
    limit_leg.symbol = raw.symbol;
    limit_leg.side = raw.side;
    limit_leg.type = OrderType::kLimit;
    limit_leg.quantity = raw.quantity;
    limit_leg.limit_price = raw.limit_price;
    limit_leg.post_only = true;
    types::OrderRequest stop_leg = limit_leg;
    stop_leg.type = OrderType::kStop;
    stop_leg.limit_price.reset();
    stop_leg.stop_price = raw.stop_price;
    stop_leg.post_only = false;
    auto limit_prepared = Prepare(limit_leg);
    if (!limit_prepared) {
        return std::unexpected(limit_prepared.error());
    }
    auto stop_prepared = Prepare(stop_leg);
    if (!stop_prepared) {
        return std::unexpected(stop_prepared.error());
    }

    Prologue prologue(*this);
    const auto now = mClock();
    const bool delayed = mOptions.order_latency.count() > 0 ||
                         (mDeferMatching &&
                          mOptions.deferred_fill_delay.count() > 0);
    const auto quote_it = mQuotes.find(limit_prepared->request.symbol);
    const types::Quote* quote =
        quote_it == mQuotes.end() ? nullptr : &quote_it->second;
    auto limit = Build(*limit_prepared, quote, now);
    if (!limit) {
        return std::unexpected(limit.error());
    }
    auto stop = Build(*stop_prepared, quote, now);
    if (!stop) {
        return std::unexpected(stop.error());
    }
    if (!delayed && !limit->deferred && WouldTake(*limit, quote)) {
        return MakeError(ErrorCategory::kWouldTake,
                         "the OCO's limit would take liquidity at " +
                             limit->status.limit_price->ToString());
    }
    // One reserve for both, the larger: the quantity is only spent once.
    Order& holder = stop->reserve_unit > limit->reserve_unit ? *stop : *limit;
    Order& other = &holder == &*stop ? *limit : *stop;
    other.reserve_unit = Decimal();
    other.shares_reserve = true;
    if (auto funds = CheckFunds(holder, Reserve(holder, holder.Remaining()));
        !funds) {
        return std::unexpected(funds.error());
    }
    limit->status.order_id = NextOrderId(limit->status.symbol);
    stop->status.order_id = NextOrderId(stop->status.symbol);
    limit->status.oco_id = NextOcoId(limit->status.symbol);
    stop->status.oco_id = limit->status.oco_id;
    limit->linked = stop->status.order_id;
    stop->linked = limit->status.order_id;

    Order& placed_limit = Book(std::move(*limit));
    Order& placed_stop = Book(std::move(*stop));
    if (!delayed) {
        Enter(placed_limit);
        if (types::IsActive(placed_stop.status.state)) {
            Enter(placed_stop);
        }
    }
    spdlog::debug(
        "paper: OCO {} / {} {} {} {} -> {} / {}", placed_limit.status.order_id,
        placed_stop.status.order_id, types::ToString(raw.side),
        placed_limit.status.quantity.ToString(), placed_limit.status.symbol,
        types::ToString(placed_limit.status.state),
        types::ToString(placed_stop.status.state));
    return types::OcoAcknowledgement{
        {placed_limit.status.order_id, placed_limit.status.client_order_id,
         placed_limit.status.state, now},
        {placed_stop.status.order_id, placed_stop.status.client_order_id,
         placed_stop.status.state, now}};
}

Result<CancelOutcome> PaperTradingVenue::CancelOrder(
    const std::string& order_id) {
    Prologue prologue(*this);
    const auto it = mOrders.find(order_id);
    if (it == mOrders.end()) {
        return MakeError(ErrorCategory::kNotFound, "unknown order " + order_id);
    }
    Order& order = it->second;
    if (order.status.state == OrderState::kFilled) {
        return CancelOutcome::kAlreadyFilled;
    }
    if (!types::IsActive(order.status.state)) {
        return CancelOutcome::kAlreadyClosed;
    }
    Cancel(order);
    return CancelOutcome::kCancelled;
}

void PaperTradingVenue::Cancel(Order& order) {
    if (mOptions.order_latency.count() == 0) {
        Close(order, OrderState::kCancelled, "cancelled by user");
    } else if (!order.cancelling) {
        order.cancelling = true;
        Schedule(
            {mClock() + mOptions.order_latency, order.status.order_id, true});
    }
}

Result<std::vector<std::string>> PaperTradingVenue::CancelAll() {
    Prologue prologue(*this);
    std::vector<std::string> cancelled;
    for (Order* order : mActive) {
        if (!types::IsActive(order->status.state)) {
            continue;
        }
        Cancel(*order);
        cancelled.push_back(order->status.order_id);
    }
    return cancelled;
}

Result<std::vector<types::OrderStatus>> PaperTradingVenue::GetOpenOrders() {
    Prologue prologue(*this);
    std::vector<types::OrderStatus> out;
    for (const Order* order : mActive) {
        // An order whose cancel was acknowledged is not listed, as a live
        // venue would not once its cancel returned, though it can still
        // fill until the cancel reaches the book.
        if (types::IsActive(order->status.state) && !order->cancelling) {
            out.push_back(order->status);
        }
    }
    return out;
}

Result<types::OrderStatus> PaperTradingVenue::GetOrder(
    const std::string& order_id) {
    Prologue prologue(*this);
    auto it = mOrders.find(order_id);
    if (it == mOrders.end()) {
        return MakeError(ErrorCategory::kNotFound, "unknown order " + order_id);
    }
    return it->second.status;
}

Result<std::vector<types::Fill>> PaperTradingVenue::GetFills(
    types::Timestamp since) {
    Prologue prologue(*this);
    // Fills are appended as they happen, so they are sorted by time.
    const auto first =
        std::ranges::lower_bound(mFills, since, {}, &types::Fill::time);
    return std::vector<types::Fill>(first, mFills.end());
}

Result<std::vector<types::Position>> PaperTradingVenue::GetPositions() {
    Prologue prologue(*this);
    std::vector<types::Position> out;
    for (auto& position : mPnl.Positions()) {
        // Flat positions are not reported, and their realized P&L goes with
        // them.
        if (!position.quantity.IsZero()) {
            out.push_back(std::move(position));
        }
    }
    return out;
}

Result<std::vector<types::Balance>> PaperTradingVenue::GetBalances() {
    Prologue prologue(*this);
    std::vector<types::Balance> out;
    for (const auto& [asset, total] : mTotal) {
        const Decimal locked =
            mLocked.contains(asset) ? mLocked.at(asset) : Decimal();
        if (total.IsZero() && locked.IsZero()) {
            continue;
        }
        out.push_back({asset, total, total - locked, locked});
    }
    return out;
}

}  // namespace kestrel::trading
