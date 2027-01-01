#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <stop_token>
#include <thread>
#include <vector>

#include "kestrel/strategy/log_context.hpp"
#include "kestrel/trading/pnl_tracker.hpp"
#include "kestrel/trading/trade_log.hpp"

namespace kestrel::strategy {

// Keeps a run's fills and P&L in a TradeLog: every fill the runner sees, and
// a snapshot of each symbol's position and profit every `interval` and when
// the run ends. P&L comes from PnlTracker (average cost, fees realized when
// paid, the same figures the risk gate and the paper venue use), starting from
// the positions the venue reported at Start; the mark for the unrealized part
// is the last price the runner saw (a quote's mid, or a bar's close).
//
// With a latency source it also stores the venue's response times: every
// `latency_interval` (and at the end) the source is asked for the window's
// per-endpoint figures, which go to TradeLog::WriteLatency. The source starts
// a new window each time it is called; the default is the HTTP statistics
// (net::HttpLatency().TakeWindow()). A window that cannot be written is lost
// (logged once), since the next call reports only the next window.
//
// With an account sync (SyncAccountFills) it also keeps the account's fills
// (account_fills) up to date while the run goes on, so the run's fills can be
// checked against the venue's afterwards (`account --check-run`).
//
// Writing must never hurt trading: a failed write is logged once and retried
// at the next Flush (fills are kept, up to kMaxQueued, after which the oldest
// are dropped); a failed snapshot is skipped, since the next one supersedes it.
// Writes happen on the caller's thread, so a slow database delays the
// strategy; the runner calls Flush from its fill poll, not per event. The
// account sync is the exception: it reads the venue, so it runs on a thread
// of its own.
//
// Not thread-safe: used from the runner's strategy thread only (NoteOrder
// aside). The account sync's thread runs only the sync function; its result
// is logged on the strategy thread.
class RunRecorder {
   public:
    static constexpr std::size_t kMaxQueued = 100'000;

    using LatencySource = std::function<std::vector<types::EndpointLatency>()>;
    using OrderLatencySource =
        std::function<std::vector<types::OrderLatency>()>;
    using AccountSync = types::AccountSync;

    // With `shorts`, a sale of more than is held opens a short, as in the
    // venue's own figures; without, the excess has no cost basis (spot).
    RunRecorder(std::shared_ptr<trading::TradeLog> log,
                std::chrono::milliseconds interval,
                LogContext log_context = LogContext("run_recorder"),
                bool shorts = false);
    ~RunRecorder();
    RunRecorder(const RunRecorder&) = delete;
    RunRecorder& operator=(const RunRecorder&) = delete;

    void SetLog(LogContext log_context) {
        mLogContext = std::move(log_context);
    }

    // Turns on latency windows of `interval` (zero keeps them off). A null
    // `source` means the process-wide HTTP statistics.
    void RecordLatency(std::chrono::milliseconds interval,
                       LatencySource source = nullptr);
    // Turns on order-side latency windows (`order_latency`) of `interval`
    // (zero keeps them off).
    void RecordOrderLatency(std::chrono::milliseconds interval,
                            OrderLatencySource source);
    // How long Finish waits for the account sync running and the last one,
    // together, before giving up on them.
    static constexpr std::chrono::seconds kFinalAccountSyncWait{60};
    // How soon AccountSyncDue asks to be ticked while a sync is running, to
    // log it once it ends.
    static constexpr std::chrono::seconds kAccountSyncCollect{5};

    // Turns on syncing the account's fills: `sync` runs every `interval`
    // after Start (zero, or an empty `sync`, keeps it off) on a thread of
    // its own, so Tick never waits for the venue, and once more in Finish,
    // after the run's last fill poll, so account_fills covers the whole run
    // (Finish waits at most `final_wait` for it). One runs at a time: one due
    // while the last is still running starts at the first Tick after that
    // one ends. A failed sync is logged as a warning and tried again an
    // interval later; the run goes on either way.
    void SyncAccountFills(
        std::chrono::milliseconds interval, AccountSync sync,
        std::chrono::milliseconds final_wait = kFinalAccountSyncWait);
    // When Tick next has account sync work: the next sync's start, or soon
    // while one runs (to log it). nullopt with no account sync. The runner
    // wakes for it, so a quiet market does not delay a sync.
    std::optional<types::Timestamp> AccountSyncDue(types::Timestamp now) const;
    // Waits for the account sync running, if any, and logs how it went.
    // Finish calls it first; tests use it to see a sync through.
    void WaitForAccountSync();

    // Takes `positions` as the cost basis and zeroes the realized P&L, or
    // with `keep_realized` goes on from theirs (a saved paper account's).
    void Start(const std::vector<types::Position>& positions,
               types::Timestamp now, bool keep_realized = false);
    void SetDefaultQuoteAsset(std::string quote_asset);
    void SetPriceLookup(
        trading::PnlTracker::PriceLookup lookup,
        std::shared_ptr<trading::PnlTracker::UnpricedFeeNotices> notices =
            nullptr);
    void NotePrice(const types::Symbol& symbol, const types::Decimal& price);
    // Applies the fill to the P&L and queues it for writing.
    void NoteFill(const types::Fill& fill);
    static constexpr std::chrono::seconds kOrderFlushInterval{1};

    // Queues a Kestrel-placed order for writing to `run_orders`. Thread-safe
    // and non-blocking, so neither strategy placements nor risk-gate closes
    // wait on the database.
    void NoteOrder(const types::RecordedOrder& order);
    bool HasQueuedOrders() const;
    // Writes the queued fills and orders.
    void Flush();
    // Writes a snapshot if `interval` has passed since the last (an interval
    // of zero never does, apart from Finish's).
    void Tick(types::Timestamp now);
    // Flush, a final snapshot, marks the run finished, then the last account
    // sync, waiting at most the final wait for it and any still running.
    void Finish(types::Timestamp now);

   private:
    void FlushFills();
    void FlushOrders();
    void Snapshot(types::Timestamp now);
    void WriteLatencyWindow(types::Timestamp now);
    void WriteOrderLatencyWindow(types::Timestamp now);
    bool SyncsAccount() const;
    void StartAccountSync();
    void LogAccountSync(const types::Result<types::FillSync>& sync, bool last);
    void FinishAccountSync();

    std::shared_ptr<trading::TradeLog> mLog;
    std::chrono::milliseconds mInterval;
    LogContext mLogContext;
    trading::PnlTracker mPnl;
    std::map<types::Symbol, types::Decimal> mMarks;
    std::deque<types::Fill> mQueue;
    mutable std::mutex mOrderMutex;
    std::deque<types::RecordedOrder> mOrderQueue;
    std::uint64_t mDroppedOrders = 0;
    types::Timestamp mLastOrderFlush;
    types::Timestamp mLastSnapshot;
    bool mFillsFailing = false;
    bool mOrdersFailing = false;
    bool mPnlFailing = false;
    std::chrono::milliseconds mLatencyInterval{0};
    LatencySource mLatencySource;
    types::Timestamp mLatencyStart;
    bool mLatencyFailing = false;
    std::chrono::milliseconds mOrderLatencyInterval{0};
    OrderLatencySource mOrderLatencySource;
    types::Timestamp mOrderLatencyStart;
    bool mOrderLatencyFailing = false;
    std::chrono::milliseconds mAccountSyncInterval{0};
    AccountSync mAccountSync;
    std::chrono::milliseconds mFinalAccountSyncWait{kFinalAccountSyncWait};
    types::Timestamp mLastAccountSync;
    // A sync running on mAccountSyncThread, and its result once it ends.
    // On a Finish timeout, mAccountSyncStop requests cooperative cancellation
    // (cutting off remaining pages and batches without writing a sync mark),
    // and ~RunRecorder joins mAccountSyncThread so no background thread
    // outlives the run's lock or static state.
    struct AccountSyncTask {
        std::mutex mutex;
        std::condition_variable done;
        std::optional<types::Result<types::FillSync>> result;
    };
    std::stop_source mAccountSyncStop;
    // Null when no sync is running or waiting to be logged.
    std::shared_ptr<AccountSyncTask> mAccountSyncRunning;
    std::thread mAccountSyncThread;
    bool AccountSyncEnded() const;
    // Whether the sync running ended by `deadline`.
    bool AccountSyncEndsBy(std::chrono::steady_clock::time_point deadline);
    // Waits for the sync running and takes its result.
    types::Result<types::FillSync> TakeAccountSync();
};

}  // namespace kestrel::strategy
