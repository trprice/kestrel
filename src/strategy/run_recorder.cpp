#include "kestrel/strategy/run_recorder.hpp"

#include <exception>
#include <set>
#include <system_error>
#include <thread>
#include <utility>

#include "kestrel/net/timed_http_client.hpp"

namespace kestrel::strategy {

using types::Decimal;

namespace {

// A sync function that throws (a database or allocation failure the store
// did not catch) is a failed sync like any other, not the end of the run.
template <typename F>
types::Result<types::FillSync> Caught(F&& sync) {
    try {
        return std::forward<F>(sync)();
    } catch (const std::exception& e) {
        return types::MakeError(types::ErrorCategory::kInternal,
                                std::string("account sync threw: ") + e.what());
    }
}

}  // namespace

RunRecorder::RunRecorder(std::shared_ptr<trading::TradeLog> log,
                         std::chrono::milliseconds interval,
                         LogContext log_context, bool shorts)
    : mLog(std::move(log)),
      mInterval(interval),
      mLogContext(std::move(log_context)),
      mPnl(shorts) {}

RunRecorder::~RunRecorder() {
    if (mAccountSyncThread.joinable()) {
        mAccountSyncStop.request_stop();
        mAccountSyncThread.join();
    }
}

void RunRecorder::RecordLatency(std::chrono::milliseconds interval,
                                LatencySource source) {
    mLatencyInterval = interval;
    mLatencySource = source ? std::move(source)
                            : [] { return net::HttpLatency().TakeWindow(); };
}

void RunRecorder::RecordOrderLatency(std::chrono::milliseconds interval,
                                     OrderLatencySource source) {
    mOrderLatencyInterval = interval;
    mOrderLatencySource = std::move(source);
}

void RunRecorder::SyncAccountFills(std::chrono::milliseconds interval,
                                   AccountSync sync,
                                   std::chrono::milliseconds final_wait) {
    if (mAccountSyncThread.joinable()) {
        mAccountSyncStop.request_stop();
        mAccountSyncThread.join();
    }
    mAccountSyncRunning.reset();
    mAccountSyncInterval = interval;
    mAccountSync = std::move(sync);
    mFinalAccountSyncWait = final_wait;
}

std::optional<types::Timestamp> RunRecorder::AccountSyncDue(
    types::Timestamp now) const {
    if (!SyncsAccount()) {
        return std::nullopt;
    }
    if (mAccountSyncRunning) {
        return now + kAccountSyncCollect;
    }
    return mLastAccountSync + mAccountSyncInterval;
}

void RunRecorder::Start(const std::vector<types::Position>& positions,
                        types::Timestamp now, bool keep_realized) {
    if (keep_realized) {
        mPnl.Restore(positions);
    } else {
        mPnl.Reset(positions);
    }
    // The first sync is an interval away: a live spot run has just synced
    // at startup (to work out `positions`). A Schwab run has not, but its
    // positions come from the venue, so nothing waits on that sync.
    mLastAccountSync = now;
    mLastOrderFlush = now;
    mLastSnapshot = now;
    mLatencyStart = now;
    mOrderLatencyStart = now;
    if (mLatencySource) {
        // What came before the run started belongs to no window.
        (void)mLatencySource();
    }
    if (mOrderLatencySource) {
        (void)mOrderLatencySource();
    }
}

void RunRecorder::SetDefaultQuoteAsset(std::string quote_asset) {
    mPnl.SetDefaultQuoteAsset(std::move(quote_asset));
}

void RunRecorder::SetPriceLookup(
    trading::PnlTracker::PriceLookup lookup,
    std::shared_ptr<trading::PnlTracker::UnpricedFeeNotices> notices) {
    mPnl.SetPriceLookup(std::move(lookup), std::move(notices));
}

void RunRecorder::NotePrice(const types::Symbol& symbol, const Decimal& price) {
    mMarks[symbol] = price;
    mPnl.NotePrice(symbol, price);
}

void RunRecorder::NoteFill(const types::Fill& fill) {
    mPnl.Apply(fill);
    if (mQueue.size() >= kMaxQueued) {
        mLogContext.Error("dropping the oldest unwritten fill");
        mQueue.pop_front();
    }
    mQueue.push_back(fill);
}

void RunRecorder::NoteOrder(const types::RecordedOrder& order) {
    if (order.venue.empty() || order.symbol.empty() || order.order_id.empty()) {
        return;
    }
    bool dropped = false;
    {
        std::lock_guard lock(mOrderMutex);
        if (mOrderQueue.size() >= kMaxQueued) {
            mOrderQueue.pop_front();
            ++mDroppedOrders;
            dropped = true;
        }
        mOrderQueue.push_back(order);
    }
    if (dropped) {
        mLogContext.Error("dropping the oldest unwritten order");
    }
}

bool RunRecorder::HasQueuedOrders() const {
    std::lock_guard lock(mOrderMutex);
    return !mOrderQueue.empty();
}

void RunRecorder::Flush() {
    FlushOrders();
    FlushFills();
}

void RunRecorder::FlushFills() {
    if (mQueue.empty()) {
        return;
    }
    const std::vector<types::Fill> batch(mQueue.begin(), mQueue.end());
    auto written = mLog->WriteFills(batch);
    if (!written) {
        if (!mFillsFailing) {
            mLogContext.Error("cannot write fills, will retry: {}",
                              written.error().ToString());
        }
        mFillsFailing = true;
        return;
    }
    if (mFillsFailing) {
        mLogContext.Info("fills are being written again");
    }
    mFillsFailing = false;
    mQueue.clear();
}

void RunRecorder::FlushOrders() {
    std::vector<types::RecordedOrder> batch;
    std::uint64_t dropped_before = 0;
    {
        std::lock_guard lock(mOrderMutex);
        if (mOrderQueue.empty()) {
            return;
        }
        batch.assign(mOrderQueue.begin(), mOrderQueue.end());
        dropped_before = mDroppedOrders;
    }
    auto written = mLog->WriteOrders(batch);
    if (!written) {
        if (!mOrdersFailing) {
            mLogContext.Error("cannot write orders, will retry: {}",
                              written.error().ToString());
        }
        mOrdersFailing = true;
        return;
    }
    if (mOrdersFailing) {
        mLogContext.Info("orders are being written again");
    }
    mOrdersFailing = false;
    {
        std::lock_guard lock(mOrderMutex);
        const std::uint64_t dropped_during = mDroppedOrders - dropped_before;
        const std::size_t count = batch.size();
        const std::size_t erase_count =
            dropped_during >= count
                ? 0
                : std::min(mOrderQueue.size(),
                           count - static_cast<std::size_t>(dropped_during));
        mOrderQueue.erase(
            mOrderQueue.begin(),
            mOrderQueue.begin() + static_cast<std::ptrdiff_t>(erase_count));
    }
}

void RunRecorder::Tick(types::Timestamp now) {
    if (HasQueuedOrders() &&
        (now < mLastOrderFlush ||
         now - mLastOrderFlush >= kOrderFlushInterval)) {
        mLastOrderFlush = now;
        FlushOrders();
    }
    if (mInterval > std::chrono::milliseconds::zero() &&
        now - mLastSnapshot >= mInterval) {
        Snapshot(now);
    }
    if (mLatencySource &&
        mLatencyInterval > std::chrono::milliseconds::zero() &&
        now - mLatencyStart >= mLatencyInterval) {
        WriteLatencyWindow(now);
    }
    if (mOrderLatencySource &&
        mOrderLatencyInterval > std::chrono::milliseconds::zero() &&
        now - mOrderLatencyStart >= mOrderLatencyInterval) {
        WriteOrderLatencyWindow(now);
    }
    if (SyncsAccount()) {
        if (mAccountSyncRunning && AccountSyncEnded()) {
            WaitForAccountSync();
        }
        if (now < mLastAccountSync) {
            mLastAccountSync = now;  // the clock stepped back
        }
        if (!mAccountSyncRunning &&
            now - mLastAccountSync >= mAccountSyncInterval) {
            mLastAccountSync = now;
            StartAccountSync();
        }
    }
}

bool RunRecorder::SyncsAccount() const {
    return mAccountSync &&
           mAccountSyncInterval > std::chrono::milliseconds::zero();
}

void RunRecorder::StartAccountSync() {
    try {
        if (mAccountSyncThread.joinable()) {
            mAccountSyncStop.request_stop();
            mAccountSyncThread.join();
        }
        mAccountSyncStop = std::stop_source{};
        auto task = std::make_shared<AccountSyncTask>();
        mAccountSyncThread = std::thread(
            [task, sync = mAccountSync,
             stop = mAccountSyncStop.get_token()]() mutable {
                auto result = Caught([&] { return sync(stop); });
                {
                    std::lock_guard lock(task->mutex);
                    task->result = std::move(result);
                }
                task->done.notify_all();
            });
        mAccountSyncRunning = std::move(task);
    } catch (const std::system_error& e) {
        mLogContext.Warn("account_fills: cannot start a sync, trying again in "
                         "{}: {}",
                         std::chrono::duration_cast<std::chrono::minutes>(
                             mAccountSyncInterval),
                         e.what());
    }
}

bool RunRecorder::AccountSyncEnded() const {
    std::lock_guard lock(mAccountSyncRunning->mutex);
    return mAccountSyncRunning->result.has_value();
}

bool RunRecorder::AccountSyncEndsBy(
    std::chrono::steady_clock::time_point deadline) {
    std::unique_lock lock(mAccountSyncRunning->mutex);
    return mAccountSyncRunning->done.wait_until(lock, deadline, [this] {
        return mAccountSyncRunning->result.has_value();
    });
}

types::Result<types::FillSync> RunRecorder::TakeAccountSync() {
    const auto task = std::exchange(mAccountSyncRunning, nullptr);
    types::Result<types::FillSync> result = types::FillSync{};
    {
        std::unique_lock lock(task->mutex);
        task->done.wait(lock, [&] { return task->result.has_value(); });
        result = std::move(*task->result);
    }
    if (mAccountSyncThread.joinable()) {
        mAccountSyncThread.join();
    }
    return result;
}

void RunRecorder::WaitForAccountSync() {
    if (!mAccountSyncRunning) {
        return;
    }
    LogAccountSync(TakeAccountSync(), /*last=*/false);
}

void RunRecorder::LogAccountSync(const types::Result<types::FillSync>& sync,
                                 bool last) {
    if (sync) {
        // Only new fills are news; an hourly "nothing new" is noise.
        if (sync->stored > 0) {
            mLogContext.Info("account_fills: synced {} fills from {} ({} new)",
                             sync->fetched, types::FormatIso8601(sync->since),
                             sync->stored);
        } else {
            mLogContext.Debug(
                "account_fills: synced {} fills from {}, none new",
                sync->fetched, types::FormatIso8601(sync->since));
        }
        return;
    }
    if (last) {
        mLogContext.Warn(
            "account_fills: the sync at the end of the run failed ({}); run "
            "`account --store` before checking the run against it",
            sync.error().ToString());
        return;
    }
    mLogContext.Warn(
        "account_fills: sync failed, trying again in {}: {}",
        std::chrono::duration_cast<std::chrono::minutes>(mAccountSyncInterval),
        sync.error().ToString());
}

void RunRecorder::WriteLatencyWindow(types::Timestamp now) {
    const auto start = mLatencyStart;
    mLatencyStart = now;
    const auto rows = mLatencySource();
    if (rows.empty()) {
        return;
    }
    auto written = mLog->WriteLatency(start, now, rows);
    if (!written) {
        if (!mLatencyFailing) {
            mLogContext.Error("cannot write latency figures: {}",
                              written.error().ToString());
        }
        mLatencyFailing = true;
        return;
    }
    mLatencyFailing = false;
}

void RunRecorder::WriteOrderLatencyWindow(types::Timestamp now) {
    const auto start = mOrderLatencyStart;
    mOrderLatencyStart = now;
    const auto rows = mOrderLatencySource();
    if (rows.empty()) {
        return;
    }
    auto written = mLog->WriteOrderLatency(start, now, rows);
    if (!written) {
        if (!mOrderLatencyFailing) {
            mLogContext.Error("cannot write order latency figures: {}",
                              written.error().ToString());
        }
        mOrderLatencyFailing = true;
        return;
    }
    mOrderLatencyFailing = false;
}

void RunRecorder::Snapshot(types::Timestamp now) {
    mLastSnapshot = now;
    std::vector<trading::PnlRow> rows;
    std::set<types::Symbol> seen;
    for (const types::Position& p : mPnl.Positions()) {
        trading::PnlRow& row = rows.emplace_back();
        row.symbol = p.symbol;
        row.quantity = p.quantity;
        row.average_price = p.average_price;
        row.realized = p.realized_pnl;
        if (auto mark = mMarks.find(p.symbol); mark != mMarks.end()) {
            row.mark_price = mark->second;
            row.unrealized = (mark->second - p.average_price) * p.quantity;
        }
        seen.insert(p.symbol);
    }
    // A symbol with a price but no fills yet still gets a row: it shows the
    // run is alive and priced.
    for (const auto& [symbol, price] : mMarks) {
        if (!seen.contains(symbol)) {
            trading::PnlRow row;
            row.symbol = symbol;
            row.mark_price = price;
            row.unrealized = Decimal();
            rows.push_back(std::move(row));
        }
    }
    if (rows.empty()) {
        return;
    }
    auto written = mLog->WritePnl(now, rows);
    if (!written) {
        if (!mPnlFailing) {
            mLogContext.Error("cannot write a P&L snapshot: {}",
                              written.error().ToString());
        }
        mPnlFailing = true;
        return;
    }
    mPnlFailing = false;
}

void RunRecorder::Finish(types::Timestamp now) {
    Flush();
    Snapshot(now);
    if (mLatencySource &&
        mLatencyInterval > std::chrono::milliseconds::zero()) {
        WriteLatencyWindow(now);
    }
    if (mOrderLatencySource &&
        mOrderLatencyInterval > std::chrono::milliseconds::zero()) {
        WriteOrderLatencyWindow(now);
    }
    if (auto done = mLog->Finish(now); !done) {
        mLogContext.Error("cannot mark the run finished: {}",
                          done.error().ToString());
    }
    if (SyncsAccount()) {
        // After the run's last fill poll, so account_fills covers every fill
        // the run could have seen. The run is marked finished first: a
        // process killed during a slow sync still leaves a finished run.
        FinishAccountSync();
    }
}

void RunRecorder::FinishAccountSync() {
    // Bounded, so a slow venue or database cannot hold up the end of the run
    // (Run returning, the heartbeat stopping). On timeout the sync is asked
    // to stop, which it does between pages and batches without writing a
    // sync mark; ~RunRecorder joins mAccountSyncThread before the live run
    // lock or static state is torn down, so the process can still wait for
    // the HTTP request or database statement under way to end or time out.
    const auto deadline =
        std::chrono::steady_clock::now() + mFinalAccountSyncWait;
    const auto give_up = [this](std::string_view which) {
        mAccountSyncStop.request_stop();
        mLogContext.Warn(
            "account_fills: gave up waiting for the {} sync after {}; run "
            "`account --store` before checking the run against it",
            which,
            std::chrono::duration_cast<std::chrono::seconds>(
                mFinalAccountSyncWait));
    };
    if (mAccountSyncRunning) {
        if (!AccountSyncEndsBy(deadline)) {
            give_up("running");
            return;
        }
        WaitForAccountSync();
    }
    StartAccountSync();
    if (!mAccountSyncRunning) {
        return;  // could not start one (logged)
    }
    if (!AccountSyncEndsBy(deadline)) {
        give_up("last");
        return;
    }
    LogAccountSync(TakeAccountSync(), /*last=*/true);
}

}  // namespace kestrel::strategy
