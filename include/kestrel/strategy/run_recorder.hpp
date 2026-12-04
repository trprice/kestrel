#pragma once

#include <chrono>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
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
// Writing must never hurt trading: a failed write is logged once and retried
// at the next Flush (fills are kept, up to kMaxQueued, after which the oldest
// are dropped); a failed snapshot is skipped, since the next one supersedes it.
// Writes happen on the caller's thread, so a slow database delays the
// strategy; the runner calls Flush from its fill poll, not per event.
//
// Not thread-safe: used from the runner's strategy thread only.
class RunRecorder {
   public:
    static constexpr std::size_t kMaxQueued = 100'000;

    using LatencySource = std::function<std::vector<types::EndpointLatency>()>;
    using OrderLatencySource =
        std::function<std::vector<types::OrderLatency>()>;

    RunRecorder(std::shared_ptr<trading::TradeLog> log,
                std::chrono::milliseconds interval,
                LogContext log_context = LogContext("run_recorder"));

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

    // Takes `positions` as the cost basis and zeroes the realized P&L.
    void Start(const std::vector<types::Position>& positions,
               types::Timestamp now);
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
    // Flush, a final snapshot, and marks the run finished.
    void Finish(types::Timestamp now);

   private:
    void FlushFills();
    void FlushOrders();
    void Snapshot(types::Timestamp now);
    void WriteLatencyWindow(types::Timestamp now);
    void WriteOrderLatencyWindow(types::Timestamp now);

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
};

}  // namespace kestrel::strategy
