#include "kestrel/strategy/run_recorder.hpp"

#include "kestrel/trading/order_latency.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::FakeTradeLog;
using strategy::RunRecorder;
using types::Side;

constexpr const char* kSymbol = "ZEC/USDT";

types::Timestamp At(int seconds) { return types::FromEpochSeconds(seconds); }

types::Fill FillOf(const char* id, Side side, const char* quantity,
                   const char* price, const char* fee = "0") {
    types::Fill f;
    f.fill_id = id;
    f.order_id = "order-" + std::string(id);
    f.symbol = kSymbol;
    f.side = side;
    f.quantity = D(quantity);
    f.price = D(price);
    f.fee = D(fee);
    f.fee_asset = "USDT";
    f.time = At(1);
    return f;
}

struct Fixture {
    explicit Fixture(int interval_seconds = 60)
        : log(std::make_shared<FakeTradeLog>()),
          recorder(log, std::chrono::seconds(interval_seconds)) {
        recorder.Start({}, At(0));
    }
    std::shared_ptr<FakeTradeLog> log;
    RunRecorder recorder;
};

TEST(RunRecorderTest, WritesFillsOnFlush) {
    Fixture f;
    f.recorder.NoteFill(FillOf("a", Side::kBuy, "1", "100"));
    EXPECT_TRUE(f.log->fills.empty());  // queued until the flush
    f.recorder.Flush();
    ASSERT_EQ(f.log->fills.size(), 1u);
    EXPECT_EQ(f.log->fills[0].fill_id, "a");
    f.recorder.Flush();
    EXPECT_EQ(f.log->fill_writes, 1);  // nothing queued, nothing written
}

TEST(RunRecorderTest, KeepsFillsThatCouldNotBeWrittenAndRetries) {
    Fixture f;
    f.log->fail_fills = true;
    f.recorder.NoteFill(FillOf("a", Side::kBuy, "1", "100"));
    f.recorder.Flush();
    f.recorder.NoteFill(FillOf("b", Side::kSell, "1", "101"));
    f.recorder.Flush();
    EXPECT_TRUE(f.log->fills.empty());

    f.log->fail_fills = false;
    f.recorder.Flush();
    ASSERT_EQ(f.log->fills.size(), 2u);
    EXPECT_EQ(f.log->fills[0].fill_id, "a");
    EXPECT_EQ(f.log->fills[1].fill_id, "b");
}

TEST(RunRecorderTest, SnapshotsRealizedAndUnrealizedPnl) {
    Fixture f;
    f.recorder.NoteFill(FillOf("a", Side::kBuy, "2", "100", "0.5"));
    f.recorder.NoteFill(FillOf("b", Side::kSell, "1", "103"));
    f.recorder.NotePrice(kSymbol, D("104"));
    f.recorder.Tick(At(60));
    ASSERT_EQ(f.log->snapshots.size(), 1u);
    EXPECT_EQ(f.log->snapshots[0].first, At(60));
    const auto& row = f.log->snapshots[0].second.at(0);
    EXPECT_EQ(row.symbol, kSymbol);
    EXPECT_EQ(row.quantity, D("1"));
    EXPECT_EQ(row.average_price, D("100"));
    EXPECT_EQ(row.realized, D("2.5"));  // 3 on the sale, 0.5 fee on the buy
    EXPECT_EQ(row.mark_price, D("104"));
    EXPECT_EQ(row.unrealized, D("4"));
}

TEST(RunRecorderTest, SnapshotsOnlyWhenTheIntervalHasPassed) {
    Fixture f;
    f.recorder.NotePrice(kSymbol, D("100"));
    f.recorder.Tick(At(59));
    EXPECT_TRUE(f.log->snapshots.empty());
    f.recorder.Tick(At(60));
    EXPECT_EQ(f.log->snapshots.size(), 1u);
    f.recorder.Tick(At(100));
    EXPECT_EQ(f.log->snapshots.size(), 1u);
    f.recorder.Tick(At(120));
    EXPECT_EQ(f.log->snapshots.size(), 2u);
}

TEST(RunRecorderTest, AZeroIntervalNeverSnapshotsOnATick) {
    Fixture f(0);
    f.recorder.NotePrice(kSymbol, D("100"));
    f.recorder.Tick(At(100000));
    EXPECT_TRUE(f.log->snapshots.empty());
}

TEST(RunRecorderTest, ASymbolWithAPriceButNoFillsStillGetsARow) {
    Fixture f;
    f.recorder.NotePrice(kSymbol, D("100"));
    f.recorder.Tick(At(60));
    ASSERT_EQ(f.log->snapshots.size(), 1u);
    const auto& row = f.log->snapshots[0].second.at(0);
    EXPECT_EQ(row.quantity, D("0"));
    EXPECT_EQ(row.realized, D("0"));
    EXPECT_EQ(row.unrealized, D("0"));
}

TEST(RunRecorderTest, NoMarkMeansNoUnrealizedFigure) {
    Fixture f;
    f.recorder.NoteFill(FillOf("a", Side::kBuy, "1", "100"));
    f.recorder.Tick(At(60));
    ASSERT_EQ(f.log->snapshots.size(), 1u);
    EXPECT_FALSE(f.log->snapshots[0].second.at(0).mark_price.has_value());
    EXPECT_FALSE(f.log->snapshots[0].second.at(0).unrealized.has_value());
}

TEST(RunRecorderTest, TheStartingPositionsAreTheCostBasis) {
    auto log = std::make_shared<FakeTradeLog>();
    RunRecorder recorder(log, std::chrono::seconds(60));
    types::Position held;
    held.symbol = kSymbol;
    held.quantity = D("2");
    held.average_price = D("90");
    recorder.Start({held}, At(0));
    recorder.NoteFill(FillOf("a", Side::kSell, "1", "100"));
    recorder.NotePrice(kSymbol, D("100"));
    recorder.Tick(At(60));
    const auto& row = log->snapshots.at(0).second.at(0);
    EXPECT_EQ(row.realized, D("10"));
    EXPECT_EQ(row.quantity, D("1"));
}

TEST(RunRecorderTest, ASkippedSnapshotDoesNotStopTheNext) {
    Fixture f;
    f.recorder.NotePrice(kSymbol, D("100"));
    f.log->fail_pnl = true;
    f.recorder.Tick(At(60));
    f.log->fail_pnl = false;
    f.recorder.Tick(At(120));
    EXPECT_EQ(f.log->snapshots.size(), 1u);
}

TEST(RunRecorderTest, FinishFlushesSnapshotsAndMarksTheRunDone) {
    Fixture f;
    f.recorder.NoteFill(FillOf("a", Side::kBuy, "1", "100"));
    f.recorder.NotePrice(kSymbol, D("100"));
    f.recorder.Finish(At(5));  // well before the interval
    EXPECT_EQ(f.log->fills.size(), 1u);
    EXPECT_EQ(f.log->snapshots.size(), 1u);
    EXPECT_EQ(f.log->finished, At(5));
}

types::EndpointLatency Latency(const char* endpoint, std::uint64_t count) {
    types::EndpointLatency row;
    row.endpoint = endpoint;
    row.count = count;
    return row;
}

// A recorder whose latency source hands out `windows` in turn, then nothing.
struct LatencyFixture {
    explicit LatencyFixture(std::vector<std::vector<types::EndpointLatency>> w)
        : windows(std::move(w)),
          log(std::make_shared<FakeTradeLog>()),
          recorder(log, std::chrono::seconds(0)) {
        recorder.RecordLatency(std::chrono::seconds(60), [this] {
            ++calls;
            if (next >= windows.size()) {
                return std::vector<types::EndpointLatency>{};
            }
            return windows[next++];
        });
        recorder.Start({}, At(0));
    }
    std::vector<std::vector<types::EndpointLatency>> windows;
    std::size_t next = 0;
    int calls = 0;
    std::shared_ptr<FakeTradeLog> log;
    RunRecorder recorder;
};

TEST(RunRecorderLatency, WritesAWindowEveryInterval) {
    LatencyFixture f({{}, {Latency("GET a", 3)}, {Latency("GET a", 5)}});
    EXPECT_EQ(f.calls, 1);  // Start discards what came before the run
    f.recorder.Tick(At(59));
    EXPECT_TRUE(f.log->latency.empty());
    f.recorder.Tick(At(60));
    ASSERT_EQ(f.log->latency.size(), 1u);
    EXPECT_EQ(f.log->latency[0].start, At(0));
    EXPECT_EQ(f.log->latency[0].end, At(60));
    EXPECT_EQ(f.log->latency[0].rows[0].count, 3u);
    f.recorder.Tick(At(90));
    EXPECT_EQ(f.log->latency.size(), 1u);
    f.recorder.Tick(At(125));
    ASSERT_EQ(f.log->latency.size(), 2u);
    EXPECT_EQ(f.log->latency[1].start, At(60));  // windows do not overlap
    EXPECT_EQ(f.log->latency[1].end, At(125));
}

TEST(RunRecorderLatency, AnEmptyWindowWritesNothing) {
    LatencyFixture f({{}});
    f.recorder.Tick(At(60));
    EXPECT_EQ(f.calls, 2);
    EXPECT_TRUE(f.log->latency.empty());
}

TEST(RunRecorderLatency, FinishWritesTheLastPartialWindow) {
    LatencyFixture f({{}, {Latency("GET a", 2)}});
    f.recorder.Finish(At(20));
    ASSERT_EQ(f.log->latency.size(), 1u);
    EXPECT_EQ(f.log->latency[0].end, At(20));
    EXPECT_EQ(f.log->finished, At(20));
}

TEST(RunRecorderLatency, ALostWindowDoesNotStopTheNext) {
    LatencyFixture f({{}, {Latency("GET a", 1)}, {Latency("GET a", 2)}});
    f.log->fail_latency = true;
    f.recorder.Tick(At(60));
    f.log->fail_latency = false;
    f.recorder.Tick(At(120));
    ASSERT_EQ(f.log->latency.size(), 1u);
    EXPECT_EQ(f.log->latency[0].rows[0].count, 2u);
    EXPECT_EQ(f.log->latency[0].start, At(60));
}

TEST(RunRecorderLatency, IsOffUnlessAskedFor) {
    Fixture f;
    f.recorder.Tick(At(600));
    f.recorder.Finish(At(601));
    EXPECT_TRUE(f.log->latency.empty());

    auto log = std::make_shared<FakeTradeLog>();
    RunRecorder zero(log, std::chrono::seconds(0));
    zero.RecordLatency(std::chrono::milliseconds(0), [] {
        return std::vector<types::EndpointLatency>{Latency("GET a", 1)};
    });
    zero.Start({}, At(0));
    zero.Tick(At(600));
    zero.Finish(At(601));
    EXPECT_TRUE(log->latency.empty());
}

TEST(RunRecorderTest, ValuesThirdAssetFeesFromMarksAndPriceLookup) {
    Fixture f;
    f.recorder.SetPriceLookup([](const types::Symbol& sym)
                                  -> std::optional<types::Decimal> {
        if (sym == "BNB/USDT") {
            return D("600");
        }
        return std::nullopt;
    });
    types::Fill buy = FillOf("a", Side::kBuy, "1", "100", "0.005");
    buy.fee_asset = "BNB";
    f.recorder.NoteFill(buy);
    f.recorder.NotePrice(kSymbol, D("105"));
    f.recorder.Tick(At(60));

    // BNB/USDT lookup converts 0.005 BNB -> 3 USDT without adding a BNB/USDT
    // snapshot row.
    ASSERT_EQ(f.log->snapshots.size(), 1u);
    ASSERT_EQ(f.log->snapshots[0].second.size(), 1u);
    const auto& row = f.log->snapshots[0].second[0];
    EXPECT_EQ(row.symbol, kSymbol);
    EXPECT_EQ(row.realized, D("-3"));
    EXPECT_EQ(row.unrealized, D("5"));
}

types::RecordedOrder OrderOf(const char* id, Side side = Side::kBuy,
                             types::OrderType type = types::OrderType::kLimit,
                             int seconds = 1) {
    types::RecordedOrder o;
    o.venue = "binanceus";
    o.order_id = id;
    o.client_order_id = "kst-7-" + std::string(id);
    o.symbol = kSymbol;
    o.side = side;
    o.type = type;
    o.placed_at = At(seconds);
    return o;
}

TEST(RunRecorderTest, WritesOrdersOnFlushTickAndFinish) {
    Fixture f;
    // Malformed orders missing venue, symbol, or order_id are ignored rather
    // than queued to poison FlushOrders.
    types::RecordedOrder missing_symbol = OrderOf("bad");
    missing_symbol.symbol.clear();
    f.recorder.NoteOrder(missing_symbol);
    EXPECT_FALSE(f.recorder.HasQueuedOrders());

    f.recorder.NoteOrder(OrderOf("101", Side::kBuy, types::OrderType::kLimit));
    EXPECT_TRUE(f.log->orders.empty());  // queued until flushed
    // Sub-second tick leaves orders batched rather than hitting the DB per
    // quote.
    f.recorder.Tick(At(0));
    EXPECT_TRUE(f.log->orders.empty());
    // One second later Tick flushes resting orders even with no fills.
    f.recorder.Tick(At(1));
    ASSERT_EQ(f.log->orders.size(), 1u);
    EXPECT_EQ(f.log->orders[0].order_id, "101");
    EXPECT_EQ(f.log->orders[0].client_order_id, "kst-7-101");

    f.recorder.NoteOrder(OrderOf("102", Side::kSell, types::OrderType::kStop));
    f.recorder.Finish(At(2));
    ASSERT_EQ(f.log->orders.size(), 2u);
    EXPECT_EQ(f.log->orders[1].order_id, "102");
    EXPECT_EQ(f.log->order_writes, 2);
}

TEST(RunRecorderTest, RetriesFailedOrderWritesWithoutBlockingFills) {
    Fixture f;
    f.log->fail_orders = true;
    f.recorder.NoteOrder(OrderOf("1"));
    f.recorder.NoteFill(FillOf("f1", Side::kBuy, "1", "100"));
    f.recorder.Flush();
    // Fills still succeeded while orders are retained for retry.
    ASSERT_EQ(f.log->fills.size(), 1u);
    EXPECT_TRUE(f.log->orders.empty());

    f.recorder.NoteOrder(OrderOf("2"));
    f.log->fail_orders = false;
    f.recorder.Flush();
    ASSERT_EQ(f.log->orders.size(), 2u);
    EXPECT_EQ(f.log->orders[0].order_id, "1");
    EXPECT_EQ(f.log->orders[1].order_id, "2");
}

types::OrderLatency OrderMetric(const char* metric, std::uint64_t count,
                                double p50 = 10.0) {
    types::OrderLatency row;
    row.metric = metric;
    row.count = count;
    row.min_ms = p50;
    row.p50_ms = p50;
    row.p95_ms = p50;
    row.p99_ms = p50;
    row.max_ms = p50;
    return row;
}

TEST(OrderLatencyStatsTest,
     PreservesSignedOffsetsCountsErrorsAndBoundsPercentileWindow) {
    trading::OrderLatencyStats stats(/*max_samples=*/4);
    stats.Record(trading::kOrderAckMetric, std::chrono::microseconds(120'500),
                 /*ok=*/true);
    stats.Record(trading::kOrderAckMetric, std::chrono::microseconds(350'000),
                 /*ok=*/false);

    // Signed clock_skew and slightly negative fill_visibility are never clamped
    // to zero; min/max/count cover all 5 samples while percentiles use the 4
    // newest samples (-40, -10, +5, +20).
    stats.RecordOffset(trading::kClockSkewMetric,
                       std::chrono::milliseconds(-500));
    stats.RecordOffset(trading::kClockSkewMetric,
                       std::chrono::milliseconds(-40));
    stats.RecordOffset(trading::kClockSkewMetric,
                       std::chrono::milliseconds(-10));
    stats.RecordOffset(trading::kClockSkewMetric, std::chrono::milliseconds(5));
    stats.RecordOffset(trading::kClockSkewMetric,
                       std::chrono::milliseconds(20));
    stats.RecordOffset(trading::kFillVisibilityMetric,
                       std::chrono::milliseconds(-12));

    const auto window = stats.TakeWindow();
    ASSERT_EQ(window.size(), 3u);
    EXPECT_EQ(window[0].metric, "clock_skew");
    EXPECT_EQ(window[0].count, 5u);
    EXPECT_EQ(window[0].errors, 0u);
    EXPECT_DOUBLE_EQ(window[0].min_ms, -500.0);
    EXPECT_DOUBLE_EQ(window[0].p50_ms, -10.0);
    EXPECT_DOUBLE_EQ(window[0].max_ms, 20.0);

    EXPECT_EQ(window[1].metric, "fill_visibility");
    EXPECT_EQ(window[1].count, 1u);
    EXPECT_DOUBLE_EQ(window[1].min_ms, -12.0);
    EXPECT_DOUBLE_EQ(window[1].p50_ms, -12.0);

    EXPECT_EQ(window[2].metric, "order_ack");
    EXPECT_EQ(window[2].count, 2u);
    EXPECT_EQ(window[2].errors, 1u);
    EXPECT_DOUBLE_EQ(window[2].min_ms, 120.5);
    EXPECT_DOUBLE_EQ(window[2].max_ms, 350.0);

    // TakeWindow() cleared the window but left whole-run Summarize() intact.
    EXPECT_TRUE(stats.TakeWindow().empty());
    EXPECT_EQ(stats.Summarize(false).size(), 3u);
    stats.Reset();
    EXPECT_TRUE(stats.Summarize(false).empty());
}

TEST(RunRecorderOrderLatency,
     WritesWindowsIndependentlyOfHttpLatencyAndFlushesOnFinish) {
    auto log = std::make_shared<FakeTradeLog>();
    RunRecorder recorder(log, std::chrono::seconds(0));
    int order_calls = 0;
    std::vector<std::vector<types::OrderLatency>> windows = {
        {OrderMetric("cancel_ack", 9)},          // discarded at Start()
        {OrderMetric("order_ack", 2, 85.0)},     // At(60): fails independently
        {OrderMetric("clock_skew", 4, -120.5)},  // At(120): succeeds
        {OrderMetric("fill_visibility", 1, 35)}  // Finish(At(140))
    };
    recorder.RecordLatency(std::chrono::seconds(60), [] {
        return std::vector<types::EndpointLatency>{Latency("POST /order", 2)};
    });
    recorder.RecordOrderLatency(std::chrono::seconds(60), [&] {
        const std::size_t idx = static_cast<std::size_t>(order_calls++);
        return idx < windows.size() ? windows[idx]
                                    : std::vector<types::OrderLatency>{};
    });
    recorder.Start({}, At(0));
    EXPECT_EQ(order_calls, 1);

    log->fail_order_latency = true;
    recorder.Tick(At(60));
    // HTTP latency still wrote while order_latency failed once.
    ASSERT_EQ(log->latency.size(), 1u);
    EXPECT_TRUE(log->order_latency.empty());

    log->fail_order_latency = false;
    recorder.Tick(At(120));
    ASSERT_EQ(log->order_latency.size(), 1u);
    EXPECT_EQ(log->order_latency[0].start, At(60));
    EXPECT_EQ(log->order_latency[0].end, At(120));
    EXPECT_EQ(log->order_latency[0].rows[0].metric, "clock_skew");
    EXPECT_DOUBLE_EQ(log->order_latency[0].rows[0].p50_ms, -120.5);

    recorder.Finish(At(140));
    ASSERT_EQ(log->order_latency.size(), 2u);
    EXPECT_EQ(log->order_latency[1].start, At(120));
    EXPECT_EQ(log->order_latency[1].end, At(140));
    EXPECT_EQ(log->order_latency[1].rows[0].metric, "fill_visibility");
}

}  // namespace
