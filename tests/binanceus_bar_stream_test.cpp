#include "kestrel/data/binanceus_bar_stream.hpp"

#include "binanceus_ws_test_support.hpp"
#include "kestrel/util/json.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;

std::string KlineMessage(bool closed) {
    return std::string(
               R"({"stream":"btcusd@kline_1m","data":{"e":"kline",)"
               R"("E":1700000060001,"s":"BTCUSD","k":{"t":1700000000000,)"
               R"("T":1700000059999,"s":"BTCUSD","i":"1m","o":"100.10",)"
               R"("c":"105.50","h":"110.00","l":"90.25","v":"12.5",)"
               R"("n":42,"x":)") +
           (closed ? "true" : "false") + "}}}";
}

TEST(BinanceUSBarStreamTest, ClosedKlineBecomesBar) {
    auto json = util::ParseJson(KlineMessage(true));
    ASSERT_OK(json);
    const auto parsed = data::ParseBinanceUSClosedKline(*json);
    ASSERT_TRUE(parsed.has_value());
    EXPECT_EQ(parsed->first, "BTC/USD");
    EXPECT_EQ(types::ToEpochMillis(parsed->second.open_time),
              1'700'000'000'000);
    EXPECT_EQ(parsed->second.open, D("100.10"));
    EXPECT_EQ(parsed->second.high, D("110.00"));
    EXPECT_EQ(parsed->second.low, D("90.25"));
    EXPECT_EQ(parsed->second.close, D("105.50"));
    EXPECT_EQ(parsed->second.volume, D("12.5"));
}

TEST(BinanceUSBarStreamTest, FormingKlineIsIgnored) {
    auto json = util::ParseJson(KlineMessage(false));
    ASSERT_OK(json);
    EXPECT_FALSE(data::ParseBinanceUSClosedKline(*json).has_value());
}

TEST(BinanceUSBarStreamTest, OtherMessagesAreIgnored) {
    auto json = util::ParseJson(
        R"({"stream":"btcusd@trade","data":{"e":"trade","s":"BTCUSD"}})");
    ASSERT_OK(json);
    EXPECT_FALSE(data::ParseBinanceUSClosedKline(*json).has_value());
}

TEST(BinanceUSBarStreamTest, BuildsCombinedUrl) {
    EXPECT_EQ(data::BinanceUSBarStream::BuildUrl("wss://h:9443",
                                                 {"BTCUSD", "ETHUSD"}, "5m"),
              "wss://h:9443/stream?streams=btcusd@kline_5m/ethusd@kline_5m");
}

TEST(BinanceUSBarStreamTest,
     DeliversClosedBarsAcrossReconnectsAndStopsCleanly) {
    using kestrel::testing::BinanceUSWire;
    using kestrel::testing::FakeBinanceUSSocket;

    auto wire = std::make_shared<BinanceUSWire>();
    std::vector<std::pair<types::Symbol, types::Bar>> received;

    data::BinanceUSBarStream stream(
        "wss://stream.binance.test:9443", {"BTCUSD"}, types::Timeframe::kM1,
        "1m",
        [&](const types::Symbol& sym, types::Timeframe tf,
            const types::Bar& bar) {
            EXPECT_EQ(tf, types::Timeframe::kM1);
            received.emplace_back(sym, bar);
        },
        std::chrono::seconds(0),
        std::make_unique<FakeBinanceUSSocket>(wire));
    stream.Start();
    EXPECT_EQ(wire->url,
              "wss://stream.binance.test:9443/stream?streams=btcusd@kline_1m");

    wire->Fire(BinanceUSWire::Event::kOpen);
    wire->Fire(BinanceUSWire::Event::kMessage, KlineMessage(false));
    EXPECT_TRUE(received.empty());

    wire->Fire(BinanceUSWire::Event::kMessage, KlineMessage(true));
    ASSERT_EQ(received.size(), 1u);
    EXPECT_EQ(received[0].first, "BTC/USD");
    EXPECT_EQ(received[0].second.close, D("105.50"));

    wire->Fire(BinanceUSWire::Event::kClose, "1006 gone");
    wire->Fire(BinanceUSWire::Event::kOpen);
    EXPECT_EQ(stream.ReconnectCount(), 1u);

    stream.Stop();
    EXPECT_EQ(wire->stopped, 1);
    wire->Fire(BinanceUSWire::Event::kMessage, KlineMessage(true));
    EXPECT_EQ(received.size(), 1u);
}

}  // namespace
