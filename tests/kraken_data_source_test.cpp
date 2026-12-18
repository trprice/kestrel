#include "kestrel/data/kraken_data_source.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <thread>

#include "kestrel/data/kraken_quote_stream.hpp"
#include "kestrel/util/json.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using namespace std::chrono_literals;

// Scripted HTTP client: pops one canned outcome per request.
class FakeHttp : public net::HttpClient {
   public:
    void Push(std::string body) {
        mScript.push_back(net::HttpResponse{200, std::move(body), {}});
    }
    void PushError(types::Error e) {
        mScript.push_back(std::unexpected(std::move(e)));
    }
    std::vector<net::HttpRequest> requests;

    types::Result<net::HttpResponse> Send(const net::HttpRequest& r) override {
        requests.push_back(r);
        if (mScript.empty()) {
            return types::MakeError(types::ErrorCategory::kInternal,
                                    "unscripted request");
        }
        auto next = std::move(mScript.front());
        mScript.pop_front();
        return next;
    }

   private:
    std::deque<types::Result<net::HttpResponse>> mScript;
};

constexpr std::int64_t kHour = 3600;
constexpr std::int64_t kBase =
    1'700'000'000 / kHour * kHour;  // an hour boundary

std::string Candle(std::int64_t t, const char* o = "100.0",
                   const char* h = "110.0", const char* l = "90.0",
                   const char* c = "105.0") {
    return "[" + std::to_string(t) + ",\"" + o + "\",\"" + h + "\",\"" + l +
           "\",\"" + c + "\",\"102.5\",\"12.34567890\",42]";
}

std::string Ohlc(const std::vector<std::int64_t>& times) {
    std::string rows;
    for (const auto t : times) rows += (rows.empty() ? "" : ",") + Candle(t);
    return R"({"error":[],"result":{"XXBTZUSD":[)" + rows + R"(],"last":)" +
           std::to_string(times.back()) + "}}";
}

struct Fixture {
    std::shared_ptr<FakeHttp> http = std::make_shared<FakeHttp>();
    types::Timestamp now = types::FromEpochSeconds(
        kBase + 10 * kHour + 600);  // 10 h 10 m after kBase
    std::vector<std::chrono::milliseconds> sleeps;
    data::KrakenDataSource MakeSource() {
        data::KrakenDataSource::Options o;
        o.clock = [this] { return now; };
        o.requests_per_second = 1000;
        o.request_burst = 1000;
        o.retry.initial_delay = 10ms;
        o.retry.jitter = 0;
        o.sleeper = [this](std::chrono::milliseconds d) {
            sleeps.push_back(d);
        };
        return data::KrakenDataSource(http, o);
    }
};

TEST(KrakenGetBars, HalfOpenRangeAndExcludesFormingBar) {
    Fixture f;
    // Bars at +0h .. +10h; the +10h bar is still forming (now is +10h10m).
    f.http->Push(Ohlc({kBase, kBase + kHour, kBase + 2 * kHour,
                       kBase + 3 * kHour, kBase + 10 * kHour}));
    auto source = f.MakeSource();

    // [+1h, +3h) must return exactly the +1h and +2h bars.
    auto bars = source.GetBars("BTC/USD", types::Timeframe::kH1,
                               types::FromEpochSeconds(kBase + kHour),
                               types::FromEpochSeconds(kBase + 3 * kHour));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 2u);
    EXPECT_EQ(types::ToEpochSeconds((*bars)[0].open_time), kBase + kHour);
    EXPECT_EQ(types::ToEpochSeconds((*bars)[1].open_time), kBase + 2 * kHour);
    EXPECT_EQ((*bars)[0].open, D("100.0"));
    EXPECT_EQ((*bars)[0].volume, D("12.34567890"));

    ASSERT_EQ(f.http->requests.size(), 1u);
    EXPECT_EQ(f.http->requests[0].query.at("pair"), "BTC/USD");
    EXPECT_EQ(f.http->requests[0].query.at("interval"), "60");
    EXPECT_EQ(f.http->requests[0].query.at("since"),
              std::to_string(kBase + kHour));
}

TEST(KrakenGetBars, NeverReturnsTheFormingBarEvenIfInRange) {
    Fixture f;
    f.http->Push(
        Ohlc({kBase + 8 * kHour, kBase + 9 * kHour, kBase + 10 * kHour}));
    auto source = f.MakeSource();
    auto bars = source.GetBars("BTC/USD", types::Timeframe::kH1,
                               types::FromEpochSeconds(kBase + 8 * kHour),
                               types::FromEpochSeconds(kBase + 20 * kHour));
    ASSERT_OK(bars);
    ASSERT_EQ(bars->size(), 2u);
    EXPECT_EQ(types::ToEpochSeconds(bars->back().open_time), kBase + 9 * kHour);
}

TEST(KrakenGetBars, PagesWhenARequestDoesNotReachTheEnd) {
    Fixture f;
    f.http->Push(Ohlc({kBase, kBase + kHour, kBase + 2 * kHour}));
    f.http->Push(
        Ohlc({kBase + 3 * kHour, kBase + 4 * kHour, kBase + 10 * kHour}));
    auto source = f.MakeSource();
    auto bars = source.GetBars("BTC/USD", types::Timeframe::kH1,
                               types::FromEpochSeconds(kBase),
                               types::FromEpochSeconds(kBase + 6 * kHour));
    ASSERT_OK(bars);
    EXPECT_EQ(bars->size(), 5u);  // +0h .. +4h
    ASSERT_EQ(f.http->requests.size(), 2u);
    EXPECT_EQ(f.http->requests[1].query.at("since"),
              std::to_string(kBase + 2 * kHour + 1));
}

TEST(KrakenGetBars, ErrorsWhenRangeIsOlderThanKrakenRetains) {
    Fixture f;
    std::vector<std::int64_t> times;
    for (int i = 0; i < 720; ++i)
        times.push_back(kBase - 700 * kHour + i * kHour);
    f.http->Push(Ohlc(times));
    auto source = f.MakeSource();
    auto bars = source.GetBars("BTC/USD", types::Timeframe::kH1,
                               types::FromEpochSeconds(kBase - 5000 * kHour),
                               types::FromEpochSeconds(kBase));
    ASSERT_FALSE(bars.has_value());
    EXPECT_EQ(bars.error().category, types::ErrorCategory::kUnsupported);
}

TEST(KrakenGetBars, RejectsUnsupportedTimeframeWithoutCallingOut) {
    Fixture f;
    auto source = f.MakeSource();
    auto bars = source.GetBars("BTC/USD", types::Timeframe::kM3,
                               types::FromEpochSeconds(kBase),
                               types::FromEpochSeconds(kBase + kHour));
    ASSERT_FALSE(bars.has_value());
    EXPECT_EQ(bars.error().category, types::ErrorCategory::kUnsupported);
    EXPECT_TRUE(f.http->requests.empty());
}

TEST(KrakenGetBars, RetriesRateLimitsAndNetworkErrors) {
    Fixture f;
    f.http->PushError({types::ErrorCategory::kNetwork, "connection reset",
                       std::nullopt, std::nullopt, std::nullopt});
    f.http->Push(R"({"error":["EAPI:Rate limit exceeded"]})");
    f.http->Push(Ohlc({kBase, kBase + kHour}));
    auto source = f.MakeSource();
    auto bars = source.GetBars("BTC/USD", types::Timeframe::kH1,
                               types::FromEpochSeconds(kBase),
                               types::FromEpochSeconds(kBase + 2 * kHour));
    ASSERT_OK(bars);
    EXPECT_EQ(bars->size(), 2u);
    EXPECT_EQ(f.http->requests.size(), 3u);
    EXPECT_EQ(f.sleeps, (std::vector{10ms, 20ms}));  // exponential backoff
}

TEST(KrakenGetBars, UnknownPairIsNotRetried) {
    Fixture f;
    f.http->Push(R"({"error":["EQuery:Unknown asset pair"]})");
    auto source = f.MakeSource();
    auto bars = source.GetBars("FAKE/USD", types::Timeframe::kH1,
                               types::FromEpochSeconds(kBase),
                               types::FromEpochSeconds(kBase + kHour));
    ASSERT_FALSE(bars.has_value());
    EXPECT_EQ(bars.error().category, types::ErrorCategory::kNotFound);
    EXPECT_EQ(bars.error().provider_code, "EQuery:Unknown asset pair");
    EXPECT_EQ(f.http->requests.size(), 1u);
}

TEST(KrakenGetBars, MalformedResponseIsAParseError) {
    Fixture f;
    f.http->Push("not json");
    auto source = f.MakeSource();
    auto bars = source.GetBars("BTC/USD", types::Timeframe::kH1,
                               types::FromEpochSeconds(kBase),
                               types::FromEpochSeconds(kBase + kHour));
    ASSERT_FALSE(bars.has_value());
    EXPECT_EQ(bars.error().category, types::ErrorCategory::kParse);
}

TEST(KrakenSymbolInfo, ParsedFromAssetPairsAndCached) {
    Fixture f;
    f.http->Push(
        R"({"error":[],"result":{"XXBTZUSD":{"altname":"XBTUSD","pair_decimals":1,"lot_decimals":8,
                  "tick_size":"0.1","ordermin":"0.00005","costmin":"0.5"}}})");
    auto source = f.MakeSource();
    auto info = source.GetSymbolInfo("BTC/USD");
    ASSERT_OK(info);
    EXPECT_EQ(info->tick_size, D("0.1"));
    EXPECT_EQ(info->lot_size, D("0.00000001"));
    EXPECT_EQ(info->min_order_size, D("0.00005"));
    EXPECT_EQ(info->min_notional, D("0.5"));
    ASSERT_OK(source.GetSymbolInfo("BTC/USD"));
    EXPECT_EQ(f.http->requests.size(), 1u);  // second call served from cache
}

TEST(KrakenErrors, Classification) {
    using types::ErrorCategory;
    EXPECT_EQ(data::ClassifyKrakenError("EAPI:Rate limit exceeded"),
              ErrorCategory::kRateLimit);
    EXPECT_EQ(data::ClassifyKrakenError("EGeneral:Too many requests"),
              ErrorCategory::kRateLimit);
    EXPECT_EQ(data::ClassifyKrakenError("EService:Unavailable"),
              ErrorCategory::kServer);
    EXPECT_EQ(data::ClassifyKrakenError("EService:Market in cancel_only mode"),
              ErrorCategory::kRejected);
    EXPECT_EQ(data::ClassifyKrakenError("EOrder:Post only order"),
              ErrorCategory::kWouldTake);
    EXPECT_EQ(data::ClassifyKrakenError("EAPI:Invalid key"),
              ErrorCategory::kAuth);
    EXPECT_EQ(data::ClassifyKrakenError("EOrder:Insufficient funds"),
              ErrorCategory::kInsufficientFunds);
    EXPECT_EQ(data::ClassifyKrakenError("EOrder:Something else"),
              ErrorCategory::kRejected);
}

nlohmann::json Msg(const char* text) { return *util::ParseJson(text); }

TEST(KrakenTickerMerger, PartialUpdatesAccumulate) {
    data::KrakenTickerMerger merger;
    const auto t1 = types::FromEpochSeconds(100);
    const auto t2 = types::FromEpochSeconds(101);

    auto q1 = merger.Apply(
        Msg(R"({"channel":"ticker","type":"snapshot","data":[{"symbol":"BTC/USD",
      "bid":50000.1,"bid_qty":0.5,"ask":50000.2,"ask_qty":1.25,"last":50000.15}]})"),
        t1);
    ASSERT_EQ(q1.size(), 1u);
    EXPECT_EQ(q1[0].symbol, "BTC/USD");
    EXPECT_EQ(q1[0].venue, "kraken");
    EXPECT_EQ(*q1[0].bid, D("50000.1"));
    EXPECT_EQ(*q1[0].ask_size, D("1.25"));
    EXPECT_FALSE(q1[0].last_size.has_value());  // not in Kraken's ticker
    EXPECT_FALSE(q1[0].exchange_time.has_value());

    // An update carrying only a new bid keeps everything else.
    auto q2 = merger.Apply(
        Msg(R"({"channel":"ticker","type":"update","data":[{"symbol":"BTC/USD","bid":50000.3,
      "timestamp":"2024-01-02T03:04:05.678901Z"}]})"),
        t2);
    ASSERT_EQ(q2.size(), 1u);
    EXPECT_EQ(*q2[0].bid, D("50000.3"));
    EXPECT_EQ(*q2[0].bid_size, D("0.5"));
    EXPECT_EQ(*q2[0].ask, D("50000.2"));
    EXPECT_EQ(*q2[0].last, D("50000.15"));
    EXPECT_EQ(q2[0].received_time, t2);
    EXPECT_EQ(types::FormatIso8601(*q2[0].exchange_time),
              "2024-01-02T03:04:05.678Z");

    // Other symbols are tracked independently; legacy codes are normalized.
    auto q3 = merger.Apply(
        Msg(R"({"channel":"ticker","type":"update","data":[{"symbol":"XDG/USD","ask":0.1}]})"),
        t2);
    ASSERT_EQ(q3.size(), 1u);
    EXPECT_EQ(q3[0].symbol, "DOGE/USD");
    EXPECT_FALSE(q3[0].bid.has_value());

    merger.Reset();
    auto q4 = merger.Apply(
        Msg(R"({"channel":"ticker","type":"update","data":[{"symbol":"BTC/USD","bid":1}]})"),
        t2);
    EXPECT_FALSE(q4[0].ask.has_value());  // state cleared on reconnect
}

TEST(KrakenTickerMerger, IgnoresNonTickerMessages) {
    data::KrakenTickerMerger merger;
    const auto t = types::FromEpochSeconds(1);
    EXPECT_TRUE(merger.Apply(Msg(R"({"channel":"heartbeat"})"), t).empty());
    EXPECT_TRUE(merger.Apply(Msg(R"({"method":"subscribe","success":true})"), t)
                    .empty());
    EXPECT_TRUE(merger.Apply(Msg(R"([1,2,3])"), t).empty());
}

TEST(QuoteMerge, OverlaysOnlyPresentFields) {
    types::Quote base;
    base.symbol = "X";
    base.bid = D("1");
    base.ask = D("2");
    types::Quote update;
    update.ask = D("3");
    update.received_time = types::FromEpochSeconds(5);
    base.MergeFrom(update);
    EXPECT_EQ(*base.bid, D("1"));
    EXPECT_EQ(*base.ask, D("3"));
    EXPECT_EQ(base.symbol, "X");
    EXPECT_EQ(base.received_time, types::FromEpochSeconds(5));
}

TEST(QuoteMerge, ATradeReplacesTheTakerSideEvenWithNone) {
    types::Quote base;
    base.last = D("1");
    base.last_taker_side = types::Side::kSell;

    types::Quote book;
    book.bid = D("1");
    base.MergeFrom(book);  // no trade: the side stays
    EXPECT_EQ(base.last_taker_side, types::Side::kSell);

    types::Quote trade;
    trade.last = D("2");
    base.MergeFrom(trade);  // a trade with no side clears it
    EXPECT_FALSE(base.last_taker_side);
}

TEST(QuoteMerge, AFullBookUpdateClearsAnEmptySide) {
    types::Quote base;
    base.bid = D("1");
    base.bid_size = D("3");
    base.ask = D("2");
    base.ask_size = D("4");

    types::Quote partial;  // a partial update leaves the ask alone
    partial.bid = D("1.5");
    base.MergeFrom(partial);
    EXPECT_EQ(base.ask, D("2"));

    types::Quote book;  // the whole book: no asks
    book.full_book = true;
    book.bid = D("1.5");
    book.bid_size = D("3");
    base.MergeFrom(book);
    EXPECT_EQ(base.bid, D("1.5"));
    EXPECT_FALSE(base.ask);
    EXPECT_FALSE(base.ask_size);
    EXPECT_TRUE(base.full_book);
}

struct KrakenWire {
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
        h(event, text);
    }

    bool WaitForCloses(int target, std::chrono::milliseconds timeout = 2s) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return closes >= target; });
    }
};

class FakeKrakenSocket final : public data::KrakenQuoteSocket {
   public:
    explicit FakeKrakenSocket(std::shared_ptr<KrakenWire> wire)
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
        std::lock_guard lock(mWire->mutex);
        ++mWire->stopped;
    }

   private:
    std::shared_ptr<KrakenWire> mWire;
};

TEST(KrakenQuoteStream, SubscribesDeliversQuotesAndResetsOnReconnect) {
    auto wire = std::make_shared<KrakenWire>();
    std::vector<types::Quote> quotes;
    data::KrakenQuoteStream stream(
        "wss://ws.kraken.test/v2", {"BTC/USD", "ETH/USD"},
        [&](const types::Quote& q) { quotes.push_back(q); }, 60s,
        std::make_unique<FakeKrakenSocket>(wire));
    stream.Start();
    EXPECT_EQ(stream.ReconnectCount(), 0u);

    wire->Fire(KrakenWire::Event::kOpen);
    EXPECT_EQ(stream.ReconnectCount(), 0u);
    ASSERT_EQ(wire->sent.size(), 1u);
    EXPECT_EQ(wire->sent[0]["method"], "subscribe");
    EXPECT_EQ(wire->sent[0]["params"]["channel"], "ticker");
    EXPECT_EQ(wire->sent[0]["params"]["symbol"],
              (nlohmann::json{"BTC/USD", "ETH/USD"}));

    wire->Fire(
        KrakenWire::Event::kMessage,
        R"({"channel":"ticker","type":"snapshot","data":[{"symbol":"BTC/USD",)"
        R"("bid":50000.1,"ask":50000.2}]})");
    ASSERT_EQ(quotes.size(), 1u);
    EXPECT_EQ(*quotes[0].bid, D("50000.1"));
    EXPECT_EQ(*quotes[0].ask, D("50000.2"));

    // Reconnect clears merged state and re-subscribes.
    wire->Fire(KrakenWire::Event::kClose, "1006 gone");
    wire->Fire(KrakenWire::Event::kOpen);
    EXPECT_EQ(stream.ReconnectCount(), 1u);
    ASSERT_EQ(wire->sent.size(), 2u);
    wire->Fire(
        KrakenWire::Event::kMessage,
        R"({"channel":"ticker","type":"update","data":[{"symbol":"BTC/USD",)"
        R"("bid":50001.0}]})");
    ASSERT_EQ(quotes.size(), 2u);
    EXPECT_EQ(*quotes[1].bid, D("50001.0"));
    EXPECT_FALSE(quotes[1].ask.has_value());

    wire->Fire(KrakenWire::Event::kClose, "1001 rollover");
    wire->Fire(KrakenWire::Event::kOpen);
    EXPECT_EQ(stream.ReconnectCount(), 2u);

    stream.Stop();
    EXPECT_EQ(stream.ReconnectCount(), 2u);
    EXPECT_EQ(wire->stopped, 1);
}

TEST(KrakenQuoteStream, SilenceWatchdogClosesSilentSocketButHeartbeatsResetIt) {
    auto wire = std::make_shared<KrakenWire>();
    data::KrakenQuoteStream stream(
        "wss://ws.kraken.test/v2", {"BTC/USD"},
        [](const types::Quote&) {}, 300ms,
        std::make_unique<FakeKrakenSocket>(wire));
    stream.Start();
    wire->Fire(KrakenWire::Event::kOpen);

    // Heartbeats every 50 ms across 450 ms (> 300 ms timeout) keep it alive.
    for (int i = 0; i < 9; ++i) {
        std::this_thread::sleep_for(50ms);
        wire->Fire(KrakenWire::Event::kMessage, R"({"channel":"heartbeat"})");
    }
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 0);
    }

    // Complete silence closes the socket so automatic reconnection takes over.
    EXPECT_TRUE(wire->WaitForCloses(1));

    // Disconnected while awaiting reconnect: watchdog does not close again.
    std::this_thread::sleep_for(360ms);
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 1);
    }

    // Reconnected: re-subscribes and watches silence again.
    wire->Fire(KrakenWire::Event::kOpen);
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->sent.size(), 2u);
    }
    EXPECT_TRUE(wire->WaitForCloses(2));

    stream.Stop();
    EXPECT_EQ(wire->stopped, 1);
}

}  // namespace
