#include "kestrel/trading/binanceus_trading_venue.hpp"

#include "kestrel/trading/risk_gate.hpp"
#include "kestrel/trading/session_gated_venue.hpp"

#include <gtest/gtest.h>

#include <spdlog/sinks/ringbuffer_sink.h>
#include <spdlog/spdlog.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>

#include "binanceus_trading_test_support.hpp"
#include "binanceus_ws_test_support.hpp"
#include "error_lines.hpp"
#include "kestrel/db/account_fill_store.hpp"
#include "kestrel/trading/client_order_id.hpp"
#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/util/hmac.hpp"
#include "test_helpers.hpp"

namespace kestrel::trading {
namespace {

using kestrel::testing::D;
using kestrel::testing::QueryValue;
using kestrel::testing::RoutedHttp;
using namespace std::chrono_literals;

constexpr std::int64_t kNowMs = 1'700'000'000'000;

// Symbol rules only: ZEC/USDT and BTC/USDT with Binance.US's filters.
class RulesSource : public data::DataSource {
   public:
    std::string_view Name() const override { return "binanceus"; }
    types::Result<std::vector<types::Bar>> GetBars(const types::Symbol&,
                                                   types::Timeframe,
                                                   types::Timestamp,
                                                   types::Timestamp) override {
        return types::MakeError(types::ErrorCategory::kNotImplemented, "n/a");
    }
    types::Result<std::unique_ptr<data::Subscription>> StreamQuotes(
        const std::vector<std::string>&, data::QuoteCallback) override {
        return types::MakeError(types::ErrorCategory::kNotImplemented, "n/a");
    }
    types::Result<types::SymbolInfo> GetSymbolInfo(
        const types::Symbol& symbol) override {
        if (symbol != "ZEC/USDT" && symbol != "BTC/USDT") {
            return types::MakeError(types::ErrorCategory::kNotFound, symbol);
        }
        return types::SymbolInfo{symbol, D("0.01"), D("0.001"), D("0.001"),
                                 D("1")};
    }
};

struct Fixture {
    std::shared_ptr<RoutedHttp> http = std::make_shared<RoutedHttp>();
    std::vector<std::chrono::milliseconds> sleeps;
    types::Timestamp now = types::FromEpochMillis(kNowMs);

    std::unique_ptr<BinanceUSTradingVenue> Venue(
        std::vector<types::Symbol> symbols = {"ZEC/USDT"}) {
        http->Push("/api/v3/time",
                   "{\"serverTime\":" + std::to_string(kNowMs) + "}");
        BinanceUSApi::Options options;
        options.clock = [this] { return now; };
        options.sleeper = [this](std::chrono::milliseconds d) {
            sleeps.push_back(d);
        };
        options.weight_per_second = 100000;
        options.weight_burst = 100000;
        options.orders_per_second = 100000;
        options.order_burst = 100000;
        return std::make_unique<BinanceUSTradingVenue>(
            config::BinanceUSCredentials{"key", "secret"},
            std::make_shared<RulesSource>(), std::move(symbols), http, options);
    }
};

std::string Order(const std::string& symbol, std::int64_t id,
                  const std::string& status, const std::string& type,
                  const std::string& side, const std::string& price,
                  const std::string& qty, const std::string& executed,
                  const std::string& quote_executed,
                  const std::string& stop = "0.00000000",
                  const std::string& client_id = "") {
    const std::string cid =
        client_id.empty() ? "cid" + std::to_string(id) : client_id;
    return "{\"symbol\":\"" + symbol + "\",\"orderId\":" + std::to_string(id) +
           ",\"clientOrderId\":\"" + cid + "\",\"price\":\"" + price +
           "\",\"origQty\":\"" + qty + "\",\"executedQty\":\"" + executed +
           "\",\"cummulativeQuoteQty\":\"" + quote_executed +
           "\",\"status\":\"" + status +
           "\",\"timeInForce\":\"GTC\",\"type\":\"" + type + "\",\"side\":\"" +
           side + "\",\"stopPrice\":\"" + stop +
           "\",\"time\":1699999990000,\"updateTime\":1699999995000}";
}

std::string Trade(const std::string& id, const std::string& order_id,
                  std::int64_t time_ms, bool buyer, bool maker,
                  const std::string& price = "1300.00",
                  const std::string& qty = "0.01",
                  const std::string& fee = "0.00000000",
                  const std::string& fee_asset = "USDT") {
    return "{\"symbol\":\"ZECUSDT\",\"id\":" + id + ",\"orderId\":" + order_id +
           ",\"price\":\"" + price + "\",\"qty\":\"" + qty +
           "\",\"quoteQty\":\"13.00\",\"commission\":\"" + fee +
           "\",\"commissionAsset\":\"" + fee_asset +
           "\",\"time\":" + std::to_string(time_ms) +
           ",\"isBuyer\":" + (buyer ? "true" : "false") +
           ",\"isMaker\":" + (maker ? "true" : "false") +
           ",\"isBestMatch\":true}";
}

TEST(BinanceUSTradingVenue, ReportsBalancesAndDropsEmptyOnes) {
    Fixture f;
    auto venue = f.Venue();
    f.http->Push(
        "/api/v3/account",
        "{\"canTrade\":true,\"balances\":["
        "{\"asset\":\"USDT\",\"free\":\"50.10\",\"locked\":\"12.00\"},"
        "{\"asset\":\"ZEC\",\"free\":\"0.04100000\",\"locked\":\"0.00000000\"},"
        "{\"asset\":\"BTC\",\"free\":\"0.00000000\",\"locked\":\"0.00000000\"}]"
        "}");

    auto balances = venue->GetBalances();
    ASSERT_OK(balances);
    ASSERT_EQ(balances->size(), 2u);
    EXPECT_EQ((*balances)[0].asset, "USDT");
    EXPECT_EQ((*balances)[0].total, D("62.10"));
    EXPECT_EQ((*balances)[0].available, D("50.10"));
    EXPECT_EQ((*balances)[0].locked, D("12.00"));
    EXPECT_EQ((*balances)[1].asset, "ZEC");
    EXPECT_EQ((*balances)[1].total, D("0.041"));

    const auto sent = f.http->To("/api/v3/account");
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].headers.at("X-MBX-APIKEY"), "key");
}

TEST(BinanceUSTradingVenue, RejectsAMalformedAccountResponse) {
    Fixture f;
    auto venue = f.Venue();
    f.http->Push("/api/v3/account", "{\"nothing\":1}");
    auto balances = venue->GetBalances();
    ASSERT_FALSE(balances.has_value());
    EXPECT_EQ(balances.error().category, types::ErrorCategory::kParse);
}

TEST(BinanceUSTradingVenue, ListsOpenOrdersForEachConfiguredSymbol) {
    Fixture f;
    auto venue = f.Venue({"ZEC/USDT", "BTC/USDT"});
    f.http->Push("/api/v3/openOrders",
                 "[" +
                     Order("ZECUSDT", 11, "NEW", "LIMIT", "BUY", "1290.00",
                           "0.01", "0.00000000", "0.00000000") +
                     "," +
                     Order("ZECUSDT", 12, "PARTIALLY_FILLED", "LIMIT", "SELL",
                           "1310.00", "0.02", "0.01", "13.10") +
                     "]");
    f.http->Push("/api/v3/openOrders", "[]");

    auto orders = venue->GetOpenOrders();
    ASSERT_OK(orders);
    ASSERT_EQ(orders->size(), 2u);

    const auto& buy = (*orders)[0];
    EXPECT_EQ(buy.order_id, "11");
    EXPECT_EQ(buy.client_order_id, "cid11");
    EXPECT_EQ(buy.symbol, "ZEC/USDT");
    EXPECT_EQ(buy.side, types::Side::kBuy);
    EXPECT_EQ(buy.type, types::OrderType::kLimit);
    EXPECT_EQ(buy.state, types::OrderState::kNew);
    EXPECT_EQ(buy.quantity, D("0.01"));
    EXPECT_EQ(buy.limit_price, D("1290"));
    EXPECT_FALSE(buy.average_fill_price.has_value());
    EXPECT_FALSE(buy.stop_price.has_value());
    EXPECT_EQ(buy.created_time, types::FromEpochMillis(1699999990000));
    EXPECT_EQ(buy.updated_time, types::FromEpochMillis(1699999995000));

    const auto& sell = (*orders)[1];
    EXPECT_EQ(sell.state, types::OrderState::kPartiallyFilled);
    EXPECT_EQ(sell.filled_quantity, D("0.01"));
    EXPECT_EQ(sell.average_fill_price, D("1310"));

    const auto sent = f.http->To("/api/v3/openOrders");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(QueryValue(sent[0].raw_query, "symbol"), "ZECUSDT");
    EXPECT_EQ(QueryValue(sent[1].raw_query, "symbol"), "BTCUSDT");
}

TEST(BinanceUSTradingVenue, MapsOrderTypesAndStates) {
    Fixture f;
    auto venue = f.Venue();
    f.http->Push("/api/v3/openOrders",
                 "[" +
                     Order("ZECUSDT", 1, "NEW", "STOP_LOSS", "SELL",
                           "0.00000000", "0.01", "0.0", "0.0", "1200.00") +
                     "," +
                     Order("ZECUSDT", 2, "NEW", "STOP_LOSS_LIMIT", "SELL",
                           "1195.00", "0.01", "0.0", "0.0", "1200.00") +
                     "," +
                     Order("ZECUSDT", 3, "NEW", "LIMIT_MAKER", "BUY", "1200.00",
                           "0.01", "0.0", "0.0") +
                     "," +
                     Order("ZECUSDT", 4, "NEW", "MARKET", "BUY", "0.00000000",
                           "0.01", "0.0", "0.0") +
                     "," +
                     Order("ZECUSDT", 5, "PENDING_CANCEL", "LIMIT", "BUY",
                           "1200.00", "0.02", "0.01", "12.00") +
                     "]");

    auto orders = venue->GetOpenOrders();
    ASSERT_OK(orders);
    ASSERT_EQ(orders->size(), 5u);
    EXPECT_EQ((*orders)[0].type, types::OrderType::kStop);
    EXPECT_EQ((*orders)[0].stop_price, D("1200"));
    EXPECT_FALSE((*orders)[0].limit_price.has_value());
    EXPECT_EQ((*orders)[1].type, types::OrderType::kStop);
    EXPECT_EQ((*orders)[1].limit_price, D("1195"));
    EXPECT_EQ((*orders)[2].type, types::OrderType::kLimit);
    EXPECT_EQ((*orders)[3].type, types::OrderType::kMarket);
    EXPECT_FALSE((*orders)[3].limit_price.has_value());
    // Still working, and judged by what it has filled.
    EXPECT_EQ((*orders)[4].state, types::OrderState::kPartiallyFilled);
}

TEST(BinanceUSTradingVenue, ReadsClosedStatesOfASingleOrder) {
    Fixture f;
    auto venue = f.Venue();
    const std::pair<const char*, types::OrderState> cases[] = {
        {"FILLED", types::OrderState::kFilled},
        {"CANCELED", types::OrderState::kCancelled},
        {"REJECTED", types::OrderState::kRejected},
        {"EXPIRED", types::OrderState::kExpired},
        {"EXPIRED_IN_MATCH", types::OrderState::kExpired}};
    for (const auto& [status, state] : cases) {
        f.http->Push("/api/v3/order",
                     Order("ZECUSDT", 21, status, "LIMIT", "BUY", "1290.00",
                           "0.01", "0.01", "12.90"));
        auto order = venue->GetOrder("21");
        ASSERT_OK(order);
        EXPECT_EQ(order->state, state) << status;
    }
}

TEST(BinanceUSTradingVenue, FindsAnUnknownOrderOnTheSymbolThatHasIt) {
    Fixture f;
    auto venue = f.Venue({"BTC/USDT", "ZEC/USDT"});
    f.http->PushStatus("/api/v3/order", 400,
                       "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    f.http->Push("/api/v3/order", Order("ZECUSDT", 31, "NEW", "LIMIT", "BUY",
                                        "1290.00", "0.01", "0.0", "0.0"));

    auto order = venue->GetOrder("31");
    ASSERT_OK(order);
    EXPECT_EQ(order->symbol, "ZEC/USDT");
    auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(QueryValue(sent[0].raw_query, "symbol"), "BTCUSDT");
    EXPECT_EQ(QueryValue(sent[1].raw_query, "symbol"), "ZECUSDT");
    EXPECT_EQ(QueryValue(sent[1].raw_query, "orderId"), "31");

    // Remembered: the next lookup asks only the right symbol.
    f.http->Push("/api/v3/order", Order("ZECUSDT", 31, "FILLED", "LIMIT", "BUY",
                                        "1290.00", "0.01", "0.01", "12.90"));
    ASSERT_OK(venue->GetOrder("31"));
    sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(QueryValue(sent[2].raw_query, "symbol"), "ZECUSDT");
}

TEST(BinanceUSTradingVenue, ReportsAnOrderOnNoSymbolAsNotFound) {
    Fixture f;
    auto venue = f.Venue({"BTC/USDT", "ZEC/USDT"});
    for (int i = 0; i < 2; ++i) {
        f.http->PushStatus(
            "/api/v3/order", 400,
            "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    }
    auto order = venue->GetOrder("99");
    ASSERT_FALSE(order.has_value());
    EXPECT_EQ(order.error().category, types::ErrorCategory::kNotFound);
}

TEST(BinanceUSTradingVenue, ASymbolErrorOtherThanNotFoundStopsTheLookup) {
    Fixture f;
    auto venue = f.Venue({"BTC/USDT", "ZEC/USDT"});
    f.http->PushStatus("/api/v3/order", 401,
                       "{\"code\":-2015,\"msg\":\"Invalid API-key\"}");
    auto order = venue->GetOrder("99");
    ASSERT_FALSE(order.has_value());
    EXPECT_EQ(order.error().category, types::ErrorCategory::kAuth);
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 1u);
}

TEST(BinanceUSTradingVenue, ReadsFills) {
    Fixture f;
    auto venue = f.Venue();
    const auto since = f.now - 1h;
    f.http->Push("/api/v3/myTrades",
                 "[" + Trade("500", "11", kNowMs - 1800000, true, true) + "," +
                     Trade("501", "12", kNowMs - 600000, false, false,
                           "1310.55", "0.02", "0.00052422", "USDT") +
                     "]");

    auto fills = venue->GetFills(since);
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 2u);

    const auto& a = (*fills)[0];
    EXPECT_EQ(a.fill_id, "ZECUSDT:500");
    EXPECT_EQ(a.order_id, "11");
    EXPECT_EQ(a.symbol, "ZEC/USDT");
    EXPECT_EQ(a.side, types::Side::kBuy);
    EXPECT_EQ(a.liquidity, types::Liquidity::kMaker);
    EXPECT_EQ(a.quantity, D("0.01"));
    EXPECT_EQ(a.price, D("1300"));
    EXPECT_TRUE(a.fee.IsZero());

    const auto& b = (*fills)[1];
    EXPECT_EQ(b.side, types::Side::kSell);
    EXPECT_EQ(b.liquidity, types::Liquidity::kTaker);
    EXPECT_EQ(b.price, D("1310.55"));
    EXPECT_EQ(b.fee, D("0.00052422"));
    EXPECT_EQ(b.fee_asset, "USDT");
    EXPECT_EQ(b.time, types::FromEpochMillis(kNowMs - 600000));

    const auto sent = f.http->To("/api/v3/myTrades");
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(QueryValue(sent[0].raw_query, "symbol"), "ZECUSDT");
    EXPECT_EQ(QueryValue(sent[0].raw_query, "startTime"),
              std::to_string(types::ToEpochMillis(since)));
    EXPECT_EQ(QueryValue(sent[0].raw_query, "endTime"), std::to_string(kNowMs));
    EXPECT_EQ(QueryValue(sent[0].raw_query, "limit"), "1000");
}

TEST(BinanceUSTradingVenue, AsksInWindowsOfAtMostADay) {
    Fixture f;
    auto venue = f.Venue();
    for (int i = 0; i < 3; ++i) {
        f.http->Push("/api/v3/myTrades", "[]");
    }
    ASSERT_OK(venue->GetFills(f.now - 50h));

    const auto sent = f.http->To("/api/v3/myTrades");
    ASSERT_EQ(sent.size(), 3u);
    const auto start = [&](std::size_t i) {
        return std::stoll(QueryValue(sent[i].raw_query, "startTime"));
    };
    const auto end = [&](std::size_t i) {
        return std::stoll(QueryValue(sent[i].raw_query, "endTime"));
    };
    for (std::size_t i = 0; i < 3; ++i) {
        EXPECT_LE(end(i) - start(i), 24 * 3'600'000 - 1);
    }
    EXPECT_EQ(start(0), kNowMs - 50 * 3'600'000);
    EXPECT_EQ(start(1), end(0) + 1);  // no gap, no overlap
    EXPECT_EQ(start(2), end(1) + 1);
    EXPECT_EQ(end(2), kNowMs);
}

TEST(BinanceUSTradingVenue, PagesThroughAFullWindowWithoutDuplicates) {
    Fixture f;
    auto venue = f.Venue();
    std::string first = "[";
    for (int i = 1; i <= 1000; ++i) {
        first +=
            (i > 1 ? "," : "") + Trade(std::to_string(i), "7",
                                       kNowMs - 3'000'000 + i * 10, true, true);
    }
    first += "]";
    f.http->Push("/api/v3/myTrades", first);
    // The next page starts at the last trade's time, so that trade comes
    // again, followed by new ones.
    f.http->Push(
        "/api/v3/myTrades",
        "[" + Trade("1000", "7", kNowMs - 3'000'000 + 10'000, true, true) +
            "," + Trade("1001", "8", kNowMs - 2'000'000, false, true) + "]");

    auto fills = venue->GetFills(f.now - 1h);
    ASSERT_OK(fills);
    EXPECT_EQ(fills->size(), 1001u);
    const auto sent = f.http->To("/api/v3/myTrades");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(QueryValue(sent[1].raw_query, "startTime"),
              std::to_string(kNowMs - 3'000'000 + 10'000));
    EXPECT_EQ(fills->back().fill_id, "ZECUSDT:1001");
}

TEST(BinanceUSTradingVenue, SortsFillsFromSeveralSymbolsByTime) {
    Fixture f;
    auto venue = f.Venue({"ZEC/USDT", "BTC/USDT"});
    f.http->Push("/api/v3/myTrades",
                 "[" + Trade("1", "1", kNowMs - 100, true, true) + "]");
    f.http->Push(
        "/api/v3/myTrades",
        "[" +
            std::string("{\"symbol\":\"BTCUSDT\",\"id\":9,\"orderId\":2,"
                        "\"price\":\"60000.00\",\"qty\":\"0.001\","
                        "\"quoteQty\":\"60\",\"commission\":\"0\","
                        "\"commissionAsset\":\"USDT\",\"time\":") +
            std::to_string(kNowMs - 500) +
            ",\"isBuyer\":true,\"isMaker\":false,\"isBestMatch\":true}]");

    auto fills = venue->GetFills(f.now - 1h);
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 2u);
    EXPECT_EQ((*fills)[0].fill_id, "BTCUSDT:9");  // older, though asked second
    EXPECT_EQ((*fills)[1].fill_id, "ZECUSDT:1");
}

TEST(BinanceUSTradingVenue, FailsTheCallOnAMalformedTrade) {
    Fixture f;
    auto venue = f.Venue();
    f.http->Push("/api/v3/myTrades", "[{\"id\":1}]");
    auto fills = venue->GetFills(f.now - 1h);
    ASSERT_FALSE(fills.has_value());
    EXPECT_EQ(fills.error().category, types::ErrorCategory::kParse);
}

TEST(BinanceUSTradingVenue, AnUnknownSideOrTypeFailsTheCall) {
    for (const auto& [type, side] :
         {std::pair<const char*, const char*>{"LIMIT", "SHORT"},
          {"OCO", "BUY"},
          {"", "SELL"}}) {
        Fixture f;
        auto venue = f.Venue();
        f.http->Push("/api/v3/order", Order("ZECUSDT", 31, "NEW", type, side,
                                            "1290.00", "0.01", "0.0", "0.0"));
        auto order = venue->GetOrder("31");
        ASSERT_FALSE(order.has_value()) << type << " " << side;
        EXPECT_EQ(order.error().category, types::ErrorCategory::kParse);
    }
}

TEST(BinanceUSTradingVenue, AMissingTimeInForceIsGtcButAnUnknownOneFails) {
    const std::string order = Order("ZECUSDT", 31, "NEW", "MARKET", "BUY",
                                    "0.00", "0.01", "0.0", "0.0");
    const std::string tif = "\"timeInForce\":\"GTC\",";
    ASSERT_NE(order.find(tif), std::string::npos);
    {
        Fixture f;
        auto venue = f.Venue();
        std::string missing = order;
        missing.erase(missing.find(tif), tif.size());
        f.http->Push("/api/v3/order", missing);
        auto parsed = venue->GetOrder("31");
        ASSERT_OK(parsed);
        EXPECT_EQ(parsed->time_in_force, types::TimeInForce::kGtc);
    }
    {
        Fixture f;
        auto venue = f.Venue();
        std::string unknown = order;
        unknown.replace(unknown.find(tif), tif.size(),
                        "\"timeInForce\":\"GTX\",");
        f.http->Push("/api/v3/order", unknown);
        auto parsed = venue->GetOrder("31");
        ASSERT_FALSE(parsed.has_value());
        EXPECT_EQ(parsed.error().category, types::ErrorCategory::kParse);
    }
}

TEST(BinanceUSTradingVenue, ReportsNoPositions) {
    Fixture f;
    auto venue = f.Venue();
    auto positions = venue->GetPositions();
    ASSERT_OK(positions);
    EXPECT_TRUE(positions->empty());
}

types::OrderRequest Limit(types::Side side, const char* qty,
                          const char* price) {
    types::OrderRequest r;
    r.symbol = "ZEC/USDT";
    r.side = side;
    r.type = types::OrderType::kLimit;
    r.quantity = D(qty);
    r.limit_price = D(price);
    return r;
}

// A newOrderRespType=RESULT answer.
std::string Placed(std::int64_t id, const std::string& client_id,
                   const std::string& status, const std::string& executed = "0",
                   const std::string& quote = "0",
                   const std::string& symbol = "ZECUSDT",
                   const std::string& side = "BUY",
                   const std::string& qty = "0.010") {
    return "{\"symbol\":\"" + symbol + "\",\"orderId\":" + std::to_string(id) +
           ",\"clientOrderId\":\"" + client_id +
           "\",\"transactTime\":1700000000123,\"price\":\"700.00\","
           "\"origQty\":\"" +
           qty + "\",\"executedQty\":\"" + executed +
           "\",\"cummulativeQuoteQty\":\"" + quote + "\",\"status\":\"" +
           status +
           "\",\"timeInForce\":\"GTC\",\"type\":\"LIMIT\",\"side\":\"" +
           side + "\"}";
}

// Scripts a 200 /api/v3/order response echoing the request's client ID,
// symbol, side and quantity.
void PushEchoedPlaced(RoutedHttp& http, std::int64_t id,
                      const std::string& status = "NEW") {
    http.PushBodyFn("/api/v3/order", [=](const net::HttpRequest& r) {
        const auto& q = r.raw_query;
        return Placed(id, QueryValue(q, "newClientOrderId"), status, "0", "0",
                      QueryValue(q, "symbol"), QueryValue(q, "side"),
                      QueryValue(q, "quantity"));
    });
}

// Scripts a 200 GET /api/v3/order lookup echoing origClientOrderId.
void PushLookup(RoutedHttp& http, const std::string& symbol, std::int64_t id,
                const std::string& status, const std::string& type,
                const std::string& side, const std::string& price,
                const std::string& qty,
                const std::string& stop = "0.00000000") {
    http.PushBodyFn("/api/v3/order", [=](const net::HttpRequest& r) {
        return Order(symbol, id, status, type, side, price, qty, "0", "0", stop,
                     QueryValue(r.raw_query, "origClientOrderId"));
    });
}

TEST(BinanceUSOrders, PlacesALimitOrderWithTheSymbolRulesApplied) {
    Fixture f;
    auto venue = f.Venue();
    PushEchoedPlaced(*f.http, 42, "NEW");
    auto ack = venue->PlaceOrder(Limit(types::Side::kBuy, "0.0105", "700.009"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->order_id, "42");
    EXPECT_EQ(ack->state, types::OrderState::kNew);
    EXPECT_EQ(ack->time, types::FromEpochMillis(1700000000123));

    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].method, net::HttpMethod::kPost);
    const auto& q = sent[0].raw_query;
    EXPECT_EQ(QueryValue(q, "symbol"), "ZECUSDT");
    EXPECT_EQ(QueryValue(q, "side"), "BUY");
    EXPECT_EQ(QueryValue(q, "type"), "LIMIT");
    EXPECT_EQ(QueryValue(q, "timeInForce"), "GTC");
    EXPECT_EQ(QueryValue(q, "quantity"), "0.010");  // down to the lot
    EXPECT_EQ(QueryValue(q, "price"), "700.00");    // a buy rounds down
    EXPECT_EQ(QueryValue(q, "newOrderRespType"), "RESULT");
    EXPECT_EQ(QueryValue(q, "newClientOrderId").rfind("kst-", 0), 0u);
    EXPECT_FALSE(QueryValue(q, "signature").empty());

    // The order's symbol is remembered, so a lookup asks only for it.
    f.http->Push("/api/v3/order", Order("ZECUSDT", 42, "NEW", "LIMIT", "BUY",
                                        "700.00", "0.010", "0", "0"));
    ASSERT_OK(venue->GetOrder("42"));
}

TEST(BinanceUSOrders, GeneratedClientIdsDifferAndACallersIdIsKept) {
    Fixture f;
    auto venue = f.Venue();
    for (int i = 1; i <= 3; ++i) {
        PushEchoedPlaced(*f.http, i, "NEW");
    }
    ASSERT_OK(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700")));
    ASSERT_OK(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700")));
    auto mine = Limit(types::Side::kBuy, "0.01", "700");
    mine.client_order_id = "my-own_1";
    ASSERT_OK(venue->PlaceOrder(mine));
    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 3u);
    const auto first = QueryValue(sent[0].raw_query, "newClientOrderId");
    const auto second = QueryValue(sent[1].raw_query, "newClientOrderId");
    EXPECT_NE(first, second);
    EXPECT_LE(first.size(), 36u);
    EXPECT_EQ(QueryValue(sent[2].raw_query, "newClientOrderId"), "my-own_1");

    mine.client_order_id = "not allowed!";
    auto bad = venue->PlaceOrder(mine);
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().category, types::ErrorCategory::kInvalidArgument);
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 3u);  // not sent
}

TEST(BinanceUSOrders, MapsMarketStopAndTimeInForce) {
    Fixture f;
    auto venue = f.Venue();
    for (int i = 1; i <= 4; ++i) {
        PushEchoedPlaced(*f.http, i, "NEW");
    }
    types::OrderRequest market;
    market.symbol = "ZEC/USDT";
    market.side = types::Side::kSell;
    market.type = types::OrderType::kMarket;
    market.quantity = D("0.01");
    ASSERT_OK(venue->PlaceOrder(market));

    types::OrderRequest stop = market;
    stop.type = types::OrderType::kStop;
    stop.stop_price = D("1200.004");
    ASSERT_OK(venue->PlaceOrder(stop));

    auto ioc = Limit(types::Side::kSell, "0.01", "1300.001");
    ioc.time_in_force = types::TimeInForce::kIoc;
    ASSERT_OK(venue->PlaceOrder(ioc));
    auto fok = ioc;
    fok.time_in_force = types::TimeInForce::kFok;
    ASSERT_OK(venue->PlaceOrder(fok));

    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 4u);
    EXPECT_EQ(QueryValue(sent[0].raw_query, "type"), "MARKET");
    EXPECT_EQ(QueryValue(sent[0].raw_query, "side"), "SELL");
    EXPECT_EQ(QueryValue(sent[0].raw_query, "timeInForce"), "");
    EXPECT_EQ(QueryValue(sent[0].raw_query, "price"), "");
    EXPECT_EQ(QueryValue(sent[1].raw_query, "type"), "STOP_LOSS");
    EXPECT_EQ(QueryValue(sent[1].raw_query, "stopPrice"), "1200.00");
    EXPECT_EQ(QueryValue(sent[1].raw_query, "timeInForce"), "");
    EXPECT_EQ(QueryValue(sent[2].raw_query, "timeInForce"), "IOC");
    EXPECT_EQ(QueryValue(sent[2].raw_query, "price"), "1300.01");  // sell: up
    EXPECT_EQ(QueryValue(sent[3].raw_query, "timeInForce"), "FOK");
}

TEST(BinanceUSOrders, RefusesWhatBinanceCannotTakeWithoutSendingIt) {
    Fixture f;
    auto venue = f.Venue();
    auto day = Limit(types::Side::kBuy, "0.01", "700");
    day.time_in_force = types::TimeInForce::kDay;
    EXPECT_EQ(venue->PlaceOrder(day).error().category,
              types::ErrorCategory::kUnsupported);

    types::OrderRequest stop;
    stop.symbol = "ZEC/USDT";
    stop.type = types::OrderType::kStop;
    stop.quantity = D("0.01");
    stop.stop_price = D("1200");
    stop.time_in_force = types::TimeInForce::kIoc;
    EXPECT_EQ(venue->PlaceOrder(stop).error().category,
              types::ErrorCategory::kUnsupported);

    // 0.001 at 700 is 0.70 USDT, under the 1 USDT minimum.
    auto small = venue->PlaceOrder(Limit(types::Side::kBuy, "0.001", "700"));
    ASSERT_FALSE(small.has_value());
    EXPECT_EQ(small.error().category, types::ErrorCategory::kRejected);
    EXPECT_NE(small.error().message.find("minimum"), std::string::npos);

    auto unknown = Limit(types::Side::kBuy, "1", "700");
    unknown.symbol = "DOGE/USDT";
    EXPECT_EQ(venue->PlaceOrder(unknown).error().category,
              types::ErrorCategory::kNotFound);

    EXPECT_TRUE(f.http->To("/api/v3/order").empty());
}

TEST(BinanceUSOrders, ARefusedOrderIsReportedAndNotLookedUp) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushStatus(
        "/api/v3/order", 400,
        "{\"code\":-2010,\"msg\":\"Account has insufficient balance for "
        "requested action.\"}");
    auto placed = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(placed.has_value());
    EXPECT_EQ(placed.error().category,
              types::ErrorCategory::kInsufficientFunds);
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 1u);  // no lookup
}

TEST(BinanceUSOrders, AnUnansweredOrderIsLookedUpNotSentAgain) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    PushLookup(*f.http, "ZECUSDT", 77, "NEW", "LIMIT", "BUY", "700.00",
               "0.010");
    auto ack = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->order_id, "77");
    EXPECT_EQ(ack->state, types::OrderState::kNew);

    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[0].method, net::HttpMethod::kPost);
    EXPECT_EQ(sent[1].method, net::HttpMethod::kGet);
    EXPECT_EQ(QueryValue(sent[1].raw_query, "origClientOrderId"),
              QueryValue(sent[0].raw_query, "newClientOrderId"));
    EXPECT_TRUE(f.sleeps.empty());  // found at the first look
}

TEST(BinanceUSOrders, AnUnansweredOrderThatCannotBeFoundIsAnError) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kServer, "HTTP 503").error());
    for (int i = 0; i < 2; ++i) {
        f.http->PushStatus(
            "/api/v3/order", 400,
            "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    }
    auto placed = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(placed.has_value());
    EXPECT_EQ(placed.error().category, types::ErrorCategory::kServer);
    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 3u);  // one POST, two lookups
    EXPECT_EQ(sent[0].method, net::HttpMethod::kPost);
    const auto client_id = QueryValue(sent[0].raw_query, "newClientOrderId");
    EXPECT_NE(placed.error().message.find(client_id), std::string::npos);
    EXPECT_EQ(f.sleeps.size(), 1u);  // a pause before the second look
}

TEST(BinanceUSOrders, A2xxOrderWhoseBodyFailsToParseIsLookedUpByClientId) {
    // Both a truncated 2xx body (kParse from BinanceUSApi) and valid JSON
    // missing fields (kParse from ParseOrder) may have placed the order.
    for (const char* bad_body : {"{\"orderId\":", "{}"}) {
        Fixture f;
        auto venue = f.Venue();
        f.http->Push("/api/v3/order", bad_body);
        PushLookup(*f.http, "ZECUSDT", 88, "NEW", "LIMIT", "BUY", "700.00",
                   "0.010");
        auto ack = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
        ASSERT_TRUE(ack.has_value())
            << bad_body << ": " << ack.error().ToString();
        EXPECT_EQ(ack->order_id, "88");
        const auto sent = f.http->To("/api/v3/order");
        ASSERT_EQ(sent.size(), 2u);
        EXPECT_EQ(sent[0].method, net::HttpMethod::kPost);
        EXPECT_EQ(sent[1].method, net::HttpMethod::kGet);
        EXPECT_EQ(QueryValue(sent[1].raw_query, "origClientOrderId"),
                  QueryValue(sent[0].raw_query, "newClientOrderId"));
    }

    // If neither lookup finds it, the error carries the "may still appear"
    // note and still counts as MayHaveTakenEffect.
    Fixture miss;
    auto venue = miss.Venue();
    miss.http->Push("/api/v3/order", "{}");
    for (int i = 0; i < 2; ++i) {
        miss.http->PushStatus(
            "/api/v3/order", 400,
            "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    }
    auto failed = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(failed.has_value());
    EXPECT_TRUE(failed.error().MayHaveTakenEffect());
    EXPECT_NE(failed.error().message.find("may still appear"),
              std::string::npos);
    EXPECT_EQ(miss.sleeps.size(), 1u);

    // A 2xx response whose symbol fails FromBinanceUSSymbol (kInvalidArgument
    // inside ParseOrder) still surfaces as kParse / MayHaveTakenEffect when
    // client-ID lookups miss.
    Fixture bad_sym;
    auto sym_venue = bad_sym.Venue();
    bad_sym.http->Push("/api/v3/order", Order("BAD", 99, "NEW", "LIMIT", "BUY",
                                              "700.00", "0.010", "0", "0"));
    for (int i = 0; i < 2; ++i) {
        bad_sym.http->PushStatus(
            "/api/v3/order", 400,
            "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    }
    auto bad_sym_res =
        sym_venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(bad_sym_res.has_value());
    EXPECT_EQ(bad_sym_res.error().category, types::ErrorCategory::kParse);
    EXPECT_TRUE(bad_sym_res.error().MayHaveTakenEffect());
}

types::OcoRequest SellOco(const char* qty, const char* limit,
                          const char* stop) {
    types::OcoRequest r;
    r.symbol = "ZEC/USDT";
    r.side = types::Side::kSell;
    r.quantity = D(qty);
    r.limit_price = D(limit);
    r.stop_price = D(stop);
    return r;
}

TEST(BinanceUSOrders, PlacesAnOcoWithBothLegsRounded) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushBodyFn("/api/v3/order/oco", [](const net::HttpRequest& r) {
        const auto& q = r.raw_query;
        return "{\"orderListId\":3,\"contingencyType\":\"OCO\","
               "\"transactionTime\":1700000000123,\"orderReports\":[" +
               Order("ZECUSDT", 11, "NEW", "STOP_LOSS", "SELL", "0.00", "0.010",
                     "0", "0", "650.00", QueryValue(q, "stopClientOrderId")) +
               "," +
               Order("ZECUSDT", 12, "NEW", "LIMIT_MAKER", "SELL", "750.01",
                     "0.010", "0", "0", "0.00000000",
                     QueryValue(q, "limitClientOrderId")) +
               "]}";
    });
    auto ack = venue->PlaceOco(SellOco("0.0105", "750.001", "650"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->limit.order_id, "12");
    EXPECT_EQ(ack->stop.order_id, "11");
    EXPECT_EQ(ack->limit.state, types::OrderState::kNew);
    EXPECT_EQ(ack->stop.time, types::FromEpochMillis(1700000000123));

    const auto sent = f.http->To("/api/v3/order/oco");
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].method, net::HttpMethod::kPost);
    const auto& q = sent[0].raw_query;
    EXPECT_EQ(QueryValue(q, "symbol"), "ZECUSDT");
    EXPECT_EQ(QueryValue(q, "side"), "SELL");
    EXPECT_EQ(QueryValue(q, "quantity"), "0.010");  // down to the lot
    EXPECT_EQ(QueryValue(q, "price"), "750.01");    // a sell limit rounds up
    EXPECT_EQ(QueryValue(q, "stopPrice"), "650.00");
    const auto list = QueryValue(q, "listClientOrderId");
    const auto limit = QueryValue(q, "limitClientOrderId");
    const auto stop = QueryValue(q, "stopClientOrderId");
    EXPECT_EQ(list.rfind("kst-", 0), 0u);
    EXPECT_NE(list, limit);
    EXPECT_NE(limit, stop);
    // Both legs' symbols are remembered: a cancel goes straight to it.
    f.http->Push("/api/v3/order",
                 Order("ZECUSDT", 11, "CANCELED", "STOP_LOSS", "SELL", "0.00",
                       "0.010", "0", "0", "650.00"));
    EXPECT_EQ(venue->CancelOrder("11"), CancelOutcome::kCancelled);
}

TEST(BinanceUSOrders, ParsesOrderListIdIntoOcoIdAndRejectsInvalidListIds) {
    Fixture f;
    auto venue = f.Venue();
    const auto with_list = [](std::string json_str,
                              const std::string& list_field) {
        json_str.pop_back();
        return json_str + "," + list_field + "}";
    };
    f.http->Push(
        "/api/v3/openOrders",
        "[" +
            with_list(Order("ZECUSDT", 11, "NEW", "STOP_LOSS", "SELL", "0.00",
                            "0.010", "0", "0", "650.00"),
                      "\"orderListId\":3") +
            "," +
            with_list(Order("ZECUSDT", 12, "NEW", "LIMIT_MAKER", "SELL",
                            "750.00", "0.010", "0", "0"),
                      "\"orderListId\":3") +
            "," +
            with_list(Order("ZECUSDT", 13, "NEW", "LIMIT", "BUY", "600.00",
                            "0.010", "0", "0"),
                      "\"orderListId\":-1") +
            "]");
    auto open = venue->GetOpenOrders();
    ASSERT_OK(open);
    ASSERT_EQ(open->size(), 3u);
    EXPECT_EQ((*open)[0].oco_id, "3");
    EXPECT_EQ((*open)[1].oco_id, "3");
    EXPECT_TRUE((*open)[2].oco_id.empty());

    // Invalid orderListId (< -1 or non-integer) fails with kParse.
    f.http->Push(
        "/api/v3/openOrders",
        "[" +
            with_list(Order("ZECUSDT", 14, "NEW", "LIMIT", "BUY", "600.00",
                            "0.010", "0", "0"),
                      "\"orderListId\":-2") +
            "]");
    auto bad_neg = venue->GetOpenOrders();
    ASSERT_FALSE(bad_neg);
    EXPECT_EQ(bad_neg.error().category, types::ErrorCategory::kParse);

    f.http->Push(
        "/api/v3/openOrders",
        "[" +
            with_list(Order("ZECUSDT", 15, "NEW", "LIMIT", "BUY", "600.00",
                            "0.010", "0", "0"),
                      "\"orderListId\":\"three\"") +
            "]");
    auto bad_str = venue->GetOpenOrders();
    ASSERT_FALSE(bad_str);
    EXPECT_EQ(bad_str.error().category, types::ErrorCategory::kParse);

    // PlaceOco where legs report distinct orderListIds fails with AckMismatch
    // and cancels both active legs.
    f.http->PushBodyFn("/api/v3/order/oco", [&](const net::HttpRequest& r) {
        const auto& q = r.raw_query;
        return "{\"orderListId\":3,\"contingencyType\":\"OCO\","
               "\"transactionTime\":1700000000123,\"orderReports\":[" +
               with_list(
                   Order("ZECUSDT", 21, "NEW", "STOP_LOSS", "SELL", "0.00",
                         "0.010", "0", "0", "650.00",
                         QueryValue(q, "stopClientOrderId")),
                   "\"orderListId\":3") +
               "," +
               with_list(
                   Order("ZECUSDT", 22, "NEW", "LIMIT_MAKER", "SELL", "750.00",
                         "0.010", "0", "0", "0.00000000",
                         QueryValue(q, "limitClientOrderId")),
                   "\"orderListId\":4") +
               "]}";
    });
    f.http->Push("/api/v3/order", "{}");
    f.http->Push("/api/v3/order", "{}");
    auto split_list = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_FALSE(split_list);
    EXPECT_TRUE(IsAckMismatch(split_list.error()));
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 2u);

    // Half-unlinked OCO (one leg has orderListId 3, the other -1) also fails
    // with AckMismatch and cancels both active legs.
    f.http->PushBodyFn("/api/v3/order/oco", [&](const net::HttpRequest& r) {
        const auto& q = r.raw_query;
        return "{\"orderListId\":3,\"contingencyType\":\"OCO\","
               "\"transactionTime\":1700000000123,\"orderReports\":[" +
               with_list(
                   Order("ZECUSDT", 23, "NEW", "STOP_LOSS", "SELL", "0.00",
                         "0.010", "0", "0", "650.00",
                         QueryValue(q, "stopClientOrderId")),
                   "\"orderListId\":3") +
               "," +
               with_list(
                   Order("ZECUSDT", 24, "NEW", "LIMIT_MAKER", "SELL", "750.00",
                         "0.010", "0", "0", "0.00000000",
                         QueryValue(q, "limitClientOrderId")),
                   "\"orderListId\":-1") +
               "]}";
    });
    f.http->Push("/api/v3/order", "{}");
    f.http->Push("/api/v3/order", "{}");
    auto half_list = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_FALSE(half_list);
    EXPECT_TRUE(IsAckMismatch(half_list.error()));
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 4u);
}

TEST(BinanceUSOrders, AnUnansweredOcoIsLookedUpByItsLegs) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushError(
        "/api/v3/order/oco",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    PushLookup(*f.http, "ZECUSDT", 12, "NEW", "LIMIT_MAKER", "SELL", "750.00",
               "0.010");
    PushLookup(*f.http, "ZECUSDT", 11, "NEW", "STOP_LOSS", "SELL", "0.00",
               "0.010", "650.00");
    auto ack = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->limit.order_id, "12");
    EXPECT_EQ(ack->stop.order_id, "11");
    const auto placed = f.http->To("/api/v3/order/oco");
    ASSERT_EQ(placed.size(), 1u);  // never sent twice
    const auto looked = f.http->To("/api/v3/order");
    ASSERT_EQ(looked.size(), 2u);
    EXPECT_EQ(looked[0].method, net::HttpMethod::kGet);
    EXPECT_EQ(QueryValue(looked[0].raw_query, "origClientOrderId"),
              QueryValue(placed[0].raw_query, "limitClientOrderId"));
    EXPECT_EQ(QueryValue(looked[1].raw_query, "origClientOrderId"),
              QueryValue(placed[0].raw_query, "stopClientOrderId"));
}

TEST(BinanceUSOrders, AnUnansweredOcoLooksAgainForALegNotFoundYet) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushError(
        "/api/v3/order/oco",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    PushLookup(*f.http, "ZECUSDT", 12, "NEW", "LIMIT_MAKER", "SELL", "750.00",
               "0.010");
    f.http->PushStatus("/api/v3/order", 400,
                       "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    PushLookup(*f.http, "ZECUSDT", 11, "NEW", "STOP_LOSS", "SELL", "0.00",
               "0.010", "650.00");
    auto ack = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->stop.order_id, "11");
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 3u);  // limit, stop twice
    EXPECT_EQ(f.sleeps.size(), 1u);
}

TEST(BinanceUSOrders, AnOcoWithOneLegFoundSaysThePairExists) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushError(
        "/api/v3/order/oco",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    f.http->Push("/api/v3/order", Order("ZECUSDT", 12, "NEW", "LIMIT_MAKER",
                                        "SELL", "750.00", "0.010", "0", "0"));
    for (int i = 0; i < 2; ++i) {
        f.http->PushStatus(
            "/api/v3/order", 400,
            "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    }
    f.http->Push("/api/v3/orderList", "{\"orderListId\":3}");
    auto ack = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_FALSE(ack.has_value());
    EXPECT_EQ(ack.error().category, types::ErrorCategory::kTimeout);
    EXPECT_NE(ack.error().message.find("was placed: its limit 12 rests"),
              std::string::npos);
    EXPECT_NE(ack.error().message.find("it was cancelled"), std::string::npos);
    // Untrackable, so taken down by its list ID.
    const auto cancels = f.http->To("/api/v3/orderList");
    ASSERT_EQ(cancels.size(), 1u);
    EXPECT_EQ(cancels[0].method, net::HttpMethod::kDelete);
    EXPECT_EQ(QueryValue(cancels[0].raw_query, "listClientOrderId"),
              QueryValue(f.http->To("/api/v3/order/oco")[0].raw_query,
                         "listClientOrderId"));
}

TEST(BinanceUSOrders, APlacedOcoWhoseLegsCannotBeReadIsCancelled) {
    Fixture f;
    auto venue = f.Venue();
    f.http->Push("/api/v3/order/oco", "{\"orderListId\":3}");
    for (int i = 0; i < 2; ++i) {
        f.http->PushStatus(
            "/api/v3/order", 400,
            "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    }
    f.http->Push("/api/v3/orderList", "{\"orderListId\":3}");
    auto ack = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_FALSE(ack.has_value());
    EXPECT_EQ(ack.error().category, types::ErrorCategory::kServer);
    EXPECT_EQ(f.http->To("/api/v3/orderList").size(), 1u);
}

// A 2xx whose reports leave out a leg: only that leg is looked up, and
// again after a pause if it does not show at once, rather than the pair
// being cancelled.
TEST(BinanceUSOrders, APlacedOcoLooksAgainForALegItsAnswerLeftOut) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushBodyFn("/api/v3/order/oco", [](const net::HttpRequest& r) {
        return "{\"orderListId\":3,\"transactionTime\":1700000000123,"
               "\"orderReports\":[" +
               Order("ZECUSDT", 12, "NEW", "LIMIT_MAKER", "SELL", "750.00",
                     "0.010", "0", "0", "0.00000000",
                     QueryValue(r.raw_query, "limitClientOrderId")) +
               "]}";
    });
    f.http->PushStatus("/api/v3/order", 400,
                       "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    PushLookup(*f.http, "ZECUSDT", 11, "NEW", "STOP_LOSS", "SELL", "0.00",
               "0.010", "650.00");
    auto ack = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->limit.order_id, "12");
    EXPECT_EQ(ack->stop.order_id, "11");
    const auto looked = f.http->To("/api/v3/order");
    ASSERT_EQ(looked.size(), 2u);  // the stop, twice; not the limit
    EXPECT_EQ(QueryValue(looked[0].raw_query, "origClientOrderId"),
              QueryValue(f.http->To("/api/v3/order/oco")[0].raw_query,
                         "stopClientOrderId"));
    EXPECT_EQ(f.sleeps.size(), 1u);
    EXPECT_TRUE(f.http->To("/api/v3/orderList").empty());  // not cancelled
}

TEST(BinanceUSOrders, A2xxOcoAndCancelWithTruncatedBodiesLookUpState) {
    Fixture f;
    auto venue = f.Venue();
    f.http->Push("/api/v3/order/oco", "{\"orderListId\":");
    PushLookup(*f.http, "ZECUSDT", 12, "NEW", "LIMIT_MAKER", "SELL", "750.00",
               "0.010");
    PushLookup(*f.http, "ZECUSDT", 11, "NEW", "STOP_LOSS", "SELL", "0.00",
               "0.010", "650.00");
    auto ack = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_OK(ack);
    EXPECT_EQ(ack->limit.order_id, "12");
    EXPECT_EQ(ack->stop.order_id, "11");

    // Truncated 2xx on DELETE /api/v3/order queries GetOrder instead of
    // returning a bare kParse failure.
    f.http->Push("/api/v3/order", "{");
    f.http->Push("/api/v3/order",
                 Order("ZECUSDT", 11, "CANCELED", "STOP_LOSS", "SELL", "0.00",
                       "0.010", "0", "0", "650.00"));
    auto cancelled = venue->CancelOrder("11");
    ASSERT_OK(cancelled);
    EXPECT_EQ(*cancelled, CancelOutcome::kCancelled);

    // Truncated 2xx on DELETE when GetOrder shows the order is still open
    // returns the parse failure (which still counts as MayHaveTakenEffect).
    f.http->Push("/api/v3/order", "{");
    f.http->Push("/api/v3/order", Order("ZECUSDT", 12, "NEW", "LIMIT_MAKER",
                                        "SELL", "750.00", "0.010", "0", "0"));
    auto still_open = venue->CancelOrder("12");
    ASSERT_FALSE(still_open.has_value());
    EXPECT_TRUE(still_open.error().MayHaveTakenEffect());

    // Truncated 2xx OCO where both leg lookups miss across both passes reports
    // "may still appear" and MayHaveTakenEffect.
    Fixture miss;
    auto miss_venue = miss.Venue();
    miss.http->Push("/api/v3/order/oco", "{\"orderListId\":");
    for (int i = 0; i < 4; ++i) {
        miss.http->PushStatus(
            "/api/v3/order", 400,
            "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    }
    auto missed_oco = miss_venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_FALSE(missed_oco.has_value());
    EXPECT_TRUE(missed_oco.error().MayHaveTakenEffect());
    EXPECT_NE(missed_oco.error().message.find("may still appear"),
              std::string::npos);
    EXPECT_EQ(miss.sleeps.size(), 1u);
}

TEST(BinanceUSOrders, ARefusedOcoIsReportedAndNothingIsSentForBadPrices) {
    Fixture f;
    auto venue = f.Venue();
    auto backwards = venue->PlaceOco(SellOco("0.01", "650", "750"));
    ASSERT_FALSE(backwards.has_value());
    EXPECT_EQ(backwards.error().category,
              types::ErrorCategory::kInvalidArgument);
    EXPECT_TRUE(f.http->To("/api/v3/order/oco").empty());
    f.http->PushStatus(
        "/api/v3/order/oco", 400,
        "{\"code\":-2010,\"msg\":\"Order would immediately match and "
        "take.\"}");
    auto refused = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_FALSE(refused.has_value());
    EXPECT_TRUE(f.http->To("/api/v3/order").empty());  // not looked up
}

TEST(BinanceUSOrders, TestOrderGoesOnlyToTheTestEndpoint) {
    Fixture f;
    auto venue = f.Venue();
    f.http->Push("/api/v3/order/test", "{}");
    ASSERT_OK(venue->TestOrder(Limit(types::Side::kBuy, "0.002", "700")));
    const auto sent = f.http->To("/api/v3/order/test");
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0].method, net::HttpMethod::kPost);
    EXPECT_EQ(QueryValue(sent[0].raw_query, "price"), "700.00");
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 0u);

    f.http->PushStatus("/api/v3/order/test", 400,
                       "{\"code\":-1013,\"msg\":\"Filter failure: "
                       "PERCENT_PRICE_BY_SIDE\"}");
    auto refused = venue->TestOrder(Limit(types::Side::kBuy, "0.002", "700"));
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().category, types::ErrorCategory::kRejected);
}

TEST(BinanceUSOrders, CancelsARememberedOrderOnItsSymbol) {
    Fixture f;
    auto venue = f.Venue();
    PushEchoedPlaced(*f.http, 42, "NEW");
    ASSERT_OK(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700")));
    f.http->Push("/api/v3/order", Order("ZECUSDT", 42, "CANCELED", "LIMIT",
                                        "BUY", "700.00", "0.010", "0", "0"));
    auto outcome = venue->CancelOrder("42");
    ASSERT_OK(outcome);
    EXPECT_EQ(*outcome, CancelOutcome::kCancelled);
    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[1].method, net::HttpMethod::kDelete);
    EXPECT_EQ(QueryValue(sent[1].raw_query, "symbol"), "ZECUSDT");
    EXPECT_EQ(QueryValue(sent[1].raw_query, "orderId"), "42");
}

TEST(BinanceUSOrders, ACancelThatComesTooLateSaysWhatHappened) {
    const std::pair<const char*, CancelOutcome> cases[] = {
        {"FILLED", CancelOutcome::kAlreadyFilled},
        {"CANCELED", CancelOutcome::kAlreadyClosed},
        {"EXPIRED", CancelOutcome::kAlreadyClosed}};
    for (const auto& [status, expected] : cases) {
        Fixture f;
        auto venue = f.Venue();
        PushEchoedPlaced(*f.http, 42, "NEW");
        ASSERT_OK(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700")));
        f.http->PushStatus("/api/v3/order", 400,
                           "{\"code\":-2011,\"msg\":\"Unknown order sent.\"}");
        f.http->Push("/api/v3/order",
                     Order("ZECUSDT", 42, status, "LIMIT", "BUY", "700.00",
                           "0.010", "0.010", "7.00"));
        auto outcome = venue->CancelOrder("42");
        ASSERT_OK(outcome);
        EXPECT_EQ(*outcome, expected) << status;
    }
}

TEST(BinanceUSOrders, CancellingAnOrderNobodyKnowsIsNotFound) {
    Fixture f;
    auto venue = f.Venue();
    // Not remembered: the symbol is looked for first, and it is on none.
    f.http->PushStatus("/api/v3/order", 400,
                       "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    auto outcome = venue->CancelOrder("999");
    ASSERT_FALSE(outcome.has_value());
    EXPECT_EQ(outcome.error().category, types::ErrorCategory::kNotFound);
    for (const auto& r : f.http->To("/api/v3/order")) {
        EXPECT_EQ(r.method, net::HttpMethod::kGet);  // no DELETE was sent
    }
}

TEST(BinanceUSOrders, CancelsAnOrderPlacedBeforeThisProcessStarted) {
    Fixture f;
    auto venue = f.Venue({"BTC/USDT", "ZEC/USDT"});
    f.http->PushStatus("/api/v3/order", 400,
                       "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    f.http->Push("/api/v3/order", Order("ZECUSDT", 5, "NEW", "LIMIT", "BUY",
                                        "700.00", "0.010", "0", "0"));
    f.http->Push("/api/v3/order", Order("ZECUSDT", 5, "CANCELED", "LIMIT",
                                        "BUY", "700.00", "0.010", "0", "0"));
    auto outcome = venue->CancelOrder("5");
    ASSERT_OK(outcome);
    EXPECT_EQ(*outcome, CancelOutcome::kCancelled);
    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(sent[2].method, net::HttpMethod::kDelete);
    EXPECT_EQ(QueryValue(sent[2].raw_query, "symbol"), "ZECUSDT");
}

TEST(BinanceUSOrders, CancelAllCoversEverySymbol) {
    Fixture f;
    auto venue = f.Venue({"BTC/USDT", "ZEC/USDT"});
    // BTC/USDT has nothing open: Binance answers -2011.
    f.http->PushStatus("/api/v3/openOrders", 400,
                       "{\"code\":-2011,\"msg\":\"Unknown order sent.\"}");
    f.http->Push("/api/v3/openOrders",
                 "[" +
                     Order("ZECUSDT", 1, "CANCELED", "LIMIT", "BUY", "700.00",
                           "0.010", "0", "0") +
                     "," +
                     Order("ZECUSDT", 2, "CANCELED", "LIMIT", "SELL", "1500.00",
                           "0.010", "0", "0") +
                     "]");
    auto cancelled = venue->CancelAll();
    ASSERT_OK(cancelled);
    EXPECT_EQ(*cancelled, (std::vector<std::string>{"1", "2"}));
    const auto sent = f.http->To("/api/v3/openOrders");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[0].method, net::HttpMethod::kDelete);
    EXPECT_EQ(QueryValue(sent[0].raw_query, "symbol"), "BTCUSDT");
}

TEST(BinanceUSOrders, AFailedLookupAfterAnUnansweredOrderSaysSo) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    // The lookup is a read, so it is retried; every attempt fails.
    for (int i = 0; i < 5; ++i) {
        f.http->PushError(
            "/api/v3/order",
            types::MakeError(types::ErrorCategory::kNetwork, "reset").error());
    }
    auto placed = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(placed.has_value());
    EXPECT_EQ(placed.error().category, types::ErrorCategory::kTimeout);
    EXPECT_NE(placed.error().message.find("could not be looked up"),
              std::string::npos);
    EXPECT_EQ(placed.error().message.find("was not found"), std::string::npos);
    std::size_t posts = 0;
    for (const auto& r : f.http->To("/api/v3/order")) {
        posts += r.method == net::HttpMethod::kPost;
    }
    EXPECT_EQ(posts, 1u);  // never sent again
}

TEST(BinanceUSOrders, AnUnansweredCancelOfAnOrderStillOpenIsAnError) {
    Fixture f;
    auto venue = f.Venue();
    PushEchoedPlaced(*f.http, 42, "NEW");
    ASSERT_OK(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700")));
    f.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    f.http->Push("/api/v3/order", Order("ZECUSDT", 42, "NEW", "LIMIT", "BUY",
                                        "700.00", "0.010", "0", "0"));
    auto outcome = venue->CancelOrder("42");
    ASSERT_FALSE(outcome.has_value());  // still working: the caller retries
    EXPECT_EQ(outcome.error().category, types::ErrorCategory::kTimeout);
}

TEST(BinanceUSOrders, CancelAllCarriesOnPastAFailingSymbol) {
    Fixture f;
    auto venue = f.Venue({"BTC/USDT", "ZEC/USDT"});
    f.http->PushStatus("/api/v3/openOrders", 503, "busy");
    f.http->Push("/api/v3/openOrders",
                 "[" +
                     Order("ZECUSDT", 1, "CANCELED", "LIMIT", "BUY", "700.00",
                           "0.010", "0", "0") +
                     "," +
                     Order("ZECUSDT", 2, "CANCELED", "LIMIT", "SELL", "1500.00",
                           "0.010", "0", "0") +
                     "]");
    auto cancelled = venue->CancelAll();
    ASSERT_FALSE(cancelled.has_value());
    EXPECT_EQ(cancelled.error().category, types::ErrorCategory::kServer);
    const auto& message = cancelled.error().message;
    EXPECT_NE(message.find("BTC/USDT"), std::string::npos);
    EXPECT_NE(message.find("cancelled 2 order(s)"), std::string::npos);
    EXPECT_NE(message.find(" 1 2"), std::string::npos);
    EXPECT_EQ(f.http->To("/api/v3/openOrders").size(), 2u);  // ZEC still tried
}

TEST(BinanceUSOrders, ABalanceRefusalInOtherWordsIsStillInsufficientFunds) {
    Fixture f;
    auto venue = f.Venue();
    f.http->PushStatus("/api/v3/order", 400,
                       "{\"code\":-2010,\"msg\":\"Insufficient Balance.\"}");
    f.http->PushStatus(
        "/api/v3/order", 400,
        "{\"code\":-2010,\"msg\":\"Order would immediately match and take.\"}");
    EXPECT_EQ(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"))
                  .error()
                  .category,
              types::ErrorCategory::kInsufficientFunds);
    EXPECT_EQ(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"))
                  .error()
                  .category,
              types::ErrorCategory::kWouldTake);
}

TEST(BinanceUSOrders, APostOnlyOrderIsALimitMakerWithNoTimeInForce) {
    Fixture f;
    auto venue = f.Venue();
    PushEchoedPlaced(*f.http, 43, "NEW");
    auto request = Limit(types::Side::kSell, "0.004", "1300.004");
    request.post_only = true;
    ASSERT_OK(venue->PlaceOrder(request));
    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 1u);
    const auto& q = sent[0].raw_query;
    EXPECT_EQ(QueryValue(q, "type"), "LIMIT_MAKER");
    EXPECT_EQ(QueryValue(q, "timeInForce"), "");
    EXPECT_EQ(QueryValue(q, "price"), "1300.01");  // a sell rounds up

    // Only a GTC limit can be post-only; refused before anything is sent.
    request.time_in_force = types::TimeInForce::kIoc;
    EXPECT_EQ(venue->PlaceOrder(request).error().category,
              types::ErrorCategory::kInvalidArgument);
    request.time_in_force = types::TimeInForce::kGtc;
    request.type = types::OrderType::kMarket;
    EXPECT_EQ(venue->PlaceOrder(request).error().category,
              types::ErrorCategory::kInvalidArgument);
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 1u);
}

TEST(BinanceUSOrders, NewOrdersAreHeldToTheOrderRate) {
    Fixture f;
    auto venue = [&] {
        f.http->Push("/api/v3/time",
                     "{\"serverTime\":" + std::to_string(kNowMs) + "}");
        BinanceUSApi::Options options;
        options.clock = [&f] { return f.now; };
        options.sleeper = [](std::chrono::milliseconds) {};
        options.weight_per_second = 100000;
        options.weight_burst = 100000;
        options.orders_per_second = 20;  // one every 50 ms after the first
        options.order_burst = 1;
        return std::make_unique<BinanceUSTradingVenue>(
            config::BinanceUSCredentials{"key", "secret"},
            std::make_shared<RulesSource>(),
            std::vector<types::Symbol>{"ZEC/USDT"}, f.http, options);
    }();
    for (int i = 1; i <= 3; ++i) {
        PushEchoedPlaced(*f.http, i, "NEW");
    }
    const auto start = std::chrono::steady_clock::now();
    for (int i = 0; i < 3; ++i) {
        ASSERT_OK(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700")));
    }
    // Two waits of 50 ms; a little slack for the clock's granularity.
    EXPECT_GE(std::chrono::steady_clock::now() - start, 90ms);
}

TEST(BinanceUSOrders,
     RejectsMismatchedAcknowledgementsAndCancelsActiveOrders) {
    kestrel::testing::ErrorLines errors;
    Fixture f;
    auto venue = f.Venue({"ZEC/USDT", "BTC/USDT"});
    EXPECT_TRUE(venue->HasSharedAccountFills());
    EXPECT_EQ(venue->ClientOrderIdPrefix().rfind("kst-", 0), 0u);

    // 1. Direct 2xx with wrong symbol: logs error, cancels on the echoed
    // symbol (BTCUSDT), and returns AckMismatchError.
    f.http->PushBodyFn("/api/v3/order", [](const net::HttpRequest& r) {
        return Placed(901, QueryValue(r.raw_query, "newClientOrderId"), "NEW",
                      "0", "0", "BTCUSDT", "BUY", "0.010");
    });
    f.http->Push("/api/v3/order", Order("BTCUSDT", 901, "CANCELED", "LIMIT",
                                        "BUY", "700.00", "0.010", "0", "0"));
    auto wrong_sym = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(wrong_sym);
    EXPECT_TRUE(IsAckMismatch(wrong_sym.error()));
    const auto sym_reqs = f.http->To("/api/v3/order");
    ASSERT_EQ(sym_reqs.size(), 2u);
    EXPECT_EQ(sym_reqs[1].method, net::HttpMethod::kDelete);
    EXPECT_EQ(QueryValue(sym_reqs[1].raw_query, "symbol"), "BTCUSDT");
    EXPECT_EQ(QueryValue(sym_reqs[1].raw_query, "orderId"), "901");

    // 2. Direct 2xx with wrong side, wrong quantity, and wrong clientOrderId.
    f.http->PushBodyFn("/api/v3/order", [](const net::HttpRequest& r) {
        return Placed(902, QueryValue(r.raw_query, "newClientOrderId"), "NEW",
                      "0", "0", "ZECUSDT", "SELL", "0.010");
    });
    f.http->Push("/api/v3/order", Order("ZECUSDT", 902, "CANCELED", "LIMIT",
                                        "SELL", "700.00", "0.010", "0", "0"));
    auto wrong_side =
        venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(wrong_side);
    EXPECT_TRUE(IsAckMismatch(wrong_side.error()));

    f.http->PushBodyFn("/api/v3/order", [](const net::HttpRequest& r) {
        return Placed(903, QueryValue(r.raw_query, "newClientOrderId"), "NEW",
                      "0", "0", "ZECUSDT", "BUY", "0.050");
    });
    f.http->Push("/api/v3/order", Order("ZECUSDT", 903, "CANCELED", "LIMIT",
                                        "BUY", "700.00", "0.050", "0", "0"));
    auto wrong_qty = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(wrong_qty);
    EXPECT_TRUE(IsAckMismatch(wrong_qty.error()));

    f.http->Push("/api/v3/order",
                 Placed(904, "wrong-client-id", "FILLED", "0.010", "7.00"));
    auto wrong_cid = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(wrong_cid);
    EXPECT_TRUE(IsAckMismatch(wrong_cid.error()));

    // 3. LookUpPlaced recovery returning wrong quantity also fails and cancels.
    f.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    PushLookup(*f.http, "ZECUSDT", 905, "NEW", "LIMIT", "BUY", "700.00",
               "0.020");
    f.http->Push("/api/v3/order", Order("ZECUSDT", 905, "CANCELED", "LIMIT",
                                        "BUY", "700.00", "0.020", "0", "0"));
    auto bad_lookup =
        venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(bad_lookup);
    EXPECT_TRUE(IsAckMismatch(bad_lookup.error()));

    // 4. Non-positive orderId in 2xx response with missing lookup returns
    // AckMismatchError.
    f.http->Push("/api/v3/order", Placed(0, "any", "NEW"));
    for (int i = 0; i < 2; ++i) {
        f.http->PushStatus(
            "/api/v3/order", 400,
            "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    }
    auto zero_id = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(zero_id);
    EXPECT_TRUE(IsAckMismatch(zero_id.error()));

    // 5. OCO leg mismatch cancels active legs and returns AckMismatchError.
    f.http->PushBodyFn("/api/v3/order/oco", [](const net::HttpRequest& r) {
        const auto& q = r.raw_query;
        return "{\"orderListId\":9,\"contingencyType\":\"OCO\","
               "\"transactionTime\":1700000000123,\"orderReports\":[" +
               Order("ZECUSDT", 911, "NEW", "STOP_LOSS", "SELL", "0.00",
                     "0.010", "0", "0", "650.00",
                     QueryValue(q, "stopClientOrderId")) +
               "," +
               Order("ZECUSDT", 912, "NEW", "LIMIT_MAKER", "SELL", "750.00",
                     "0.090", "0", "0", "0.00000000",
                     QueryValue(q, "limitClientOrderId")) +
               "]}";
    });
    f.http->Push("/api/v3/order", Order("ZECUSDT", 912, "CANCELED", "LIMIT",
                                        "SELL", "750.00", "0.090", "0", "0"));
    f.http->Push("/api/v3/order",
                 Order("ZECUSDT", 911, "CANCELED", "STOP_LOSS", "SELL", "0.00",
                       "0.010", "0", "0", "650.00"));
    auto bad_oco = venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_FALSE(bad_oco);
    EXPECT_TRUE(IsAckMismatch(bad_oco.error()));
    EXPECT_GE(errors.Count("acknowledgement mismatch"), 6u);
}

TEST(BinanceUSOrders, SkipsImpossibleTradesOnceAndRejectsImpossibleOrders) {
    kestrel::testing::ErrorLines errors;
    kestrel::testing::Notices notices;
    Fixture f;
    auto venue = f.Venue();
    const auto since = types::FromEpochMillis(kNowMs - 1000);

    // One batch mixing valid fills before & after 7 impossible trade rows:
    // GetFills skips only the bad rows, logs/notices once per bad fill ID, and
    // delivers the valid fills on both the first and second poll.
    const std::string mixed =
        "[" +
        Trade("10", "101", kNowMs - 500, true, false, "100", "0.02", "0") +
        "," + Trade("11", "102", kNowMs - 400, true, false, "0", "0.01", "0") +
        "," +
        Trade("12", "103", kNowMs - 350, true, false, "-100", "0.01", "0") +
        "," + Trade("13", "104", kNowMs - 300, true, false, "100", "0", "0") +
        "," +
        Trade("14", "105", kNowMs - 250, true, false, "100", "-0.01", "0") +
        "," +
        Trade("15", "106", kNowMs - 200, true, false, "100", "0.01", "-0.001") +
        "," +
        Trade("-1", "107", kNowMs - 150, true, false, "100", "0.01", "0") +
        "," + Trade("16", "0", kNowMs - 100, true, false, "100", "0.01", "0") +
        "," + Trade("17", "108", kNowMs, false, true, "105", "0.03", "0.01") +
        "]";

    f.http->Push("/api/v3/myTrades", mixed);
    auto poll1 = venue->GetFills(since);
    ASSERT_OK(poll1);
    ASSERT_EQ(poll1->size(), 2u);
    EXPECT_EQ((*poll1)[0].fill_id, "ZECUSDT:10");
    EXPECT_EQ((*poll1)[1].fill_id, "ZECUSDT:17");
    EXPECT_EQ(errors.Count("skipping impossible fill"), 7u);
    EXPECT_EQ(notices.Count("skipping impossible fill"), 7u);

    // Second poll over the same window does NOT spam duplicate errors/notices.
    f.http->Push("/api/v3/myTrades", mixed);
    auto poll2 = venue->GetFills(since);
    ASSERT_OK(poll2);
    ASSERT_EQ(poll2->size(), 2u);
    EXPECT_EQ((*poll2)[0].fill_id, "ZECUSDT:10");
    EXPECT_EQ((*poll2)[1].fill_id, "ZECUSDT:17");
    EXPECT_EQ(errors.Count("skipping impossible fill"), 7u);
    EXPECT_EQ(notices.Count("skipping impossible fill"), 7u);

    for (const std::string& bad_order : {
             Order("ZECUSDT", 0, "NEW", "LIMIT", "BUY", "700", "0.010", "0",
                   "0"),
             Order("ZECUSDT", 1, "NEW", "LIMIT", "BUY", "700", "0", "0", "0"),
             Order("ZECUSDT", 1, "NEW", "LIMIT", "BUY", "700", "-0.010", "0",
                   "0"),
             Order("ZECUSDT", 1, "NEW", "LIMIT", "BUY", "700", "0.010",
                   "-0.001", "0"),
             Order("ZECUSDT", 1, "NEW", "LIMIT", "BUY", "-700", "0.010", "0",
                   "0"),
         }) {
        f.http->Push("/api/v3/openOrders", "[" + bad_order + "]");
        auto open = venue->GetOpenOrders();
        ASSERT_FALSE(open) << bad_order;
        EXPECT_EQ(open.error().category, types::ErrorCategory::kParse);
    }
}

TEST(BinanceUSOrders, GetOrderBySymbolQueriesExactPairWithoutCrossSymbolHit) {
    Fixture f;
    auto venue = f.Venue({"BTC/USDT", "ZEC/USDT"});

    // Even if orderId 100 was previously remembered on BTC/USDT, looking up
    // GetOrder("ZEC/USDT", "100") queries ZECUSDT directly.
    f.http->Push("/api/v3/order", Order("BTCUSDT", 100, "NEW", "LIMIT", "BUY",
                                        "700.00", "0.010", "0", "0",
                                        "0.00000000", "kst-own-1"));
    types::OrderRequest btc_req = Limit(types::Side::kBuy, "0.01", "700");
    btc_req.symbol = "BTC/USDT";
    btc_req.client_order_id = "kst-own-1";
    ASSERT_OK(venue->PlaceOrder(btc_req));

    f.http->Push("/api/v3/order", Order("ZECUSDT", 100, "FILLED", "MARKET",
                                        "BUY", "0.00", "0.050", "0.050",
                                        "35.00", "0.00000000", "web-manual-9"));
    auto zec = venue->GetOrder("ZEC/USDT", "100");
    ASSERT_OK(zec);
    EXPECT_EQ(zec->symbol, "ZEC/USDT");
    EXPECT_EQ(zec->client_order_id, "web-manual-9");
    auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(QueryValue(sent[1].raw_query, "symbol"), "ZECUSDT");

    // A mismatched PlaceOrder echoing orderId 100 on ZECUSDT cancels ZECUSDT
    // without clobbering the remembered BTC/USDT mapping for order "100".
    f.http->PushBodyFn("/api/v3/order", [](const net::HttpRequest& r) {
        return Order("ZECUSDT", 100, "NEW", "LIMIT", "BUY", "700.00", "0.010",
                     "0", "0", "0.00000000",
                     QueryValue(r.raw_query, "newClientOrderId"));
    });
    f.http->Push("/api/v3/order", "{\"status\":\"CANCELED\"}");
    types::OrderRequest mismatch_req = Limit(types::Side::kBuy, "0.01", "700");
    mismatch_req.symbol = "BTC/USDT";
    auto mismatched = venue->PlaceOrder(mismatch_req);
    ASSERT_FALSE(mismatched);
    EXPECT_TRUE(IsAckMismatch(mismatched.error()));

    // Cancelling our placed order "100" still targets BTCUSDT, not ZECUSDT!
    f.http->Push("/api/v3/order", "{\"status\":\"CANCELED\"}");
    ASSERT_OK(venue->CancelOrder("100"));
    sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 5u);
    EXPECT_EQ(sent[3].method, net::HttpMethod::kDelete);
    EXPECT_EQ(QueryValue(sent[3].raw_query, "symbol"), "ZECUSDT");
    EXPECT_EQ(sent[4].method, net::HttpMethod::kDelete);
    EXPECT_EQ(QueryValue(sent[4].raw_query, "symbol"), "BTCUSDT");
}

TEST(BinanceUSOrders, SetRunIdEmbedsTheRunIdAndFourCharProcessTagInClientIds) {
    Fixture f;
    auto venue = f.Venue();
    const std::string unrecorded_prefix = venue->ClientOrderIdPrefix();
    ASSERT_EQ(unrecorded_prefix.size(), 13u);  // "kst-" + 8-char tag + "-"
    const std::string tag4 = unrecorded_prefix.substr(4, 4);

    venue->SetRunId(0);   // ignored: keeps random tag
    venue->SetRunId(-3);  // ignored
    EXPECT_EQ(venue->ClientOrderIdPrefix(), unrecorded_prefix);

    f.http->Push("/api/v3/order",
                 Placed(1, (unrecorded_prefix + "1").c_str(), "NEW"));
    ASSERT_OK(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700")));
    const auto random_id = QueryValue(f.http->To("/api/v3/order")[0].raw_query,
                                      "newClientOrderId");
    EXPECT_EQ(random_id, unrecorded_prefix + "1");
    EXPECT_FALSE(ParseClientOrderRunId(random_id).has_value());

    venue->SetRunId(68);
    const std::string expected_prefix = "kst-68-" + tag4 + "-";
    EXPECT_EQ(venue->ClientOrderIdPrefix(), expected_prefix);
    f.http->Push("/api/v3/order",
                 Placed(2, (expected_prefix + "2").c_str(), "NEW"));
    auto ack = venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_OK(ack);
    const std::string run_cid =
        QueryValue(f.http->To("/api/v3/order")[1].raw_query,
                   "newClientOrderId");
    EXPECT_EQ(run_cid, expected_prefix + "2");
    EXPECT_TRUE(IsKestrelClientOrderId(run_cid));
    EXPECT_EQ(ParseClientOrderRunId(run_cid), 68);
    // Legacy 3-part numeric run_id also parses, while non-numeric tag yields
    // nullopt.
    EXPECT_EQ(ParseClientOrderRunId("kst-68-2"), 68);
    EXPECT_FALSE(ParseClientOrderRunId("kst-a1b2c3d4-2").has_value());

    // Separate process instances with the same run_id get distinct 4-char tags.
    std::set<std::string> prefixes{venue->ClientOrderIdPrefix()};
    for (int i = 0; i < 4; ++i) {
        Fixture other_f;
        auto other = other_f.Venue();
        other->SetRunId(68);
        prefixes.insert(other->ClientOrderIdPrefix());
    }
    EXPECT_GT(prefixes.size(), 1u);

    // OCO legs and list ID also carry the run ID + 4-char tag.
    f.http->Push(
        "/api/v3/order/oco",
        "{\"orderListId\":9,\"transactionTime\":1700000001000,"
        "\"orderReports\":["
        "{\"symbol\":\"ZECUSDT\",\"orderId\":3,\"clientOrderId\":\"" +
            expected_prefix +
            "3\",\"price\":\"1400.00\",\"origQty\":\"0.010\","
            "\"executedQty\":\"0\",\"cummulativeQuoteQty\":\"0\","
            "\"status\":\"NEW\",\"timeInForce\":\"GTC\","
            "\"type\":\"LIMIT_MAKER\",\"side\":\"SELL\",\"stopPrice\":\"0.00\"}"
            ",{\"symbol\":\"ZECUSDT\",\"orderId\":4,\"clientOrderId\":\"" +
            expected_prefix +
            "4\",\"price\":\"0.00\",\"origQty\":\"0.010\","
            "\"executedQty\":\"0\",\"cummulativeQuoteQty\":\"0\","
            "\"status\":\"NEW\",\"timeInForce\":\"GTC\","
            "\"type\":\"STOP_LOSS\",\"side\":\"SELL\","
            "\"stopPrice\":\"1200.00\"}]}");
    auto oco = venue->PlaceOco(SellOco("0.01", "1400", "1200"));
    ASSERT_OK(oco);
    const auto oco_q = f.http->To("/api/v3/order/oco")[0].raw_query;
    EXPECT_EQ(QueryValue(oco_q, "limitClientOrderId"), expected_prefix + "3");
    EXPECT_EQ(QueryValue(oco_q, "stopClientOrderId"), expected_prefix + "4");
    EXPECT_EQ(QueryValue(oco_q, "listClientOrderId"), expected_prefix + "5");

    // Plain format fits 18 chars up to kst-999-a1b2-99999; over max_length
    // returns nullopt so the venue warns once and falls back to random tag.
    const auto fits18 = FormatRunClientOrderId(999, "a1b2", 99999, 18);
    ASSERT_TRUE(fits18.has_value());
    EXPECT_EQ(*fits18, "kst-999-a1b2-99999");
    EXPECT_EQ(fits18->size(), 18u);
    EXPECT_EQ(ParseClientOrderRunId(*fits18), 999);
    const auto max_run = std::numeric_limits<std::int64_t>::max();
    const auto max_seq = std::numeric_limits<std::uint64_t>::max();
    EXPECT_FALSE(
        FormatRunClientOrderId(max_run, "a1b2", max_seq, 36).has_value());
}

TEST(BinanceUSOrders,
     TimeoutLookupRejectsStaleOrdersFromEarlierRunsAndAcceptsClockSkewSlack) {
    // The client order ID echoes what was sent (`cid`), as Binance does.
    const auto order_at = [](std::int64_t id, std::int64_t created_ms,
                             const std::string& cid = "cid") {
        return "{\"symbol\":\"ZECUSDT\",\"orderId\":" + std::to_string(id) +
               ",\"clientOrderId\":\"" + cid + "\",\"price\":\"700.00\","
               "\"origQty\":\"0.010\",\"executedQty\":\"0\","
               "\"cummulativeQuoteQty\":\"0\",\"status\":\"NEW\","
               "\"timeInForce\":\"GTC\",\"type\":\"LIMIT\",\"side\":\"BUY\","
               "\"stopPrice\":\"0.00\",\"time\":" +
               std::to_string(created_ms) +
               ",\"updateTime\":" + std::to_string(created_ms) + "}";
    };

    // 1. Order created 61 s before `now` (> 60 s slack) is rejected on both
    // recovery attempts and never adopted as the new timed-out order.
    Fixture stale;
    auto stale_venue = stale.Venue();
    stale.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    stale.http->Push("/api/v3/order", order_at(501, kNowMs - 61'000));
    stale.http->Push("/api/v3/order", order_at(501, kNowMs - 61'000));
    auto rejected =
        stale_venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(rejected.has_value());
    EXPECT_EQ(rejected.error().category, types::ErrorCategory::kTimeout);
    EXPECT_EQ(stale.sleeps.size(), 1u);

    // 2. Order created 59 s before `now` (within 60 s clock-skew slack) is
    // accepted.
    Fixture skewed;
    auto skewed_venue = skewed.Venue();
    skewed.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    skewed.http->Push("/api/v3/order",
                      order_at(502, kNowMs - 59'000,
                               skewed_venue->ClientOrderIdPrefix() + "1"));
    auto recovered =
        skewed_venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_OK(recovered);
    EXPECT_EQ(recovered->order_id, "502");

    // 3. OCO timeout lookup also ignores a stale leg from an earlier run.
    Fixture stale_oco;
    auto oco_venue = stale_oco.Venue();
    stale_oco.http->PushError(
        "/api/v3/order/oco",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    for (int round = 0; round < 2; ++round) {
        stale_oco.http->Push("/api/v3/order", order_at(601, kNowMs - 120'000));
        stale_oco.http->Push("/api/v3/order", order_at(602, kNowMs - 120'000));
    }
    auto oco_res = oco_venue->PlaceOco(SellOco("0.01", "750", "650"));
    ASSERT_FALSE(oco_res.has_value());
    EXPECT_EQ(oco_res.error().category, types::ErrorCategory::kTimeout);

    // 4. When the host clock runs 10 min ahead of Binance.US (`serverTime` =
    // kNowMs - 600'000), `LookupClientOrder` adjusts `placed_local` by
    // `mApi.ClockOffsetMs()`: a fresh order at `serverTime` is recovered, while
    // one at `serverTime - 61s` is still rejected.
    const std::int64_t server_ms = kNowMs - 600'000;
    Fixture drifted;
    drifted.http->Push("/api/v3/time",
                       "{\"serverTime\":" + std::to_string(server_ms) + "}");
    BinanceUSApi::Options drifted_opts;
    drifted_opts.clock = [&drifted] { return drifted.now; };
    drifted_opts.sleeper = [&drifted](std::chrono::milliseconds d) {
        drifted.sleeps.push_back(d);
    };
    drifted_opts.weight_per_second = 100000;
    drifted_opts.weight_burst = 100000;
    drifted_opts.orders_per_second = 100000;
    drifted_opts.order_burst = 100000;
    BinanceUSTradingVenue drifted_venue(
        config::BinanceUSCredentials{"key", "secret"},
        std::make_shared<RulesSource>(), std::vector<types::Symbol>{"ZEC/USDT"},
        drifted.http, drifted_opts);

    drifted.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    drifted.http->Push(
        "/api/v3/order",
        order_at(701, server_ms, drifted_venue.ClientOrderIdPrefix() + "1"));
    auto drifted_ok =
        drifted_venue.PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_OK(drifted_ok);
    EXPECT_EQ(drifted_ok->order_id, "701");

    drifted.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    drifted.http->Push("/api/v3/order", order_at(702, server_ms - 61'000));
    drifted.http->Push("/api/v3/order", order_at(702, server_ms - 61'000));
    auto drifted_stale =
        drifted_venue.PlaceOrder(Limit(types::Side::kBuy, "0.01", "700"));
    ASSERT_FALSE(drifted_stale.has_value());
    EXPECT_EQ(drifted_stale.error().category, types::ErrorCategory::kTimeout);
}

TEST(BinanceUSOrders, GetOrderWithSymbolQueriesUnconfiguredPairsAtWeightFour) {
    Fixture f;
    auto venue = f.Venue({"ZEC/USDT"});  // ETH/USDT not in configured symbols
    f.http->Push("/api/v3/order", Order("ETHUSDT", 991, "FILLED", "MARKET",
                                        "BUY", "0.00", "0.500", "0.500",
                                        "1500.00"));
    auto order = venue->GetOrder("ETH/USDT", "991");
    ASSERT_OK(order);
    EXPECT_EQ(order->order_id, "991");
    EXPECT_EQ(order->symbol, "ETH/USDT");
    EXPECT_EQ(order->type, types::OrderType::kMarket);
    const auto sent = f.http->To("/api/v3/order");
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(QueryValue(sent[0].raw_query, "symbol"), "ETHUSDT");
    EXPECT_EQ(QueryValue(sent[0].raw_query, "orderId"), "991");
}

class MemoryBackfillStore final : public db::OrderBackfillStore {
   public:
    struct FillRow {
        types::Symbol symbol;
        std::string order_id;
        std::string client_order_id;
        bool order_checked = false;
    };
    struct RunRow {
        std::string venue = "binanceus";
        std::string mode = "live";
        types::Timestamp started_at = types::FromEpochMillis(kNowMs);
        std::optional<types::Timestamp> ended_at;
    };

    std::vector<FillRow> account_fills;
    std::map<std::string, types::RecordedOrder> run_orders;
    std::map<std::string, std::int64_t> fills_runs;
    std::map<std::int64_t, RunRow> valid_runs;

    static std::string Key(std::string_view venue, std::string_view symbol,
                           std::string_view order_id) {
        return std::string(venue) + ":" + std::string(symbol) + ":" +
               std::string(order_id);
    }

    types::Result<std::size_t> CopyKnownClientOrderIds(
        const std::string& venue) override {
        std::size_t copied = 0;
        for (auto& f : account_fills) {
            const auto it = run_orders.find(Key(venue, f.symbol, f.order_id));
            if (it == run_orders.end()) {
                continue;
            }
            if (!f.order_checked ||
                (f.client_order_id.empty() &&
                 !it->second.client_order_id.empty())) {
                if (f.client_order_id.empty()) {
                    f.client_order_id = it->second.client_order_id;
                }
                f.order_checked = true;
                ++copied;
            }
        }
        return copied;
    }

    types::Result<std::vector<std::pair<types::Symbol, std::string>>>
    UncheckedOrders(const std::string& venue) override {
        std::set<std::pair<types::Symbol, std::string>> distinct;
        for (const auto& f : account_fills) {
            if (!f.order_checked &&
                !run_orders.contains(Key(venue, f.symbol, f.order_id))) {
                distinct.emplace(f.symbol, f.order_id);
            }
        }
        return std::vector<std::pair<types::Symbol, std::string>>(
            distinct.begin(), distinct.end());
    }

    types::Result<std::optional<std::int64_t>> ResolveRunId(
        const std::string& venue, const types::Symbol& symbol,
        const std::string& order_id, const std::string& client_order_id,
        types::Timestamp placed_at) override {
        if (const auto parsed = ParseClientOrderRunId(client_order_id)) {
            if (placed_at != types::Timestamp{}) {
                if (const auto it = valid_runs.find(*parsed);
                    it != valid_runs.end() && it->second.venue == venue &&
                    it->second.mode == "live" &&
                    placed_at >=
                        it->second.started_at - std::chrono::minutes(5) &&
                    (!it->second.ended_at ||
                     placed_at <=
                         *it->second.ended_at + std::chrono::hours(24))) {
                    return parsed;
                }
            }
            if (std::ranges::count(client_order_id, '-') >= 3) {
                return std::optional<std::int64_t>{};
            }
        }
        if (const auto it = fills_runs.find(symbol + ":" + order_id);
            it != fills_runs.end()) {
            return std::optional<std::int64_t>(it->second);
        }
        return std::optional<std::int64_t>{};
    }

    types::Result<void> RecordKestrelOrder(
        const types::RecordedOrder& order) override {
        run_orders[Key(order.venue, order.symbol, order.order_id)] = order;
        for (auto& f : account_fills) {
            if (f.symbol == order.symbol && f.order_id == order.order_id) {
                if (f.client_order_id.empty()) {
                    f.client_order_id = order.client_order_id;
                }
                f.order_checked = true;
            }
        }
        return {};
    }

    types::Result<void> MarkExternalOrder(
        const std::string& /*venue*/, const types::Symbol& symbol,
        const std::string& order_id,
        const std::string& client_order_id) override {
        for (auto& f : account_fills) {
            if (f.symbol == symbol && f.order_id == order_id) {
                if (f.client_order_id.empty()) {
                    f.client_order_id = client_order_id;
                }
                f.order_checked = true;
            }
        }
        return {};
    }
};

TEST(BinanceUSOrders,
     BackfillAccountOrdersClassifiesIdempotentlyAndHonoursWeightFourLimiter) {
    Fixture f;
    // Burst 4, rate 80/s => each weight-4 GET /api/v3/order after the first
    // waits 50 ms on BinanceUSApi's token bucket.
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    BinanceUSApi::Options options;
    options.clock = [&f] { return f.now; };
    options.sleeper = [](std::chrono::milliseconds) {};
    options.weight_per_second = 80;
    options.weight_burst = 4;
    options.orders_per_second = 1000;
    options.order_burst = 1000;
    BinanceUSTradingVenue venue(
        config::BinanceUSCredentials{"key", "secret"},
        std::make_shared<RulesSource>(),
        std::vector<types::Symbol>{"ZEC/USDT"}, f.http, options);
    ASSERT_OK(venue.GetPositions());  // warm; SyncClock runs on first Signed

    MemoryBackfillStore store;
    store.valid_runs[42] = MemoryBackfillStore::RunRow{
        "binanceus", "live", types::FromEpochMillis(kNowMs), std::nullopt};
    // Local run 9 ended 3 days earlier; run 51 is on a different venue
    // ("kraken"); run 52 is mode = "paper": none may link to binanceus orders.
    store.valid_runs[9] = MemoryBackfillStore::RunRow{
        "binanceus", "live", types::FromEpochMillis(kNowMs - 4 * 86'400'000LL),
        types::FromEpochMillis(kNowMs - 3 * 86'400'000LL)};
    store.valid_runs[51] = MemoryBackfillStore::RunRow{
        "kraken", "live", types::FromEpochMillis(kNowMs), std::nullopt};
    store.valid_runs[52] = MemoryBackfillStore::RunRow{
        "binanceus", "paper", types::FromEpochMillis(kNowMs), std::nullopt};
    store.fills_runs["ZEC/USDT:101"] = 17;
    // Even if `fills` had seen 106 before ownership filtering, a 4-part
    // kst-9-z9y8-1 whose local run 9 is implausible must stay run_id = nullopt.
    store.fills_runs["ZEC/USDT:106"] = 9;
    types::RecordedOrder pre_existing;
    pre_existing.venue = "binanceus";
    pre_existing.order_id = "100";
    pre_existing.run_id = 42;
    pre_existing.client_order_id = "kst-42-a1b2-1";
    pre_existing.symbol = "ZEC/USDT";
    store.run_orders["binanceus:ZEC/USDT:100"] = pre_existing;

    // Duplicate fills for order 101 collapse to one GET /api/v3/order.
    store.account_fills = {
        {"ZEC/USDT", "100", ""},
        {"ZEC/USDT", "101", ""},
        {"ZEC/USDT", "101", ""},
        {"ETH/USDT", "102", ""},  // historical pair outside configured symbols
        {"ZEC/USDT", "103", ""},
        {"ZEC/USDT", "104", ""},
        {"ZEC/USDT", "105", ""},
        {"ZEC/USDT", "106", ""},  // cross-DB kst-9-z9y8-1 (implausible run 9)
        {"ZEC/USDT", "107", ""},  // wrong-venue local run 51 (kraken)
        {"ZEC/USDT", "108", ""},  // paper-mode local run 52
    };

    const auto reply = [](const char* sym, int id, const char* cid,
                          const char* type = "LIMIT") {
        return std::string("{\"symbol\":\"") + sym +
               "\",\"orderId\":" + std::to_string(id) +
               ",\"clientOrderId\":\"" + cid +
               "\",\"price\":\"1200.00\",\"origQty\":\"0.02\","
               "\"executedQty\":\"0.02\",\"cummulativeQuoteQty\":\"24.00\","
               "\"status\":\"FILLED\",\"timeInForce\":\"GTC\",\"type\":\"" +
               type +
               "\",\"side\":\"SELL\",\"stopPrice\":\"0.00\","
               "\"time\":1700000020000,\"updateTime\":1700000025000}";
    };
    // Ordered by (symbol, order_id): ETH/USDT:102 first, then 101..108.
    f.http->Push("/api/v3/order",
                 reply("ETHUSDT", 102, "kst-42-a1b2-2", "MARKET"));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 101, "kst-a8b9c0d1-7"));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 103, "kst-deadbeef-3"));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 104, "web_998877"));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 105, ""));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 106, "kst-9-z9y8-1"));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 107, "kst-51-z9y8-1"));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 108, "kst-52-z9y8-1"));

    const auto start = std::chrono::steady_clock::now();
    auto first = db::BackfillAccountOrders(venue, store);
    const auto elapsed = std::chrono::steady_clock::now() - start;
    ASSERT_OK(first);
    // SyncClock (weight 1) + 8 orders * weight 4 = 33 tokens, burst 4 => 29
    // tokens refilled at 80/s (~362 ms).
    EXPECT_GE(elapsed, 280ms);

    EXPECT_EQ(first->from_run_orders, 1u);
    EXPECT_EQ(first->checked, 8u);
    EXPECT_EQ(first->kestrel, 6u);
    EXPECT_EQ(first->matched_runs, 2u);
    EXPECT_EQ(first->external, 2u);
    EXPECT_EQ(first->failed, 0u);
    ASSERT_EQ(f.http->To("/api/v3/order").size(), 8u);

    // Kestrel orders recorded in run_orders with right run_id & metadata.
    EXPECT_EQ(store.run_orders.size(), 7u);  // 100 + 101 + 102 + 103 + 106..108
    EXPECT_EQ(store.run_orders.at("binanceus:ZEC/USDT:101").run_id, 17);
    EXPECT_EQ(store.run_orders.at("binanceus:ETH/USDT:102").run_id, 42);
    EXPECT_EQ(store.run_orders.at("binanceus:ETH/USDT:102").symbol, "ETH/USDT");
    EXPECT_EQ(store.run_orders.at("binanceus:ETH/USDT:102").type,
              types::OrderType::kMarket);
    EXPECT_FALSE(
        store.run_orders.at("binanceus:ZEC/USDT:103").run_id.has_value());
    EXPECT_FALSE(
        store.run_orders.at("binanceus:ZEC/USDT:106").run_id.has_value());
    EXPECT_FALSE(
        store.run_orders.at("binanceus:ZEC/USDT:107").run_id.has_value());
    EXPECT_FALSE(
        store.run_orders.at("binanceus:ZEC/USDT:108").run_id.has_value());

    // Manual orders marked order_checked = true in account_fills without
    // polluting empty client_order_id with "external".
    EXPECT_FALSE(store.run_orders.contains("binanceus:ZEC/USDT:104"));
    EXPECT_FALSE(store.run_orders.contains("binanceus:ZEC/USDT:105"));
    EXPECT_EQ(store.account_fills[5].client_order_id, "web_998877");
    EXPECT_TRUE(store.account_fills[5].order_checked);
    EXPECT_TRUE(store.account_fills[6].client_order_id.empty());
    EXPECT_TRUE(store.account_fills[6].order_checked);

    // Re-running is 100% idempotent and sends zero HTTP requests.
    auto second = db::BackfillAccountOrders(venue, store);
    ASSERT_OK(second);
    EXPECT_EQ(second->from_run_orders, 0u);
    EXPECT_EQ(second->checked, 0u);
    EXPECT_EQ(second->external, 0u);
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 8u);
}

TEST(BinanceUSOrders,
     BackfillIsolatesSameOrderIdAcrossSymbolsAndRejectsMismatchedReplies) {
    Fixture f;
    auto venue = f.Venue();
    MemoryBackfillStore store;
    store.fills_runs["BTC/USDT:100"] = 19;

    // ETH/USDT:100 is already in run_orders; BTC/USDT:100 and ZEC/USDT:100
    // share the same per-symbol numeric orderId on Binance.US.
    types::RecordedOrder eth_order;
    eth_order.venue = "binanceus";
    eth_order.symbol = "ETH/USDT";
    eth_order.order_id = "100";
    eth_order.run_id = 11;
    eth_order.client_order_id = "kst-11-1";
    store.run_orders["binanceus:ETH/USDT:100"] = eth_order;

    store.account_fills = {
        {"BTC/USDT", "100", ""},
        {"ETH/USDT", "100", ""},
        {"ZEC/USDT", "100", ""},
        {"ZEC/USDT", "200", ""},  // wrong symbol in reply
        {"ZEC/USDT", "201", ""},  // wrong orderId in reply
    };

    const auto reply = [](const char* sym, int id, const char* cid) {
        return std::string("{\"symbol\":\"") + sym +
               "\",\"orderId\":" + std::to_string(id) +
               ",\"clientOrderId\":\"" + cid +
               "\",\"price\":\"100.00\",\"origQty\":\"0.02\","
               "\"executedQty\":\"0.02\",\"cummulativeQuoteQty\":\"2.00\","
               "\"status\":\"FILLED\",\"timeInForce\":\"GTC\","
               "\"type\":\"LIMIT\",\"side\":\"BUY\",\"stopPrice\":\"0.00\","
               "\"time\":1700000020000,\"updateTime\":1700000025000}";
    };
    f.http->Push("/api/v3/order", reply("BTCUSDT", 100, "kst-random-1"));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 100, "web_manual_zec"));
    f.http->Push("/api/v3/order", reply("BTCUSDT", 200, "kst-19-2"));
    f.http->Push("/api/v3/order", reply("ZECUSDT", 999, "kst-19-3"));

    auto summary = db::BackfillAccountOrders(*venue, store);
    ASSERT_OK(summary);
    EXPECT_EQ(summary->from_run_orders, 1u);  // only ETH/USDT:100
    EXPECT_EQ(summary->checked, 2u);          // BTC/USDT:100 + ZEC/USDT:100
    EXPECT_EQ(summary->kestrel, 1u);
    EXPECT_EQ(summary->matched_runs, 1u);
    EXPECT_EQ(summary->external, 1u);
    EXPECT_EQ(summary->failed, 2u);           // 200 and 201 rejected

    EXPECT_EQ(store.account_fills[0].client_order_id, "kst-random-1");
    EXPECT_EQ(store.account_fills[1].client_order_id, "kst-11-1");
    EXPECT_EQ(store.account_fills[2].client_order_id, "web_manual_zec");
    EXPECT_TRUE(store.account_fills[3].client_order_id.empty());
    EXPECT_TRUE(store.account_fills[4].client_order_id.empty());
    EXPECT_EQ(store.run_orders.at("binanceus:BTC/USDT:100").run_id, 19);
    EXPECT_FALSE(store.run_orders.contains("binanceus:ZEC/USDT:100"));
    EXPECT_FALSE(store.run_orders.contains("binanceus:ZEC/USDT:200"));
    EXPECT_FALSE(store.run_orders.contains("binanceus:ZEC/USDT:201"));
}

TEST(BinanceUSOrders, BackfillStopsOnIpBanOrAuthErrorAndCountsNotFound) {
    Fixture f;
    auto venue = f.Venue();
    MemoryBackfillStore store;
    store.account_fills = {
        {"ZEC/USDT", "201", ""},
        {"ZEC/USDT", "202", ""},
        {"ZEC/USDT", "203", ""},
    };
    f.http->PushStatus("/api/v3/order", 400,
                       "{\"code\":-2013,\"msg\":\"Order does not exist.\"}");
    f.http->PushStatus(
        "/api/v3/order", 418,
        "{\"code\":-1003,\"msg\":\"Way too much request weight\"}",
        {{"Retry-After", "60"}});

    auto summary = db::BackfillAccountOrders(*venue, store);
    ASSERT_OK(summary);
    EXPECT_EQ(summary->checked, 0u);
    EXPECT_EQ(summary->failed, 2u);
    // Stopped immediately on 418 without attempting order 203.
    EXPECT_EQ(f.http->To("/api/v3/order").size(), 2u);

    Fixture auth_f;
    auto auth_venue = auth_f.Venue();
    auth_f.http->PushStatus(
        "/api/v3/order", 401,
        "{\"code\":-2015,\"msg\":\"Invalid API-key, IP, or permissions.\"}");
    auto auth_summary = db::BackfillAccountOrders(*auth_venue, store);
    ASSERT_OK(auth_summary);
    EXPECT_EQ(auth_summary->checked, 0u);
    EXPECT_EQ(auth_summary->failed, 1u);
    // Stopped immediately on kAuth without attempting orders 202 or 203.
    EXPECT_EQ(auth_f.http->To("/api/v3/order").size(), 1u);
}

}  // namespace
TEST(BinanceUSOrders, AnUnansweredCancelOfAnExpiredOrderSaysItIsClosed) {
    Fixture f;
    auto venue = f.Venue();
    PushEchoedPlaced(*f.http, 42, "NEW");
    ASSERT_OK(venue->PlaceOrder(Limit(types::Side::kBuy, "0.01", "700")));
    f.http->PushError(
        "/api/v3/order",
        types::MakeError(types::ErrorCategory::kTimeout, "timed out").error());
    f.http->Push("/api/v3/order", Order("ZECUSDT", 42, "EXPIRED", "LIMIT",
                                        "BUY", "700.00", "0.010", "0", "0"));
    auto outcome = venue->CancelOrder("42");
    ASSERT_OK(outcome);
    EXPECT_EQ(*outcome, trading::CancelOutcome::kAlreadyClosed);
}

TEST(BinanceUSOrders, AnOcoWhoseLegsRoundTogetherIsRefused) {
    Fixture f;
    auto venue = f.Venue();
    // A buy limit rounds down and a stop to the nearest: both 650.00.
    auto pair = SellOco("0.01", "650.001", "650.002");
    pair.side = types::Side::kBuy;
    auto ack = venue->PlaceOco(pair);
    ASSERT_FALSE(ack.has_value());
    EXPECT_EQ(ack.error().category, types::ErrorCategory::kInvalidArgument);
    EXPECT_TRUE(f.http->To("/api/v3/order/oco").empty());  // never sent
}

TEST(BinanceUSOrders, OwnsBothClientIdFormsOfThisProcessOnly) {
    Fixture f;
    auto venue = f.Venue();
    const std::string tag_prefix = venue->ClientOrderIdPrefix();  // kst-<tag8>-
    ASSERT_EQ(tag_prefix.size(), 13u);
    const std::string tag4 = tag_prefix.substr(4, 4);
    EXPECT_TRUE(venue->OwnsClientOrderId(tag_prefix + "1"));

    venue->SetRunId(68);
    const std::string run_prefix = "kst-68-" + tag4 + "-";
    EXPECT_EQ(venue->ClientOrderIdPrefix(), run_prefix);
    EXPECT_TRUE(venue->OwnsClientOrderId(run_prefix + "2"));
    // The random-tag form a run falls back to past 36 characters.
    EXPECT_TRUE(venue->OwnsClientOrderId(tag_prefix + "3"));

    const std::string other_tag8 =
        tag_prefix.substr(4, 8) == "zzzzzzzz" ? "yyyyyyyy" : "zzzzzzzz";
    EXPECT_FALSE(venue->OwnsClientOrderId("kst-68-" + other_tag8.substr(0, 4) +
                                          "-2"));
    EXPECT_FALSE(venue->OwnsClientOrderId("kst-67-" + tag4 + "-2"));
    EXPECT_FALSE(venue->OwnsClientOrderId("kst-" + other_tag8 + "-1"));
    EXPECT_FALSE(venue->OwnsClientOrderId("manual-1"));
    EXPECT_FALSE(venue->OwnsClientOrderId(""));
}

namespace {

struct StreamFixture {
    using Wire = kestrel::testing::BinanceUSWire;
    using FakeSocket = kestrel::testing::FakeBinanceUSSocket;

    std::shared_ptr<RoutedHttp> http = std::make_shared<RoutedHttp>();
    std::shared_ptr<Wire> wire = std::make_shared<Wire>();
    net::LatencyStats latency;
    types::Timestamp now = types::FromEpochMillis(kNowMs);

    std::unique_ptr<BinanceUSTradingVenue> Venue(
        std::vector<types::Symbol> symbols = {"ZEC/USDT"},
        config::BinanceUSCredentials creds = {"ws-key-alpha",
                                              "ws-secret-bravo"},
        std::chrono::milliseconds retry_delay = 0ms) {
        BinanceUSApi::Options options;
        options.ws_api_url = "wss://ws-api.binance.test:443/ws-api/v3";
        options.ws_silence_timeout = 0ms;
        options.ws_retry_initial_delay = retry_delay;
        options.clock = [this] { return now; };
        options.sleeper = [](std::chrono::milliseconds) {};
        options.weight_per_second = 100000;
        options.weight_burst = 100000;
        options.orders_per_second = 100000;
        options.order_burst = 100000;
        options.latency = &latency;
        options.make_socket = [w = wire] {
            return std::make_unique<FakeSocket>(w);
        };
        return std::make_unique<BinanceUSTradingVenue>(
            std::move(creds), std::make_shared<RulesSource>(),
            std::move(symbols), http, options);
    }
};

}  // namespace

TEST(BinanceUSStreamExecutions, RejectsMissingCallbackOrMissingCredentials) {
    StreamFixture f;
    auto venue = f.Venue();
    auto no_cb = venue->StreamExecutions({});
    ASSERT_FALSE(no_cb.has_value());
    EXPECT_EQ(no_cb.error().category, types::ErrorCategory::kInvalidArgument);

    auto no_creds = f.Venue({"ZEC/USDT"}, {"", ""});
    auto denied =
        no_creds->StreamExecutions([](const ExecutionUpdate&) {});
    ASSERT_FALSE(denied.has_value());
    EXPECT_EQ(denied.error().category, types::ErrorCategory::kAuth);
}

TEST(BinanceUSStreamExecutions,
     SubscribesWithSortedSignatureSyncsClockAndUnsubscribesOnStop) {
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs + 1250) + "}");
    auto venue = f.Venue();

    std::vector<ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);
    EXPECT_EQ(f.wire->url, "wss://ws-api.binance.test:443/ws-api/v3");

    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    EXPECT_EQ(f.http->To("/api/v3/time").size(), 1u);
    ASSERT_EQ(f.wire->sent.size(), 1u);

    const auto& sub_req = f.wire->sent[0];
    EXPECT_EQ(sub_req.at("id"), "1");
    EXPECT_EQ(sub_req.at("method"), "userDataStream.subscribe.signature");
    const auto& params = sub_req.at("params");
    EXPECT_EQ(params.at("apiKey"), "ws-key-alpha");
    EXPECT_EQ(params.at("recvWindow"), 5000);
    EXPECT_EQ(params.at("timestamp"), kNowMs + 1250);
    const std::string expected_sig = util::HexEncode(util::HmacSha256(
        "ws-secret-bravo",
        "apiKey=ws-key-alpha&recvWindow=5000&timestamp=" +
            std::to_string(kNowMs + 1250)));
    EXPECT_EQ(params.at("signature"), expected_sig);

    // Initial subscribe ack (status 200) emits live = true so Runner closes
    // the OnStart() window and switches to its 30 s backstop poll.
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"1","status":200,"result":{"subscriptionId":7}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, std::optional<bool>(true));
    EXPECT_FALSE(updates[0].catch_up);
    EXPECT_FALSE(updates[0].fill.has_value());
    EXPECT_FALSE(updates[0].order.has_value());

    (*sub)->Stop();
    EXPECT_EQ(updates.size(), 1u);
    ASSERT_EQ(f.wire->sent.size(), 2u);
    EXPECT_EQ(f.wire->sent[1].at("method"), "userDataStream.unsubscribe");
    EXPECT_EQ(f.wire->sent[1].at("params").at("subscriptionId"), 7);
    EXPECT_EQ(f.wire->stopped, 1);
}

TEST(BinanceUSStreamExecutions,
     ResyncsClockAndRetriesOnMinus1021WithoutLoggingSecrets) {
    auto ring = std::make_shared<spdlog::sinks::ringbuffer_sink_mt>(64);
    auto& sinks = spdlog::default_logger()->sinks();
    sinks.push_back(ring);
    struct RemoveSink {
        std::shared_ptr<spdlog::sinks::sink> sink;
        ~RemoveSink() { std::erase(spdlog::default_logger()->sinks(), sink); }
    } cleanup{ring};

    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs + 4500) + "}");
    auto venue = f.Venue({"ZEC/USDT"},
                         {"top-secret-api-key", "top-secret-hmac-key"});

    std::vector<ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    ASSERT_EQ(f.wire->sent.size(), 1u);
    const std::string sig1 =
        f.wire->sent[0].at("params").at("signature").get<std::string>();
    EXPECT_EQ(f.wire->sent[0].at("params").at("timestamp"), kNowMs);

    // -1021 triggers clock resync and immediate retry subscribe.
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"id":"1","status":400,"error":{"code":-1021,)"
        R"("msg":"Timestamp outside recvWindow for top-secret-api-key"}})");
    EXPECT_EQ(f.http->To("/api/v3/time").size(), 2u);
    ASSERT_EQ(f.wire->sent.size(), 2u);
    EXPECT_EQ(f.wire->sent[1].at("id"), "2");
    EXPECT_EQ(f.wire->sent[1].at("params").at("timestamp"), kNowMs + 4500);
    const std::string sig2 =
        f.wire->sent[1].at("params").at("signature").get<std::string>();

    // Succeeds on retry: 1st successful subscription emits live = true.
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"2","status":200,"result":{"subscriptionId":0}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, std::optional<bool>(true));

    // Simulate a reconnect whose subscribe fails with -2015 echoing secrets.
    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1006 gone");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[1].live, std::optional<bool>(false));
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    ASSERT_EQ(f.wire->sent.size(), 3u);
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"id":"3","status":401,"error":{"code":-2015,)"
        R"("msg":"Invalid key top-secret-api-key / top-secret-hmac-key"}})");
    EXPECT_EQ(updates.size(), 2u);

    for (const auto& line : ring->last_formatted()) {
        EXPECT_EQ(line.find("top-secret-api-key"), std::string::npos) << line;
        EXPECT_EQ(line.find("top-secret-hmac-key"), std::string::npos) << line;
        EXPECT_EQ(line.find(sig1), std::string::npos) << line;
        EXPECT_EQ(line.find(sig2), std::string::npos) << line;
    }

    (*sub)->Stop();
}

TEST(BinanceUSStreamExecutions,
     TracksStreamLivenessAcrossDisconnectStreamTerminatedAndServerShutdown) {
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue();

    std::vector<ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    // 1. Handshake drop and pre-subscribe serverShutdown leave `live` unset
    // (false in Runner) without emitting spurious live = false transitions.
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1006 handshake drop");
    EXPECT_TRUE(updates.empty());

    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"event":{"e":"serverShutdown","E":1700000000500}})");
    EXPECT_EQ(f.wire->closes, 1);
    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1001 going away");
    EXPECT_TRUE(updates.empty());

    // 2. First confirmed subscribe (status 200) emits live = true.
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    ASSERT_EQ(f.wire->sent.size(), 3u);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"3","status":200,"result":{"subscriptionId":0}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, std::optional<bool>(true));
    EXPECT_FALSE(updates[0].catch_up);
    EXPECT_FALSE(updates[0].fill.has_value());
    EXPECT_FALSE(updates[0].order.has_value());

    // 3. Socket close on a live session emits live = false; reconnect + 2nd
    // status 200 ack emits live = true again.
    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1006 dropped");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[1].live, std::optional<bool>(false));

    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    EXPECT_EQ(updates.size(), 2u);
    ASSERT_EQ(f.wire->sent.size(), 4u);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"4","status":200,"result":{"subscriptionId":1}})");
    ASSERT_EQ(updates.size(), 3u);
    EXPECT_EQ(updates[2].live, std::optional<bool>(true));

    // 4. eventStreamTerminated emits live = false once, closes immediately,
    // and resubscribes to live = true.
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":1,"event":{"e":"eventStreamTerminated",)"
        R"("E":1700000001000}})");
    EXPECT_EQ(f.wire->closes, 2);
    ASSERT_EQ(updates.size(), 4u);
    EXPECT_EQ(updates[3].live, std::optional<bool>(false));
    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1000 closed");
    EXPECT_EQ(updates.size(), 4u);

    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    ASSERT_EQ(f.wire->sent.size(), 5u);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"5","status":200,"result":{"subscriptionId":2}})");
    ASSERT_EQ(updates.size(), 5u);
    EXPECT_EQ(updates[4].live, std::optional<bool>(true));

    // 5. serverShutdown on a live session emits live = false and triggers an
    // immediate Reconnect() without waiting for the server's TCP close.
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"subscriptionId":2,"event":{"e":"serverShutdown",)"
                 R"("E":1700000002000}})");
    EXPECT_EQ(f.wire->closes, 3);
    ASSERT_EQ(updates.size(), 6u);
    EXPECT_EQ(updates[5].live, std::optional<bool>(false));
    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1001 rollover");
    EXPECT_EQ(updates.size(), 6u);

    (*sub)->Stop();
}

TEST(BinanceUSStreamExecutions,
     EmitsCatchUpOnMalformedFramesWhileIgnoringForeignSymbolsAndAccountEvents) {
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue({"ZEC/USDT"});

    std::vector<ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"1","status":200,"result":{"subscriptionId":0}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, std::optional<bool>(true));
    updates.clear();

    // Benign account/OCO events and foreign symbols do NOT trigger catch_up.
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"outboundAccountPosition",)"
        R"("E":1700000000010}})");
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"subscriptionId":0,"event":{"e":"balanceUpdate",)"
                 R"("E":1700000000011}})");
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"subscriptionId":0,"event":{"e":"listStatus",)"
                 R"("E":1700000000012}})");
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000013,"s":"ETHUSDT","S":"SIDEWAYS"}})");
    EXPECT_TRUE(updates.empty());

    // Malformed raw JSON, bad envelopes, and unparseable executionReport frames
    // each emit ExecutionUpdate{.catch_up = true} without changing `live`.
    const std::vector<std::string> bad_frames = {
        "{broken json",
        "[1,2,3]",
        R"({"subscriptionId":0,"event":"not-an-object"})",
        R"({"subscriptionId":0,"event":{"E":1700000000020}})",
        R"({"subscriptionId":0})",
        R"({"subscriptionId":0,"event":{"e":"executionReport","E":1}})",
        R"({"subscriptionId":0,"event":{"e":"executionReport","s":"UNKNOWN"}})",
        R"({"subscriptionId":0,"event":{"e":"executionReport","s":"ZECUSDT"}})",
        std::string(R"({"subscriptionId":0,"event":{"e":"executionReport",)") +
            R"("s":"ZECUSDT","x":"NEW","i":1,"S":"SIDEWAYS","o":"LIMIT",)" +
            R"("q":"1","z":"0","X":"NEW"}})",
        std::string(R"({"subscriptionId":0,"event":{"e":"executionReport",)") +
            R"("s":"ZECUSDT","x":"NEW","i":1,"S":"BUY","o":"LIMIT",)" +
            R"("q":"1","z":"0","X":"BOGUS"}})",
    };
    for (const auto& frame : bad_frames) {
        const std::size_t before = updates.size();
        f.wire->Fire(StreamFixture::Wire::Event::kMessage, frame);
        ASSERT_EQ(updates.size(), before + 1) << frame;
        EXPECT_TRUE(updates.back().catch_up) << frame;
        EXPECT_FALSE(updates.back().live.has_value()) << frame;
        EXPECT_FALSE(updates.back().fill.has_value()) << frame;
        EXPECT_FALSE(updates.back().order.has_value()) << frame;
    }

    (*sub)->Stop();
}

TEST(BinanceUSStreamExecutions,
     MapsExecutionReportOrdersCancelsOcoIdsTradesTradePreventionAndScope) {
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue({"ZEC/USDT"});

    std::vector<ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"1","status":200,"result":{"subscriptionId":0}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, std::optional<bool>(true));
    updates.clear();

    // 1. Unconfigured symbol (ETHUSDT) and outboundAccountPosition are ignored.
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"outboundAccountPosition",)"
        R"("E":1700000000010}})");
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000010,"s":"ETHUSDT","c":"kst-eth-1","C":"",)"
        R"("S":"BUY","o":"LIMIT","f":"GTC","q":"0.50","p":"2000.00",)"
        R"("P":"0.00","g":-1,"x":"NEW","X":"NEW","r":"NONE","i":999,)"
        R"("l":"0.00","z":"0.00","L":"0.00","n":"0","N":null,)"
        R"("T":1700000000005,"t":-1,"O":1700000000005,"Z":"0.00","m":false}})");
    EXPECT_TRUE(updates.empty());

    // 2. NEW limit order on ZECUSDT (g = -1 -> empty oco_id); remembers symbol
    // for later CancelOrder(501).
    f.now = types::FromEpochMillis(kNowMs + 45);
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000020,"s":"ZECUSDT","c":"kst-zec-1","C":"null",)"
        R"("S":"BUY","o":"LIMIT_MAKER","f":"GTC","q":"0.020","p":"1250.50",)"
        R"("P":"0.00","g":-1,"x":"NEW","X":"NEW","r":"NONE","i":501,)"
        R"("l":"0.00","z":"0.00","L":"0.00","n":"0","N":null,)"
        R"("T":1700000000015,"t":-1,"O":1700000000010,)"
        R"("Z":"-1.00","m":false}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_FALSE(updates[0].fill.has_value());
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->order_id, "501");
    EXPECT_EQ(updates[0].order->client_order_id, "kst-zec-1");
    EXPECT_TRUE(updates[0].order->oco_id.empty());
    EXPECT_EQ(updates[0].order->symbol, "ZEC/USDT");
    EXPECT_EQ(updates[0].order->side, types::Side::kBuy);
    EXPECT_EQ(updates[0].order->type, types::OrderType::kLimit);
    EXPECT_EQ(updates[0].order->state, types::OrderState::kNew);
    EXPECT_EQ(updates[0].order->limit_price, D("1250.50"));
    EXPECT_FALSE(updates[0].order->stop_price.has_value());
    EXPECT_FALSE(updates[0].order->average_fill_price.has_value());
    EXPECT_FALSE(updates[0].order->reason.has_value());

    // 3. CANCELED OCO stop leg: `c` is cancel request ID, `C` is original
    // placed clientOrderId, `g >= 0` maps to oco_id, missing `T` falls back to
    // `E`.
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000040,"s":"ZECUSDT","c":"cancel-req-77",)"
        R"("C":"kst-oco-stop-2","S":"SELL","o":"STOP_LOSS","f":"",)"
        R"("q":"0.020","p":"0.00","P":"1200.00","g":88,"x":"CANCELED",)"
        R"("X":"CANCELED","r":"NONE","i":502,"l":"0.00","z":"0.00",)"
        R"("L":"0.00","n":"0","N":null,"t":-1,"O":1700000000012,)"
        R"("Z":"0.00","m":false}})");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_FALSE(updates[1].fill.has_value());
    ASSERT_TRUE(updates[1].order.has_value());
    EXPECT_EQ(updates[1].order->order_id, "502");
    EXPECT_EQ(updates[1].order->client_order_id, "kst-oco-stop-2");
    EXPECT_EQ(updates[1].order->oco_id, "88");
    EXPECT_EQ(updates[1].order->type, types::OrderType::kStop);
    EXPECT_EQ(updates[1].order->time_in_force, types::TimeInForce::kGtc);
    EXPECT_EQ(updates[1].order->stop_price, D("1200.00"));
    EXPECT_EQ(updates[1].order->state, types::OrderState::kCancelled);
    EXPECT_EQ(updates[1].order->updated_time,
              types::FromEpochMillis(1'700'000'000'040));

    // 4. TRADE_PREVENTION (l = 0, L = 0, EXPIRED_IN_MATCH) produces NO fill and
    // NO BadFillTracker error.
    kestrel::testing::ErrorLines errors;
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000042,"s":"ZECUSDT","c":"kst-stp-3","C":"",)"
        R"("S":"BUY","o":"LIMIT","f":"GTC","q":"0.020","p":"1250.00",)"
        R"("P":"0.00","g":-1,"x":"TRADE_PREVENTION","X":"EXPIRED_IN_MATCH",)"
        R"("r":"SELF_TRADE_PREVENTION","i":503,"l":"0.00000000",)"
        R"("z":"0.00000000","L":"0.00000000","n":"0","N":null,)"
        R"("T":1700000000041,"t":-1,"O":1700000000030,"Z":"0.00","m":false}})");
    ASSERT_EQ(updates.size(), 3u);
    EXPECT_FALSE(updates[2].fill.has_value());
    ASSERT_TRUE(updates[2].order.has_value());
    EXPECT_EQ(updates[2].order->state, types::OrderState::kExpired);
    EXPECT_EQ(updates[2].order->reason, "SELF_TRADE_PREVENTION");
    EXPECT_EQ(errors.Count(""), 0u);

    // 5. TRADE fill: exact <native>:<t> fill_id parity with GetFills(), maker
    // mapping, average_fill_price = Z / z, and latency recorded.
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000020,"s":"ZECUSDT","c":"kst-zec-1","C":"",)"
        R"("S":"BUY","o":"LIMIT","f":"GTC","q":"0.020","p":"1250.50",)"
        R"("P":"0.00","g":-1,"x":"TRADE","X":"FILLED","r":"NONE","i":501,)"
        R"("l":"0.020","z":"0.020","L":"1250.00","n":"0.025","N":"USDT",)"
        R"("T":1700000000018,"t":777,"O":1700000000010,)"
        R"("Z":"25.00","m":true}})");
    ASSERT_EQ(updates.size(), 4u);
    ASSERT_TRUE(updates[3].fill.has_value());
    ASSERT_TRUE(updates[3].order.has_value());
    EXPECT_EQ(updates[3].fill->fill_id, "ZECUSDT:777");
    EXPECT_EQ(updates[3].fill->order_id, "501");
    EXPECT_EQ(updates[3].fill->client_order_id, "kst-zec-1");
    EXPECT_EQ(updates[3].fill->symbol, "ZEC/USDT");
    EXPECT_EQ(updates[3].fill->side, types::Side::kBuy);
    EXPECT_EQ(updates[3].fill->quantity, D("0.020"));
    EXPECT_EQ(updates[3].fill->price, D("1250.00"));
    EXPECT_EQ(updates[3].fill->fee, D("0.025"));
    EXPECT_EQ(updates[3].fill->fee_asset, "USDT");
    EXPECT_EQ(updates[3].fill->liquidity, types::Liquidity::kMaker);
    EXPECT_EQ(updates[3].fill->time,
              types::FromEpochMillis(1'700'000'000'018));
    EXPECT_EQ(updates[3].order->state, types::OrderState::kFilled);
    EXPECT_EQ(updates[3].order->average_fill_price, D("1250"));

    // Verify exact fill_id parity with GetFills().
    f.http->Push("/api/v3/myTrades",
                 "[" +
                     Trade("777", "501", 1'700'000'000'018, true, true,
                           "1250.00", "0.020", "0.025", "USDT") +
                     "]");
    auto rest_fills = venue->GetFills(types::FromEpochMillis(kNowMs));
    ASSERT_OK(rest_fills);
    ASSERT_EQ(rest_fills->size(), 1u);
    EXPECT_EQ((*rest_fills)[0].fill_id, updates[3].fill->fill_id);

    // Verify Remember(501, ZEC/USDT) avoided a symbol scan on CancelOrder.
    f.http->Push("/api/v3/order", "{}");
    ASSERT_OK(venue->CancelOrder("501"));
    EXPECT_TRUE(f.http->To("/api/v3/order").size() == 1u);

    // Verify event-to-receipt latency was recorded (received kNowMs+45 vs E).
    const auto lat = f.latency.Summarize(false);
    ASSERT_EQ(lat.size(), 1u);
    EXPECT_EQ(lat[0].endpoint, "WS binanceus executionReport");
    EXPECT_EQ(lat[0].count, 4u);
    EXPECT_DOUBLE_EQ(lat[0].max_ms, 25.0);

    (*sub)->Stop();
}

TEST(BinanceUSStreamExecutions,
     ReportsImpossibleTradeFillOnceViaBadFillTrackerAndKeepsOrderUpdate) {
    kestrel::testing::ErrorLines errors;
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue();

    std::vector<ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"1","status":200,"result":{"subscriptionId":0}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, std::optional<bool>(true));
    updates.clear();

    const char* bad_trade =
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000020,"s":"ZECUSDT","c":"kst-bad-1","C":"",)"
        R"("S":"BUY","o":"MARKET","f":"GTC","q":"0.010","p":"0.00",)"
        R"("P":"0.00","g":-1,"x":"TRADE","X":"FILLED","r":"NONE","i":601,)"
        R"("l":"0.000","z":"0.010","L":"1200.00","n":"0","N":"USDT",)"
        R"("T":1700000000018,"t":888,"O":1700000000010,)"
        R"("Z":"12.00","m":false}})";
    f.wire->Fire(StreamFixture::Wire::Event::kMessage, bad_trade);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage, bad_trade);

    // Order state still delivered, corrupt fill dropped with catch_up = true,
    // and error logged once.
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_FALSE(updates[0].fill.has_value());
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->state, types::OrderState::kFilled);
    EXPECT_TRUE(updates[0].catch_up);
    EXPECT_TRUE(updates[1].catch_up);
    EXPECT_EQ(errors.Count("ZECUSDT:888"), 1u);

    (*sub)->Stop();
}

TEST(BinanceUSStreamExecutions,
     DrainsInFlightCallbackOnStopAndSurvivesVenueDestructionBeforeSubStop) {
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue();

    std::mutex sync;
    std::condition_variable cv;
    bool entered = false;
    bool release = false;
    std::atomic<bool> block_cb{false};
    std::atomic<bool> finished{false};
    std::atomic<bool> stop_done{false};

    auto sub = venue->StreamExecutions([&](const ExecutionUpdate&) {
        if (!block_cb.load(std::memory_order_acquire)) {
            return;
        }
        {
            std::unique_lock lock(sync);
            entered = true;
            cv.notify_all();
            cv.wait_for(lock, 5s, [&] { return release; });
        }
        std::this_thread::sleep_for(15ms);
        finished.store(true, std::memory_order_release);
    });
    ASSERT_OK(sub);
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"1","status":200,"result":{"subscriptionId":0}})");
    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1006 drop");
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    block_cb.store(true, std::memory_order_release);

    std::thread push_thread([&] {
        f.wire->Fire(
            StreamFixture::Wire::Event::kMessage,
            R"({"id":"2","status":200,"result":{"subscriptionId":1}})");
    });

    {
        std::unique_lock lock(sync);
        ASSERT_TRUE(cv.wait_for(lock, 5s, [&] { return entered; }));
    }

    std::thread stop_thread([&] {
        // Destroying the venue while a callback is in flight stops & drains
        // the stream before venue members go out of scope.
        venue.reset();
        EXPECT_TRUE(finished.load(std::memory_order_acquire));
        stop_done.store(true, std::memory_order_release);
    });

    std::this_thread::sleep_for(30ms);
    EXPECT_FALSE(stop_done.load(std::memory_order_acquire));

    {
        std::lock_guard lock(sync);
        release = true;
    }
    cv.notify_all();

    push_thread.join();
    stop_thread.join();
    EXPECT_TRUE(stop_done.load(std::memory_order_acquire));

    // Stopping the subscription after the venue is gone is a safe no-op.
    (*sub)->Stop();
}

TEST(BinanceUSStreamExecutions,
     DeduplicatesConsecutiveSubscribeErrorLogsAndHandlesRejectedOrder) {
    kestrel::testing::ErrorLines errors;
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue();

    std::vector<ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    // Three consecutive 500 subscribe failures log spdlog::error only once,
    // downgrading repeats until a 200 subscribe ack resets the streak.
    for (int i = 1; i <= 3; ++i) {
        f.wire->Fire(StreamFixture::Wire::Event::kOpen);
        f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                     "{\"id\":\"" + std::to_string(i) +
                         "\",\"status\":500,\"error\":{\"code\":-1000,"
                         "\"msg\":\"Internal error\"}}");
    }
    EXPECT_TRUE(updates.empty());
    EXPECT_EQ(errors.Count("user-data subscription failed"), 1u);
    EXPECT_EQ(f.wire->closes, 3);

    // Recovery resets the failure streak and emits live = true.
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"4","status":200,"result":{"subscriptionId":0}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, std::optional<bool>(true));
    updates.clear();

    // REJECTED order with O = -1 leaves created_time unset and populates
    // reason.
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000050,"s":"ZECUSDT","c":"kst-rej-1","C":"",)"
        R"("S":"BUY","o":"LIMIT","f":"GTC","q":"0.010","p":"1250.00",)"
        R"("P":"0.00","g":-1,"x":"REJECTED","X":"REJECTED",)"
        R"("r":"INSUFFICIENT_BALANCE","i":701,"l":"0.00","z":"0.00",)"
        R"("L":"0.00","n":"0","N":null,"T":1700000000050,"t":-1,"O":-1,)"
        R"("Z":"0.00","m":false}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_FALSE(updates[0].fill.has_value());
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->state, types::OrderState::kRejected);
    EXPECT_EQ(updates[0].order->reason, "INSUFFICIENT_BALANCE");
    EXPECT_EQ(updates[0].order->created_time, types::Timestamp{});

    (*sub)->Stop();
}

TEST(
    BinanceUSStreamExecutions,
    SubscribeAndClockResyncFailuresBackOffOffSocketThreadAndCancelOnStop) {
    kestrel::testing::ErrorLines errors;
    StreamFixture f;
    // Initial /api/v3/time succeeds; subsequent ResyncClock() calls fail.
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue({"ZEC/USDT"},
                         {"ws-key-alpha", "ws-secret-bravo"}, 80ms);

    std::vector<ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    // Streak 1: -1021 + failed ResyncClock() logs error once, returns from
    // on_message immediately without blocking the socket thread, and closes
    // after ~80 ms on the watchdog thread.
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    const auto t0 = std::chrono::steady_clock::now();
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"id":"1","status":400,"error":{"code":-1021,"msg":"skewed"}})");
    EXPECT_LT(std::chrono::steady_clock::now() - t0, 40ms);
    {
        std::lock_guard lock(f.wire->mutex);
        EXPECT_EQ(f.wire->closes, 0);
    }
    EXPECT_TRUE(f.wire->WaitForCloses(1));
    EXPECT_GE(std::chrono::steady_clock::now() - t0, 60ms);
    EXPECT_EQ(errors.Count("clock resync failed after -1021"), 1u);

    // Streak 2: 500 subscribe failure also returns immediately from on_message
    // while doubling the scheduled reconnect delay to ~160 ms.
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    const auto t1 = std::chrono::steady_clock::now();
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"id":"2","status":500,"error":{"code":-1000,"msg":"busy"}})");
    EXPECT_LT(std::chrono::steady_clock::now() - t1, 40ms);
    {
        std::lock_guard lock(f.wire->mutex);
        EXPECT_EQ(f.wire->closes, 1);
    }
    EXPECT_TRUE(f.wire->WaitForCloses(2));
    EXPECT_GE(std::chrono::steady_clock::now() - t1, 120ms);
    EXPECT_EQ(errors.Count("user-data subscription failed"), 0u);

    // Recovery resets failure streak and emits live = true; a subsequent -1022
    // INVALID_SIGNATURE (status 400) after a disconnect keeps live = false and
    // does NOT schedule Reconnect().
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"3","status":200,"result":{"subscriptionId":0}})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, std::optional<bool>(true));
    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1006 gone");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[1].live, std::optional<bool>(false));
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"id":"4","status":400,"error":{"code":-1022,)"
        R"("msg":"Signature for this request is not valid."}})");
    EXPECT_EQ(errors.Count("code -1022"), 1u);
    EXPECT_EQ(updates.size(), 2u);
    EXPECT_EQ(f.wire->closes, 2);

    (*sub)->Stop();

    // Long post-subscribe-failure backoff (10 s) cancels immediately on Stop()
    // without blocking either on_message or Stop().
    StreamFixture f2;
    f2.http->Push("/api/v3/time",
                  "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue2 = f2.Venue({"ZEC/USDT"},
                           {"ws-key-alpha", "ws-secret-bravo"}, 10s);
    auto sub2 = venue2->StreamExecutions([](const ExecutionUpdate&) {});
    ASSERT_OK(sub2);
    f2.wire->Fire(StreamFixture::Wire::Event::kOpen);
    const auto msg_start = std::chrono::steady_clock::now();
    f2.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"id":"1","status":503,"error":{"code":-1001,"msg":"overloaded"}})");
    EXPECT_LT(std::chrono::steady_clock::now() - msg_start, 50ms);
    EXPECT_EQ(f2.wire->closes, 0);

    const auto stop_start = std::chrono::steady_clock::now();
    (*sub2)->Stop();
    EXPECT_LT(std::chrono::steady_clock::now() - stop_start, 500ms);
    EXPECT_EQ(f2.wire->closes, 0);
}

TEST(BinanceUSStreamExecutions,
     ExecutionReportUsesRememberIfAbsentSoCollidingOrderIdsDoNotClobberPlaced) {
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue({"BTC/USDT", "ZEC/USDT"});

    // Place order 501 on BTC/USDT so mOrderSymbols["501"] = "BTC/USDT".
    f.http->PushBodyFn("/api/v3/order", [](const net::HttpRequest& req) {
        const std::string cid = QueryValue(req.raw_query, "newClientOrderId");
        return Order("BTCUSDT", 501, "NEW", "LIMIT", "BUY", "30000.00", "0.010",
                     "0", "0", "0.00", cid);
    });
    types::OrderRequest btc_buy;
    btc_buy.symbol = "BTC/USDT";
    btc_buy.side = types::Side::kBuy;
    btc_buy.type = types::OrderType::kLimit;
    btc_buy.quantity = D("0.010");
    btc_buy.limit_price = D("30000.00");
    ASSERT_OK(venue->PlaceOrder(btc_buy));

    auto sub = venue->StreamExecutions([](const ExecutionUpdate&) {});
    ASSERT_OK(sub);
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    f.wire->Fire(StreamFixture::Wire::Event::kMessage,
                 R"({"id":"1","status":200,"result":{"subscriptionId":0}})");

    // ZEC/USDT executionReport with colliding per-symbol orderId 501 must NOT
    // overwrite BTC/USDT in mOrderSymbols.
    f.wire->Fire(
        StreamFixture::Wire::Event::kMessage,
        R"({"subscriptionId":0,"event":{"e":"executionReport",)"
        R"("E":1700000000020,"s":"ZECUSDT","c":"other-zec","C":"",)"
        R"("S":"BUY","o":"LIMIT","f":"GTC","q":"0.010","p":"1200.00",)"
        R"("P":"0.00","g":-1,"x":"NEW","X":"NEW","r":"NONE","i":501,)"
        R"("l":"0.00","z":"0.00","L":"0.00","n":"0","N":null,)"
        R"("T":1700000000020,"t":-1,"O":1700000000020,"Z":"0.00","m":false}})");

    f.http->Push("/api/v3/order", "{}");
    ASSERT_OK(venue->CancelOrder("501"));
    const auto cancels = f.http->To("/api/v3/order");
    ASSERT_EQ(cancels.size(), 2u);
    EXPECT_EQ(QueryValue(cancels[1].raw_query, "symbol"), "BTCUSDT");

    (*sub)->Stop();
}

TEST(BinanceUSStreamExecutions,
     ReentrantStopAndSelfDestructionInsideCallbackOnSocketThreadAreSafe) {
    // 1. Re-entrant sub->Stop() on simulated socket thread.
    {
        StreamFixture f;
        f.wire->simulate_socket_thread = true;
        f.http->Push("/api/v3/time",
                     "{\"serverTime\":" + std::to_string(kNowMs) + "}");
        auto venue = f.Venue();

        int seen = 0;
        std::unique_ptr<data::Subscription> sub;
        auto started = venue->StreamExecutions([&](const ExecutionUpdate&) {
            ++seen;
            sub->Stop();
        });
        ASSERT_OK(started);
        sub = std::move(*started);

        f.wire->Fire(StreamFixture::Wire::Event::kOpen);
        f.wire->Fire(
            StreamFixture::Wire::Event::kMessage,
            R"({"id":"1","status":200,"result":{"subscriptionId":0}})");
        f.wire->Fire(
            StreamFixture::Wire::Event::kMessage,
            R"({"subscriptionId":0,"event":{"e":"executionReport",)"
            R"("E":1700000000020,"s":"ZECUSDT","c":"kst-1","C":"",)"
            R"("S":"BUY","o":"LIMIT","f":"GTC","q":"0.010","p":"1200.00",)"
            R"("P":"0.00","g":-1,"x":"NEW","X":"NEW","r":"NONE","i":801,)"
            R"("l":"0.00","z":"0.00","L":"0.00","n":"0","N":null,)"
            R"("T":1700000000020,"t":-1,"O":1700000000020,"Z":"0.00",)"
            R"("m":false}})");
        EXPECT_EQ(seen, 1);
        EXPECT_EQ(f.wire->stop_reconnecting, 1);
        EXPECT_EQ(f.wire->closes, 1);

        sub.reset();
        EXPECT_EQ(f.wire->stopped, 1);
    }

    // 2. Re-entrant sub.reset() (self-destruction) on simulated socket thread.
    {
        StreamFixture f;
        f.wire->simulate_socket_thread = true;
        f.http->Push("/api/v3/time",
                     "{\"serverTime\":" + std::to_string(kNowMs) + "}");
        auto venue = f.Venue();

        auto guard_val = std::make_shared<int>(99);
        int read_after_reset = 0;
        std::unique_ptr<data::Subscription> sub;
        auto started = venue->StreamExecutions(
            [&, guard_val](const ExecutionUpdate& u) {
                if (!u.order) {
                    return;
                }
                sub.reset();
                read_after_reset = *guard_val;
            });
        ASSERT_OK(started);
        sub = std::move(*started);

        f.wire->Fire(StreamFixture::Wire::Event::kOpen);
        f.wire->Fire(
            StreamFixture::Wire::Event::kMessage,
            R"({"id":"1","status":200,"result":{"subscriptionId":0}})");
        f.wire->Fire(
            StreamFixture::Wire::Event::kMessage,
            R"({"subscriptionId":0,"event":{"e":"executionReport",)"
            R"("E":1700000000020,"s":"ZECUSDT","c":"kst-2","C":"",)"
            R"("S":"BUY","o":"LIMIT","f":"GTC","q":"0.010","p":"1200.00",)"
            R"("P":"0.00","g":-1,"x":"NEW","X":"NEW","r":"NONE","i":802,)"
            R"("l":"0.00","z":"0.00","L":"0.00","n":"0","N":null,)"
            R"("T":1700000000020,"t":-1,"O":1700000000020,"Z":"0.00",)"
            R"("m":false}})");

        EXPECT_EQ(read_after_reset, 99);
        EXPECT_TRUE(f.wire->WaitForStopped(1));
    }
}

TEST(BinanceUSStreamExecutions, CountsReconnectsAndPreservesCountAfterStop) {
    StreamFixture f;
    f.http->Push("/api/v3/time",
                 "{\"serverTime\":" + std::to_string(kNowMs) + "}");
    auto venue = f.Venue();
    auto sub = venue->StreamExecutions([](const ExecutionUpdate&) {});
    ASSERT_OK(sub);
    EXPECT_EQ((*sub)->ReconnectCount(), 0u);

    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    EXPECT_EQ((*sub)->ReconnectCount(), 0u);

    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1006 dropped");
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    EXPECT_EQ((*sub)->ReconnectCount(), 1u);

    f.wire->Fire(StreamFixture::Wire::Event::kClose, "1001 rollover");
    f.wire->Fire(StreamFixture::Wire::Event::kOpen);
    EXPECT_EQ((*sub)->ReconnectCount(), 2u);

    (*sub)->Stop();
    EXPECT_EQ((*sub)->ReconnectCount(), 2u);
}

TEST(BinanceUSTradingVenue,
     GetFillsForSymbolsFetchesExtraAccountSymbolsThroughWrappers) {
    Fixture f;
    // Active venue is scoped to ZEC/USDT only (multi-slot active symbols U).
    std::shared_ptr<TradingVenue> raw = f.Venue({"ZEC/USDT"});
    RiskLimits limits;
    limits.max_open_orders = 5;
    auto gated = std::make_shared<RiskGatedVenue>(raw, limits);
    SessionGatedVenue wrapped(gated, types::MarketHours::AlwaysOpen(),
                              [&] { return f.now; });

    f.http->Push("/api/v3/myTrades",
                 "[" + Trade("1", "11", kNowMs - 100, true, true) + "]");
    f.http->Push(
        "/api/v3/myTrades",
        "[" +
            std::string("{\"symbol\":\"BTCUSDT\",\"id\":9,\"orderId\":22,"
                        "\"price\":\"60000.00\",\"qty\":\"0.001\","
                        "\"quoteQty\":\"60\",\"commission\":\"0\","
                        "\"commissionAsset\":\"USDT\",\"time\":") +
            std::to_string(kNowMs - 500) +
            ",\"isBuyer\":true,\"isMaker\":false,\"isBestMatch\":true}]");

    // Duplicate/unnormalized symbols are normalized and queried once each.
    const std::vector<types::Symbol> account_syms = {
        "ZEC/USDT", "btc/usdt", "BTC/USDT"};
    auto synced = wrapped.GetFillsForSymbols(account_syms, f.now - 1h);
    ASSERT_OK(synced);
    ASSERT_EQ(synced->size(), 2u);
    EXPECT_EQ((*synced)[0].fill_id, "BTCUSDT:9");
    EXPECT_EQ((*synced)[0].symbol, "BTC/USDT");
    EXPECT_EQ((*synced)[1].fill_id, "ZECUSDT:1");
    EXPECT_EQ((*synced)[1].symbol, "ZEC/USDT");

    // Regular GetFills remains strictly scoped to active symbol ZEC/USDT.
    f.http->Push("/api/v3/myTrades",
                 "[" + Trade("2", "12", kNowMs - 50, false, true) + "]");
    auto active_only = wrapped.GetFills(f.now - 1h);
    ASSERT_OK(active_only);
    ASSERT_EQ(active_only->size(), 1u);
    EXPECT_EQ((*active_only)[0].fill_id, "ZECUSDT:2");

    const auto sent = f.http->To("/api/v3/myTrades");
    ASSERT_EQ(sent.size(), 3u);
    EXPECT_EQ(QueryValue(sent[0].raw_query, "symbol"), "ZECUSDT");
    EXPECT_EQ(QueryValue(sent[1].raw_query, "symbol"), "BTCUSDT");
    EXPECT_EQ(QueryValue(sent[2].raw_query, "symbol"), "ZECUSDT");
}

}  // namespace kestrel::trading
