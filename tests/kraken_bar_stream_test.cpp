#include "kestrel/data/kraken_bar_stream.hpp"

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <condition_variable>
#include <future>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <tuple>
#include <vector>

#include "kestrel/data/kraken_data_source.hpp"
#include "kestrel/util/json.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using namespace std::chrono_literals;

nlohmann::json Msg(std::string_view text) { return *util::ParseJson(text); }

types::Timestamp Ts(std::string_view iso) { return *types::ParseIso8601(iso); }

struct ScopedLogCapture {
    std::shared_ptr<spdlog::sinks::ringbuffer_sink_mt> sink =
        std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(128);
    std::shared_ptr<spdlog::logger> previous = spdlog::default_logger();

    ScopedLogCapture() {
        auto logger = std::make_shared<spdlog::logger>("capture", sink);
        logger->set_level(spdlog::level::trace);
        spdlog::set_default_logger(logger);
    }
    ~ScopedLogCapture() { spdlog::set_default_logger(previous); }

    std::vector<std::string> Lines() const { return sink->last_formatted(); }
};

struct KrakenBarWire {
    using Event = data::KrakenQuoteSocket::Event;
    std::mutex mutex;
    std::condition_variable cv;
    std::string url;
    data::KrakenQuoteSocket::Handler handler;
    std::vector<nlohmann::json> sent;
    int started = 0;
    int closes = 0;
    int stopped = 0;

    void Fire(Event event, const std::string& text = "") {
        data::KrakenQuoteSocket::Handler h;
        {
            std::lock_guard lock(mutex);
            h = handler;
        }
        if (h) {
            h(event, text);
        }
    }

    bool WaitForCloses(int target, std::chrono::milliseconds timeout = 3s) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return closes >= target; });
    }

    bool WaitForStopped(int target, std::chrono::milliseconds timeout = 3s) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return stopped >= target; });
    }
};

class FakeBarSocket final : public data::KrakenQuoteSocket {
   public:
    explicit FakeBarSocket(std::shared_ptr<KrakenBarWire> wire)
        : mWire(std::move(wire)) {}

    void Start(const std::string& url, Handler handler) override {
        std::lock_guard lock(mWire->mutex);
        mWire->url = url;
        mWire->handler = std::move(handler);
        ++mWire->started;
    }

    void Send(const std::string& text) override {
        std::lock_guard lock(mWire->mutex);
        mWire->sent.push_back(nlohmann::json::parse(text));
    }

    void Close() override {
        {
            std::lock_guard lock(mWire->mutex);
            ++mWire->closes;
        }
        mWire->cv.notify_all();
    }

    void Stop() override {
        {
            std::lock_guard lock(mWire->mutex);
            ++mWire->stopped;
        }
        mWire->cv.notify_all();
    }

   private:
    std::shared_ptr<KrakenBarWire> mWire;
};

class NullHttp final : public net::HttpClient {
   public:
    types::Result<net::HttpResponse> Send(const net::HttpRequest&) override {
        return types::MakeError(types::ErrorCategory::kInternal, "unused");
    }
};

TEST(KrakenOhlcTracker, IgnoresPreStartUpdatesInPlaceAndEmitsOnRollover) {
    // Started at 15:27:10Z on 5m bars: 15:15..15:20 and 15:20..15:25 closed
    // before startup; 15:25..15:30 is forming.
    const auto started = Ts("2026-12-02T15:27:10.000Z");
    data::KrakenOhlcTracker tracker({"BTC/USD"}, types::Timeframe::kM5, 5,
                                    started, 5s);

    auto init = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "snapshot",
        "data": [
            {"symbol": "BTC/USD", "open": 95000.0, "high": 95100.0,
             "low": 94900.0, "close": 95050.0, "volume": 1.5,
             "interval": 5, "interval_begin": "2026-12-02T15:20:00.000000000Z",
             "timestamp": "2026-12-02T15:25:00.000000Z"},
            {"symbol": "BTC/USD", "open": 95050.0, "high": 95200.5,
             "low": 95010.25, "close": 95180.0, "volume": 2.25,
             "interval": 5, "interval_begin": "2026-12-02T15:25:00.000000000Z",
             "timestamp": "2026-12-02T15:30:00.000000Z"}
        ]
    })"));
    EXPECT_TRUE(init.empty());

    // Intra-bar update using string decimals updates the forming 15:25 bar
    // without emitting.
    auto mid = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD",
            "open": "95050.0",
            "high": "95350.75",
            "low": "95000.10",
            "close": "95310.20",
            "volume": "4.12500000",
            "trades": 19,
            "vwap": "95210.00",
            "interval": 5,
            "interval_begin": "2026-12-02T15:25:00.000000000Z",
            "timestamp": "2026-12-02T15:30:00.000000Z"
        }]
    })"));
    EXPECT_TRUE(mid.empty());

    // First trade of 15:30 rolls 15:25 over and emits the completed 15:25 bar.
    auto closed = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD",
            "open": 95310.2,
            "high": 95320.0,
            "low": 95300.0,
            "close": 95315.0,
            "volume": 0.1,
            "interval": 5,
            "interval_begin": "2026-12-02T15:30:00.000000000Z"
        }]
    })"));
    ASSERT_EQ(closed.size(), 1u);
    EXPECT_EQ(closed[0].first, "BTC/USD");
    EXPECT_EQ(closed[0].second.open_time, Ts("2026-12-02T15:25:00.000Z"));
    EXPECT_EQ(closed[0].second.open, D("95050.0"));
    EXPECT_EQ(closed[0].second.high, D("95350.75"));
    EXPECT_EQ(closed[0].second.low, D("95000.10"));
    EXPECT_EQ(closed[0].second.close, D("95310.20"));
    EXPECT_EQ(closed[0].second.volume, D("4.125"));

    // Late/duplicate frame for 15:25 is suppressed by mLastEmitted.
    auto dup = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD",
            "open": 95050.0, "high": 95999.0, "low": 95000.1,
            "close": 95999.0, "volume": 9.0, "interval": 5,
            "interval_begin": "2026-12-02T15:25:00.000000000Z"
        }]
    })"));
    EXPECT_TRUE(dup.empty());
}

TEST(KrakenOhlcTracker, SortsOutOfOrderCandlesAndNormalizesLegacySymbols) {
    const auto started = Ts("2026-12-02T15:00:10.000Z");
    data::KrakenOhlcTracker tracker({"DOGE/USD", "BTC/USD"},
                                    types::Timeframe::kM1, 1, started, 5s);

    // Out-of-order array: 15:01 arrives ahead of two 15:00 entries, and XDG/USD
    // + XBT/USD use legacy Kraken aliases.
    auto bars = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "snapshot",
        "data": [
            {"symbol": "XDG/USD", "open": 0.42, "high": 0.43, "low": 0.41,
             "close": 0.425, "volume": 100.0, "interval": 1,
             "interval_begin": "2026-12-02T15:01:00.000000000Z"},
            {"symbol": "XDG/USD", "open": 0.40, "high": 0.41, "low": 0.39,
             "close": 0.405, "volume": 500.0, "interval": 1,
             "interval_begin": "2026-12-02T15:00:00.000000000Z"},
            {"symbol": "XDG/USD", "open": 0.40, "high": 0.42, "low": 0.39,
             "close": 0.418, "volume": 750.0, "interval": 1,
             "interval_begin": "2026-12-02T15:00:00.000000000Z"},
            {"symbol": "XBT/USD", "open": 95000.0, "high": 95010.0,
             "low": 94990.0, "close": 95005.0, "volume": 1.0, "interval": 1,
             "interval_begin": "2026-12-02T15:00:00.000000000Z"}
        ]
    })"));
    ASSERT_EQ(bars.size(), 1u);
    EXPECT_EQ(bars[0].first, "DOGE/USD");
    EXPECT_EQ(bars[0].second.open_time, Ts("2026-12-02T15:00:00.000Z"));
    EXPECT_EQ(bars[0].second.high, D("0.42"));
    EXPECT_EQ(bars[0].second.close, D("0.418"));
    EXPECT_EQ(bars[0].second.volume, D("750.0"));
}

TEST(KrakenOhlcTracker, WarnsOnMalformedOrUnexpectedWithoutDroppingGood) {
    ScopedLogCapture logs;
    const auto started = Ts("2026-12-02T15:00:10.000Z");
    data::KrakenOhlcTracker tracker({"BTC/USD"}, types::Timeframe::kM1, 1,
                                    started, 5s);

    // Non-ohlc frames produce neither bars nor warnings.
    EXPECT_TRUE(tracker.Apply(Msg(R"({"channel":"heartbeat"})")).empty());
    EXPECT_TRUE(
        tracker.Apply(Msg(R"({"channel":"status","data":[]})")).empty());
    EXPECT_TRUE(tracker.Apply(Msg(R"([1,2,3])")).empty());
    EXPECT_TRUE(logs.Lines().empty());

    EXPECT_TRUE(
        tracker.Apply(Msg(R"({"channel":"ohlc","type":"weird","data":[]})"))
            .empty());
    EXPECT_TRUE(
        tracker
            .Apply(Msg(R"({"channel":"ohlc","type":"update","data":"bad"})"))
            .empty());

    auto out = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "update",
        "data": [
            42,
            {"open": 1, "high": 1, "low": 1, "close": 1, "volume": 1},
            {"symbol": "SOL/USD", "open": 1, "high": 1, "low": 1, "close": 1,
             "volume": 1, "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 1, "high": 1, "low": 1, "close": 1,
             "volume": 1, "interval": 15,
             "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 1, "high": 1, "low": 1, "close": 1,
             "volume": 1, "interval": 4294967297,
             "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 1, "high": 1, "low": 1, "close": 1,
             "volume": 1},
            {"symbol": "BTC/USD", "open": 1, "high": 1, "low": 1, "close": 1,
             "volume": 1, "interval_begin": "not-a-timestamp"},
            {"symbol": "BTC/USD", "open": 0, "high": 1, "low": 1, "close": 1,
             "volume": 1, "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 100, "high": 105, "low": 98,
             "close": 101, "volume": -0.1,
             "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 100, "high": 95, "low": 98,
             "close": 97, "volume": 1,
             "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 100, "high": 105, "low": 98,
             "close": 106, "volume": 1,
             "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 97, "high": 105, "low": 98,
             "close": 100, "volume": 1,
             "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 100, "high": 110, "low": 95,
             "close": 105, "volume": 2,
             "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 105, "high": 106, "low": 104,
             "close": 105, "volume": 1,
             "interval_begin": "2026-12-02T15:01:00Z"}
        ]
    })"));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].first, "BTC/USD");
    EXPECT_EQ(out[0].second.open_time, Ts("2026-12-02T15:00:00.000Z"));
    EXPECT_GE(logs.Lines().size(), 13u);
}

TEST(KrakenOhlcTracker, FlushDueAndDisconnectKeepEmittedWithoutTruncated) {
    const auto started = Ts("2026-12-02T15:00:10.000Z");
    data::KrakenOhlcTracker tracker({"BTC/USD"}, types::Timeframe::kM1, 1,
                                    started, 5s);

    EXPECT_FALSE(tracker.EarliestFlushDeadline().has_value());
    EXPECT_TRUE(tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD", "open": 100, "high": 105, "low": 99,
            "close": 102, "volume": 3, "interval": 1,
            "interval_begin": "2026-12-02T15:00:00.000000000Z"
        }]
    })")).empty());
    ASSERT_TRUE(tracker.EarliestFlushDeadline().has_value());
    EXPECT_EQ(*tracker.EarliestFlushDeadline(), Ts("2026-12-02T15:01:05.000Z"));

    EXPECT_TRUE(tracker.FlushDue(Ts("2026-12-02T15:01:04.999Z")).empty());
    auto flushed = tracker.FlushDue(Ts("2026-12-02T15:01:05.000Z"));
    ASSERT_EQ(flushed.size(), 1u);
    EXPECT_EQ(flushed[0].second.open_time, Ts("2026-12-02T15:00:00.000Z"));
    // Next: 15:01, as a quiet bar if nothing trades in it.
    ASSERT_TRUE(tracker.EarliestFlushDeadline().has_value());
    EXPECT_EQ(*tracker.EarliestFlushDeadline(), Ts("2026-12-02T15:02:05.000Z"));

    // Partial 15:01 candle arrives, then socket disconnects at 15:01:20.
    EXPECT_TRUE(tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD", "open": 102, "high": 103, "low": 101,
            "close": 102, "volume": 0.5, "interval": 1,
            "interval_begin": "2026-12-02T15:01:00.000000000Z"
        }]
    })")).empty());
    tracker.OnDisconnect();
    EXPECT_FALSE(tracker.EarliestFlushDeadline().has_value());

    // Reconnect at 15:03:10 with only 15:03 update (15:01 & 15:02 absent):
    // truncated pre-disconnect 15:01 is NOT emitted, and 15:00 in a snapshot is
    // not re-emitted either.
    auto post_reconnect = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "snapshot",
        "data": [
            {"symbol": "BTC/USD", "open": 100, "high": 105, "low": 99,
             "close": 102, "volume": 3, "interval": 1,
             "interval_begin": "2026-12-02T15:00:00.000000000Z"},
            {"symbol": "BTC/USD", "open": 110, "high": 112, "low": 109,
             "close": 111, "volume": 2, "interval": 1,
             "interval_begin": "2026-12-02T15:03:00.000000000Z"}
        ]
    })"));
    EXPECT_TRUE(post_reconnect.empty());
}

TEST(KrakenOhlcTracker, QuietIntervalsBecomeZeroVolumeBarsAtThePreviousClose) {
    const auto started = Ts("2026-12-02T15:00:10.000Z");
    data::KrakenOhlcTracker tracker({"BTC/USD"}, types::Timeframe::kM1, 1,
                                    started, 5s);
    // The newest candle at subscribe time is from before the run: not
    // emitted, but the reference for the quiet intervals after it.
    EXPECT_TRUE(tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "snapshot",
        "data": [{
            "symbol": "BTC/USD", "open": 98, "high": 101, "low": 97,
            "close": 100, "volume": 3, "interval": 1,
            "interval_begin": "2026-12-02T14:58:00.000000000Z"
        }]
    })")).empty());

    // 14:59 had no trade but ended before the run: not emitted.
    EXPECT_TRUE(tracker.FlushDue(Ts("2026-12-02T15:00:05.000Z")).empty());
    ASSERT_TRUE(tracker.EarliestFlushDeadline().has_value());
    EXPECT_EQ(*tracker.EarliestFlushDeadline(), Ts("2026-12-02T15:01:05.000Z"));
    EXPECT_TRUE(tracker.FlushDue(Ts("2026-12-02T15:01:04.999Z")).empty());

    // 15:00 had no trade either: a zero-volume bar at 14:58's close, as
    // Kraken's REST OHLC has.
    auto quiet = tracker.FlushDue(Ts("2026-12-02T15:01:05.000Z"));
    ASSERT_EQ(quiet.size(), 1u);
    EXPECT_EQ(quiet[0].first, "BTC/USD");
    EXPECT_EQ(quiet[0].second.open_time, Ts("2026-12-02T15:00:00.000Z"));
    EXPECT_EQ(quiet[0].second.open, D("100"));
    EXPECT_EQ(quiet[0].second.high, D("100"));
    EXPECT_EQ(quiet[0].second.low, D("100"));
    EXPECT_EQ(quiet[0].second.close, D("100"));
    EXPECT_TRUE(quiet[0].second.volume.IsZero());

    // A trade at 15:02 before 15:01's deadline: the update shows 15:01 was
    // skipped, so its quiet bar comes at once, and 15:02 forms.
    auto skipped = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD", "open": 104, "high": 106, "low": 104,
            "close": 105, "volume": 1, "interval": 1,
            "interval_begin": "2026-12-02T15:02:00.000000000Z"
        }]
    })"));
    ASSERT_EQ(skipped.size(), 1u);
    EXPECT_EQ(skipped[0].second.open_time, Ts("2026-12-02T15:01:00.000Z"));
    EXPECT_EQ(skipped[0].second.close, D("100"));
    EXPECT_TRUE(skipped[0].second.volume.IsZero());

    // Then 15:02 itself on the next interval's first update, and three quiet
    // minutes after 15:03 at its close.
    auto real = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD", "open": 105, "high": 107, "low": 105,
            "close": 107, "volume": 2, "interval": 1,
            "interval_begin": "2026-12-02T15:03:00.000000000Z"
        }]
    })"));
    ASSERT_EQ(real.size(), 1u);
    EXPECT_EQ(real[0].second.open_time, Ts("2026-12-02T15:02:00.000Z"));
    EXPECT_EQ(real[0].second.close, D("105"));
    auto later = tracker.FlushDue(Ts("2026-12-02T15:07:05.000Z"));
    ASSERT_EQ(later.size(), 4u);
    EXPECT_EQ(later[0].second.open_time, Ts("2026-12-02T15:03:00.000Z"));
    EXPECT_EQ(later[0].second.volume, D("2"));
    for (std::size_t i = 1; i < later.size(); ++i) {
        EXPECT_EQ(later[i].second.open_time,
                  Ts("2026-12-02T15:03:00.000Z") + std::chrono::minutes(i));
        EXPECT_EQ(later[i].second.close, D("107"));
        EXPECT_TRUE(later[i].second.volume.IsZero());
    }
}

TEST(KrakenOhlcTracker, GapsInSnapshotsAndAcrossDisconnectsAreNotFilled) {
    const auto started = Ts("2026-12-02T14:00:00.000Z");
    data::KrakenOhlcTracker tracker({"BTC/USD"}, types::Timeframe::kM1, 1,
                                    started, 5s);
    // A snapshot without 15:01 and 15:02 may have left them out: 15:00 is
    // finished by 15:03, but no quiet bars are made up between them (the
    // runner backfills the gap from REST).
    auto out = tracker.Apply(Msg(R"({
        "channel": "ohlc",
        "type": "snapshot",
        "data": [
            {"symbol": "BTC/USD", "open": 100, "high": 105, "low": 99,
             "close": 102, "volume": 3, "interval": 1,
             "interval_begin": "2026-12-02T15:00:00.000000000Z"},
            {"symbol": "BTC/USD", "open": 110, "high": 112, "low": 109,
             "close": 111, "volume": 2, "interval": 1,
             "interval_begin": "2026-12-02T15:03:00.000000000Z"}
        ]
    })"));
    ASSERT_EQ(out.size(), 1u);
    EXPECT_EQ(out[0].second.open_time, Ts("2026-12-02T15:00:00.000Z"));

    // Down from 15:03:30: nothing is made up for the outage, however long.
    tracker.OnDisconnect();
    EXPECT_FALSE(tracker.EarliestFlushDeadline().has_value());
    EXPECT_TRUE(tracker.FlushDue(Ts("2026-12-02T16:00:00.000Z")).empty());
}

TEST(KrakenBarStream, SubscribesDeliversRolloverAndDropsPartialOnReconnect) {
    auto wire = std::make_shared<KrakenBarWire>();
    const auto t0 = Ts("2026-12-02T15:00:10.000Z");
    std::atomic<std::int64_t> now_ms{types::ToEpochMillis(t0)};
    std::vector<std::tuple<types::Symbol, types::Timeframe, types::Bar>> got;
    std::mutex got_mu;

    data::KrakenBarStream stream(
        "wss://ws.kraken.test/v2", {"BTC/USD", "DOGE/USD"},
        {"BTC/USD", "DOGE/USD"}, types::Timeframe::kM1, 1,
        [&](const types::Symbol& sym, types::Timeframe tf,
            const types::Bar& bar) {
            std::lock_guard lock(got_mu);
            got.emplace_back(sym, tf, bar);
        },
        60s, 5s, std::make_unique<FakeBarSocket>(wire),
        [&] { return types::FromEpochMillis(now_ms.load()); });
    stream.Start();

    wire->Fire(KrakenBarWire::Event::kOpen);
    ASSERT_EQ(wire->sent.size(), 1u);
    EXPECT_EQ(wire->sent[0]["method"], "subscribe");
    EXPECT_EQ(wire->sent[0]["params"]["channel"], "ohlc");
    EXPECT_EQ(wire->sent[0]["params"]["interval"], 1);
    EXPECT_EQ(wire->sent[0]["params"]["snapshot"], true);
    EXPECT_EQ(wire->sent[0]["params"]["symbol"],
              (nlohmann::json{"BTC/USD", "DOGE/USD"}));

    wire->Fire(KrakenBarWire::Event::kMessage, R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD", "open": 100, "high": 104, "low": 99,
            "close": 103, "volume": 2.5, "interval": 1,
            "interval_begin": "2026-12-02T15:00:00.000000000Z"
        }]
    })");
    wire->Fire(KrakenBarWire::Event::kMessage, R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD", "open": 103, "high": 105, "low": 102,
            "close": 104, "volume": 1.0, "interval": 1,
            "interval_begin": "2026-12-02T15:01:00.000000000Z"
        }]
    })");
    {
        std::lock_guard lock(got_mu);
        ASSERT_EQ(got.size(), 1u);
        EXPECT_EQ(std::get<0>(got[0]), "BTC/USD");
        EXPECT_EQ(std::get<1>(got[0]), types::Timeframe::kM1);
        EXPECT_EQ(std::get<2>(got[0]).open_time,
                  Ts("2026-12-02T15:00:00.000Z"));
    }

    // Disconnect drops forming 15:01 bar; reconnect resubscribes cleanly.
    wire->Fire(KrakenBarWire::Event::kClose, "1006 reset");
    wire->Fire(KrakenBarWire::Event::kOpen);
    ASSERT_EQ(wire->sent.size(), 2u);
    wire->Fire(KrakenBarWire::Event::kMessage, R"({
        "channel": "ohlc",
        "type": "update",
        "data": [{
            "symbol": "BTC/USD", "open": 106, "high": 107, "low": 105,
            "close": 106, "volume": 0.5, "interval": 1,
            "interval_begin": "2026-12-02T15:02:00.000000000Z"
        }]
    })");
    {
        std::lock_guard lock(got_mu);
        EXPECT_EQ(got.size(), 1u);
    }

    stream.Stop();
    EXPECT_EQ(wire->stopped, 1);
}

TEST(KrakenBarStream, WatchdogWakesEarlyToFlushQuietBoundary) {
    auto wire = std::make_shared<KrakenBarWire>();
    const auto bar_open =
        std::chrono::floor<std::chrono::minutes>(types::Now());
    const auto start_clock = bar_open + 59s + 985ms;
    const auto steady_anchor = std::chrono::steady_clock::now();
    auto clock = [=] {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - steady_anchor);
        return start_clock + elapsed;
    };

    std::promise<types::Bar> flushed_promise;
    auto flushed_future = flushed_promise.get_future();
    std::atomic<bool> delivered{false};

    // Silence timeout is 60 s, while flush_grace is 20 ms: WatchLoop is parked
    // on the 60 s silence deadline when kOpen fires, and must wake early when
    // the new pending candle arms EarliestFlushDeadline (~35 ms out).
    data::KrakenBarStream stream(
        "wss://ws.kraken.test/v2", {"BTC/USD"}, {"BTC/USD"},
        types::Timeframe::kM1, 1,
        [&](const types::Symbol&, types::Timeframe, const types::Bar& bar) {
            if (!delivered.exchange(true)) {
                flushed_promise.set_value(bar);
            }
        },
        60s, 20ms, std::make_unique<FakeBarSocket>(wire), clock);
    stream.Start();
    wire->Fire(KrakenBarWire::Event::kOpen);

    const std::string msg =
        R"({"channel":"ohlc","type":"update","data":[{"symbol":"BTC/USD",)"
        R"("open":100,"high":102,"low":99,"close":101,"volume":4,)"
        R"("interval":1,"interval_begin":")" +
        types::FormatIso8601(bar_open) + R"("}]})";
    wire->Fire(KrakenBarWire::Event::kMessage, msg);

    ASSERT_EQ(flushed_future.wait_for(2s), std::future_status::ready);
    const types::Bar got = flushed_future.get();
    EXPECT_EQ(got.open_time, bar_open);
    EXPECT_EQ(got.close, D("101"));

    stream.Stop();
}

TEST(KrakenBarStream, SilenceWatchdogClosesSilentSocketWhileHeartbeatsHold) {
    auto wire = std::make_shared<KrakenBarWire>();
    data::KrakenBarStream stream(
        "wss://ws.kraken.test/v2", {"BTC/USD"}, {"BTC/USD"},
        types::Timeframe::kM1, 1,
        [](const types::Symbol&, types::Timeframe, const types::Bar&) {},
        300ms, 5s, std::make_unique<FakeBarSocket>(wire));
    stream.Start();
    wire->Fire(KrakenBarWire::Event::kOpen);

    // Heartbeats every 50 ms across 450 ms (> 300 ms timeout) keep it alive.
    for (int i = 0; i < 9; ++i) {
        std::this_thread::sleep_for(50ms);
        wire->Fire(KrakenBarWire::Event::kMessage,
                   R"({"channel":"heartbeat"})");
    }
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 0);
    }

    EXPECT_TRUE(wire->WaitForCloses(1));
    stream.Stop();
}

TEST(KrakenBarStream, ZeroSilenceTimeoutWakesFromUnboundedWaitToFlushBar) {
    auto wire = std::make_shared<KrakenBarWire>();
    const auto bar_open =
        std::chrono::floor<std::chrono::minutes>(types::Now());
    const auto start_clock = bar_open + 59s + 985ms;
    const auto steady_anchor = std::chrono::steady_clock::now();
    auto clock = [=] {
        const auto elapsed =
            std::chrono::duration_cast<std::chrono::milliseconds>(
                std::chrono::steady_clock::now() - steady_anchor);
        return start_clock + elapsed;
    };

    std::promise<types::Bar> flushed_promise;
    auto flushed_future = flushed_promise.get_future();
    std::atomic<bool> delivered{false};

    // With silence_timeout = 0ms, WatchLoop parks on unbounded wait(!next_wake)
    // until a pending bar arms EarliestFlushDeadline.
    data::KrakenBarStream stream(
        "wss://ws.kraken.test/v2", {"BTC/USD"}, {"BTC/USD"},
        types::Timeframe::kM1, 1,
        [&](const types::Symbol&, types::Timeframe, const types::Bar& bar) {
            if (!delivered.exchange(true)) {
                flushed_promise.set_value(bar);
            }
        },
        0ms, 20ms, std::make_unique<FakeBarSocket>(wire), clock);
    stream.Start();
    wire->Fire(KrakenBarWire::Event::kOpen);
    std::this_thread::sleep_for(10ms);

    const std::string msg =
        R"({"channel":"ohlc","type":"update","data":[{"symbol":"BTC/USD",)"
        R"("open":100,"high":102,"low":99,"close":101,"volume":4,)"
        R"("interval":1,"interval_begin":")" +
        types::FormatIso8601(bar_open) + R"("}]})";
    wire->Fire(KrakenBarWire::Event::kMessage, msg);

    ASSERT_EQ(flushed_future.wait_for(2s), std::future_status::ready);
    EXPECT_EQ(flushed_future.get().open_time, bar_open);
    stream.Stop();
}

TEST(KrakenBarStream, LogsSubscribeRejectionAndCatchesThrowingCallback) {
    ScopedLogCapture logs;
    auto wire = std::make_shared<KrakenBarWire>();
    const auto t0 = Ts("2026-12-02T15:00:10.000Z");
    int calls = 0;

    data::KrakenBarStream stream(
        "wss://ws.kraken.test/v2", {"BTC/USD"}, {"BTC/USD"},
        types::Timeframe::kM1, 1,
        [&](const types::Symbol&, types::Timeframe, const types::Bar&) {
            ++calls;
            throw std::runtime_error("boom in bar callback");
        },
        60s, 5s, std::make_unique<FakeBarSocket>(wire), [=] { return t0; });
    stream.Start();
    wire->Fire(KrakenBarWire::Event::kOpen);

    wire->Fire(KrakenBarWire::Event::kMessage,
               R"({"method":"subscribe","success":false,"error":"bad pair"})");
    wire->Fire(KrakenBarWire::Event::kMessage, R"({
        "channel": "ohlc",
        "type": "snapshot",
        "data": [
            {"symbol": "BTC/USD", "open": 100, "high": 101, "low": 99,
             "close": 100, "volume": 1, "interval": 1,
             "interval_begin": "2026-12-02T15:00:00Z"},
            {"symbol": "BTC/USD", "open": 100, "high": 102, "low": 100,
             "close": 101, "volume": 1, "interval": 1,
             "interval_begin": "2026-12-02T15:01:00Z"}
        ]
    })");
    EXPECT_EQ(calls, 1);

    bool saw_reject = false;
    bool saw_boom = false;
    for (const auto& line : logs.Lines()) {
        if (line.find("subscription rejected: bad pair") != std::string::npos) {
            saw_reject = true;
        }
        if (line.find("boom in bar callback") != std::string::npos) {
            saw_boom = true;
        }
    }
    EXPECT_TRUE(saw_reject);
    EXPECT_TRUE(saw_boom);

    stream.Stop();
}

TEST(KrakenBarStream, ReentrantStopAndDestroyFromSocketAndWatchdogCallbacks) {
    // 1. Re-entrant reset() on the socket thread inside BarCallback.
    {
        auto wire = std::make_shared<KrakenBarWire>();
        const auto t0 = Ts("2026-12-02T15:00:10.000Z");
        std::unique_ptr<data::Subscription> sub;
        std::atomic<int> calls{0};

        auto stream = std::make_unique<data::KrakenBarStream>(
            "wss://ws.kraken.test/v2", std::vector<std::string>{"BTC/USD"},
            std::vector<types::Symbol>{"BTC/USD"}, types::Timeframe::kM1, 1,
            [&](const types::Symbol&, types::Timeframe, const types::Bar&) {
                ++calls;
                sub->Stop();
                sub.reset();
            },
            60s, 5s, std::make_unique<FakeBarSocket>(wire), [=] { return t0; });
        stream->Start();
        sub = std::move(stream);

        std::thread sock_thread([&] {
            wire->Fire(KrakenBarWire::Event::kOpen);
            wire->Fire(KrakenBarWire::Event::kMessage, R"({
                "channel": "ohlc",
                "type": "snapshot",
                "data": [
                    {"symbol": "BTC/USD", "open": 100, "high": 101, "low": 99,
                     "close": 100, "volume": 1, "interval": 1,
                     "interval_begin": "2026-12-02T15:00:00Z"},
                    {"symbol": "BTC/USD", "open": 100, "high": 102, "low": 100,
                     "close": 101, "volume": 1, "interval": 1,
                     "interval_begin": "2026-12-02T15:01:00Z"},
                    {"symbol": "BTC/USD", "open": 101, "high": 103, "low": 101,
                     "close": 102, "volume": 1, "interval": 1,
                     "interval_begin": "2026-12-02T15:02:00Z"}
                ]
            })");
        });
        sock_thread.join();
        EXPECT_EQ(calls.load(), 1);
        EXPECT_TRUE(wire->WaitForStopped(1));
    }

    // 2. Re-entrant reset() on the watchdog thread inside FlushDue callback.
    {
        auto wire = std::make_shared<KrakenBarWire>();
        const auto bar_open =
            std::chrono::floor<std::chrono::minutes>(types::Now());
        const auto start_clock = bar_open + 59s + 990ms;
        const auto steady_anchor = std::chrono::steady_clock::now();
        auto clock = [=] {
            const auto elapsed =
                std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - steady_anchor);
            return start_clock + elapsed;
        };

        std::unique_ptr<data::Subscription> sub;
        std::promise<void> done;
        auto done_future = done.get_future();

        auto stream = std::make_unique<data::KrakenBarStream>(
            "wss://ws.kraken.test/v2", std::vector<std::string>{"BTC/USD"},
            std::vector<types::Symbol>{"BTC/USD"}, types::Timeframe::kM1, 1,
            [&](const types::Symbol&, types::Timeframe, const types::Bar&) {
                sub->Stop();
                sub.reset();
                done.set_value();
            },
            60s, 15ms, std::make_unique<FakeBarSocket>(wire), clock);
        stream->Start();
        sub = std::move(stream);

        wire->Fire(KrakenBarWire::Event::kOpen);
        const std::string msg =
            R"({"channel":"ohlc","type":"update","data":[{"symbol":"BTC/USD",)"
            R"("open":100,"high":102,"low":99,"close":101,"volume":4,)"
            R"("interval":1,"interval_begin":")" +
            types::FormatIso8601(bar_open) + R"("}]})";
        wire->Fire(KrakenBarWire::Event::kMessage, msg);

        ASSERT_EQ(done_future.wait_for(2s), std::future_status::ready);
        EXPECT_TRUE(wire->WaitForStopped(1));
    }

    // 3. Synchronous kOpen + rollover kMessage inside socket->Start() where
    // BarCallback calls sub->Stop(); sub.reset() before Start() returns;
    // Stop()/destruction of the socket must run off the socket thread.
    {
        struct SyncState {
            std::thread::id start_tid;
            std::atomic<bool> stop_on_start_thread{false};
            std::atomic<bool> dtor_on_start_thread{false};
            std::promise<void> destroyed;
        };
        struct SyncStartSocket final : data::KrakenQuoteSocket {
            explicit SyncStartSocket(std::shared_ptr<SyncState> s)
                : state(std::move(s)) {}
            ~SyncStartSocket() override {
                state->dtor_on_start_thread.store(std::this_thread::get_id() ==
                                                  state->start_tid);
                state->destroyed.set_value();
            }
            void Start(const std::string&, Handler handler) override {
                state->start_tid = std::this_thread::get_id();
                handler(Event::kOpen, "");
                handler(Event::kMessage, R"({
                    "channel": "ohlc",
                    "type": "snapshot",
                    "data": [
                        {"symbol": "BTC/USD", "open": 100, "high": 101,
                         "low": 99, "close": 100, "volume": 1, "interval": 1,
                         "interval_begin": "2026-12-02T15:00:00Z"},
                        {"symbol": "BTC/USD", "open": 100, "high": 102,
                         "low": 100, "close": 101, "volume": 1, "interval": 1,
                         "interval_begin": "2026-12-02T15:01:00Z"}
                    ]
                })");
            }
            void Send(const std::string&) override {}
            void Close() override {}
            void Stop() override {
                state->stop_on_start_thread.store(std::this_thread::get_id() ==
                                                  state->start_tid);
            }
            std::shared_ptr<SyncState> state;
        };

        const auto t0 = Ts("2026-12-02T15:00:10.000Z");
        auto sync_state = std::make_shared<SyncState>();
        auto destroyed_future = sync_state->destroyed.get_future();

        std::unique_ptr<data::Subscription> sub;
        std::atomic<int> calls{0};
        auto stream = std::make_unique<data::KrakenBarStream>(
            "wss://ws.kraken.test/v2", std::vector<std::string>{"BTC/USD"},
            std::vector<types::Symbol>{"BTC/USD"}, types::Timeframe::kM1, 1,
            [&](const types::Symbol&, types::Timeframe, const types::Bar&) {
                ++calls;
                sub->Stop();
                sub.reset();
            },
            60s, 5s, std::make_unique<SyncStartSocket>(sync_state),
            [=] { return t0; });
        auto* raw_stream = stream.get();
        sub = std::move(stream);
        raw_stream->Start();

        EXPECT_EQ(calls.load(), 1);
        ASSERT_EQ(destroyed_future.wait_for(2s), std::future_status::ready);
        EXPECT_FALSE(sync_state->stop_on_start_thread.load());
        EXPECT_FALSE(sync_state->dtor_on_start_thread.load());
    }
}

TEST(KrakenDataSourceStreamBars, ValidatesInputsDeduplicatesAndStreams) {
    auto wire = std::make_shared<KrakenBarWire>();
    data::KrakenDataSource::Options opts;
    opts.ws_url = "wss://ws.kraken.test/v2";
    opts.clock = [] { return Ts("2026-12-02T15:00:10.000Z"); };
    opts.make_socket = [wire] { return std::make_unique<FakeBarSocket>(wire); };
    data::KrakenDataSource source(std::make_shared<NullHttp>(), opts);

    auto noop = [](const types::Symbol&, types::Timeframe, const types::Bar&) {
    };
    EXPECT_EQ(
        source.StreamBars({}, types::Timeframe::kM1, noop).error().category,
        types::ErrorCategory::kInvalidArgument);
    EXPECT_EQ(
        source.StreamBars({"BTC/USD"}, types::Timeframe::kM1, nullptr)
            .error()
            .category,
        types::ErrorCategory::kInvalidArgument);
    EXPECT_EQ(
        source.StreamBars({"BTC/USD"}, types::Timeframe::kM3, noop)
            .error()
            .category,
        types::ErrorCategory::kUnsupported);
    EXPECT_EQ(
        source.StreamBars({"BTC/USD"}, types::Timeframe::kMo1, noop)
            .error()
            .category,
        types::ErrorCategory::kUnsupported);
    EXPECT_EQ(
        source.StreamBars({"AAPL"}, types::Timeframe::kM1, noop)
            .error()
            .category,
        types::ErrorCategory::kInvalidArgument);
    EXPECT_EQ(
        source.StreamBars({""}, types::Timeframe::kM1, noop)
            .error()
            .category,
        types::ErrorCategory::kInvalidArgument);

    std::vector<types::Symbol> seen;
    auto sub = source.StreamBars(
        {" btc/usd ", "BTC-USD", "BTC/USD", "XDG/USD"}, types::Timeframe::kH4,
        [&](const types::Symbol& sym, types::Timeframe tf, const types::Bar&) {
            EXPECT_EQ(tf, types::Timeframe::kH4);
            seen.push_back(sym);
        });
    ASSERT_OK(sub);

    wire->Fire(KrakenBarWire::Event::kOpen);
    ASSERT_EQ(wire->sent.size(), 1u);
    EXPECT_EQ(wire->sent[0]["params"]["interval"], 240);
    EXPECT_EQ(wire->sent[0]["params"]["symbol"],
              (nlohmann::json{"BTC/USD", "DOGE/USD"}));

    wire->Fire(KrakenBarWire::Event::kMessage, R"({
        "channel": "ohlc",
        "type": "snapshot",
        "data": [
            {"symbol": "XDG/USD", "open": 0.4, "high": 0.5, "low": 0.3,
             "close": 0.45, "volume": 100, "interval": 240,
             "interval_begin": "2026-12-02T12:00:00Z"},
            {"symbol": "DOGE/USD", "open": 0.45, "high": 0.46, "low": 0.44,
             "close": 0.45, "volume": 10, "interval": 240,
             "interval_begin": "2026-12-02T16:00:00Z"}
        ]
    })");
    EXPECT_EQ(seen, (std::vector<types::Symbol>{"DOGE/USD"}));
    EXPECT_EQ((*sub)->ReconnectCount(), 0u);
    wire->Fire(KrakenBarWire::Event::kClose, "1006 gone");
    wire->Fire(KrakenBarWire::Event::kOpen);
    EXPECT_EQ((*sub)->ReconnectCount(), 1u);
    wire->Fire(KrakenBarWire::Event::kClose, "1001 rollover");
    wire->Fire(KrakenBarWire::Event::kOpen);
    EXPECT_EQ((*sub)->ReconnectCount(), 2u);
    (*sub)->Stop();
    EXPECT_EQ((*sub)->ReconnectCount(), 2u);
}

}  // namespace
