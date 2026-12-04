#include "kestrel/strategy/run_recorder.hpp"

#include <set>
#include <utility>

#include "kestrel/net/timed_http_client.hpp"

namespace kestrel::strategy {

using types::Decimal;

RunRecorder::RunRecorder(std::shared_ptr<trading::TradeLog> log,
                         std::chrono::milliseconds interval,
                         LogContext log_context)
    : mLog(std::move(log)),
      mInterval(interval),
      mLogContext(std::move(log_context)) {}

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

void RunRecorder::Start(const std::vector<types::Position>& positions,
                        types::Timestamp now) {
    mPnl.Reset(positions);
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
}

}  // namespace kestrel::strategy
