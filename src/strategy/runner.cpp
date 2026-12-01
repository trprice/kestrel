#include "kestrel/strategy/runner.hpp"

#include <algorithm>

#include "kestrel/data/recent_bars.hpp"
#include "kestrel/strategy/run_recorder.hpp"
#include "kestrel/trading/paper_trading_venue.hpp"
#include "kestrel/trading/session_gated_venue.hpp"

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
        const types::Symbol symbol =
            types::NormalizeSymbol(raw).value_or(raw);
        const types::Timestamp now = mClock();
        {
            std::lock_guard lock(mMutex);
            if (const auto it = mCache.find(symbol); it != mCache.end()) {
                const auto ttl = it->second.second ? kFreshBarAge
                                                   : std::chrono::minutes(1);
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
        } else if (m1 || (m1.error().category !=
                              types::ErrorCategory::kNotFound &&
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
    std::map<types::Symbol,
             std::pair<types::Timestamp, std::optional<Decimal>>>
        mCache;
};

}  // namespace

// Passes everything to the venue it wraps and remembers the orders that were
// still active when acknowledged.
class OrderTracker : public trading::TradingVenue {
   public:
    struct Seen {
        types::OrderState state{};
        Decimal filled;
    };

    explicit OrderTracker(std::shared_ptr<trading::TradingVenue> venue)
        : mVenue(std::move(venue)) {}

    std::string_view Name() const override { return mVenue->Name(); }
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest& request) override {
        auto ack = mVenue->PlaceOrder(request);
        if (ack && types::IsActive(ack->state)) {
            std::lock_guard lock(mMutex);
            mActive[ack->order_id] = Seen{ack->state, Decimal()};
        }
        return ack;
    }
    types::Result<types::OcoAcknowledgement> PlaceOco(
        const types::OcoRequest& request) override {
        auto ack = mVenue->PlaceOco(request);
        if (ack) {
            std::lock_guard lock(mMutex);
            for (const auto* leg : {&ack->limit, &ack->stop}) {
                if (types::IsActive(leg->state)) {
                    mActive[leg->order_id] = Seen{leg->state, Decimal()};
                }
            }
        }
        return ack;
    }
    types::Result<trading::CancelOutcome> CancelOrder(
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
    types::Result<std::vector<types::Fill>> GetFills(
        types::Timestamp since) override {
        return mVenue->GetFills(since);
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

    // Whether `status` is ahead of what was last seen for a tracked order;
    // changes nothing.
    bool Changed(const types::OrderStatus& status) const {
        std::lock_guard lock(mMutex);
        auto it = mActive.find(status.order_id);
        return it != mActive.end() && Ahead(it->second, status);
    }
    // The orders last seen active, by venue order ID.
    std::map<std::string, Seen> Active() const {
        std::lock_guard lock(mMutex);
        return mActive;
    }
    // Records `status` for a tracked order and returns whether it is ahead of
    // what was last seen; a closed order is forgotten. A status behind the
    // last one seen (a poll's snapshot overtaken by a pushed update while it
    // was queued) is ignored, so the strategy never sees an order go back.
    bool Note(const types::OrderStatus& status) {
        std::lock_guard lock(mMutex);
        auto it = mActive.find(status.order_id);
        if (it == mActive.end() || !Ahead(it->second, status)) {
            return false;
        }
        if (types::IsActive(status.state)) {
            it->second = Seen{status.state, status.filled_quantity};
        } else {
            mActive.erase(it);
        }
        return true;
    }
    void Forget(const std::string& order_id) {
        std::lock_guard lock(mMutex);
        mActive.erase(order_id);
    }
    void Track(const types::OrderStatus& status) {
        if (status.order_id.empty() || !types::IsActive(status.state)) {
            return;
        }
        std::lock_guard lock(mMutex);
        mActive.try_emplace(status.order_id,
                            Seen{status.state, status.filled_quantity});
    }

   private:
    // An order only moves forward: more filled, or from new to partially
    // filled, or closed. A closed status is always ahead (it is final, and a
    // closed order is no longer tracked).
    static bool Ahead(const Seen& seen, const types::OrderStatus& status) {
        if (!types::IsActive(status.state)) {
            return true;
        }
        if (status.filled_quantity != seen.filled) {
            return status.filled_quantity > seen.filled;
        }
        return status.state == types::OrderState::kPartiallyFilled &&
               seen.state == types::OrderState::kNew;
    }

    const std::shared_ptr<trading::TradingVenue> mVenue;
    mutable std::mutex mMutex;
    std::map<std::string, Seen> mActive;
};

Runner::Runner(std::shared_ptr<data::DataSource> data_source,
               std::shared_ptr<trading::TradingVenue> venue,
               std::unique_ptr<Strategy> strategy, RunnerOptions options,
               std::function<types::Timestamp()> clock)
    : mData(std::move(data_source)),
      mHours(mData->Hours()),
      mVenue(std::move(venue)),
      mStrategy(std::move(strategy)),
      mOptions(std::move(options)),
      mOnLoopTurn(mOptions.on_loop_turn),
      mMaxIdleSleep(mOptions.max_idle_sleep),
      mClock(std::move(clock)),
      mLog(mOptions.log.Strategy().empty()
               ? mOptions.log.WithStrategy(mStrategy->Name())
               : mOptions.log) {
    mPaper = std::dynamic_pointer_cast<trading::PaperTradingVenue>(mVenue);
    const auto fee_prices =
        (mOptions.risk || mOptions.trade_log)
            ? std::make_shared<FeePriceCache>(mData, mClock)
            : nullptr;
    const auto fee_notices =
        (mOptions.risk || mOptions.trade_log)
            ? std::make_shared<trading::PnlTracker::UnpricedFeeNotices>()
            : nullptr;
    if (mOptions.risk) {
        mGate = std::make_shared<trading::RiskGatedVenue>(
            mVenue, *mOptions.risk, mClock, mHours);
        mGate->SetSymbolInfo([data = mData](const types::Symbol& symbol) {
            return data->GetSymbolInfo(symbol);
        });
        mGate->SetFeePriceLookup(
            [fee_prices](const types::Symbol& symbol) {
                return fee_prices->Lookup(symbol);
            },
            fee_notices);
        mVenue = mGate;
    }
    if (!mHours->IsAlwaysOpen()) {
        mVenue = std::make_shared<trading::SessionGatedVenue>(mVenue, mHours,
                                                              mClock);
    }
    mTracker = std::make_shared<OrderTracker>(mVenue);
    mVenue = mTracker;
    if (mOptions.trade_log) {
        mRecorder = std::make_unique<RunRecorder>(mOptions.trade_log,
                                                  mOptions.pnl_interval, mLog);
        if (mOptions.risk) {
            mRecorder->SetDefaultQuoteAsset(mOptions.risk->default_quote_asset);
        }
        mRecorder->SetPriceLookup(
            [fee_prices](const types::Symbol& symbol) {
                return fee_prices->Lookup(symbol);
            },
            fee_notices);
        mRecorder->RecordLatency(mOptions.latency_interval,
                                 mOptions.latency_source);
    }
}

Runner::~Runner() { StopPoller(); }

void Runner::TrackOrder(const types::OrderStatus& order) {
    mTracker->Track(order);
}

void Runner::Push(Event event) {
    {
        std::lock_guard lock(mMutex);
        mEvents.push_back(std::move(event));
    }
    mWake.notify_one();
}

void Runner::PushQuote(const types::Quote& quote) {
    {
        std::lock_guard lock(mMutex);
        auto [it, inserted] = mPendingQuotes.try_emplace(quote.symbol, quote);
        if (!inserted) {
            it->second.MergeFrom(quote);
            ++mConflated;
            return;  // the queued event will carry the merged quote
        }
        mEvents.push_back(QuoteEvent{quote.symbol, {}});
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

Runner::Event Runner::TakeFront() {
    Event event = std::move(mEvents.front());
    mEvents.pop_front();
    if (std::holds_alternative<BarEvent>(event)) {
        --mQueuedBars;
    }
    if (auto* quote = std::get_if<QuoteEvent>(&event)) {
        auto pending = mPendingQuotes.extract(quote->symbol);
        quote->quote = std::move(pending.mapped());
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
    const Requirements requirements = mStrategy->Needs();
    mSymbols = requirements.symbols;
    if (mSymbols.size() == 1 && !mLog.Has("symbol")) {
        mLog = mLog.With("symbol", mSymbols.front());
    }
    if (mRecorder) {
        mRecorder->SetLog(mLog);
    }
    if (requirements.state) {
        mState = mOptions.state_store;
    }
    mStrategyQuotes = requirements.quotes;
    if (requirements.quotes) {
        for (const auto& symbol : requirements.symbols) {
            mLastQuote[symbol] = mClock();
        }
    }
    if (requirements.symbols.empty()) {
        return MakeError(
            ErrorCategory::kInvalidArgument,
            "strategy " + std::string(mStrategy->Name()) + " needs no symbols");
    }
    if (!requirements.quotes && requirements.bar_timeframes.empty()) {
        return MakeError(ErrorCategory::kInvalidArgument,
                         "strategy " + std::string(mStrategy->Name()) +
                             " subscribes to neither quotes nor bars");
    }
    mWindowSize = std::max<std::size_t>(requirements.warmup_bars, 1);

    // Each symbol's info, now rather than at its first order: an unknown
    // symbol stops the run before it starts (its bars and quotes would just
    // never come), and the orders do not wait on the request. Another
    // failure (a timeout, say) only warns; the first order asks again.
    for (const auto& symbol : requirements.symbols) {
        auto info = mData->GetSymbolInfo(symbol);
        if (!info && info.error().category == ErrorCategory::kNotFound) {
            types::Error error = info.error();
            error.message = "strategy " + std::string(mStrategy->Name()) +
                            ": " + symbol + ": " + error.message;
            return std::unexpected(std::move(error));
        }
        if (!info) {
            mLog.Warn("no symbol info for {} yet: {}", symbol,
                      info.error().ToString());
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

    // Subscribe before the warmup fetch so a bar that closes in between is
    // queued rather than lost; DeliverBar drops the overlap.
    for (types::Timeframe timeframe : requirements.bar_timeframes) {
        auto sub = mData->StreamBars(
            requirements.symbols, timeframe,
            [this](const types::Symbol& symbol, types::Timeframe tf,
                   const types::Bar& bar) {
                PushBar(BarEvent{symbol, tf, bar});
            });
        if (!sub) {
            mSubscriptions.clear();
            return std::unexpected(sub.error());
        }
        mSubscriptions.push_back(std::move(*sub));
    }
    // For the strategy, or else for the paper venue, the risk gate and the
    // recorder: with only bar closes, a paper order would have no book to
    // trade against, and a loss limit and the recorded marks would be up to a
    // bar behind the market.
    const bool quote_stream =
        requirements.quotes || mPaper || mGate || mRecorder;
    if (quote_stream) {
        // Before the stream's thread starts, which notes each quote as it
        // arrives (PushQuote), so a strategy slow to take them from the
        // queue does not look like a stream down. Checked only in Run().
        if (mOptions.quote_stream_down > std::chrono::milliseconds::zero()) {
            mQuoteFeed = std::make_unique<data::FeedWatch>(
                mOptions.quote_stream_down,
                std::make_shared<const types::MarketHours>(mHours->Regular()));
        }
        auto sub = mData->StreamQuotes(
            requirements.symbols, [this](const types::Quote& quote) {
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
                if (mPaper) {
                    mPaper->OnQuote(quote);
                }
                if (mStrategyQuotes || mGate || mRecorder) {
                    PushQuote(quote);
                }
            });
        if (!sub) {
            mSubscriptions.clear();
            types::Error error = sub.error();
            if (!requirements.quotes) {
                error.message = std::string("quotes for ") +
                                (mGate       ? "the risk gate"
                                 : mRecorder ? "the recorded P&L"
                                             : "the paper venue") +
                                ": " + error.message;
            }
            return std::unexpected(std::move(error));
        }
        mSubscriptions.push_back(std::move(*sub));
    }

    auto ready = Warmup(requirements);
    if (!ready) {
        mSubscriptions.clear();
        return ready;
    }

    auto basis = LoadStartingBasis(quote_stream);
    if (!basis) {
        mSubscriptions.clear();
        return std::unexpected(basis.error());
    }
    if (mGate) {
        // Losses are counted from here, from the positions the venue reports
        // (none on spot): the gate limits only what the strategy holds, never
        // coins the account had before the run. Boundary fill IDs already in
        // the stored history are skipped.
        mGate->ResetDailyBaseline(basis->venue_positions, basis->since,
                                  basis->seen_fill_ids);
    }
    if (mRecorder) {
        for (const auto& [sym, mark] : basis->marks) {
            if (mark.fresh) {
                mRecorder->NotePrice(sym, mark.price);
            }
        }
    }

    mRunStart = mFillCursor = basis->since;
    mPublishedCursor = mFillCursor.time_since_epoch().count();
    mSeenFills.clear();
    for (const std::string& id : basis->seen_fill_ids) {
        mSeenFills.emplace(id, basis->since);
    }
    SubscribeExecutions();
    if (mRecorder) {
        mRecorder->Start(basis->positions, mClock());
    }
    mBegun = true;
    Guarded("OnStart", [this] { mStrategy->OnStart(*this); });
    StartSessions(mClock());
    mTimerInterval = requirements.timer_interval;
    if (mTimerInterval > std::chrono::milliseconds::zero()) {
        mNextTimer = mClock() + mTimerInterval;
    }
    return {};
}

void Runner::CheckTimer(types::Timestamp now) {
    if (!mNextTimer) {
        return;
    }
    if (*mNextTimer - now > mTimerInterval) {
        // The clock stepped back (NTP, a resumed VM): due an interval from
        // now, not when the clock catches up.
        mNextTimer = now + mTimerInterval;
    }
    if (now < *mNextTimer) {
        return;
    }
    Guarded("OnTimer", [this] { mStrategy->OnTimer(*this); });
    mNextTimer = mClock() + mTimerInterval;  // an interval after it ran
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
            Guarded("OnSessionOpen",
                    [this] { mStrategy->OnSessionOpen(*this); });
        }
        if (mOpenCalled && !mClosingCalled && now >= mSession->end - Lead()) {
            mClosingCalled = true;
            const auto close = mSession->end;
            Guarded("OnSessionClosing", [this, close] {
                mStrategy->OnSessionClosing(*this, close);
            });
        }
        return;
    }
}

void Runner::NoteQuote(const types::Symbol& symbol, types::Timestamp now) {
    const auto it = mLastQuote.find(symbol);
    if (it == mLastQuote.end()) {
        return;
    }
    if (mGateStale.erase(symbol) > 0) {
        mGate->SetQuotesStale(symbol, false);
        mLog.Info("quotes for {} again; entries allowed", symbol);
    }
    if (mStaleQuotes.erase(symbol) > 0) {
        mLog.Info("quotes for {} again, after {} s of open market", symbol,
                  std::chrono::duration_cast<std::chrono::seconds>(
                      mHours->OpenDuration(it->second, now))
                      .count());
    }
    it->second = now;
}

void Runner::CheckQuoteFeeds(types::Timestamp now) {
    const bool warn =
        mOptions.stale_quote_warning > std::chrono::milliseconds::zero();
    const auto pause = mGate ? mOptions.risk->max_quote_age : std::nullopt;
    if (mLastQuote.empty() || (!warn && !pause) || !mHours->IsOpen(now)) {
        return;
    }
    // Only open time counts: quiet from the close to the open is normal.
    for (const auto& [symbol, last] : mLastQuote) {
        const auto quiet = mHours->OpenDuration(last, now);
        if (pause && quiet >= *pause && mGateStale.insert(symbol).second) {
            mGate->SetQuotesStale(symbol, true);
            mLog.Warn(
                "no quote for {} for {} s of open market; the risk gate "
                "refuses new positions in it until quotes return",
                symbol,
                std::chrono::duration_cast<std::chrono::seconds>(quiet)
                    .count());
        }
        if (warn && quiet >= mOptions.stale_quote_warning &&
            mStaleQuotes.insert(symbol).second) {
            mLog.Warn(
                "no quote for {} for {} s of open market; the feed may be "
                "stale",
                symbol,
                std::chrono::duration_cast<std::chrono::seconds>(quiet)
                    .count());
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
        if (std::ranges::find(seen, symbol) != seen.end()) {
            continue;
        }
        seen.push_back(symbol);
        std::vector<const types::OrderStatus*> orders;
        for (const auto& order : open) {
            if (order.symbol == symbol) {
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
                if (position.symbol == symbol) {
                    held = position.quantity;
                    found = true;
                }
            }
            if (!found) {
                if (const auto parts = types::SplitSymbol(symbol)) {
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
        // Stops first (the protection), then oldest first.
        std::ranges::stable_sort(orders, [](const types::OrderStatus* a,
                                            const types::OrderStatus* b) {
            const bool a_stop = a->type == types::OrderType::kStop;
            const bool b_stop = b->type == types::OrderType::kStop;
            return a_stop != b_stop ? a_stop
                                    : a->created_time < b->created_time;
        });
        Decimal room = held ? held->Abs() : Decimal();
        const auto reducing = !held              ? types::Side::kSell
                              : held->Sign() < 0 ? types::Side::kBuy
                                                 : types::Side::kSell;
        bool closing = false;
        for (const types::OrderStatus* order : orders) {
            const Decimal remaining = order->quantity - order->filled_quantity;
            bool keep = false;
            if (order->side == reducing && (!held || held->Sign() != 0)) {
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
                result.ids.push_back(order->order_id);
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
        }
    }
    for (const auto& [base, first_symbol] : balance_bases) {
        if (base_remaining[base].Sign() > 0 && kept_for_base[base].IsZero()) {
            result.unprotected.push_back(first_symbol);
        }
    }
    return result;
}

void Runner::CancelEntries() {
    auto open = mVenue->GetOpenOrders();
    if (!open) {
        mLog.Error(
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
        mLog.Warn(
            "could not read holdings on stop; keeping open sells and "
            "cancelling open buys: {}",
            (fetched_positions ? fetched_balances.error()
                               : fetched_positions.error())
                .ToString());
    }
    const auto plan = EntriesToCancel(*open, mSymbols, positions, balances);
    const auto& ids = plan.ids;
    std::size_t kept = 0;
    for (const auto& order : *open) {
        if (std::ranges::find(mSymbols, order.symbol) != mSymbols.end() &&
            std::ranges::find(ids, order.order_id) == ids.end()) {
            ++kept;
            mLog.Info("left open on stop: {} {} {} {}", order.order_id,
                      order.symbol,
                      order.side == types::Side::kBuy ? "buy" : "sell",
                      (order.quantity - order.filled_quantity).ToString());
        }
    }
    std::size_t cancelled = 0;
    for (const auto& id : ids) {
        if (auto outcome = mVenue->CancelOrder(id); !outcome) {
            mLog.Error("could not cancel order {} on stop: {}", id,
                       outcome.error().ToString());
        } else if (*outcome == trading::CancelOutcome::kCancelled) {
            ++cancelled;
        } else if (*outcome == trading::CancelOutcome::kAlreadyFilled) {
            mLog.Warn(
                "order {} filled before it could be cancelled on stop; the "
                "strategy hears of the fill before it stops",
                id);
        }
    }
    for (const auto& symbol : plan.unprotected) {
        mLog.Warn("{} is held with no order left open to close it", symbol);
    }
    if (cancelled > 0 || kept > 0) {
        mLog.Info(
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
    // Entries are cancelled before the last poll, so an entry that filled
    // first still reaches OnFill, where a strategy places its protective
    // stop.
    if (mOptions.cancel_entries_on_stop) {
        Guarded("the entry cancel", [this] { CancelEntries(); });
    }
    if (mRecorder || mOptions.cancel_entries_on_stop) {
        PollFills();  // fills that landed since the last poll
    }
    // Stop the streams first so nothing is enqueued after the last hook.
    for (auto& sub : mSubscriptions) {
        sub->Stop();
    }
    mSubscriptions.clear();
    Guarded("OnStop", [this] { mStrategy->OnStop(*this); });
    if (mRecorder) {
        mRecorder->Finish(mClock());
    }
}

void Runner::SetLoopCallback(std::function<void()> callback,
                             std::chrono::milliseconds max_idle_sleep) {
    mOnLoopTurn = std::move(callback);
    mMaxIdleSleep = max_idle_sleep;
}

types::Result<void> Runner::Run() {
    if (auto begun = Begin(); !begun) {
        return begun;
    }

    const auto interval =
        mPushed ? mOptions.fill_backstop_interval : mOptions.fill_poll_interval;
    const bool polling = interval > std::chrono::milliseconds::zero();
    if (polling) {
        StartPoller(interval);
    }
    if (mQuoteFeed) {
        mQuoteFeed->Start(mClock());
    }
    mWatchingStreams = true;
    mNextBarDue = NextBarDue();
    if (mOnLoopTurn) {
        mOnLoopTurn();
    }
    for (bool running = true; running;) {
        // The deadline paces the recorder's ticks when nothing arrives, and
        // wakes the loop for the next session hook.
        const auto steady = std::chrono::steady_clock::now();
        std::optional<SteadyTime> deadline;
        if (polling) {
            deadline = steady + interval;
        }
        if (mOnLoopTurn && mMaxIdleSleep > std::chrono::milliseconds::zero()) {
            const SteadyTime idle = steady + mMaxIdleSleep;
            deadline = deadline ? std::min(*deadline, idle) : idle;
        }
        if (mQuoteFeed || (!mLastQuote.empty() &&
                           (mOptions.stale_quote_warning >
                                std::chrono::milliseconds::zero() ||
                            (mGate && mOptions.risk->max_quote_age)))) {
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
        if (mNextTimer) {
            // At most an interval, so a clock that steps back cannot stall
            // the timer (CheckTimer re-arms it).
            const auto wait = std::clamp<types::Timestamp::duration>(
                *mNextTimer - mClock(), types::Timestamp::duration::zero(),
                mTimerInterval);
            const SteadyTime at = steady + wait;
            deadline = deadline ? std::min(*deadline, at) : at;
        }
        auto event = Pop(deadline);
        CheckSession(mClock());
        CheckQuoteFeeds(mClock());
        CheckTimer(mClock());
        if (event) {
            running = Handle(*event);
        }
        // After the event: a bar that was waiting in the queue counts.
        CheckStreams(mClock());
        if (mRecorder) {
            mRecorder->Tick(mClock());
        }
        if (running && mOnLoopTurn) {
            mOnLoopTurn();
        }
    }

    End();
    return {};
}

bool Runner::Drain() {
    CheckSession(mClock());
    CheckTimer(mClock());
    do {
        while (auto event = TryPop()) {
            if (!Handle(*event)) {
                return false;
            }
        }
    } while (Poll() > 0);
    return true;
}

void Runner::SubscribeExecutions() {
    mPushed = false;
    auto sub = mVenue->StreamExecutions(
        [this](const trading::ExecutionUpdate& update) {
            Push(ExecutionEvent{update});
        });
    if (!sub) {
        if (sub.error().category != ErrorCategory::kNotImplemented) {
            mLog.Warn("no pushed executions, polling: {}",
                      sub.error().ToString());
        }
        return;
    }
    mPushed = true;
    mSubscriptions.push_back(std::move(*sub));
}

void Runner::HandleExecution(const trading::ExecutionUpdate& update) {
    if (update.fill) {
        DeliverFill(*update.fill);
        if (mRecorder) {
            mRecorder->Flush();
        }
    }
    if (update.order && mTracker->Note(*update.order)) {
        Guarded("OnOrderUpdate",
                [&] { mStrategy->OnOrderUpdate(*this, *update.order); });
    }
}

bool Runner::Handle(const Event& event) {
    if (const auto* bar = std::get_if<BarEvent>(&event)) {
        HandleBar(*bar);
    } else if (const auto* execution = std::get_if<ExecutionEvent>(&event)) {
        HandleExecution(execution->update);
    } else if (const auto* polled = std::get_if<PolledEvent>(&event)) {
        DeliverPolled(*polled);
    } else if (const auto* quote = std::get_if<QuoteEvent>(&event)) {
        NoteQuote(quote->quote.symbol, mClock());
        if (mGate || mRecorder) {
            if (auto price = QuotePrice(quote->quote)) {
                // The runner's own quotes reach the gate only in the hours
                // the strategy's bars cover: a pre-market or after-hours
                // print would otherwise pause or halt on a price the
                // strategy never trades at.
                if (mGate && (mStrategyQuotes || mHours->IsOpen(mClock()))) {
                    mGate->NoteReferencePrice(quote->quote.symbol, *price);
                }
                if (mRecorder) {
                    mRecorder->NotePrice(quote->quote.symbol, *price);
                }
            }
        }
        if (mStrategyQuotes) {
            Guarded("OnQuote",
                    [&] { mStrategy->OnQuote(*this, quote->quote); });
        }
    } else {
        return false;
    }
    return true;
}

types::Result<void> Runner::Warmup(const Requirements& requirements) {
    const types::Timestamp now = mClock();
    for (types::Timeframe timeframe : requirements.bar_timeframes) {
        for (const types::Symbol& symbol : requirements.symbols) {
            auto& window = mBars[{symbol, timeframe}];
            if (requirements.warmup_bars == 0) {
                continue;
            }
            // The newest bars, however much closed time lies between them.
            auto bars = data::RecentBars(*mData, symbol, timeframe,
                                         requirements.warmup_bars, now);
            if (!bars) {
                return std::unexpected(bars.error());
            }
            window.assign(bars->begin(), bars->end());
            if (window.size() < requirements.warmup_bars) {
                // Not an error (a young market, a gap in stored bars), but the
                // strategy starts on a shorter history than it asked for.
                mLog.Warn("warmup for {} {} has {} of the {} bars asked for",
                          symbol, types::ToString(timeframe), window.size(),
                          requirements.warmup_bars);
            }
            if (!window.empty()) {
                if (mGate) {
                    mGate->NoteReferencePrice(symbol, window.back().close);
                }
                if (mRecorder && BarCloseTime(window.back(), timeframe) >=
                                     now - kFreshBarAge) {
                    mRecorder->NotePrice(symbol, window.back().close);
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
    if (!mGate && !mRecorder) {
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
    basis.positions = std::move(*positions);
    // The reconciled cost basis is for the recorder only, so nothing below
    // can stop the run: a failure records P&L from no starting holdings.
    if (!mRecorder || !basis.positions.empty() || mPaper ||
        !mOptions.starting_fills) {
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
        mLog.Warn("recording P&L without stored account fills: {}",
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
        mLog.Warn("recording P&L without the starting balances: {}",
                  balances.error().ToString());
        return basis;
    }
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
                    basis.marks.emplace_back(sym, *it->second);
                }
            }
            return it->second ? std::optional<Decimal>(it->second->price)
                              : std::nullopt;
        });
    basis.positions.clear();
    for (auto& pos : reconciled) {
        if (run_symbols.contains(pos.symbol)) {
            basis.positions.push_back(std::move(pos));
        }
    }
    return basis;
}

std::optional<Runner::StartupMark> Runner::StartupReferencePrice(
    const types::Symbol& symbol, types::Timestamp now, bool quote_stream) {
    const auto pending_quote_price = [&]() -> std::optional<Decimal> {
        std::lock_guard lock(mMutex);
        const auto it = mPendingQuotes.find(symbol);
        if (it == mPendingQuotes.end()) {
            return std::nullopt;
        }
        const auto price = QuotePrice(it->second);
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
            const auto p = QuotePrice(it->second);
            return p && p->Sign() > 0;
        });
        if (const auto it = mPendingQuotes.find(symbol);
            it != mPendingQuotes.end()) {
            if (const auto price = QuotePrice(it->second);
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
                    DeliverBar(event.symbol, event.timeframe, bar);
                }
            } else {
                mLog.Warn("could not backfill {} {} bars: {}", event.symbol,
                          types::ToString(event.timeframe),
                          gap.error().ToString());
            }
        }
    }
    DeliverBar(event.symbol, event.timeframe, event.bar);
}

void Runner::DeliverBar(const types::Symbol& symbol, types::Timeframe timeframe,
                        const types::Bar& bar) {
    auto& window = mBars[{symbol, timeframe}];
    if (!window.empty() && bar.open_time <= window.back().open_time) {
        return;
    }
    window.push_back(bar);
    if (window.size() > mWindowSize) {
        window.erase(window.begin());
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
    if (mGate) {
        mGate->NoteReferencePrice(symbol, bar.close);
    }
    if (mRecorder) {
        mRecorder->NotePrice(symbol, bar.close);
    }
    Guarded("OnBar", [&] { mStrategy->OnBar(*this, symbol, timeframe, bar); });
}

std::size_t Runner::Poll() {
    const std::size_t fills = PollFills();
    return fills + DeliverPolled(PolledEvent{{}, FetchOrders()});
}

std::size_t Runner::PollFills() {
    return DeliverPolled(PolledEvent{FetchFills(), {}});
}

void Runner::StartPoller(std::chrono::milliseconds interval) {
    {
        std::lock_guard lock(mPollerMutex);
        mPollerStop = false;
    }
    mPoller = std::thread([this, interval] {
        std::unique_lock lock(mPollerMutex);
        while (!mPollerWake.wait_for(lock, interval,
                                     [this] { return mPollerStop; })) {
            lock.unlock();
            // Venues return errors rather than throw, but an exception here
            // would end the process: log it and poll again next time.
            try {
                PolledEvent polled{FetchFills(), FetchOrders()};
                if (!polled.fills.empty() || !polled.orders.empty()) {
                    Push(std::move(polled));
                }
            } catch (const std::exception& e) {
                mLog.Error("poll threw: {}", e.what());
            } catch (...) {
                mLog.Error("poll threw a non-standard exception");
            }
            lock.lock();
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
    if (tracked.empty()) {
        return {};
    }
    auto open = mVenue->GetOpenOrders();
    if (!open) {
        mLog.Warn("could not read open orders: {}", open.error().ToString());
        return {};
    }
    std::map<std::string, const types::OrderStatus*> open_by_id;
    for (const types::OrderStatus& status : *open) {
        open_by_id[status.order_id] = &status;
    }

    std::vector<types::OrderStatus> changed;
    for (const auto& entry : tracked) {
        const std::string& order_id = entry.first;
        types::OrderStatus status;
        if (auto it = open_by_id.find(order_id); it != open_by_id.end()) {
            status = *it->second;
        } else {
            // Not open any more: ask what became of it.
            auto closed = mVenue->GetOrder(order_id);
            if (!closed) {
                mLog.Warn("could not look up order {}: {}", order_id,
                          closed.error().ToString());
                if (closed.error().category == ErrorCategory::kNotFound) {
                    mTracker->Forget(order_id);  // it will never be found
                }
                continue;
            }
            status = std::move(*closed);
        }
        // Checked again on delivery, where the tracker is updated.
        if (mTracker->Changed(status)) {
            changed.push_back(std::move(status));
        }
    }
    return changed;
}

std::vector<types::Fill> Runner::FetchFills() {
    // A pushed fill moves the cursor on, so a fill the push missed can be
    // older than it: with pushes, look back as far as the duplicate check
    // reaches.
    const types::Timestamp cursor{
        std::chrono::milliseconds(mPublishedCursor.load())};
    const types::Timestamp since =
        mPushed ? std::max(mRunStart, cursor - kSeenFillHorizon) : cursor;
    auto fills = mVenue->GetFills(since);
    if (!fills) {
        mLog.Warn("could not read fills: {}", fills.error().ToString());
        return {};
    }
    const auto by_time = [](const types::Fill& a, const types::Fill& b) {
        return a.time < b.time;
    };
    // Venues return fills oldest first, so this is usually a no-op (and a
    // sort allocates a buffer on every poll).
    if (!std::ranges::is_sorted(*fills, by_time)) {
        std::stable_sort(fills->begin(), fills->end(), by_time);
    }
    return std::move(*fills);
}

std::size_t Runner::DeliverPolled(const PolledEvent& polled) {
    std::size_t delivered = 0;
    for (const types::Fill& fill : polled.fills) {
        // GetFills includes fills at exactly the cursor, so the last poll's
        // newest fills come back every time; pushed ones come back too.
        if (DeliverFill(fill)) {
            ++delivered;
        }
    }
    if (mRecorder) {
        mRecorder->Flush();
    }
    for (const types::OrderStatus& status : polled.orders) {
        if (mTracker->Note(status)) {
            ++delivered;
            Guarded("OnOrderUpdate",
                    [&] { mStrategy->OnOrderUpdate(*this, status); });
        }
    }
    return delivered;
}

bool Runner::DeliverFill(const types::Fill& fill) {
    const types::Timestamp horizon = mFillCursor - kSeenFillHorizon;
    if (fill.time < horizon) {
        mLog.Warn(
            "dropping fill {} from {}, older than the duplicate check reaches",
            fill.fill_id, types::FormatIso8601(fill.time));
        return false;
    }
    if (!mSeenFills.emplace(fill.fill_id, fill.time).second) {
        return false;
    }
    if (fill.time > mFillCursor) {
        mFillCursor = fill.time;
        mPublishedCursor = mFillCursor.time_since_epoch().count();
        const types::Timestamp keep = mFillCursor - kSeenFillHorizon;
        std::erase_if(mSeenFills,
                      [keep](const auto& seen) { return seen.second < keep; });
    }
    if (mRecorder) {
        mRecorder->NoteFill(fill);
    }
    Guarded("OnFill", [&] { mStrategy->OnFill(*this, fill); });
    return true;
}

}  // namespace kestrel::strategy
