#include "kestrel/trading/kraken_trading_venue.hpp"

#include <atomic>
#include <condition_variable>
#include <deque>
#include <limits>
#include <map>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "error_lines.hpp"
#include "kestrel/backtest/replay_data_source.hpp"
#include "kestrel/trading/order_recovery.hpp"
#include "kestrel/trading/client_order_id.hpp"
#include "kestrel/util/json.hpp"
#include "kestrel/util/url.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using namespace std::chrono_literals;

// Official Kraken documentation test private key (base64).
constexpr const char* kTestSecret =
    "kQH5HW/8p1uGOVjbgWA7FunAmGO8lsSUXNsu3eow76sz84Q18fWxnyRzBHCd3pd5nE9qa99HAZ"
    "tuZuj6F1huXg==";
constexpr const char* kTestKey = "kraken-secret-key-value";

class FakeHttp : public net::HttpClient {
   public:
    void Push(std::string body, int status = 200) {
        std::lock_guard lock(mMutex);
        mScript.push_back(net::HttpResponse{status, std::move(body), {}});
    }
    void PushError(types::Error error) {
        std::lock_guard lock(mMutex);
        mScript.push_back(std::unexpected(std::move(error)));
    }

    std::vector<net::HttpRequest> Requests() const {
        std::lock_guard lock(mMutex);
        return mRequests;
    }
    void ClearRequests() {
        std::lock_guard lock(mMutex);
        mRequests.clear();
    }

    void PushDelay(std::chrono::milliseconds delay) {
        std::lock_guard lock(mMutex);
        mDelays.push_back(delay);
    }

    types::Result<net::HttpResponse> Send(const net::HttpRequest& r) override {
        std::chrono::milliseconds delay{0};
        {
            std::lock_guard lock(mMutex);
            if (!mDelays.empty()) {
                delay = mDelays.front();
                mDelays.pop_front();
            }
        }
        if (delay.count() > 0) {
            std::this_thread::sleep_for(delay);
        }
        std::lock_guard lock(mMutex);
        mRequests.push_back(r);
        if (mScript.empty()) {
            return types::MakeError(types::ErrorCategory::kInternal,
                                    "unscripted request to " + r.url);
        }
        auto next = std::move(mScript.front());
        mScript.pop_front();
        return next;
    }

   private:
    mutable std::mutex mMutex;
    std::deque<types::Result<net::HttpResponse>> mScript;
    std::deque<std::chrono::milliseconds> mDelays;
    std::vector<net::HttpRequest> mRequests;
};

// Decodes a simple application/x-www-form-urlencoded body for assertions.
std::map<std::string, std::string> ParseForm(std::string_view body) {
    std::map<std::string, std::string> out;
    while (!body.empty()) {
        const auto amp = body.find('&');
        const auto part = body.substr(0, amp);
        const auto eq = part.find('=');
        if (eq != std::string_view::npos) {
            out.emplace(util::UrlDecode(part.substr(0, eq)),
                        util::UrlDecode(part.substr(eq + 1)));
        }
        if (amp == std::string_view::npos) {
            break;
        }
        body.remove_prefix(amp + 1);
    }
    return out;
}

void ExpectNoSecretsIn(std::string_view text) {
    EXPECT_EQ(text.find(kTestKey), std::string_view::npos) << text;
    EXPECT_EQ(text.find(kTestSecret), std::string_view::npos) << text;
}

class KrakenTradingVenueTest : public ::testing::Test {
   protected:
    KrakenTradingVenueTest() {
        data->SetSymbolInfo(
            {"BTC/USD", D("0.1"), D("0.0001"), D("0.0001"), D("0.5")});
        data->SetSymbolInfo(
            {"ETH/USD", D("0.01"), D("0.001"), D("0.001"), D("0.5")});
    }

    std::unique_ptr<trading::KrakenTradingVenue> Make(
        std::vector<types::Symbol> symbols = {"BTC/USD"},
        config::KrakenCredentials creds = {kTestKey, kTestSecret}) {
        trading::KrakenTradingVenue::Options opts;
        opts.rest_base_url = "https://api.kraken.test";
        opts.counter_per_second = 10'000;
        opts.counter_burst = 10'000;
        opts.orders_per_second = 10'000;
        opts.order_burst = 10'000;
        opts.retry.initial_delay = 5ms;
        opts.retry.jitter = 0;
        opts.clock = [this] { return now; };
        opts.sleeper = [this](std::chrono::milliseconds d) {
            sleeps.push_back(d);
        };
        return std::make_unique<trading::KrakenTradingVenue>(
            std::move(creds), data, std::move(symbols), http, std::move(opts));
    }

    std::shared_ptr<FakeHttp> http = std::make_shared<FakeHttp>();
    std::shared_ptr<backtest::ReplayDataSource> data =
        std::make_shared<backtest::ReplayDataSource>();
    types::Timestamp now = types::FromEpochMillis(1'700'000'000'123);
    std::vector<std::chrono::milliseconds> sleeps;
};

TEST(KrakenSignature, MatchesOfficialKrakenTestVector) {
    auto sign = trading::SignKrakenRequest(
        "/0/private/AddOrder", "1616492376594",
        "nonce=1616492376594&ordertype=limit&pair=XBTUSD&price=37500&type=buy&"
        "volume=1.25",
        kTestSecret);
    ASSERT_OK(sign);
    EXPECT_EQ(
        *sign,
        "4/dpxb3iT4tp/ZCVEwSnEsLxx0bqyhLpdfOpc6fn7OR8+UClSV5n9E6aSS8MPtnRfp32bA"
        "b0nmbRn6H8ndwLUQ==");
}

TEST(KrakenSignature, RejectsEmptyOrMalformedSecret) {
    EXPECT_EQ(
        trading::SignKrakenRequest("/0/private/BalanceEx", "1", "nonce=1", "")
            .error()
            .category,
        types::ErrorCategory::kAuth);
    EXPECT_EQ(trading::SignKrakenRequest("/0/private/BalanceEx", "1", "nonce=1",
                                         "not-base64!")
                  .error()
                  .category,
              types::ErrorCategory::kAuth);
}

TEST_F(KrakenTradingVenueTest,
       SignsEveryRequestWithStrictlyIncreasingNoncesAcrossThreads) {
    auto venue = Make();
    constexpr int kThreads = 4;
    constexpr int kPerThread = 10;
    for (int i = 0; i < kThreads * kPerThread; ++i) {
        http->Push(R"({"error":[],"result":{}})");
    }

    std::vector<std::thread> threads;
    for (int t = 0; t < kThreads; ++t) {
        threads.emplace_back([&] {
            for (int i = 0; i < kPerThread; ++i) {
                EXPECT_TRUE(venue->GetBalances().has_value());
            }
        });
    }
    for (auto& t : threads) {
        t.join();
    }

    const auto seen = http->Requests();
    ASSERT_EQ(seen.size(), static_cast<std::size_t>(kThreads * kPerThread));
    std::uint64_t prev = 0;
    for (const auto& req : seen) {
        EXPECT_EQ(req.method, net::HttpMethod::kPost);
        EXPECT_EQ(req.url, "https://api.kraken.test/0/private/BalanceEx");
        EXPECT_EQ(req.headers.at("Content-Type"),
                  "application/x-www-form-urlencoded");
        EXPECT_EQ(req.headers.at("API-Key"), kTestKey);
        const auto form = ParseForm(req.body);
        const auto nonce = std::stoull(form.at("nonce"));
        EXPECT_GT(nonce, prev);
        prev = nonce;
        auto expected = trading::SignKrakenRequest(
            "/0/private/BalanceEx", form.at("nonce"), req.body, kTestSecret);
        ASSERT_OK(expected);
        EXPECT_EQ(req.headers.at("API-Sign"), *expected);
    }
}

TEST_F(KrakenTradingVenueTest,
       InvalidCredentialsFailWithoutNetworkCallOrSecretLeak) {
    auto bad_secret = Make({"BTC/USD"}, {kTestKey, "bad-secret-value"});
    auto r1 = bad_secret->GetBalances();
    ASSERT_FALSE(r1);
    EXPECT_EQ(r1.error().category, types::ErrorCategory::kAuth);
    EXPECT_EQ(r1.error().ToString().find("bad-secret-value"),
              std::string::npos);
    ExpectNoSecretsIn(r1.error().ToString());

    auto empty_key = Make({"BTC/USD"}, {"", kTestSecret});
    auto r2 = empty_key->GetBalances();
    ASSERT_FALSE(r2);
    EXPECT_EQ(r2.error().category, types::ErrorCategory::kAuth);
    ExpectNoSecretsIn(r2.error().ToString());
    EXPECT_TRUE(http->Requests().empty());
}

TEST_F(KrakenTradingVenueTest, PlacesMarketLimitPostOnlyFokAndStopOrders) {
    auto venue = Make();

    // 1. Limit post-only buy: price rounded down to 0.1 tick, quantity down to
    // 0.0001 lot.
    http->Push(
        R"({"error":[],"result":{"descr":{"order":"buy"},"txid":["O1"]}})");
    types::OrderRequest limit;
    limit.symbol = "BTC/USD";
    limit.side = types::Side::kBuy;
    limit.type = types::OrderType::kLimit;
    limit.quantity = D("0.12349");
    limit.limit_price = D("50000.19");
    limit.post_only = true;
    auto ack1 = venue->PlaceOrder(limit);
    ASSERT_OK(ack1);
    EXPECT_EQ(ack1->order_id, "O1");
    EXPECT_EQ(ack1->state, types::OrderState::kNew);
    EXPECT_LE(ack1->client_order_id.size(), 18u);
    EXPECT_EQ(ack1->client_order_id.rfind("kst", 0), 0u);

    auto f1 = ParseForm(http->Requests().back().body);
    EXPECT_EQ(f1.at("pair"), "BTC/USD");
    EXPECT_EQ(f1.at("type"), "buy");
    EXPECT_EQ(f1.at("ordertype"), "limit");
    EXPECT_EQ(f1.at("price"), "50000.1");
    EXPECT_EQ(f1.at("volume"), "0.1234");
    EXPECT_EQ(f1.at("timeinforce"), "GTC");
    EXPECT_EQ(f1.at("oflags"), "post,fciq");
    EXPECT_EQ(f1.at("cl_ord_id"), ack1->client_order_id);

    // 2. IOC limit sell with a caller-supplied UUID client_order_id.
    http->Push(R"({"error":[],"result":{"txid":["O2"]}})");
    types::OrderRequest ioc;
    ioc.symbol = "BTC/USD";
    ioc.side = types::Side::kSell;
    ioc.type = types::OrderType::kLimit;
    ioc.quantity = D("0.01");
    ioc.limit_price = D("51000.01");  // sell limit rounds up to 51000.1
    ioc.time_in_force = types::TimeInForce::kIoc;
    ioc.client_order_id = "6d1b345e-2821-40e2-ad83-4ecb18a06876";
    auto ack2 = venue->PlaceOrder(ioc);
    ASSERT_OK(ack2);
    EXPECT_EQ(ack2->order_id, "O2");
    EXPECT_EQ(ack2->client_order_id, ioc.client_order_id);
    auto f2 = ParseForm(http->Requests().back().body);
    EXPECT_EQ(f2.at("price"), "51000.1");
    EXPECT_EQ(f2.at("timeinforce"), "IOC");
    // A sell's fee is taken in the quote asset, as the fills report it.
    EXPECT_EQ(f2.at("oflags"), "fciq");

    // 3. FOK limit buy.
    http->Push(R"({"error":[],"result":{"txid":["O-FOK"]}})");
    types::OrderRequest fok = ioc;
    fok.side = types::Side::kBuy;
    fok.time_in_force = types::TimeInForce::kFok;
    fok.client_order_id = "kst-fok-1";
    ASSERT_OK(venue->PlaceOrder(fok));
    EXPECT_EQ(ParseForm(http->Requests().back().body).at("timeinforce"), "FOK");

    // 4. Stop-loss sell: trigger goes in `price`.
    http->Push(R"({"error":[],"result":{"txid":["O3"]}})");
    types::OrderRequest stop;
    stop.symbol = "BTC/USD";
    stop.side = types::Side::kSell;
    stop.type = types::OrderType::kStop;
    stop.quantity = D("0.05");
    stop.stop_price = D("48999.96");  // nearest tick: 49000.0
    auto ack3 = venue->PlaceOrder(stop);
    ASSERT_OK(ack3);
    auto f3 = ParseForm(http->Requests().back().body);
    EXPECT_EQ(f3.at("ordertype"), "stop-loss");
    EXPECT_EQ(f3.at("price"), "49000.0");
    EXPECT_EQ(f3.at("volume"), "0.0500");
    EXPECT_EQ(f3.at("oflags"), "fciq");

    // 5. Market buy.
    http->Push(R"({"error":[],"result":{"txid":["O4"]}})");
    types::OrderRequest market;
    market.symbol = "BTC/USD";
    market.side = types::Side::kBuy;
    market.type = types::OrderType::kMarket;
    market.quantity = D("0.01");
    ASSERT_OK(venue->PlaceOrder(market));
    auto f4 = ParseForm(http->Requests().back().body);
    EXPECT_EQ(f4.at("ordertype"), "market");
    EXPECT_FALSE(f4.contains("price"));
    EXPECT_EQ(f4.at("oflags"), "fciq");
}

TEST_F(KrakenTradingVenueTest, RejectsUnsupportedAndInvalidOrdersLocally) {
    auto venue = Make();

    types::OrderRequest day;
    day.symbol = "BTC/USD";
    day.quantity = D("0.01");
    day.time_in_force = types::TimeInForce::kDay;
    EXPECT_EQ(venue->PlaceOrder(day).error().category,
              types::ErrorCategory::kUnsupported);

    types::OrderRequest ioc_stop;
    ioc_stop.symbol = "BTC/USD";
    ioc_stop.type = types::OrderType::kStop;
    ioc_stop.stop_price = D("49000");
    ioc_stop.quantity = D("0.01");
    ioc_stop.time_in_force = types::TimeInForce::kIoc;
    EXPECT_EQ(venue->PlaceOrder(ioc_stop).error().category,
              types::ErrorCategory::kUnsupported);

    types::OrderRequest bad_client_id;
    bad_client_id.symbol = "BTC/USD";
    bad_client_id.quantity = D("0.01");
    bad_client_id.client_order_id = "this-id-is-longer-than-18-chars";
    EXPECT_EQ(venue->PlaceOrder(bad_client_id).error().category,
              types::ErrorCategory::kInvalidArgument);

    types::OrderRequest below_costmin;
    below_costmin.symbol = "BTC/USD";
    below_costmin.type = types::OrderType::kLimit;
    below_costmin.limit_price = D("1000");
    below_costmin.quantity = D("0.0001");  // 0.10 < costmin 0.5
    EXPECT_EQ(venue->PlaceOrder(below_costmin).error().category,
              types::ErrorCategory::kRejected);

    EXPECT_TRUE(http->Requests().empty());
}

TEST_F(KrakenTradingVenueTest, TestOrderSendsValidateTrueAndPropagatesErrors) {
    auto venue = Make();
    http->Push(R"({"error":[],"result":{"descr":{"order":"buy"}}})");

    types::OrderRequest req;
    req.symbol = "BTC/USD";
    req.quantity = D("0.01");
    ASSERT_OK(venue->TestOrder(req));
    ASSERT_EQ(http->Requests().size(), 1u);
    EXPECT_EQ(ParseForm(http->Requests()[0].body).at("validate"), "true");

    http->Push(R"({"error":["EOrder:Insufficient funds"]})");
    auto err = venue->TestOrder(req);
    ASSERT_FALSE(err);
    EXPECT_EQ(err.error().category, types::ErrorCategory::kInsufficientFunds);
    ExpectNoSecretsIn(err.error().ToString());
}

TEST_F(KrakenTradingVenueTest,
       PlaceOrderNeverRetriesAndRecoversUnknownOutcome) {
    auto venue = Make();

    // 1. Rate-limit error on AddOrder is NOT retried.
    http->Push(R"({"error":["EOrder:Rate limit exceeded"]})");
    types::OrderRequest req;
    req.symbol = "BTC/USD";
    req.quantity = D("0.01");
    req.client_order_id = "kst-rate-1";
    auto rate = venue->PlaceOrder(req);
    ASSERT_FALSE(rate);
    EXPECT_EQ(rate.error().category, types::ErrorCategory::kRateLimit);
    EXPECT_EQ(http->Requests().size(), 1u);

    // 2. Timeout on AddOrder: ignores manual orders without cl_ord_id, ignores
    // other cl_ord_ids, ignores an old closed order from hours earlier that
    // reused the same cl_ord_id, and finds the new order filled (`closetm`) on
    // the second look.
    http->ClearRequests();
    http->PushError({types::ErrorCategory::kTimeout, "timed out", std::nullopt,
                     std::nullopt, std::nullopt});
    // Look 1: OpenOrders has a manual order (no cl_ord_id) and another order;
    // ClosedOrders has an old order with the same cl_ord_id from an hour ago!
    http->Push(R"({"error":[],"result":{"open":{
        "O-MANUAL":{"status":"open","opentm":1700000000.1,
                    "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"48000.0"},
                    "vol":"0.5","vol_exec":"0"},
        "O-OTHER":{"cl_ord_id":"other-id","status":"open","opentm":1700000000.1,
                   "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"48000.0"},
                   "vol":"0.5","vol_exec":"0"}
    }}})");
    http->Push(R"({"error":[],"result":{"closed":{
        "O-STALE":{"cl_ord_id":"kst-timeout-1","status":"closed",
                   "opentm":1699996000.0,"closetm":1699996005.0,
                   "descr":{"pair":"XBTUSD","type":"buy","ordertype":"market","price":"0"},
                   "vol":"0.01","vol_exec":"0.01","price":"49000.0"}
    }}})");
    // Look 2: empty in OpenOrders, found filled in ClosedOrders with `closetm`.
    http->Push(R"({"error":[],"result":{"open":{}}})");
    http->Push(R"({"error":[],"result":{"closed":{
        "O-FILLED":{"cl_ord_id":"kst-timeout-1","status":"closed",
                    "opentm":1700000000.25,"closetm":1700000001.5,
                    "descr":{"pair":"XBTUSD","type":"buy","ordertype":"market",
                             "price":"0","price2":"0"},
                    "vol":"0.01","vol_exec":"0.01","cost":"500.0","price":"50000.0"}
    }}})");

    req.client_order_id = "kst-timeout-1";
    auto recovered = venue->PlaceOrder(req);
    ASSERT_OK(recovered);
    EXPECT_EQ(recovered->order_id, "O-FILLED");
    EXPECT_EQ(recovered->client_order_id, "kst-timeout-1");
    EXPECT_EQ(recovered->state, types::OrderState::kFilled);
    EXPECT_EQ(recovered->time, types::FromEpochMillis(1'700'000'001'500));
    EXPECT_EQ(sleeps, std::vector<std::chrono::milliseconds>{1000ms});
    ASSERT_EQ(http->Requests().size(), 5u);
    EXPECT_EQ(http->Requests()[0].url,
              "https://api.kraken.test/0/private/AddOrder");
    EXPECT_EQ(http->Requests()[1].url,
              "https://api.kraken.test/0/private/OpenOrders");
    EXPECT_EQ(http->Requests()[2].url,
              "https://api.kraken.test/0/private/ClosedOrders");
    EXPECT_EQ(ParseForm(http->Requests()[2].body).at("start"), "1699999700");

    // Generated cl_ord_id omits `start` and recovers even when the local clock
    // runs 10 minutes ahead of Kraken's opentm.
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"descr":{"order":"buy"}}})");
    types::OrderRequest probe;
    probe.symbol = "BTC/USD";
    probe.quantity = D("0.01");
    ASSERT_OK(venue->TestOrder(probe));
    const std::string first_gen =
        ParseForm(http->Requests()[0].body).at("cl_ord_id");
    ASSERT_EQ(first_gen.size(), 9u);  // "kst" + 5-char tag + "1"
    const std::string next_gen = first_gen.substr(0, 8) + "2";

    http->ClearRequests();
    http->PushError({types::ErrorCategory::kTimeout, "timed out", std::nullopt,
                     std::nullopt, std::nullopt});
    http->Push(R"({"error":[],"result":{"open":{}}})");
    http->Push(R"({"error":[],"result":{"closed":{
        "O-SKEW":{"cl_ord_id":")" +
               next_gen + R"(","status":"closed",
                  "opentm":1699999400.0,"closetm":1699999401.0,
                  "descr":{"pair":"XBTUSD","type":"buy","ordertype":"market","price":"0"},
                  "vol":"0.01","vol_exec":"0.01","price":"50000.0"}
    }}})");
    auto from_skew = venue->PlaceOrder(probe);
    ASSERT_OK(from_skew);
    EXPECT_EQ(from_skew->order_id, "O-SKEW");
    EXPECT_FALSE(ParseForm(http->Requests()[2].body).contains("start"));

    // 3. Non-JSON 200 (proxy HTML) and missing-txid 200 both trigger lookup!
    http->ClearRequests();
    http->Push("<html>gateway hiccup</html>", 200);
    http->Push(R"({"error":[],"result":{"open":{
        "O-PROXY":{"cl_ord_id":"kst-proxy-1","status":"open","opentm":1700000000.5,
                   "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"50000.0"},
                   "vol":"0.01","vol_exec":"0"}
    }}})");
    req.type = types::OrderType::kLimit;
    req.limit_price = D("50000.0");
    req.client_order_id = "kst-proxy-1";
    auto from_html = venue->PlaceOrder(req);
    ASSERT_OK(from_html);
    EXPECT_EQ(from_html->order_id, "O-PROXY");

    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"descr":{"order":"buy"}}})", 200);
    http->Push(R"({"error":[],"result":{"open":{
        "O-NOTXID":{"cl_ord_id":"kst-notxid-1","status":"open","opentm":1700000000.5,
                    "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"50000.0"},
                    "vol":"0.01","vol_exec":"0"}
    }}})");
    req.client_order_id = "kst-notxid-1";
    auto from_notxid = venue->PlaceOrder(req);
    ASSERT_OK(from_notxid);
    EXPECT_EQ(from_notxid->order_id, "O-NOTXID");

    // 4. EService:Unavailable triggers lookup, and if lookup itself fails with
    // auth/network error, reports that failure clearly.
    http->ClearRequests();
    http->Push(R"({"error":["EService:Unavailable"]})");
    http->Push(R"({"error":["EAPI:Invalid nonce"]})");
    req.client_order_id = "kst-unavail-1";
    auto unavail = venue->PlaceOrder(req);
    ASSERT_FALSE(unavail);
    EXPECT_EQ(unavail.error().category, types::ErrorCategory::kServer);
    EXPECT_NE(unavail.error().message.find(
                  "order kst-unavail-1 could not be looked up either"),
              std::string::npos);
    ExpectNoSecretsIn(unavail.error().ToString());
}

TEST_F(KrakenTradingVenueTest,
       CancelOrderResolvesFilledClosedTimeoutAndZeroCount) {
    auto venue = Make();

    // Direct cancel succeeds.
    http->Push(R"({"error":[],"result":{"count":1}})");
    auto c1 = venue->CancelOrder("O-OPEN");
    ASSERT_OK(c1);
    EXPECT_EQ(*c1, trading::CancelOutcome::kCancelled);

    // EOrder:Unknown order -> QueryOrders shows closed & filled ->
    // kAlreadyFilled.
    http->Push(R"({"error":["EOrder:Unknown order"]})");
    http->Push(R"({"error":[],"result":{"O-DONE":{
        "status":"closed","opentm":1700000000,"closetm":1700000005,
        "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit","price":"52000.0"},
        "vol":"0.1","vol_exec":"0.1","cost":"5200.0"
    }}})");
    auto c2 = venue->CancelOrder("O-DONE");
    ASSERT_OK(c2);
    EXPECT_EQ(*c2, trading::CancelOutcome::kAlreadyFilled);

    // count: 0 without pending -> QueryOrders shows post-only kRejected ->
    // kAlreadyClosed.
    http->Push(R"({"error":[],"result":{"count":0}})");
    http->Push(R"({"error":[],"result":{"O-CANC":{
        "status":"canceled","reason":"Post only order","opentm":1700000000,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto c3 = venue->CancelOrder("O-CANC");
    ASSERT_OK(c3);
    EXPECT_EQ(*c3, trading::CancelOutcome::kAlreadyClosed);

    // Timeout on CancelOrder -> QueryOrders shows canceled -> kCancelled.
    http->PushError({types::ErrorCategory::kTimeout, "timed out", std::nullopt,
                     std::nullopt, std::nullopt});
    http->Push(R"({"error":[],"result":{"O-TIMED":{
        "status":"canceled","opentm":1700000000,"closetm":1700000002,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto c4 = venue->CancelOrder("O-TIMED");
    ASSERT_OK(c4);
    EXPECT_EQ(*c4, trading::CancelOutcome::kCancelled);

    // Timeout on CancelOrder -> QueryOrders shows still open -> propagates
    // timeout error!
    http->PushError({types::ErrorCategory::kTimeout, "timed out", std::nullopt,
                     std::nullopt, std::nullopt});
    http->Push(R"({"error":[],"result":{"O-STILL":{
        "status":"open","opentm":1700000000,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    EXPECT_EQ(venue->CancelOrder("O-STILL").error().category,
              types::ErrorCategory::kTimeout);

    // EOrder:Invalid order -> QueryOrders also invalid -> kNotFound.
    http->Push(R"({"error":["EOrder:Invalid order"]})");
    http->Push(R"({"error":["EOrder:Invalid order"]})");
    auto c5 = venue->CancelOrder("O-NOPE");
    ASSERT_FALSE(c5);
    EXPECT_EQ(c5.error().category, types::ErrorCategory::kNotFound);

    // Rejects empty or comma-separated IDs without calling out.
    const auto before = http->Requests().size();
    EXPECT_EQ(venue->CancelOrder("").error().category,
              types::ErrorCategory::kInvalidArgument);
    EXPECT_EQ(venue->CancelOrder("O1,O2").error().category,
              types::ErrorCategory::kInvalidArgument);
    EXPECT_EQ(http->Requests().size(), before);
}

TEST_F(KrakenTradingVenueTest,
       CancelAllCoversConfiguredSymbolsOnlyAndContinuesOnFailure) {
    auto venue = Make({"BTC/USD"});

    http->Push(R"({"error":[],"result":{"open":{
        "O-BTC-1":{"status":"open","opentm":1700000000,
                   "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"49000.0"},
                   "vol":"0.1","vol_exec":"0"},
        "O-BTC-2":{"status":"open","opentm":1700000001,
                   "descr":{"pair":"BTC/USD","type":"sell","ordertype":"stop-loss","price":"48000.0"},
                   "vol":"0.1","vol_exec":"0"},
        "O-ETH":{"status":"open","opentm":1700000002,
                 "descr":{"pair":"XETHZUSD","type":"buy","ordertype":"limit","price":"2000.0"},
                 "vol":"1.0","vol_exec":"0"},
        "O-EXOTIC":{"status":"open","opentm":1700000003,
                    "descr":{"pair":"BONKSOL","type":"buy","ordertype":"limit","price":"0.01"},
                    "vol":"100","vol_exec":"0"}
    }}})");
    http->Push(R"({"error":["EOrder:Unknown order"]})");  // batch -> fallback
    http->Push(R"({"error":[],"result":{"count":1}})");   // O-BTC-1 cancelled
    http->Push(R"({"error":["EOrder:Unknown order"]})");  // O-BTC-2 filled!
    http->Push(R"({"error":[],"result":{"O-BTC-2":{
        "status":"closed","opentm":1700000001,"closetm":1700000004,
        "descr":{"pair":"BTC/USD","type":"sell","ordertype":"stop-loss","price":"48000.0"},
        "vol":"0.1","vol_exec":"0.1","price":"47990.0"
    }}})");

    auto cancelled = venue->CancelAll();
    ASSERT_OK(cancelled);
    EXPECT_EQ(*cancelled, std::vector<std::string>{"O-BTC-1"});
    ASSERT_GE(http->Requests().size(), 2u);
    EXPECT_EQ(http->Requests()[1].url,
              "https://api.kraken.test/0/private/CancelOrderBatch");
    auto batch_body = util::ParseJson(http->Requests()[1].body);
    ASSERT_OK(batch_body);
    EXPECT_EQ((*batch_body)["orders"],
              (nlohmann::json::array({"O-BTC-1", "O-BTC-2"})));

    // Partial failure: batch fails, first fallback cancel fails, second still
    // runs and succeeds.
    http->Push(R"({"error":[],"result":{"open":{
        "O-A":{"status":"open","opentm":1700000000,
               "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit","price":"49000.0"},
               "vol":"0.1","vol_exec":"0"},
        "O-B":{"status":"open","opentm":1700000001,
               "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit","price":"51000.0"},
               "vol":"0.1","vol_exec":"0"}
    }}})");
    http->Push(R"({"error":["EService:Unavailable"]})");
    http->Push(R"({"error":["EOrder:Rate limit exceeded"]})");
    http->Push(R"({"error":[],"result":{"count":1}})");
    auto partial = venue->CancelAll();
    ASSERT_FALSE(partial);
    EXPECT_EQ(partial.error().category, types::ErrorCategory::kRateLimit);
    EXPECT_NE(
        partial.error().message.find("1 of 2 cancels failed; 1 cancelled"),
        std::string::npos);

    // Unscoped venue (empty symbols) treats an unrecognised pair as kParse.
    auto unscoped = Make({});
    http->Push(R"({"error":[],"result":{"open":{
        "O-EXOTIC":{"status":"open","opentm":1700000003,
                    "descr":{"pair":"BONKSOL","type":"buy","ordertype":"limit","price":"0.01"},
                    "vol":"100","vol_exec":"0"}
    }}})");
    EXPECT_EQ(unscoped->GetOpenOrders().error().category,
              types::ErrorCategory::kParse);
}

TEST_F(KrakenTradingVenueTest,
       CancelOrderConfirmsPendingCancelsWithGetOrderAndPropagatesUnsettled) {
    auto venue = Make({"BTC/USD"});

    // 1. pending: true confirmed canceled on the first QueryOrders ->
    // kCancelled with zero sleeps.
    sleeps.clear();
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->Push(R"({"error":[],"result":{"O-PEND-NOW":{
        "status":"canceled","opentm":1700000000,"closetm":1700000001,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto now_ok = venue->CancelOrder("O-PEND-NOW");
    ASSERT_OK(now_ok);
    EXPECT_EQ(*now_ok, trading::CancelOutcome::kCancelled);
    EXPECT_TRUE(sleeps.empty());
    ASSERT_EQ(http->Requests().size(), 2u);
    EXPECT_EQ(http->Requests()[1].url,
              "https://api.kraken.test/0/private/QueryOrders");

    // 2. pending: true still open on first QueryOrders, then canceled after 1
    // sleep -> kCancelled.
    sleeps.clear();
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->Push(R"({"error":[],"result":{"O-PEND-1S":{
        "status":"open","opentm":1700000000,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    http->Push(R"({"error":[],"result":{"O-PEND-1S":{
        "status":"canceled","reason":"User requested","opentm":1700000000,
        "closetm":1700000001,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto after_one = venue->CancelOrder("O-PEND-1S");
    ASSERT_OK(after_one);
    EXPECT_EQ(*after_one, trading::CancelOutcome::kCancelled);
    EXPECT_EQ(sleeps, std::vector<std::chrono::milliseconds>{1000ms});

    // 3. pending: true (even with count: 1) across `pending` and partially
    // filled `open`, then canceled on the 2nd retry -> kCancelled.
    sleeps.clear();
    http->Push(R"({"error":[],"result":{"count":1,"pending":true}})");
    http->Push(R"({"error":[],"result":{"O-PEND-2S":{
        "status":"pending","opentm":1700000000,
        "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                 "price":"51000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    http->Push(R"({"error":[],"result":{"O-PEND-2S":{
        "status":"open","opentm":1700000000,
        "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                 "price":"51000.0"},
        "vol":"0.1","vol_exec":"0.04","cost":"2040.0"
    }}})");
    http->Push(R"({"error":[],"result":{"O-PEND-2S":{
        "status":"canceled","opentm":1700000000,"closetm":1700000002,
        "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                 "price":"51000.0"},
        "vol":"0.1","vol_exec":"0.04","cost":"2040.0"
    }}})");
    auto after_two = venue->CancelOrder("O-PEND-2S");
    ASSERT_OK(after_two);
    EXPECT_EQ(*after_two, trading::CancelOutcome::kCancelled);
    EXPECT_EQ(sleeps, (std::vector<std::chrono::milliseconds>{1000ms, 1000ms}));

    // 4. pending: true confirmed closed (filled) -> kAlreadyFilled.
    sleeps.clear();
    http->Push(R"({"error":[],"result":{"pending":true}})");
    http->Push(R"({"error":[],"result":{"O-PEND-FILL":{
        "status":"open","opentm":1700000000,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    http->Push(R"({"error":[],"result":{"O-PEND-FILL":{
        "status":"closed","opentm":1700000000,"closetm":1700000001,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0.1","cost":"5000.0"
    }}})");
    auto filled = venue->CancelOrder("O-PEND-FILL");
    ASSERT_OK(filled);
    EXPECT_EQ(*filled, trading::CancelOutcome::kAlreadyFilled);
    EXPECT_EQ(sleeps, std::vector<std::chrono::milliseconds>{1000ms});

    // 5. pending: true confirmed expired or post-only rejected ->
    // kAlreadyClosed.
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->Push(R"({"error":[],"result":{"O-PEND-EXP":{
        "status":"expired","opentm":1700000000,"closetm":1700000002,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto expired = venue->CancelOrder("O-PEND-EXP");
    ASSERT_OK(expired);
    EXPECT_EQ(*expired, trading::CancelOutcome::kAlreadyClosed);

    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->Push(R"({"error":[],"result":{"O-PEND-POST":{
        "status":"canceled","reason":"Post only order","opentm":1700000000,
        "closetm":1700000000.1,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto post_rej = venue->CancelOrder("O-PEND-POST");
    ASSERT_OK(post_rej);
    EXPECT_EQ(*post_rej, trading::CancelOutcome::kAlreadyClosed);

    // 6. pending: true still active after all retries -> kServer error with
    // MayHaveTakenEffect() == true, never kCancelled.
    sleeps.clear();
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    for (int i = 0; i < 3; ++i) {
        http->Push(R"({"error":[],"result":{"O-STILL-OPEN":{
            "status":"open","opentm":1700000000,
            "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                     "price":"50000.0"},
            "vol":"0.1","vol_exec":"0"
        }}})");
    }
    auto still_open = venue->CancelOrder("O-STILL-OPEN");
    ASSERT_FALSE(still_open);
    EXPECT_EQ(still_open.error().category, types::ErrorCategory::kServer);
    EXPECT_TRUE(still_open.error().MayHaveTakenEffect());
    EXPECT_NE(still_open.error().message.find(
                  "cancel of order O-STILL-OPEN is still pending"),
              std::string::npos);
    EXPECT_EQ(sleeps, (std::vector<std::chrono::milliseconds>{1000ms, 1000ms}));

    // 7. CancelAll includes pending-confirmed cancels in `cancelled`, omits
    // filled and post-only rejected orders, and surfaces a still-pending order
    // as a failure while continuing to cancel remaining open orders.
    http->Push(R"({"error":[],"result":{"open":{
        "O-ALL-1-OK":{"status":"open","opentm":1700000000,
                      "descr":{"pair":"XBTUSD","type":"buy",
                               "ordertype":"limit","price":"49000.0"},
                      "vol":"0.1","vol_exec":"0"},
        "O-ALL-2-FILL":{"status":"open","opentm":1700000001,
                        "descr":{"pair":"XBTUSD","type":"sell",
                                 "ordertype":"limit","price":"51000.0"},
                        "vol":"0.1","vol_exec":"0"},
        "O-ALL-3-POST":{"status":"open","opentm":1700000002,
                        "descr":{"pair":"XBTUSD","type":"buy",
                                 "ordertype":"limit","price":"50000.0"},
                        "vol":"0.1","vol_exec":"0"}
    }}})");
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->Push(R"({"error":[],"result":{"O-ALL-1-OK":{
        "status":"canceled","opentm":1700000000,"closetm":1700000003,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"49000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    http->Push(R"({"error":[],"result":{"O-ALL-2-FILL":{
        "status":"closed","opentm":1700000001,"closetm":1700000003,
        "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                 "price":"51000.0"},
        "vol":"0.1","vol_exec":"0.1","cost":"5100.0"
    }}})");
    http->Push(R"({"error":[],"result":{"O-ALL-3-POST":{
        "status":"canceled","reason":"Post only order","opentm":1700000002,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto all_ok = venue->CancelAll();
    ASSERT_OK(all_ok);
    EXPECT_EQ(*all_ok, std::vector<std::string>{"O-ALL-1-OK"});

    http->Push(R"({"error":[],"result":{"open":{
        "O-ALL-1-STUCK":{"status":"open","opentm":1700000000,
                         "descr":{"pair":"XBTUSD","type":"buy",
                                  "ordertype":"limit","price":"49000.0"},
                         "vol":"0.1","vol_exec":"0"},
        "O-ALL-2-NEXT":{"status":"open","opentm":1700000001,
                        "descr":{"pair":"XBTUSD","type":"sell",
                                 "ordertype":"limit","price":"51000.0"},
                        "vol":"0.1","vol_exec":"0"}
    }}})");
    http->Push(R"({"error":["EService:Unavailable"]})");
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    for (int i = 0; i < 3; ++i) {
        http->Push(R"({"error":[],"result":{"O-ALL-1-STUCK":{
            "status":"open","opentm":1700000000,
            "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                     "price":"49000.0"},
            "vol":"0.1","vol_exec":"0"
        }}})");
    }
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->Push(R"({"error":[],"result":{"O-ALL-2-NEXT":{
        "status":"canceled","opentm":1700000001,"closetm":1700000004,
        "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                 "price":"51000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto all_stuck = venue->CancelAll();
    ASSERT_FALSE(all_stuck);
    EXPECT_EQ(all_stuck.error().category, types::ErrorCategory::kServer);
    EXPECT_TRUE(all_stuck.error().MayHaveTakenEffect());
    EXPECT_NE(all_stuck.error().message.find(
                  "cancel of order O-ALL-1-STUCK is still pending"),
              std::string::npos);
    EXPECT_NE(
        all_stuck.error().message.find("1 of 2 cancels failed; 1 cancelled"),
        std::string::npos);

    // 8. QueryOrders error handling during pending confirmation:
    // (a) transient network error inside GetOrder recovers via RetryPolicy;
    sleeps.clear();
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->PushError({types::ErrorCategory::kNetwork, "reset by peer",
                     std::nullopt, std::nullopt, std::nullopt});
    http->Push(R"({"error":[],"result":{"O-NET-OK":{
        "status":"open","opentm":1700000000,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    http->Push(R"({"error":[],"result":{"O-NET-OK":{
        "status":"canceled","opentm":1700000000,"closetm":1700000001,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto net_ok = venue->CancelOrder("O-NET-OK");
    ASSERT_OK(net_ok);
    EXPECT_EQ(*net_ok, trading::CancelOutcome::kCancelled);
    EXPECT_EQ(sleeps, (std::vector<std::chrono::milliseconds>{5ms, 1000ms}));

    // (b) brief kNotFound lag recovers on retry; persistent kNotFound after
    // pending: true reports kServer (MayHaveTakenEffect) rather than kNotFound
    // so callers keep tracking the in-flight order;
    sleeps.clear();
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->Push(R"({"error":[],"result":{}})");
    http->Push(R"({"error":[],"result":{"O-LAG-OK":{
        "status":"canceled","opentm":1700000000,"closetm":1700000001,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto lag_ok = venue->CancelOrder("O-LAG-OK");
    ASSERT_OK(lag_ok);
    EXPECT_EQ(*lag_ok, trading::CancelOutcome::kCancelled);
    EXPECT_EQ(sleeps, std::vector<std::chrono::milliseconds>{1000ms});

    sleeps.clear();
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    for (int i = 0; i < 3; ++i) {
        http->Push(R"({"error":["EOrder:Unknown order"]})");
    }
    auto missing = venue->CancelOrder("O-PEND-GONE");
    ASSERT_FALSE(missing);
    EXPECT_EQ(missing.error().category, types::ErrorCategory::kServer);
    EXPECT_TRUE(missing.error().MayHaveTakenEffect());
    EXPECT_NE(missing.error().message.find(
                  "cancel of order O-PEND-GONE is still pending "
                  "(order not found in QueryOrders)"),
              std::string::npos);
    EXPECT_EQ(sleeps, (std::vector<std::chrono::milliseconds>{1000ms, 1000ms}));

    // (c) permanent kAuth and exhausted kRateLimit propagate without outer
    // lookup retries.
    sleeps.clear();
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    http->Push(R"({"error":["EAPI:Invalid key"]})");
    auto auth_err = venue->CancelOrder("O-PEND-AUTH");
    ASSERT_FALSE(auth_err);
    EXPECT_EQ(auth_err.error().category, types::ErrorCategory::kAuth);
    EXPECT_TRUE(sleeps.empty());
    EXPECT_EQ(http->Requests().size(), 2u);
    ExpectNoSecretsIn(auth_err.error().ToString());

    sleeps.clear();
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"count":0,"pending":true}})");
    for (int i = 0; i < 5; ++i) {
        http->Push(R"({"error":["EAPI:Rate limit exceeded"]})");
    }
    auto rate_err = venue->CancelOrder("O-PEND-RATE");
    ASSERT_FALSE(rate_err);
    EXPECT_EQ(rate_err.error().category, types::ErrorCategory::kRateLimit);
    EXPECT_EQ(http->Requests().size(), 6u);
    EXPECT_EQ(sleeps.size(), 4u);

    // 9. Explicit `pending: false` and malformed 2xx CancelOrder bodies:
    // `{"count":1,"pending":false}` cancels directly with zero QueryOrders;
    // `{"count":0,"pending":false}` delegates to CancelOutcomeOf; non-object
    // result, non-boolean pending, missing count, and negative/bad count check
    // GetOrder via MayHaveTakenEffect() (kParse while open, kCancelled when
    // confirmed canceled).
    sleeps.clear();
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"count":1,"pending":false}})");
    auto pend_false_1 = venue->CancelOrder("O-PF-ONE");
    ASSERT_OK(pend_false_1);
    EXPECT_EQ(*pend_false_1, trading::CancelOutcome::kCancelled);
    EXPECT_EQ(http->Requests().size(), 1u);
    EXPECT_TRUE(sleeps.empty());

    http->Push(R"({"error":[],"result":{"count":0,"pending":false}})");
    http->Push(R"({"error":[],"result":{"O-PF-ZERO":{
        "status":"canceled","reason":"User requested","opentm":1700000000,
        "closetm":1700000001,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto pend_false_0 = venue->CancelOrder("O-PF-ZERO");
    ASSERT_OK(pend_false_0);
    EXPECT_EQ(*pend_false_0, trading::CancelOutcome::kAlreadyClosed);

    const auto push_open_order = [&](const char* id) {
        http->Push(std::string(R"({"error":[],"result":{")") + id + R"(":{
            "status":"open","opentm":1700000000,
            "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                     "price":"50000.0"},
            "vol":"0.1","vol_exec":"0"
        }}})");
    };

    http->Push(R"({"error":[],"result":[]})");
    push_open_order("O-ARR-RES");
    auto arr_res = venue->CancelOrder("O-ARR-RES");
    ASSERT_FALSE(arr_res);
    EXPECT_EQ(arr_res.error().category, types::ErrorCategory::kParse);
    EXPECT_TRUE(arr_res.error().MayHaveTakenEffect());

    http->Push(R"({"error":[],"result":{"count":1,"pending":"true"}})");
    push_open_order("O-MAL-PEND");
    auto mal_pend = venue->CancelOrder("O-MAL-PEND");
    ASSERT_FALSE(mal_pend);
    EXPECT_EQ(mal_pend.error().category, types::ErrorCategory::kParse);
    EXPECT_TRUE(mal_pend.error().MayHaveTakenEffect());

    http->Push(R"({"error":[],"result":{}})");
    push_open_order("O-NO-COUNT");
    auto no_count = venue->CancelOrder("O-NO-COUNT");
    ASSERT_FALSE(no_count);
    EXPECT_EQ(no_count.error().category, types::ErrorCategory::kParse);
    EXPECT_TRUE(no_count.error().MayHaveTakenEffect());

    http->Push(R"({"error":[],"result":{"count":-1}})");
    push_open_order("O-NEG-COUNT");
    auto neg_count = venue->CancelOrder("O-NEG-COUNT");
    ASSERT_FALSE(neg_count);
    EXPECT_EQ(neg_count.error().category, types::ErrorCategory::kParse);
    EXPECT_TRUE(neg_count.error().MayHaveTakenEffect());

    http->Push(R"({"error":[],"result":{"count":"bad"}})");
    http->Push(R"({"error":[],"result":{"O-BAD-REC":{
        "status":"canceled","opentm":1700000000,"closetm":1700000001,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto bad_recovered = venue->CancelOrder("O-BAD-REC");
    ASSERT_OK(bad_recovered);
    EXPECT_EQ(*bad_recovered, trading::CancelOutcome::kCancelled);
}

TEST_F(KrakenTradingVenueTest,
       UnknownOutcomeLookupPagesClosedOrdersWithOfsAndStopsAtWindowOrEnd) {
    auto venue = Make();

    const auto make_closed_entry = [](const std::string& id,
                                      const std::string& cid,
                                      const std::string& opentm,
                                      const std::string& closetm) {
        std::string row = "\"" + id + R"(":{"status":"closed","opentm":)" +
                          opentm + R"(,"closetm":)" + closetm;
        if (!cid.empty()) {
            row += R"(,"cl_ord_id":")" + cid + '"';
        }
        row += R"(,"descr":{"pair":"XBTUSD","type":"buy","ordertype":"market",)"
               R"("price":"0"},"vol":"0.01","vol_exec":"0.01",)"
               R"("price":"50000.0"})";
        return row;
    };

    const auto make_closed_page = [&](const std::string& prefix, int count,
                                      const std::string& opentm,
                                      const std::string& closetm,
                                      const std::string& extra = {},
                                      std::optional<int> total = std::nullopt) {
        std::string body = R"({"error":[],"result":{"closed":{)";
        for (int i = 0; i < count; ++i) {
            if (i > 0) body += ',';
            body += make_closed_entry(prefix + std::to_string(i),
                                      "other-" + std::to_string(i), opentm,
                                      closetm);
        }
        if (!extra.empty()) {
            if (count > 0) body += ',';
            body += extra;
        }
        body += '}';
        if (total) {
            body += R"(,"count":)" + std::to_string(*total);
        }
        body += "}}";
        return body;
    };

    // 1. Order found on Page 2 (`ofs=50`): Page 1 has 50 old resting orders
    // (`opentm` 2 hours ago, `< now - 5m`) that were cancelled 10 s ago
    // (`closetm >= now - 5m`), proving pagination checks Kraken's `closetm`
    // sort key rather than stopping prematurely on `opentm`. Page 2 also has an
    // older entry ("O-AAA-OLD") sorting alphabetically ahead of "O-ZZZ-FOUND"
    // to verify the whole page is scanned before stopping.
    sleeps.clear();
    http->ClearRequests();
    http->PushError({types::ErrorCategory::kTimeout, "timed out", std::nullopt,
                     std::nullopt, std::nullopt});
    http->Push(R"({"error":[],"result":{"open":{}}})");
    http->Push(
        make_closed_page("O-P1-", 50, "1699992800.0", "1699999990.0", {}, 75));
    const std::string page2_extra =
        make_closed_entry("O-AAA-OLD", "other-old", "1699999000.0",
                          "1699999001.0") +
        "," +
        make_closed_entry("O-ZZZ-FOUND", "kst-page2-1", "1700000000.2",
                          "1700000000.8");
    http->Push(make_closed_page("O-P2-", 10, "1699999980.0", "1699999985.0",
                                page2_extra, 75));

    types::OrderRequest req;
    req.symbol = "BTC/USD";
    req.side = types::Side::kBuy;
    req.type = types::OrderType::kMarket;
    req.quantity = D("0.01");
    req.client_order_id = "kst-page2-1";
    auto found_p2 = venue->PlaceOrder(req);
    ASSERT_OK(found_p2);
    EXPECT_EQ(found_p2->order_id, "O-ZZZ-FOUND");
    EXPECT_EQ(found_p2->client_order_id, "kst-page2-1");
    EXPECT_EQ(found_p2->state, types::OrderState::kFilled);
    EXPECT_TRUE(sleeps.empty());
    const auto p2_reqs = http->Requests();
    ASSERT_EQ(p2_reqs.size(), 4u);
    EXPECT_EQ(p2_reqs[2].url, "https://api.kraken.test/0/private/ClosedOrders");
    EXPECT_EQ(p2_reqs[3].url, "https://api.kraken.test/0/private/ClosedOrders");
    const auto cf0 = ParseForm(p2_reqs[2].body);
    const auto cf1 = ParseForm(p2_reqs[3].body);
    EXPECT_EQ(cf0.at("ofs"), "0");
    EXPECT_EQ(cf0.at("start"), "1699999700");
    EXPECT_EQ(cf0.at("cl_ord_id"), "kst-page2-1");
    EXPECT_EQ(cf1.at("ofs"), "50");
    EXPECT_EQ(cf1.at("start"), "1699999700");
    EXPECT_EQ(cf1.at("cl_ord_id"), "kst-page2-1");

    // Helper for single-round LookupPendingPlacement pagination checks.
    trading::PendingPlacement pending;
    pending.symbol = "BTC/USD";
    pending.placed_at = now;
    pending.legs.push_back(trading::PendingOrderLeg{req, "kst-miss-1", true});

    // 2. Stops once the 5-minute window (`now - 5m` = 1699999700.123) is
    // covered, even when `count` reports 500 total orders (both for
    // caller-supplied and generated client order IDs).
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"open":{}}})");
    const std::string past_window = make_closed_entry(
        "O-PAST-WIN", "other-past", "1699999500.0", "1699999600.0");
    http->Push(make_closed_page("O-WIN-", 49, "1699999900.0", "1699999950.0",
                                past_window, 500));
    auto win_stop = venue->LookupPendingPlacement(pending);
    ASSERT_OK(win_stop);
    EXPECT_TRUE(win_stop->found.empty());
    EXPECT_EQ(http->Requests().size(), 2u);

    trading::PendingPlacement gen_pending = pending;
    gen_pending.legs[0].client_order_id = "kstabcde99";
    gen_pending.legs[0].caller_client_id = false;
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"open":{}}})");
    http->Push(make_closed_page("O-GENW-", 49, "1699999900.0", "1699999950.0",
                                past_window, 500));
    auto gen_win_stop = venue->LookupPendingPlacement(gen_pending);
    ASSERT_OK(gen_win_stop);
    EXPECT_TRUE(gen_win_stop->found.empty());
    ASSERT_EQ(http->Requests().size(), 2u);
    EXPECT_FALSE(ParseForm(http->Requests()[1].body).contains("start"));

    // 3. Stops when no orders remain:
    // (a) short page (`< 50` entries) on Page 2 without `count`;
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"open":{}}})");
    http->Push(make_closed_page("O-S1-", 50, "1699999900.0", "1699999950.0"));
    http->Push(make_closed_page("O-S2-", 12, "1699999800.0", "1699999850.0"));
    auto short_stop = venue->LookupPendingPlacement(pending);
    ASSERT_OK(short_stop);
    EXPECT_TRUE(short_stop->found.empty());
    ASSERT_EQ(http->Requests().size(), 3u);
    EXPECT_EQ(ParseForm(http->Requests()[1].body).at("ofs"), "0");
    EXPECT_EQ(ParseForm(http->Requests()[2].body).at("ofs"), "50");

    // (b) exact `count: 50` boundary stops after Page 1 without fetching
    // `ofs=50`;
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"open":{}}})");
    http->Push(make_closed_page("O-CNT-", 50, "1699999900.0", "1699999950.0",
                                {}, 50));
    auto count_stop = venue->LookupPendingPlacement(pending);
    ASSERT_OK(count_stop);
    EXPECT_TRUE(count_stop->found.empty());
    EXPECT_EQ(http->Requests().size(), 2u);

    // (c) empty Page 2 stops cleanly.
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"open":{}}})");
    http->Push(make_closed_page("O-E1-", 50, "1699999900.0", "1699999950.0"));
    http->Push(R"({"error":[],"result":{"closed":{}}})");
    auto empty_stop = venue->LookupPendingPlacement(pending);
    ASSERT_OK(empty_stop);
    EXPECT_TRUE(empty_stop->found.empty());
    EXPECT_EQ(http->Requests().size(), 3u);

    // 4. Loop-termination guards against stalled pages and runaway responses:
    // (a) duplicate order IDs on Page 2 (`!any_new`) stop immediately;
    http->ClearRequests();
    const std::string dup_page =
        make_closed_page("O-DUP-", 50, "1699999900.0", "1699999950.0");
    http->Push(R"({"error":[],"result":{"open":{}}})");
    http->Push(dup_page);
    http->Push(dup_page);
    auto stalled = venue->LookupPendingPlacement(pending);
    ASSERT_OK(stalled);
    EXPECT_TRUE(stalled->found.empty());
    EXPECT_EQ(http->Requests().size(), 3u);

    // (b) max-page cap (`kMaxClosedOrdersPages = 20`) stops boundedly even if
    // a mock returns endless fresh pages.
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"open":{}}})");
    for (int p = 0; p < 25; ++p) {
        http->Push(make_closed_page("O-INF-" + std::to_string(p) + "-", 50,
                                    "1699999900.0", "1699999950.0"));
    }
    auto capped = venue->LookupPendingPlacement(pending);
    ASSERT_OK(capped);
    EXPECT_TRUE(capped->found.empty());
    EXPECT_EQ(http->Requests().size(), 21u);  // 1 OpenOrders + 20 ClosedOrders
}

TEST_F(KrakenTradingVenueTest,
       CancelAllBatchesOneHundredTwentyOpenOrdersIntoFiftyFiftyTwenty) {
    auto venue = Make({"BTC/USD"});

    // 0 open orders makes no CancelOrderBatch call.
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"open":{}}})");
    auto none = venue->CancelAll();
    ASSERT_OK(none);
    EXPECT_TRUE(none->empty());
    EXPECT_EQ(http->Requests().size(), 1u);

    // 120 open BTC/USD orders (plus 1 unconfigured ETH/USD order) cancel in
    // 3 CancelOrderBatch calls of 50 + 50 + 20 IDs.
    std::string open_json = R"({"error":[],"result":{"open":{)";
    std::vector<std::string> expected_ids;
    expected_ids.reserve(120);
    for (int i = 0; i < 120; ++i) {
        char buf[16];
        std::snprintf(buf, sizeof buf, "O-BATCH-%03d", i);
        expected_ids.emplace_back(buf);
        if (i > 0) open_json += ',';
        open_json += "\"" + expected_ids.back() +
                     R"(":{"status":"open","opentm":1700000000,)"
                     R"("descr":{"pair":"XBTUSD","type":"buy",)"
                     R"("ordertype":"limit","price":"49000.0"},)"
                     R"("vol":"0.01","vol_exec":"0"})";
    }
    open_json +=
        R"(,"O-ETH-SKIP":{"status":"open","opentm":1700000000,)"
        R"("descr":{"pair":"XETHZUSD","type":"buy","ordertype":"limit",)"
        R"("price":"2000.0"},"vol":"1.0","vol_exec":"0"}}}})";

    http->ClearRequests();
    http->Push(open_json);
    http->Push(R"({"error":[],"result":{"count":50}})");
    http->Push(R"({"error":[],"result":{"count":50}})");
    http->Push(R"({"error":[],"result":{"count":20}})");

    auto cancelled = venue->CancelAll();
    ASSERT_OK(cancelled);
    EXPECT_EQ(*cancelled, expected_ids);

    const auto reqs = http->Requests();
    ASSERT_EQ(reqs.size(), 4u);
    EXPECT_EQ(reqs[0].url, "https://api.kraken.test/0/private/OpenOrders");
    std::uint64_t prev_nonce =
        std::stoull(ParseForm(reqs[0].body).at("nonce"));

    const std::size_t batch_sizes[3] = {50, 50, 20};
    std::size_t offset = 0;
    for (std::size_t b = 0; b < 3; ++b) {
        const auto& r = reqs[b + 1];
        EXPECT_EQ(r.method, net::HttpMethod::kPost);
        EXPECT_EQ(r.url,
                  "https://api.kraken.test/0/private/CancelOrderBatch");
        EXPECT_EQ(r.headers.at("Content-Type"), "application/json");
        EXPECT_EQ(r.headers.at("API-Key"), kTestKey);
        ExpectNoSecretsIn(r.body);

        auto parsed = util::ParseJson(r.body);
        ASSERT_OK(parsed);
        ASSERT_TRUE(parsed->is_object());
        ASSERT_TRUE((*parsed)["nonce"].is_number_integer());
        const auto nonce = (*parsed)["nonce"].get<std::uint64_t>();
        EXPECT_GT(nonce, prev_nonce);
        prev_nonce = nonce;

        auto expected_sig = trading::SignKrakenRequest(
            "/0/private/CancelOrderBatch", std::to_string(nonce), r.body,
            kTestSecret);
        ASSERT_OK(expected_sig);
        EXPECT_EQ(r.headers.at("API-Sign"), *expected_sig);

        const auto& orders = (*parsed)["orders"];
        ASSERT_TRUE(orders.is_array());
        ASSERT_EQ(orders.size(), batch_sizes[b]);
        for (std::size_t j = 0; j < batch_sizes[b]; ++j) {
            EXPECT_EQ(orders[j].get<std::string>(), expected_ids[offset + j]);
        }
        offset += batch_sizes[b];
    }
}

TEST_F(KrakenTradingVenueTest,
       CancelAllBatchFailureFallsBackToSingleCancelsAndReportsOutcomes) {
    auto venue = Make({"BTC/USD"});

    const auto make_open_list = [](int count, const std::string& extra = {}) {
        std::string out = R"({"error":[],"result":{"open":{)";
        for (int i = 0; i < count; ++i) {
            char buf[16];
            std::snprintf(buf, sizeof buf, "O-B1-%03d", i);
            if (i > 0) out += ',';
            out += std::string("\"") + buf +
                   R"(":{"status":"open","opentm":1700000000,)"
                   R"("descr":{"pair":"XBTUSD","type":"buy",)"
                   R"("ordertype":"limit","price":"49000.0"},)"
                   R"("vol":"0.01","vol_exec":"0"})";
        }
        if (!extra.empty()) {
            if (count > 0) out += ',';
            out += extra;
        }
        out += "}}}";
        return out;
    };

    // 1. 54 open orders (`50 + 4`): Batch 1 (50) succeeds via CancelOrderBatch;
    // Batch 2 (4: cancelled, already-filled, post-only-closed, rate-limited)
    // fails CancelOrderBatch with a network error and falls back to 4
    // individual CancelOrder calls, reporting 51 cancelled and 1 failure.
    const std::string batch2_entries = R"(
        "O-Z1-OK":{"status":"open","opentm":1700000001,
                   "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                            "price":"49000.0"},"vol":"0.01","vol_exec":"0"},
        "O-Z2-FILL":{"status":"open","opentm":1700000002,
                     "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                              "price":"51000.0"},"vol":"0.01","vol_exec":"0"},
        "O-Z3-POST":{"status":"open","opentm":1700000003,
                     "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                              "price":"50000.0"},"vol":"0.01","vol_exec":"0"},
        "O-Z4-FAIL":{"status":"open","opentm":1700000004,
                     "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                              "price":"52000.0"},"vol":"0.01","vol_exec":"0"})";
    http->ClearRequests();
    http->Push(make_open_list(50, batch2_entries));
    http->Push(R"({"error":[],"result":{"count":50}})");  // Batch 1 ok
    http->PushError({types::ErrorCategory::kNetwork, "connection reset",
                     std::nullopt, std::nullopt, std::nullopt});  // Batch 2 err
    http->Push(R"({"error":[],"result":{"count":1}})");           // O-Z1-OK
    http->Push(R"({"error":["EOrder:Unknown order"]})");          // O-Z2-FILL
    http->Push(R"({"error":[],"result":{"O-Z2-FILL":{
        "status":"closed","opentm":1700000002,"closetm":1700000005,
        "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                 "price":"51000.0"},
        "vol":"0.01","vol_exec":"0.01","cost":"510.0"
    }}})");
    http->Push(R"({"error":[],"result":{"count":0}})");  // O-Z3-POST
    http->Push(R"({"error":[],"result":{"O-Z3-POST":{
        "status":"canceled","reason":"Post only order","opentm":1700000003,
        "closetm":1700000003.1,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.01","vol_exec":"0"
    }}})");
    http->Push(R"({"error":["EOrder:Rate limit exceeded"]})");  // O-Z4-FAIL

    auto mixed = venue->CancelAll();
    ASSERT_FALSE(mixed);
    EXPECT_EQ(mixed.error().category, types::ErrorCategory::kRateLimit);
    EXPECT_NE(
        mixed.error().message.find("1 of 54 cancels failed; 51 cancelled"),
        std::string::npos);
    ExpectNoSecretsIn(mixed.error().ToString());

    // 2. Unparseable 200 CancelOrderBatch replies (HTML, missing count, bad
    // count, count > batch_size) also fall back cleanly to one-by-one
    // CancelOrder and succeed when individual cancels succeed.
    for (const char* bad_batch_reply : {
             "<html>bad gateway</html>",
             R"({"error":[],"result":{}})",
             R"({"error":[],"result":{"count":-1}})",
             R"({"error":[],"result":{"count":3}})",
             R"({"error":[],"result":{"count":1,"pending":"yes"}})",
         }) {
        http->ClearRequests();
        http->Push(R"({"error":[],"result":{"open":{
            "O-F1":{"status":"open","opentm":1700000000,
                    "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                             "price":"49000.0"},"vol":"0.01","vol_exec":"0"},
            "O-F2":{"status":"open","opentm":1700000001,
                    "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                             "price":"51000.0"},"vol":"0.01","vol_exec":"0"}
        }}})");
        http->Push(bad_batch_reply);
        http->Push(R"({"error":[],"result":{"count":1}})");
        http->Push(R"({"error":["EOrder:Unknown order"]})");
        http->Push(R"({"error":[],"result":{"O-F2":{
            "status":"closed","opentm":1700000001,"closetm":1700000002,
            "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                     "price":"51000.0"},
            "vol":"0.01","vol_exec":"0.01","cost":"510.0"
        }}})");
        auto recovered = venue->CancelAll();
        ASSERT_OK(recovered);
        EXPECT_EQ(*recovered, std::vector<std::string>{"O-F1"});
    }

    // 3. Partial batch count (`count: 1` for 2 orders where O-P1 cancelled and
    // O-P2 already filled) inspects QueryOrders and credits O-P1 without error.
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"open":{
        "O-P1":{"status":"open","opentm":1700000000,
                "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                         "price":"49000.0"},"vol":"0.01","vol_exec":"0"},
        "O-P2":{"status":"open","opentm":1700000001,
                "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                         "price":"51000.0"},"vol":"0.01","vol_exec":"0"}
    }}})");
    http->Push(R"({"error":[],"result":{"count":1}})");
    http->Push(R"({"error":[],"result":{"O-P1":{
        "status":"canceled","opentm":1700000000,"closetm":1700000002,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"49000.0"},
        "vol":"0.01","vol_exec":"0"
    }}})");
    http->Push(R"({"error":[],"result":{"O-P2":{
        "status":"closed","opentm":1700000001,"closetm":1700000002,
        "descr":{"pair":"XBTUSD","type":"sell","ordertype":"limit",
                 "price":"51000.0"},
        "vol":"0.01","vol_exec":"0.01","cost":"510.0"
    }}})");
    auto partial_ok = venue->CancelAll();
    ASSERT_OK(partial_ok);
    EXPECT_EQ(*partial_ok, std::vector<std::string>{"O-P1"});
}

TEST_F(KrakenTradingVenueTest, ParsesOpenAndClosedOrdersViaGetOrder) {
    auto venue = Make();
    http->Push(R"({"error":[],"result":{"O-STOP":{
        "cl_ord_id":"kst-stop-1","status":"open","opentm":1700000010.5,
        "descr":{"pair":"XXBTZUSD","type":"sell","ordertype":"stop-loss",
                 "price":"48500.5","price2":"0"},
        "vol":"0.25","vol_exec":"0.10","cost":"4850.05","avg_price":"48500.5"
    }}})");
    auto stop = venue->GetOrder("O-STOP");
    ASSERT_OK(stop);
    EXPECT_EQ(stop->symbol, "BTC/USD");
    EXPECT_EQ(stop->side, types::Side::kSell);
    EXPECT_EQ(stop->type, types::OrderType::kStop);
    EXPECT_EQ(stop->state, types::OrderState::kPartiallyFilled);
    EXPECT_EQ(stop->quantity, D("0.25"));
    EXPECT_EQ(stop->filled_quantity, D("0.10"));
    EXPECT_EQ(stop->stop_price, D("48500.5"));
    EXPECT_FALSE(stop->limit_price.has_value());
    EXPECT_EQ(stop->average_fill_price, D("48500.5"));
    EXPECT_EQ(stop->created_time, types::FromEpochMillis(1'700'000'010'500));
    EXPECT_EQ(stop->updated_time, stop->created_time);

    // A post-only order Kraken cancelled because it would have taken is
    // refused, not cancelled; any other cancel stays a cancel.
    http->Push(R"({"error":[],"result":{"O-POST":{
        "status":"canceled","reason":"Post only order","opentm":1700000020,
        "closetm":1700000020.01,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto post = venue->GetOrder("O-POST");
    ASSERT_OK(post);
    EXPECT_EQ(post->state, types::OrderState::kRejected);
    EXPECT_EQ(post->reason, "Post only order");
    http->Push(R"({"error":[],"result":{"O-USER":{
        "status":"canceled","reason":"User requested","opentm":1700000020,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0"
    }}})");
    auto user = venue->GetOrder("O-USER");
    ASSERT_OK(user);
    EXPECT_EQ(user->state, types::OrderState::kCancelled);

    // Defensive guard: a partially filled canceled order is never kRejected.
    http->Push(R"({"error":[],"result":{"O-PARTIAL-CANC":{
        "status":"canceled","reason":"Post only order","opentm":1700000020,
        "descr":{"pair":"XBTUSD","type":"buy","ordertype":"limit",
                 "price":"50000.0"},
        "vol":"0.1","vol_exec":"0.05"
    }}})");
    auto partial_canc = venue->GetOrder("O-PARTIAL-CANC");
    ASSERT_OK(partial_canc);
    EXPECT_EQ(partial_canc->state, types::OrderState::kCancelled);
}

TEST_F(KrakenTradingVenueTest,
       GetFillsPagesWithCursorAttachesClientIdAndRejectsStalledCursor) {
    auto venue = Make({"BTC/USD"});

    // Place an order first so its client_order_id is remembered for its fills.
    http->Push(R"({"error":[],"result":{"txid":["O-MINE"]}})");
    types::OrderRequest placed;
    placed.symbol = "BTC/USD";
    placed.quantity = D("0.2");
    placed.client_order_id = "kst-my-order";
    ASSERT_OK(venue->PlaceOrder(placed));

    const auto since = types::FromEpochMillis(1'700'000'100'500);

    // Page 0: ETH/USD trades >= since (filtered out by symbol), `count: null`
    // as Kraken returns in cursor mode, and `cursor.next` pointing to Page 1.
    std::string page0;
    for (int i = 0; i < 50; ++i) {
        if (!page0.empty()) page0 += ",";
        const std::string id = "T-ETH-" + std::to_string(i);
        page0 +=
            "\"" + id +
            R"(":{"ordertxid":"O-ETH","pair":"XETHZUSD","time":1700000105.0,)"
            R"("type":"buy","price":"2000.0","vol":"0.1","fee":"0.5","maker":false})";
    }
    http->Push(R"({"error":[],"result":{"trades":{)" + page0 +
               R"(},"count":null,"cursor":{"next":"cur-page-1"}}})");

    // Page 1 (`cursor=cur-page-1`): two BTC/USD trades >= since, one 100 ms
    // before, and `cursor.next: null` (final page).
    http->Push(R"({"error":[],"result":{"trades":{
        "T-Z-LATER":{"ordertxid":"O-MINE","pair":"XXBTZUSD","time":1700000102.250,
                     "type":"buy","price":"50010.0","vol":"0.12","fee":"1.50","maker":false},
        "T-A-EARLIER":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000100.500,
                       "type":"buy","price":"50000.0","vol":"0.08","fee":"0.60","maker":true},
        "T-BEFORE":{"ordertxid":"O-OLD","pair":"XXBTZUSD","time":1700000100.400,
                    "type":"sell","price":"49990.0","vol":"0.05","fee":"0.40","maker":true}
    },"count":null,"cursor":{"next":null}}})");

    auto fills = venue->GetFills(since);
    ASSERT_OK(fills);
    ASSERT_EQ(fills->size(), 2u);

    const auto seen = http->Requests();
    ASSERT_EQ(seen.size(), 3u);
    const auto q0 = ParseForm(seen[1].body);
    const auto q1 = ParseForm(seen[2].body);
    EXPECT_EQ(q0.at("start"), "1700000099");
    EXPECT_EQ(q0.at("limit"), "100");
    EXPECT_EQ(q0.at("with_cursor"), "true");
    EXPECT_FALSE(q0.contains("ofs"));
    EXPECT_FALSE(q0.contains("cursor"));
    EXPECT_EQ(q1.at("start"), "1700000099");
    EXPECT_EQ(q1.at("limit"), "100");
    EXPECT_EQ(q1.at("with_cursor"), "true");
    EXPECT_FALSE(q1.contains("ofs"));
    EXPECT_EQ(q1.at("cursor"), "cur-page-1");

    EXPECT_EQ((*fills)[0].fill_id, "T-A-EARLIER");
    EXPECT_EQ((*fills)[0].order_id, "O-MINE");
    EXPECT_EQ((*fills)[0].client_order_id, "kst-my-order");
    EXPECT_EQ((*fills)[0].symbol, "BTC/USD");
    EXPECT_EQ((*fills)[0].side, types::Side::kBuy);
    EXPECT_EQ((*fills)[0].quantity, D("0.08"));
    EXPECT_EQ((*fills)[0].price, D("50000.0"));
    EXPECT_EQ((*fills)[0].fee, D("0.60"));
    EXPECT_EQ((*fills)[0].fee_asset, "USD");
    EXPECT_EQ((*fills)[0].liquidity, types::Liquidity::kMaker);
    EXPECT_EQ((*fills)[0].time, since);

    EXPECT_EQ((*fills)[1].fill_id, "T-Z-LATER");
    EXPECT_EQ((*fills)[1].liquidity, types::Liquidity::kTaker);

    // Without a next cursor (omitted `cursor` block), stops in one request even
    // when 100 rows came back and `count` is null.
    std::string page100 = page0;
    for (int i = 50; i < 100; ++i) {
        const std::string id = "T-ETH-" + std::to_string(i);
        page100 +=
            ",\"" + id +
            R"(":{"ordertxid":"O-ETH","pair":"XETHZUSD","time":1700000105.0,)"
            R"("type":"buy","price":"2000.0","vol":"0.1","fee":"0.5","maker":false})";
    }
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"trades":{)" + page100 +
               R"(},"count":null}})");
    ASSERT_OK(venue->GetFills(since));
    EXPECT_EQ(http->Requests().size(), 1u);

    // Once an entire page is older than `since`, stops immediately without
    // chasing `cursor.next` into older history.
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"trades":{
        "T-OLD":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000100.400,
                 "type":"buy","price":"50000.0","vol":"0.08","fee":"0.60","maker":true}
    },"count":null,"cursor":{"next":"cur-older"}}})");
    auto none_new_enough = venue->GetFills(since);
    ASSERT_OK(none_new_enough);
    EXPECT_TRUE(none_new_enough->empty());
    EXPECT_EQ(http->Requests().size(), 1u);

    // An empty trades page stops cleanly even if a trailing cursor is present.
    http->ClearRequests();
    http->Push(
        R"({"error":[],"result":{"trades":{},"count":null,"cursor":{"next":"cur-eof"}}})");
    auto empty_page = venue->GetFills(since);
    ASSERT_OK(empty_page);
    EXPECT_TRUE(empty_page->empty());
    EXPECT_EQ(http->Requests().size(), 1u);

    // 1. Stall via duplicate rows (`!any_new`) with a distinct cursor token ->
    // kParse after 2 requests (never a partial Ok!).
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"trades":{
        "T-DUP":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000105.0,
                 "type":"buy","price":"50000.0","vol":"0.08","fee":"0.60","maker":true}
    },"count":null,"cursor":{"next":"cur-1"}}})");
    http->Push(R"({"error":[],"result":{"trades":{
        "T-DUP":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000105.0,
                 "type":"buy","price":"50000.0","vol":"0.08","fee":"0.60","maker":true}
    },"count":null,"cursor":{"next":"cur-2"}}})");
    auto stalled_rows = venue->GetFills(since);
    ASSERT_FALSE(stalled_rows);
    EXPECT_EQ(stalled_rows.error().category, types::ErrorCategory::kParse);
    EXPECT_EQ(http->Requests().size(), 2u);

    // 2. Stall via repeating cursor token (`seen_cursors`) even when trade IDs
    // are new -> kParse after 2 requests.
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"trades":{
        "T-R1":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000105.0,
                "type":"buy","price":"50000.0","vol":"0.08","fee":"0.60","maker":true}
    },"count":null,"cursor":{"next":"cur-repeat"}}})");
    http->Push(R"({"error":[],"result":{"trades":{
        "T-R2":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000104.0,
                "type":"buy","price":"50000.0","vol":"0.08","fee":"0.60","maker":true}
    },"count":null,"cursor":{"next":"cur-repeat"}}})");
    auto stalled_cursor = venue->GetFills(since);
    ASSERT_FALSE(stalled_cursor);
    EXPECT_EQ(stalled_cursor.error().category, types::ErrorCategory::kParse);
    EXPECT_EQ(http->Requests().size(), 2u);

    // 3. Malformed `cursor` or `cursor.next` -> kParse.
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"trades":{
        "T-BAD1":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000105.0,
                  "type":"buy","price":"50000.0","vol":"0.08","fee":"0.60","maker":true}
    },"cursor":123}})");
    EXPECT_EQ(venue->GetFills(since).error().category,
              types::ErrorCategory::kParse);

    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"trades":{
        "T-BAD2":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000105.0,
                  "type":"buy","price":"50000.0","vol":"0.08","fee":"0.60","maker":true}
    },"cursor":{"next":123}}})");
    EXPECT_EQ(venue->GetFills(since).error().category,
              types::ErrorCategory::kParse);

    // 4. Transient error on Page 2 retries and succeeds; persistent error on
    // Page 2 exhausting retries fails the whole call (never partial Ok!).
    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"trades":{
        "T-P1":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000105.0,
                "type":"buy","price":"50000.0","vol":"0.05","fee":"0.40","maker":true}
    },"cursor":{"next":"cur-p2"}}})");
    http->Push(R"({"error":["EService:Unavailable"]})");
    http->Push(R"({"error":[],"result":{"trades":{
        "T-P2":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000101.0,
                "type":"buy","price":"49995.0","vol":"0.03","fee":"0.20","maker":true}
    },"cursor":{"next":null}}})");
    auto retried_p2 = venue->GetFills(since);
    ASSERT_OK(retried_p2);
    ASSERT_EQ(retried_p2->size(), 2u);
    EXPECT_EQ((*retried_p2)[0].fill_id, "T-P2");
    EXPECT_EQ((*retried_p2)[1].fill_id, "T-P1");
    ASSERT_EQ(http->Requests().size(), 3u);
    EXPECT_EQ(ParseForm(http->Requests()[2].body).at("cursor"), "cur-p2");

    http->ClearRequests();
    http->Push(R"({"error":[],"result":{"trades":{
        "T-ONLY-P1":{"ordertxid":"O-MINE","pair":"XBTUSD","time":1700000105.0,
                     "type":"buy","price":"50000.0","vol":"0.05","fee":"0.40","maker":true}
    },"cursor":{"next":"cur-fail"}}})");
    const int attempts = util::RetryPolicy{}.max_attempts;
    for (int i = 0; i < attempts; ++i) {
        http->Push(R"({"error":["EService:Unavailable"]})");
    }
    auto failed_p2 = venue->GetFills(since);
    ASSERT_FALSE(failed_p2);
    EXPECT_EQ(failed_p2.error().category, types::ErrorCategory::kServer);
    EXPECT_EQ(http->Requests().size(), static_cast<std::size_t>(1 + attempts));
}

TEST_F(KrakenTradingVenueTest,
       GetBalancesNormalizesAssetsComputesAvailableAndRetriesReads) {
    auto venue = Make();
    http->Push(R"({"error":["EAPI:Rate limit exceeded"]})");
    http->Push(R"({"error":[],"result":{
        "ZUSD":{"balance":"10000.50","hold_trade":"1250.25","credit":"500.00","credit_used":"100.00"},
        "XXBT":{"balance":"0.75000000","hold_trade":"0.25000000"},
        "XXBT.F":{"balance":"0.10000000","hold_trade":"0.00000000"},
        "XZEC":{"balance":"0.00000000","hold_trade":"0.00000000"}
    }})");

    auto balances = venue->GetBalances();
    ASSERT_OK(balances);
    ASSERT_EQ(balances->size(), 3u);

    EXPECT_EQ((*balances)[0].asset, "BTC");
    EXPECT_EQ((*balances)[0].total, D("0.75"));
    EXPECT_EQ((*balances)[0].locked, D("0.25"));
    EXPECT_EQ((*balances)[0].available, D("0.50"));

    EXPECT_EQ((*balances)[1].asset, "BTC.F");
    EXPECT_EQ((*balances)[1].total, D("0.10"));
    EXPECT_EQ((*balances)[1].available, D("0.10"));

    EXPECT_EQ((*balances)[2].asset, "USD");
    EXPECT_EQ((*balances)[2].total, D("10000.50"));
    EXPECT_EQ((*balances)[2].locked, D("1250.25"));
    EXPECT_EQ((*balances)[2].available, D("9150.25"));

    auto positions = venue->GetPositions();
    ASSERT_OK(positions);
    EXPECT_TRUE(positions->empty());

    types::OcoRequest oco{"BTC/USD", types::Side::kSell, D("0.1"), D("55000"),
                          D("48000")};
    EXPECT_EQ(venue->PlaceOco(oco).error().category,
              types::ErrorCategory::kNotImplemented);
}

TEST_F(KrakenTradingVenueTest, GetFeesReadsMakerAndTakerTiersPerPair) {
    auto venue = Make();
    http->Push(R"({"error":[],"result":{
        "currency":"ZUSD","volume":"1234.5600",
        "fees":{
            "XXBTZUSD":{"fee":"0.4000","minfee":"0.0800","maxfee":"0.4000",
                        "nextfee":"0.3500","tiervolume":"0.0000",
                        "nextvolume":"10000.0000"},
            "SOLUSD":{"fee":"0.1000","minfee":"0.1000","maxfee":"0.4000",
                      "nextfee":null,"tiervolume":"10000000.0000",
                      "nextvolume":null}
        },
        "fees_maker":{
            "XXBTZUSD":{"fee":"0.2500","minfee":"0.0000","maxfee":"0.2500",
                        "nextfee":"0.2000","tiervolume":"0.0000",
                        "nextvolume":"10000.0000"}
        }
    }})");

    auto fees = venue->GetFees({"SOL/USD", "BTC/USD"});
    ASSERT_OK(fees);
    const auto requests = http->Requests();
    ASSERT_EQ(requests.size(), 1u);
    EXPECT_EQ(requests[0].url, "https://api.kraken.test/0/private/TradeVolume");
    EXPECT_EQ(ParseForm(requests[0].body).at("pair"), "SOL/USD,BTC/USD");

    EXPECT_EQ(fees->volume, D("1234.56"));
    EXPECT_EQ(fees->volume_asset, "USD");
    ASSERT_EQ(fees->pairs.size(), 2u);

    const auto& btc = fees->pairs[0];
    EXPECT_EQ(btc.symbol, "BTC/USD");
    EXPECT_EQ(btc.taker.percent, D("0.40"));
    EXPECT_EQ(btc.taker.next_percent, D("0.35"));
    EXPECT_EQ(btc.taker.next_volume, D("10000"));
    ASSERT_TRUE(btc.maker);
    EXPECT_EQ(btc.maker->percent, D("0.25"));
    EXPECT_EQ(btc.maker->next_percent, D("0.20"));

    const auto& sol = fees->pairs[1];
    EXPECT_EQ(sol.symbol, "SOL/USD");
    EXPECT_EQ(sol.taker.percent, D("0.10"));
    EXPECT_FALSE(sol.taker.next_percent);
    EXPECT_FALSE(sol.taker.next_volume);
    EXPECT_FALSE(sol.maker);
}

TEST_F(KrakenTradingVenueTest, GetFeesRefusesNoPairsAndMalformedReplies) {
    auto venue = Make();
    EXPECT_EQ(venue->GetFees({}).error().category,
              types::ErrorCategory::kInvalidArgument);
    EXPECT_TRUE(http->Requests().empty());

    // A null `fees_maker` is no maker schedule, not an error.
    http->Push(R"({"error":[],"result":{"currency":"ZUSD","volume":"0",
        "fees":{"XXBTZUSD":{"fee":"0.4000","nextfee":"0.3500",
                            "nextvolume":"10000"}},
        "fees_maker":null}})");
    auto no_maker = venue->GetFees({"BTC/USD"});
    ASSERT_OK(no_maker);
    ASSERT_EQ(no_maker->pairs.size(), 1u);
    EXPECT_FALSE(no_maker->pairs[0].maker);

    http->Push(R"({"error":[],"result":{"currency":"ZUSD","volume":"0",
        "fees":{"XXBTZUSD":{"fee":"lots"}}}})");
    EXPECT_EQ(venue->GetFees({"BTC/USD"}).error().category,
              types::ErrorCategory::kParse);

    http->Push(R"({"error":[],"result":{"currency":"ZUSD","volume":"0",
        "fees":null}})");
    EXPECT_EQ(venue->GetFees({"BTC/USD"}).error().category,
              types::ErrorCategory::kParse);

    http->Push(R"({"error":["EGeneral:Permission denied"]})");
    auto denied = venue->GetFees({"BTC/USD"});
    ASSERT_FALSE(denied);
    EXPECT_EQ(denied.error().category, types::ErrorCategory::kAuth);
    for (const auto& request : http->Requests()) {
        ExpectNoSecretsIn(request.body);
    }
}

TEST_F(KrakenTradingVenueTest,
       OrderRateLimitPenalizesOrderLimiterNotCounterLimiter) {
    trading::KrakenTradingVenue::Options opts;
    opts.rest_base_url = "https://api.kraken.test";
    // If mCounterLimiter were penalized, the next read would block 100 s.
    opts.counter_per_second = 0.01;
    opts.counter_burst = 100.0;
    // Penalizing mOrderLimiter drains its 100-token burst so the next order
    // waits one 40 ms refill interval.
    opts.orders_per_second = 25.0;
    opts.order_burst = 100.0;
    opts.clock = [this] { return now; };
    trading::KrakenTradingVenue venue({kTestKey, kTestSecret}, data,
                                      {"BTC/USD"}, http, std::move(opts));

    http->Push(R"({"error":["EOrder:Rate limit exceeded"]})");
    types::OrderRequest req;
    req.symbol = "BTC/USD";
    req.quantity = D("0.01");
    ASSERT_FALSE(venue.PlaceOrder(req));

    http->Push(R"({"error":[],"result":{}})");
    const auto read_start = std::chrono::steady_clock::now();
    ASSERT_OK(venue.GetBalances());
    const auto read_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - read_start);
    EXPECT_LT(read_ms, 500ms);

    http->Push(R"({"error":[],"result":{"txid":["O-NEXT"]}})");
    const auto order_start = std::chrono::steady_clock::now();
    ASSERT_OK(venue.PlaceOrder(req));
    const auto order_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - order_start);
    EXPECT_GE(order_ms, 25ms);
}

TEST_F(KrakenTradingVenueTest,
       RejectsMismatchedAcknowledgementsAndImpossibleValues) {
    kestrel::testing::ErrorLines errors;
    kestrel::testing::Notices notices;
    auto venue = Make();
    EXPECT_TRUE(venue->HasSharedAccountFills());
    EXPECT_EQ(venue->ClientOrderIdPrefix().rfind("kst", 0), 0u);

    types::OrderRequest req;
    req.symbol = "BTC/USD";
    req.side = types::Side::kBuy;
    req.type = types::OrderType::kLimit;
    req.limit_price = D("50000.0");
    req.quantity = D("0.01");

    // 1. Empty txid[0] fails as AckMismatchError.
    http->Push(R"({"error":[],"result":{"txid":[""]}})");
    auto empty_id = venue->PlaceOrder(req);
    ASSERT_FALSE(empty_id);
    EXPECT_TRUE(trading::IsAckMismatch(empty_id.error()));

    // 2. Multiple txids for one order cancels both and fails.
    http->Push(R"({"error":[],"result":{"txid":["O-DUP1","O-DUP2"]}})");
    http->Push(R"({"error":[],"result":{"count":1}})");
    http->Push(R"({"error":[],"result":{"count":1}})");
    auto multi = venue->PlaceOrder(req);
    ASSERT_FALSE(multi);
    EXPECT_TRUE(trading::IsAckMismatch(multi.error()));

    // 3. Echoed cl_ord_id mismatch cancels O-WRONG and fails.
    req.client_order_id = "kst-expected";
    http->Push(R"({"error":[],"result":{)"
               R"("txid":["O-WRONG"],"cl_ord_id":"kst-other"}})");
    http->Push(R"({"error":[],"result":{"count":1}})");
    auto wrong_cid = venue->PlaceOrder(req);
    ASSERT_FALSE(wrong_cid);
    EXPECT_TRUE(trading::IsAckMismatch(wrong_cid.error()));

    // 4. LookUpPlaced recovery with wrong quantity cancels and fails.
    req.client_order_id = "kst-rec-qty";
    http->PushError({types::ErrorCategory::kTimeout, "timed out", std::nullopt,
                     std::nullopt, std::nullopt});
    http->Push(R"({"error":[],"result":{"open":{
        "O-BADQTY":{"cl_ord_id":"kst-rec-qty","status":"open",
                    "opentm":1700000000.5,
                    "descr":{"pair":"XBTUSD","type":"buy",
                             "ordertype":"limit","price":"50000.0"},
                    "vol":"0.50","vol_exec":"0"}
    }}})");
    http->Push(R"({"error":[],"result":{"count":1}})");
    auto bad_lookup = venue->PlaceOrder(req);
    ASSERT_FALSE(bad_lookup);
    EXPECT_TRUE(trading::IsAckMismatch(bad_lookup.error()));
    EXPECT_GE(errors.Count("acknowledgement mismatch"), 4u);

    // 5. Impossible trade values (price <= 0, vol <= 0, fee < 0, empty
    // ordertxid, empty trade ID) are skipped in GetFills with one error + one
    // notice per bad fill ID, while valid fills before & after still arrive.
    const auto since = types::FromEpochSeconds(1'700'000'000);
    const std::string mixed_trades = R"({"error":[],"result":{"trades":{
        "T-AFTER":{"ordertxid":"O9","pair":"XBTUSD","time":1700000009.0,
                   "type":"sell","price":"50100","vol":"0.02","fee":"0.1"},
        "T-ZERO-P":{"ordertxid":"O1","pair":"XBTUSD","time":1700000005.0,
                    "type":"buy","price":"0","vol":"0.01","fee":"0"},
        "T-ZERO-Q":{"ordertxid":"O2","pair":"XBTUSD","time":1700000004.0,
                    "type":"buy","price":"50000","vol":"0","fee":"0"},
        "T-NEG-FEE":{"ordertxid":"O3","pair":"XBTUSD","time":1700000003.0,
                     "type":"buy","price":"50000","vol":"0.01","fee":"-0.1"},
        "T-NO-ORD":{"ordertxid":"","pair":"XBTUSD","time":1700000002.0,
                    "type":"buy","price":"50000","vol":"0.01","fee":"0"},
        "":{"ordertxid":"O4","pair":"XBTUSD","time":1700000002.0,
            "type":"buy","price":"50000","vol":"0.01","fee":"0"},
        "T-BEFORE":{"ordertxid":"O0","pair":"XBTUSD","time":1700000001.0,
                    "type":"buy","price":"49900","vol":"0.01","fee":"0.05"}
    }}})";

    http->Push(mixed_trades);
    auto poll1 = venue->GetFills(since);
    ASSERT_OK(poll1);
    ASSERT_EQ(poll1->size(), 2u);
    EXPECT_EQ((*poll1)[0].fill_id, "T-BEFORE");
    EXPECT_EQ((*poll1)[1].fill_id, "T-AFTER");
    EXPECT_EQ(errors.Count("skipping impossible fill"), 5u);
    EXPECT_EQ(notices.Count("skipping impossible fill"), 5u);

    // Polling the same window again delivers the valid fills without repeating
    // the error or notice for the already-seen bad fill IDs.
    http->Push(mixed_trades);
    auto poll2 = venue->GetFills(since);
    ASSERT_OK(poll2);
    ASSERT_EQ(poll2->size(), 2u);
    EXPECT_EQ((*poll2)[0].fill_id, "T-BEFORE");
    EXPECT_EQ((*poll2)[1].fill_id, "T-AFTER");
    EXPECT_EQ(errors.Count("skipping impossible fill"), 5u);
    EXPECT_EQ(notices.Count("skipping impossible fill"), 5u);

    // 6. Impossible order values (vol <= 0, vol_exec < 0, negative price).
    for (const char* bad_order : {
             R"({"status":"open","vol":"0","vol_exec":"0",)"
             R"("descr":{"pair":"XBTUSD","type":"buy",)"
             R"("ordertype":"limit","price":"50000"}})",
             R"({"status":"open","vol":"0.01","vol_exec":"-0.01",)"
             R"("descr":{"pair":"XBTUSD","type":"buy",)"
             R"("ordertype":"limit","price":"50000"}})",
             R"({"status":"open","vol":"0.01","vol_exec":"0",)"
             R"("descr":{"pair":"XBTUSD","type":"buy",)"
             R"("ordertype":"limit","price":"-50000"}})",
         }) {
        http->Push(std::string(R"({"error":[],"result":{"open":{"O1":)") +
                   bad_order + "}}}");
        auto open = venue->GetOpenOrders();
        ASSERT_FALSE(open) << bad_order;
        EXPECT_EQ(open.error().category, types::ErrorCategory::kParse);
    }
}

TEST_F(KrakenTradingVenueTest,
       SetRunIdUsesPlainFourCharTagWithinEighteenCharsAndFallsBackWhenTooLong) {
    auto venue = Make();
    const std::string unrecorded_prefix = venue->ClientOrderIdPrefix();
    ASSERT_EQ(unrecorded_prefix.size(), 8u);  // "kst" + 5-char tag
    const std::string tag4 = unrecorded_prefix.substr(3, 4);
    venue->SetRunId(0);  // ignored
    EXPECT_EQ(venue->ClientOrderIdPrefix(), unrecorded_prefix);

    types::OrderRequest req;
    req.symbol = "BTC/USD";
    req.side = types::Side::kBuy;
    req.type = types::OrderType::kLimit;
    req.quantity = D("0.01");
    req.limit_price = D("50000.0");

    venue->SetRunId(999);
    const std::string expected_prefix = "kst-999-" + tag4 + "-";
    EXPECT_EQ(venue->ClientOrderIdPrefix(), expected_prefix);
    http->Push(R"({"error":[],"result":{"txid":["O-999-1"]}})");
    auto ack1 = venue->PlaceOrder(req);
    ASSERT_OK(ack1);
    EXPECT_EQ(ack1->client_order_id, expected_prefix + "1");
    EXPECT_LE(ack1->client_order_id.size(), 18u);
    EXPECT_EQ(ParseForm(http->Requests().back().body).at("cl_ord_id"),
              expected_prefix + "1");
    EXPECT_EQ(trading::ParseClientOrderRunId(ack1->client_order_id), 999);

    // An oversized run_id (> 18 chars even at seq=1) warns once and falls back
    // to the unrecorded random-tag form ("kst<tag5><seq>" <= 18 chars),
    // updating ClientOrderIdPrefix() to match.
    venue->SetRunId(9'876'543'210'123LL);
    EXPECT_EQ(venue->ClientOrderIdPrefix(), unrecorded_prefix);
    http->Push(R"({"error":[],"result":{"txid":["O-BIG-2"]}})");
    auto ack2 = venue->PlaceOrder(req);
    ASSERT_OK(ack2);
    EXPECT_EQ(ack2->client_order_id, unrecorded_prefix + "2");
    EXPECT_LE(ack2->client_order_id.size(), 18u);
    EXPECT_TRUE(trading::IsKestrelClientOrderId(ack2->client_order_id));
    EXPECT_FALSE(
        trading::ParseClientOrderRunId(ack2->client_order_id).has_value());

    // Even at INT64_MAX, Kraken's 18-char cl_ord_id validation passes and
    // consecutive orders stay distinct.
    venue->SetRunId(std::numeric_limits<std::int64_t>::max());
    http->Push(R"({"error":[],"result":{"txid":["O-MAX-3"]}})");
    http->Push(R"({"error":[],"result":{"txid":["O-MAX-4"]}})");
    auto ack3 = venue->PlaceOrder(req);
    auto ack4 = venue->PlaceOrder(req);
    ASSERT_OK(ack3);
    ASSERT_OK(ack4);
    EXPECT_LE(ack3->client_order_id.size(), 18u);
    EXPECT_LE(ack4->client_order_id.size(), 18u);
    EXPECT_NE(ack3->client_order_id, ack4->client_order_id);
}

TEST_F(KrakenTradingVenueTest, OwnsBothClientIdFormsAcrossAMidRunFallback) {
    auto venue = Make();
    const std::string tag_prefix = venue->ClientOrderIdPrefix();  // "kst"+tag5
    ASSERT_EQ(tag_prefix.size(), 8u);
    const std::string tag4 = tag_prefix.substr(3, 4);

    // "kst-1234567-<tag4>-" is 17 characters: orders 1-9 fit Kraken's 18,
    // and order 10 falls back to the random-tag form mid-run.
    venue->SetRunId(1'234'567);
    types::OrderRequest req;
    req.symbol = "BTC/USD";
    req.side = types::Side::kBuy;
    req.type = types::OrderType::kLimit;
    req.quantity = D("0.01");
    req.limit_price = D("50000.0");
    std::vector<std::string> ids;
    for (int i = 1; i <= 10; ++i) {
        http->Push(R"({"error":[],"result":{"txid":["O-RUN-)" +
                   std::to_string(i) + R"("]}})");
        auto ack = venue->PlaceOrder(req);
        ASSERT_OK(ack);
        ids.push_back(ack->client_order_id);
    }
    const std::string run_prefix = "kst-1234567-" + tag4 + "-";
    EXPECT_EQ(ids[0], run_prefix + "1");
    EXPECT_EQ(ids[8], run_prefix + "9");
    EXPECT_EQ(ids[9], tag_prefix + "10");
    EXPECT_EQ(venue->ClientOrderIdPrefix(), tag_prefix);

    for (const auto& id : ids) {
        EXPECT_TRUE(venue->OwnsClientOrderId(id)) << id;
    }
    // Another process's IDs, in either form, and manual ones are not.
    const std::string other_tag5 =
        tag_prefix.substr(3) == "zzzzz" ? "yyyyy" : "zzzzz";
    const std::string other_tag4 = other_tag5.substr(0, 4);
    EXPECT_FALSE(venue->OwnsClientOrderId("kst-1234567-" + other_tag4 + "-1"));
    EXPECT_FALSE(venue->OwnsClientOrderId("kst" + other_tag5 + "1"));
    EXPECT_FALSE(venue->OwnsClientOrderId("manual-1"));
    EXPECT_FALSE(venue->OwnsClientOrderId(""));

    // A fill of an order sent before the switch whose answer was lost (so it
    // was never remembered by order ID) is still this run's.
    trading::OwnedOrders owned;
    types::Fill fill;
    fill.fill_id = "T-LOST";
    fill.order_id = "O-LOST";
    fill.client_order_id = ids[0];
    fill.symbol = "BTC/USD";
    fill.quantity = D("0.01");
    fill.price = D("50000");
    EXPECT_EQ(owned.Classify(fill, *venue).ownership,
              trading::FillOwnership::kOwned);
}

struct ExecWire {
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

    std::vector<nlohmann::json> Sent() {
        std::lock_guard lock(mutex);
        return sent;
    }

    bool WaitForCloses(int target, std::chrono::milliseconds timeout = 2s) {
        std::unique_lock lock(mutex);
        return cv.wait_for(lock, timeout, [&] { return closes >= target; });
    }
};

class FakeExecSocket final : public data::KrakenQuoteSocket {
   public:
    explicit FakeExecSocket(std::shared_ptr<ExecWire> wire)
        : mWire(std::move(wire)) {}

    void Start(const std::string& url, Handler handler) override {
        std::lock_guard lock(mWire->mutex);
        mWire->url = url;
        mWire->handler = std::move(handler);
        ++mWire->started;
    }

    void Send(const std::string& text) override {
        auto parsed = util::ParseJson(text);
        ASSERT_OK(parsed);
        std::lock_guard lock(mWire->mutex);
        mWire->sent.push_back(std::move(*parsed));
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
    std::shared_ptr<ExecWire> mWire;
};

class AllLogLines {
   public:
    AllLogLines() : mSink(std::make_shared<Sink>()) {
        mSink->set_level(spdlog::level::trace);
        spdlog::default_logger()->sinks().push_back(mSink);
    }
    ~AllLogLines() { std::erase(spdlog::default_logger()->sinks(), mSink); }

    std::size_t CountAtOrAbove(spdlog::level::level_enum min_level,
                               std::string_view needle = "") const {
        std::lock_guard lock(mSink->mutex());
        std::size_t hits = 0;
        for (const auto& [lvl, line] : mSink->entries) {
            if (lvl >= min_level &&
                (needle.empty() || line.find(needle) != std::string::npos)) {
                ++hits;
            }
        }
        return hits;
    }

    bool Contains(std::string_view needle) const {
        return CountAtOrAbove(spdlog::level::trace, needle) > 0;
    }

   private:
    struct Sink final : spdlog::sinks::base_sink<std::mutex> {
        std::vector<std::pair<spdlog::level::level_enum, std::string>> entries;
        std::mutex& mutex() { return mutex_; }
        void sink_it_(const spdlog::details::log_msg& msg) override {
            entries.emplace_back(
                msg.level, std::string(msg.payload.data(), msg.payload.size()));
        }
        void flush_() override {}
    };
    std::shared_ptr<Sink> mSink;
};

class KrakenExecutionsTest : public KrakenTradingVenueTest {
   protected:
    std::shared_ptr<ExecWire> wire = std::make_shared<ExecWire>();
    std::shared_ptr<net::LatencyStats> latency =
        std::make_shared<net::LatencyStats>();
    std::chrono::milliseconds failure_backoff{0};

    std::unique_ptr<trading::KrakenTradingVenue> MakeWs(
        std::vector<types::Symbol> symbols = {"BTC/USD"},
        std::chrono::milliseconds silence = 60s,
        config::KrakenCredentials creds = {kTestKey, kTestSecret},
        std::string ws_auth_url = "wss://ws-auth.kraken.test/v2") {
        trading::KrakenTradingVenue::Options opts;
        opts.rest_base_url = "https://api.kraken.test";
        opts.ws_auth_url = std::move(ws_auth_url);
        opts.ws_silence_timeout = silence;
        opts.ws_failure_backoff = failure_backoff;
        opts.make_socket = [w = wire] {
            return std::make_unique<FakeExecSocket>(w);
        };
        opts.latency = latency;
        opts.counter_per_second = 10'000;
        opts.counter_burst = 10'000;
        opts.orders_per_second = 10'000;
        opts.order_burst = 10'000;
        opts.retry.initial_delay = 5ms;
        opts.retry.jitter = 0;
        opts.clock = [this] { return now; };
        opts.sleeper = [this](std::chrono::milliseconds d) {
            sleeps.push_back(d);
        };
        return std::make_unique<trading::KrakenTradingVenue>(
            std::move(creds), data, std::move(symbols), http, std::move(opts));
    }
};

TEST_F(KrakenExecutionsTest,
       FetchesTokenSubscribesWithInitialLiveTrueAndNeverLogsSecrets) {
    AllLogLines logs;
    // Empty callback and empty ws_auth_url fail without network I/O.
    auto venue_empty_url = MakeWs({"BTC/USD"}, 60s, {kTestKey, kTestSecret},
                                  "");
    EXPECT_EQ(
        venue_empty_url
            ->StreamExecutions([](const trading::ExecutionUpdate&) {})
            .error()
            .category,
        types::ErrorCategory::kInvalidArgument);

    auto venue = MakeWs({"BTC/USD"}, 0ms);
    EXPECT_EQ(venue->StreamExecutions({}).error().category,
              types::ErrorCategory::kInvalidArgument);
    EXPECT_TRUE(http->Requests().empty());

    // GetWebSocketsToken is idempotent: transient network failure retries.
    constexpr const char* kSecretWsToken = "ws-secret-token-value-998877";
    http->PushError({types::ErrorCategory::kNetwork, "reset", std::nullopt,
                     std::nullopt, std::nullopt});
    http->Push(std::string(R"({"error":[],"result":{"token":")") +
               kSecretWsToken + R"(","expires":900}})");

    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    const auto reqs = http->Requests();
    ASSERT_EQ(reqs.size(), 2u);
    EXPECT_EQ(reqs[1].method, net::HttpMethod::kPost);
    EXPECT_EQ(reqs[1].url,
              "https://api.kraken.test/0/private/GetWebSocketsToken");
    EXPECT_EQ(reqs[1].headers.at("API-Key"), kTestKey);
    const auto form = ParseForm(reqs[1].body);
    auto expected_sig = trading::SignKrakenRequest(
        "/0/private/GetWebSocketsToken", form.at("nonce"), reqs[1].body,
        kTestSecret);
    ASSERT_OK(expected_sig);
    EXPECT_EQ(reqs[1].headers.at("API-Sign"), *expected_sig);

    EXPECT_EQ(wire->url, "wss://ws-auth.kraken.test/v2");
    wire->Fire(ExecWire::Event::kOpen);
    const auto sent = wire->Sent();
    ASSERT_EQ(sent.size(), 1u);
    EXPECT_EQ(sent[0]["method"], "subscribe");
    EXPECT_EQ(sent[0]["params"]["channel"], "executions");
    EXPECT_EQ(sent[0]["params"]["token"], kSecretWsToken);
    EXPECT_EQ(sent[0]["params"]["snap_orders"], true);
    EXPECT_EQ(sent[0]["params"]["snap_trades"], false);

    // Bare kOpen does not emit live = true yet; initial subscribe ack does!
    EXPECT_TRUE(updates.empty());
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","result":{"channel":"executions",)"
               R"("snap_orders":true,"snap_trades":false},"success":true})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, true);
    EXPECT_FALSE(updates[0].catch_up);
    EXPECT_FALSE(updates[0].fill.has_value());
    EXPECT_FALSE(updates[0].order.has_value());

    // Rejected subscribe emits live = false; even if a server error or close
    // reason echoes the token, it is redacted.
    wire->Fire(ExecWire::Event::kMessage,
               std::string(R"({"method":"subscribe","success":false,)") +
                   R"("error":"bad )" + kSecretWsToken + R"("})");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[1].live, false);
    EXPECT_FALSE(updates[1].catch_up);
    wire->Fire(ExecWire::Event::kClose,
               std::string("1008 closed ") + kSecretWsToken);
    EXPECT_EQ(updates.size(), 2u);

    (*sub)->Stop();
    EXPECT_FALSE(logs.Contains(kSecretWsToken));
    EXPECT_FALSE(logs.Contains(kTestKey));
    EXPECT_FALSE(logs.Contains(kTestSecret));
}

TEST_F(KrakenExecutionsTest,
       SnapshotCachesStaticOrderFieldsForIncrementalDeltaUpdatesAndLatency) {
    // Place an order first so ClientIdOf fallback is also exercised when WS
    // frames omit cl_ord_id.
    auto venue = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"txid":["O-STOP-1"]}})");
    types::OrderRequest stop_req;
    stop_req.symbol = "BTC/USD";
    stop_req.side = types::Side::kSell;
    stop_req.type = types::OrderType::kStop;
    stop_req.quantity = D("0.05");
    stop_req.stop_price = D("49000.0");
    stop_req.client_order_id = "kst-stop-1";
    ASSERT_OK(venue->PlaceOrder(stop_req));

    http->Push(R"({"error":[],"result":{"token":"tok-1","expires":900}})");
    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    now = types::FromEpochMillis(1'700'000'100'250);
    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","result":{"channel":"executions"},)"
               R"("success":true})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, true);
    updates.clear();

    // 1. Snapshot carries resting limit order O-LIM-1 (with cl_ord_id) and
    // resting stop-loss order O-STOP-1 (triggers.price, omitting cl_ord_id so
    // ClientIdOf fills it in). Snapshot timestamps are old and must NOT be
    // recorded as live update latency.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"snapshot",
        "data":[
            {
                "order_id":"O-LIM-1",
                "cl_ord_id":"kst-lim-1",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"XBT/USD",
                "side":"buy",
                "order_type":"limit",
                "time_in_force":"GTC",
                "order_qty":0.10,
                "limit_price":50000.5,
                "cum_qty":0,
                "timestamp":"2023-11-14T22:13:20.000000Z"
            },
            {
                "order_id":"O-STOP-1",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"BTC/USD",
                "side":"sell",
                "order_type":"stop-loss",
                "order_qty":0.05,
                "triggers":{"price":49000.0,"reference":"last"},
                "cum_qty":0,
                "timestamp":"2023-11-14T22:13:21.000000Z"
            }
        ]
    })");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_FALSE(updates[0].fill.has_value());
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->order_id, "O-LIM-1");
    EXPECT_EQ(updates[0].order->client_order_id, "kst-lim-1");
    EXPECT_EQ(updates[0].order->symbol, "BTC/USD");
    EXPECT_EQ(updates[0].order->side, types::Side::kBuy);
    EXPECT_EQ(updates[0].order->type, types::OrderType::kLimit);
    EXPECT_EQ(updates[0].order->quantity, D("0.10"));
    EXPECT_EQ(*updates[0].order->limit_price, D("50000.5"));
    EXPECT_EQ(updates[0].order->state, types::OrderState::kNew);

    ASSERT_TRUE(updates[1].order.has_value());
    EXPECT_EQ(updates[1].order->order_id, "O-STOP-1");
    EXPECT_EQ(updates[1].order->client_order_id, "kst-stop-1");
    EXPECT_EQ(updates[1].order->type, types::OrderType::kStop);
    EXPECT_EQ(*updates[1].order->stop_price, D("49000.0"));
    EXPECT_TRUE(latency->Summarize(false).empty());

    // 2. Delta "trade" update on O-LIM-1 omitting symbol, side, order_type,
    // order_qty, limit_price, time_in_force, and cl_ord_id.
    // timestamp = 1700000100.200Z -> 50 ms before `now` (1700000100.250Z).
    updates.clear();
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[
            {
                "order_id":"O-LIM-1",
                "exec_id":"TGBB7L-HT5LX-J3BZ4A",
                "trade_id":62887576,
                "exec_type":"trade",
                "order_status":"partially_filled",
                "last_qty":0.04,
                "last_price":50000.5,
                "cum_qty":0.04,
                "avg_price":50000.5,
                "liquidity_ind":"m",
                "fees":[{"asset":"USD","qty":0.3458}],
                "timestamp":"2023-11-14T22:15:00.200456Z"
            }
        ]
    })");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_FALSE(updates[0].live.has_value());
    EXPECT_FALSE(updates[0].catch_up);
    ASSERT_TRUE(updates[0].fill.has_value());
    EXPECT_EQ(updates[0].fill->fill_id, "TGBB7L-HT5LX-J3BZ4A");
    EXPECT_EQ(updates[0].fill->order_id, "O-LIM-1");
    EXPECT_EQ(updates[0].fill->client_order_id, "kst-lim-1");
    EXPECT_EQ(updates[0].fill->symbol, "BTC/USD");
    EXPECT_EQ(updates[0].fill->side, types::Side::kBuy);
    EXPECT_EQ(updates[0].fill->quantity, D("0.04"));
    EXPECT_EQ(updates[0].fill->price, D("50000.5"));
    EXPECT_EQ(updates[0].fill->fee, D("0.3458"));
    EXPECT_EQ(updates[0].fill->fee_asset, "USD");
    EXPECT_EQ(updates[0].fill->liquidity, types::Liquidity::kMaker);
    EXPECT_EQ(updates[0].fill->time, types::FromEpochMillis(1'700'000'100'200));

    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->order_id, "O-LIM-1");
    EXPECT_EQ(updates[0].order->client_order_id, "kst-lim-1");
    EXPECT_EQ(updates[0].order->symbol, "BTC/USD");
    EXPECT_EQ(updates[0].order->side, types::Side::kBuy);
    EXPECT_EQ(updates[0].order->type, types::OrderType::kLimit);
    EXPECT_EQ(updates[0].order->time_in_force, types::TimeInForce::kGtc);
    EXPECT_EQ(updates[0].order->quantity, D("0.10"));
    EXPECT_EQ(updates[0].order->filled_quantity, D("0.04"));
    EXPECT_EQ(*updates[0].order->limit_price, D("50000.5"));
    EXPECT_EQ(*updates[0].order->average_fill_price, D("50000.5"));
    EXPECT_EQ(updates[0].order->state, types::OrderState::kPartiallyFilled);
    EXPECT_EQ(updates[0].order->created_time,
              types::FromEpochMillis(1'700'000'000'000));
    EXPECT_EQ(updates[0].order->updated_time,
              types::FromEpochMillis(1'700'000'100'200));

    const auto lat = latency->Summarize(false);
    ASSERT_EQ(lat.size(), 1u);
    EXPECT_EQ(lat[0].endpoint,
              "WS wss://ws-auth.kraken.test/v2 executions");
    EXPECT_EQ(lat[0].count, 1u);
    EXPECT_DOUBLE_EQ(lat[0].min_ms, 50.0);
    EXPECT_DOUBLE_EQ(lat[0].max_ms, 50.0);

    // 3. Delta "canceled" update on O-STOP-1 omitting all static fields; also
    // verify non-trade exec_types ("filled", "expired") emit no Fill.
    updates.clear();
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[
            {
                "order_id":"O-STOP-1",
                "exec_type":"canceled",
                "order_status":"canceled",
                "cum_qty":0,
                "reason":"User requested",
                "timestamp":"2023-11-14T22:15:00.220000Z"
            },
            {
                "order_id":"O-LIM-1",
                "exec_type":"expired",
                "order_status":"expired",
                "cum_qty":0.04,
                "timestamp":"2023-11-14T22:15:00.230000Z"
            }
        ]
    })");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_FALSE(updates[0].fill.has_value());
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->order_id, "O-STOP-1");
    EXPECT_EQ(updates[0].order->type, types::OrderType::kStop);
    EXPECT_EQ(*updates[0].order->stop_price, D("49000.0"));
    EXPECT_EQ(updates[0].order->state, types::OrderState::kCancelled);
    EXPECT_EQ(updates[0].order->reason, "User requested");

    EXPECT_FALSE(updates[1].fill.has_value());
    ASSERT_TRUE(updates[1].order.has_value());
    EXPECT_EQ(updates[1].order->state, types::OrderState::kExpired);

    (*sub)->Stop();
}

TEST_F(KrakenExecutionsTest,
       ExecIdMatchesGetFillsAndNormalizesFeeQtyAndThirdAssetFees) {
    auto venue = MakeWs({"BTC/USD", "ETH/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-parity","expires":900}})");
    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, true);
    updates.clear();

    // Push 3 trades:
    // 1. TGBB7L-HT5LX-J3BZ4A with multiple ZUSD/USD fees summed (0.20 + 0.1458)
    //    and cl_ord_id remembered for subsequent GetFills().
    // 2. T-KFEE-1 with third-asset fee (KFEE) and taker liquidity_ind "t".
    // 3. T-BASE-1 with legacy Kraken asset code XXBT -> normalized to "BTC".
    // 4. T-NO-FEES with omitted fees[] -> 0 USD fallback.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[
            {
                "order_id":"O-PAR-1",
                "cl_ord_id":"kst-par-1",
                "exec_id":"TGBB7L-HT5LX-J3BZ4A",
                "trade_id":62887576,
                "exec_type":"trade",
                "order_status":"filled",
                "symbol":"XBT/USD",
                "side":"buy",
                "order_type":"limit",
                "order_qty":0.01,
                "limit_price":50000.0,
                "last_qty":0.01,
                "last_price":50000.0,
                "cum_qty":0.01,
                "avg_price":50000.0,
                "liquidity_ind":"m",
                "fees":[
                    {"asset":"ZUSD","qty":0.20},
                    {"asset":"USD","qty":0.1458}
                ],
                "timestamp":"2023-11-14T22:13:25.000000Z"
            },
            {
                "order_id":"O-PAR-2",
                "exec_id":"T-KFEE-1",
                "trade_id":62887577,
                "exec_type":"trade",
                "order_status":"filled",
                "symbol":"ETH/USD",
                "side":"sell",
                "order_type":"market",
                "order_qty":1.0,
                "last_qty":1.0,
                "last_price":2000.0,
                "cum_qty":1.0,
                "avg_price":2000.0,
                "liquidity_ind":"t",
                "fees":[{"asset":"KFEE","qty":250}],
                "timestamp":"2023-11-14T22:13:26.000000Z"
            },
            {
                "order_id":"O-PAR-3",
                "exec_id":"T-BASE-1",
                "trade_id":62887578,
                "exec_type":"trade",
                "order_status":"filled",
                "symbol":"BTC/USD",
                "side":"sell",
                "order_type":"market",
                "order_qty":0.02,
                "last_qty":0.02,
                "last_price":50100.0,
                "cum_qty":0.02,
                "liquidity_ind":"t",
                "fees":[{"asset":"XXBT","qty":"0.00005"}],
                "timestamp":"2023-11-14T22:13:27.000000Z"
            },
            {
                "order_id":"O-PAR-4",
                "exec_id":"T-NO-FEES",
                "trade_id":62887579,
                "exec_type":"trade",
                "order_status":"filled",
                "symbol":"BTC/USD",
                "side":"buy",
                "order_type":"market",
                "order_qty":0.01,
                "last_qty":0.01,
                "last_price":50200.0,
                "cum_qty":0.01,
                "timestamp":"2023-11-14T22:13:28.000000Z"
            }
        ]
    })");
    ASSERT_EQ(updates.size(), 4u);
    ASSERT_TRUE(updates[0].fill.has_value());
    EXPECT_EQ(updates[0].fill->fill_id, "TGBB7L-HT5LX-J3BZ4A");
    EXPECT_EQ(updates[0].fill->fee, D("0.3458"));
    EXPECT_EQ(updates[0].fill->fee_asset, "USD");
    EXPECT_EQ(updates[0].fill->liquidity, types::Liquidity::kMaker);

    ASSERT_TRUE(updates[1].fill.has_value());
    EXPECT_EQ(updates[1].fill->fill_id, "T-KFEE-1");
    EXPECT_EQ(updates[1].fill->fee, D("250"));
    EXPECT_EQ(updates[1].fill->fee_asset, "KFEE");
    EXPECT_EQ(updates[1].fill->liquidity, types::Liquidity::kTaker);

    ASSERT_TRUE(updates[2].fill.has_value());
    EXPECT_EQ(updates[2].fill->fee, D("0.00005"));
    EXPECT_EQ(updates[2].fill->fee_asset, "BTC");

    ASSERT_TRUE(updates[3].fill.has_value());
    EXPECT_EQ(updates[3].fill->fee, D("0"));
    EXPECT_EQ(updates[3].fill->fee_asset, "USD");

    // Poll the exact same trade via REST TradesHistory: fill_id and remembered
    // client_order_id match 1:1 for Runner::mSeenFills deduplication!
    http->Push(R"({"error":[],"result":{"trades":{
        "TGBB7L-HT5LX-J3BZ4A":{
            "ordertxid":"O-PAR-1",
            "pair":"XXBTZUSD",
            "time":1700000005.0,
            "type":"buy",
            "ordertype":"limit",
            "price":"50000.0",
            "vol":"0.01",
            "fee":"0.3458",
            "maker":true
        }
    }}})");
    auto polled = venue->GetFills(types::FromEpochSeconds(1'700'000'000));
    ASSERT_OK(polled);
    ASSERT_EQ(polled->size(), 1u);
    EXPECT_EQ((*polled)[0].fill_id, updates[0].fill->fill_id);
    EXPECT_EQ((*polled)[0].client_order_id, "kst-par-1");

    (*sub)->Stop();
}

TEST_F(KrakenExecutionsTest,
       PostOnlyCancelMapsToRejectedAndSymbolScopingIgnoresOtherPairs) {
    auto venue = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-post","expires":900}})");
    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, true);
    updates.clear();

    // 1. Unconfigured symbol (DOGE/USD / XDG/USD) in snapshot + trade +
    // symbol-less cancel delta is completely ignored.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"snapshot",
        "data":[
            {
                "order_id":"O-DOGE-1",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"XDG/USD",
                "side":"buy",
                "order_type":"limit",
                "order_qty":100,
                "limit_price":0.10,
                "timestamp":"2023-11-14T22:13:20.000000Z"
            }
        ]
    })");
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[
            {
                "order_id":"O-DOGE-1",
                "exec_type":"canceled",
                "order_status":"canceled",
                "cum_qty":0,
                "timestamp":"2023-11-14T22:13:21.000000Z"
            }
        ]
    })");
    EXPECT_TRUE(updates.empty());

    // 2. Crossing post-only order on BTC/USD: accepted as "new" then cancelled
    // with cum_qty == 0 and reason "Post only order" -> OrderState::kRejected!
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[
            {
                "order_id":"O-POST-1",
                "cl_ord_id":"kst-post-1",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"BTC/USD",
                "side":"buy",
                "order_type":"limit",
                "order_qty":0.01,
                "limit_price":51000.0,
                "cum_qty":0,
                "timestamp":"2023-11-14T22:13:22.000000Z"
            },
            {
                "order_id":"O-POST-1",
                "exec_type":"canceled",
                "order_status":"canceled",
                "cum_qty":0,
                "reason":"Post only order",
                "timestamp":"2023-11-14T22:13:22.001000Z"
            }
        ]
    })");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[0].order->state, types::OrderState::kNew);
    EXPECT_EQ(updates[1].order->state, types::OrderState::kRejected);
    EXPECT_EQ(updates[1].order->reason, "Post only order");

    (*sub)->Stop();
}

TEST_F(KrakenExecutionsTest,
       SkipsImpossibleWsFillsOnceViaBadFillTrackerWithoutCorruptingCache) {
    kestrel::testing::ErrorLines errors;
    kestrel::testing::Notices notices;

    auto venue = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-bad","expires":900}})");
    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, true);
    updates.clear();

    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"snapshot",
        "data":[{
            "order_id":"O-BAD-1",
            "exec_type":"new",
            "order_status":"new",
            "symbol":"BTC/USD",
            "side":"buy",
            "order_type":"limit",
            "order_qty":0.10,
            "limit_price":50000.0,
            "cum_qty":0,
            "timestamp":"2023-11-14T22:13:20.000000Z"
        }]
    })");
    updates.clear();

    const char* bad_batch = R"({
        "channel":"executions",
        "type":"update",
        "data":[
            {
                "order_id":"O-BAD-1",
                "exec_id":"T-BAD-PRICE",
                "exec_type":"trade",
                "order_status":"partially_filled",
                "last_qty":0.01,
                "last_price":0,
                "cum_qty":0.01,
                "timestamp":"2023-11-14T22:13:21.000000Z"
            },
            {
                "order_id":"O-BAD-1",
                "exec_id":"T-BAD-QTY",
                "exec_type":"trade",
                "order_status":"partially_filled",
                "last_qty":0,
                "last_price":50000.0,
                "cum_qty":0.01,
                "timestamp":"2023-11-14T22:13:21.000000Z"
            },
            {
                "order_id":"O-BAD-1",
                "exec_id":"T-BAD-FEE",
                "exec_type":"trade",
                "order_status":"partially_filled",
                "last_qty":0.01,
                "last_price":50000.0,
                "fees":[{"asset":"USD","qty":-0.25}],
                "cum_qty":0.01,
                "timestamp":"2023-11-14T22:13:21.000000Z"
            },
            {
                "order_id":"O-BAD-1",
                "exec_id":"",
                "exec_type":"trade",
                "order_status":"partially_filled",
                "last_qty":0.01,
                "last_price":50000.0,
                "timestamp":"2023-11-14T22:13:21.000000Z"
            },
            {
                "order_id":"",
                "exec_id":"T-BAD-ORD",
                "symbol":"BTC/USD",
                "exec_type":"trade",
                "order_status":"partially_filled",
                "last_qty":0.01,
                "last_price":50000.0,
                "timestamp":"2023-11-14T22:13:21.000000Z"
            },
            {
                "order_id":"O-BAD-1",
                "exec_id":"T-GOOD-1",
                "exec_type":"trade",
                "order_status":"partially_filled",
                "last_qty":0.02,
                "last_price":50000.0,
                "fees":[{"asset":"USD","qty":0.10}],
                "timestamp":"2023-11-14T22:13:22.000000Z"
            }
        ]
    })";

    wire->Fire(ExecWire::Event::kMessage, bad_batch);
    ASSERT_EQ(updates.size(), 6u);
    for (std::size_t i = 0; i < 5; ++i) {
        EXPECT_TRUE(updates[i].catch_up) << i;
        EXPECT_FALSE(updates[i].live.has_value()) << i;
        EXPECT_FALSE(updates[i].fill.has_value()) << i;
        EXPECT_FALSE(updates[i].order.has_value()) << i;
    }
    EXPECT_FALSE(updates[5].catch_up);
    EXPECT_FALSE(updates[5].live.has_value());
    ASSERT_TRUE(updates[5].fill.has_value());
    EXPECT_EQ(updates[5].fill->fill_id, "T-GOOD-1");
    // Corrupt frames did not advance cached cum_qty before T-GOOD-1!
    EXPECT_EQ(updates[5].order->filled_quantity, D("0.02"));
    EXPECT_EQ(errors.Count("skipping impossible fill"), 5u);
    EXPECT_EQ(notices.Count("skipping impossible fill"), 5u);

    // Repeating the same bad IDs does not duplicate error/notice alerts.
    wire->Fire(ExecWire::Event::kMessage, bad_batch);
    EXPECT_EQ(errors.Count("skipping impossible fill"), 5u);
    EXPECT_EQ(notices.Count("skipping impossible fill"), 5u);

    (*sub)->Stop();
}

TEST_F(KrakenExecutionsTest,
       WatchdogReconnectFetchesFreshTokenClearsCacheAndTracksLiveness) {
    auto venue = MakeWs({"BTC/USD"}, 250ms);
    http->Push(R"({"error":[],"result":{"token":"tok-conn-1","expires":900}})");

    std::mutex mu;
    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        std::lock_guard lock(mu);
        updates.push_back(u);
    });
    ASSERT_OK(sub);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].live, true);
        updates.clear();
    }
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"snapshot",
        "data":[{
            "order_id":"O-STALE-CACHE",
            "exec_type":"new",
            "order_status":"new",
            "symbol":"BTC/USD",
            "side":"buy",
            "order_type":"limit",
            "order_qty":0.01,
            "limit_price":50000.0,
            "timestamp":"2023-11-14T22:13:20.000000Z"
        }]
    })");
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        updates.clear();
    }

    // Heartbeats keep the 250 ms watchdog alive across 400 ms.
    for (int i = 0; i < 8; ++i) {
        std::this_thread::sleep_for(50ms);
        wire->Fire(ExecWire::Event::kMessage, R"({"channel":"heartbeat"})");
    }
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 0);
    }

    // Complete silence triggers watchdog Close(), and kClose emits live=false.
    EXPECT_TRUE(wire->WaitForCloses(1));
    wire->Fire(ExecWire::Event::kClose, "1006 silence");
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].live, false);
        EXPECT_FALSE(updates[0].catch_up);
        updates.clear();
    }

    // Reconnect fetches a FRESH GetWebSocketsToken ("tok-conn-2").
    http->Push(R"({"error":[],"result":{"token":"tok-conn-2","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);

    const auto sent = wire->Sent();
    ASSERT_EQ(sent.size(), 2u);
    EXPECT_EQ(sent[0]["params"]["token"], "tok-conn-1");
    EXPECT_EQ(sent[1]["params"]["token"], "tok-conn-2");
    EXPECT_EQ(http->Requests().size(), 2u);

    // Not live yet on bare kOpen!
    {
        std::lock_guard lock(mu);
        EXPECT_TRUE(updates.empty());
    }

    // An orphan delta for O-STALE-CACHE proves the cache was cleared on close
    // and requests an immediate catch-up poll instead of emitting an order.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-STALE-CACHE",
            "exec_type":"canceled",
            "order_status":"canceled",
            "cum_qty":0,
            "timestamp":"2023-11-14T22:13:25.000000Z"
        }]
    })");
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_TRUE(updates[0].catch_up);
        EXPECT_FALSE(updates[0].live.has_value());
        EXPECT_FALSE(updates[0].order.has_value());
        updates.clear();
    }

    // 2nd subscribe success: true emits ExecutionUpdate{.live = true}!
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","result":{"channel":"executions"},)"
               R"("success":true})");
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].live, true);
        EXPECT_FALSE(updates[0].catch_up);
        EXPECT_FALSE(updates[0].fill.has_value());
        EXPECT_FALSE(updates[0].order.has_value());
    }

    (*sub)->Stop();
    EXPECT_EQ(wire->stopped, 1);
}

TEST_F(KrakenExecutionsTest,
       StopDrainsCrossThreadCallbackAndAllowsReentrantSelfStop) {
    // 1. Cross-thread Stop() blocks until an in-flight callback finishes.
    auto venue = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-drain","expires":900}})");

    std::mutex sync;
    std::condition_variable cv;
    bool callback_entered = false;
    bool release_callback = false;
    std::atomic<bool> callback_finished{false};
    std::atomic<bool> stop_returned{false};
    std::atomic<int> seen{0};

    auto sub = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        if (!u.fill && !u.order) {
            return;
        }
        ++seen;
        {
            std::unique_lock lock(sync);
            callback_entered = true;
            cv.notify_all();
            cv.wait(lock, [&] { return release_callback; });
        }
        std::this_thread::sleep_for(20ms);
        callback_finished.store(true);
    });
    ASSERT_OK(sub);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");

    std::thread sender([&] {
        wire->Fire(ExecWire::Event::kMessage, R"({
            "channel":"executions",
            "type":"update",
            "data":[{
                "order_id":"O-DRAIN-1",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"BTC/USD",
                "side":"buy",
                "order_type":"limit",
                "order_qty":0.01,
                "limit_price":50000.0,
                "timestamp":"2023-11-14T22:13:20.000000Z"
            }]
        })");
    });

    {
        std::unique_lock lock(sync);
        ASSERT_TRUE(cv.wait_for(lock, 2s, [&] { return callback_entered; }));
    }

    std::thread stopper([&] {
        (*sub)->Stop();
        stop_returned.store(true);
    });

    std::this_thread::sleep_for(30ms);
    EXPECT_FALSE(stop_returned.load());

    {
        std::lock_guard lock(sync);
        release_callback = true;
    }
    cv.notify_all();

    stopper.join();
    sender.join();
    EXPECT_TRUE(callback_finished.load());
    EXPECT_TRUE(stop_returned.load());
    EXPECT_EQ(seen.load(), 1);

    // After Stop(), firing another message delivers nothing.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-DRAIN-2",
            "exec_type":"new",
            "order_status":"new",
            "symbol":"BTC/USD",
            "side":"buy",
            "order_type":"limit",
            "order_qty":0.01,
            "limit_price":50000.0,
            "timestamp":"2023-11-14T22:13:21.000000Z"
        }]
    })");
    EXPECT_EQ(seen.load(), 1);

    // 2. Re-entrant Stop() and reset() from inside the callback itself neither
    // deadlock nor deliver trailing items in the same `data` array.
    auto wire2 = std::make_shared<ExecWire>();
    wire = wire2;
    auto venue2 = MakeWs({"BTC/USD"}, 250ms);
    http->Push(R"({"error":[],"result":{"token":"tok-reent","expires":900}})");

    std::unique_ptr<data::Subscription> reent_sub;
    int reent_calls = 0;
    auto created =
        venue2->StreamExecutions([&](const trading::ExecutionUpdate& u) {
            if (!u.fill && !u.order) {
                return;
            }
            ++reent_calls;
            reent_sub->Stop();
            reent_sub.reset();
        });
    ASSERT_OK(created);
    reent_sub = std::move(*created);

    wire2->Fire(ExecWire::Event::kOpen);
    wire2->Fire(ExecWire::Event::kMessage,
                R"({"method":"subscribe","success":true})");
    wire2->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[
            {
                "order_id":"O-REENT-1",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"BTC/USD",
                "side":"buy",
                "order_type":"limit",
                "order_qty":0.01,
                "limit_price":50000.0,
                "timestamp":"2023-11-14T22:13:20.000000Z"
            },
            {
                "order_id":"O-REENT-2",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"BTC/USD",
                "side":"buy",
                "order_type":"limit",
                "order_qty":0.01,
                "limit_price":50000.0,
                "timestamp":"2023-11-14T22:13:21.000000Z"
            }
        ]
    })");
    EXPECT_EQ(reent_calls, 1);
    EXPECT_EQ(wire2->stopped, 1);

    // 3. Re-entrant Stop() racing with a cross-thread Stop(): the cross-thread
    // caller must STILL block until the in-flight callback exits!
    auto wire3 = std::make_shared<ExecWire>();
    wire = wire3;
    auto venue3 = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-race","expires":900}})");

    std::unique_ptr<data::Subscription> race_sub;
    std::mutex race_mu;
    std::condition_variable race_cv;
    bool reentrant_stopped = false;
    bool allow_callback_exit = false;
    std::atomic<bool> race_cb_exited{false};
    std::atomic<bool> external_stop_done{false};

    auto created3 =
        venue3->StreamExecutions([&](const trading::ExecutionUpdate& u) {
            if (!u.fill && !u.order) {
                return;
            }
            race_sub->Stop();  // re-entrant: returns immediately
            {
                std::unique_lock lock(race_mu);
                reentrant_stopped = true;
                race_cv.notify_all();
                race_cv.wait(lock, [&] { return allow_callback_exit; });
            }
            std::this_thread::sleep_for(25ms);
            race_cb_exited.store(true);
        });
    ASSERT_OK(created3);
    race_sub = std::move(*created3);

    wire3->Fire(ExecWire::Event::kOpen);
    wire3->Fire(ExecWire::Event::kMessage,
                R"({"method":"subscribe","success":true})");

    std::thread cb_thread([&] {
        wire3->Fire(ExecWire::Event::kMessage, R"({
            "channel":"executions",
            "type":"update",
            "data":[{
                "order_id":"O-RACE-1",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"BTC/USD",
                "side":"buy",
                "order_type":"limit",
                "order_qty":0.01,
                "limit_price":50000.0,
                "timestamp":"2023-11-14T22:13:20.000000Z"
            }]
        })");
    });

    {
        std::unique_lock lock(race_mu);
        ASSERT_TRUE(
            race_cv.wait_for(lock, 2s, [&] { return reentrant_stopped; }));
    }

    std::thread ext_stopper([&] {
        race_sub->Stop();
        external_stop_done.store(true);
    });

    std::this_thread::sleep_for(30ms);
    EXPECT_FALSE(external_stop_done.load());

    {
        std::lock_guard lock(race_mu);
        allow_callback_exit = true;
    }
    race_cv.notify_all();

    ext_stopper.join();
    cb_thread.join();
    EXPECT_TRUE(race_cb_exited.load());
    EXPECT_TRUE(external_stop_done.load());
}

TEST_F(KrakenExecutionsTest,
       OrderStatusLessTradesInferStateAvgPriceLowercaseTifAndCancelReason) {
    AllLogLines logs;
    auto venue = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-delta","expires":900}})");
    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, true);
    updates.clear();

    // 1. Unconfigured symbol with exotic/invalid fields + symbol-less delta
    // short-circuits immediately with zero warnings.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"snapshot",
        "data":[{
            "order_id":"O-FOREIGN-EXOTIC",
            "symbol":"XDG/USD",
            "side":"invalid_side",
            "order_type":"future_exotic_order_type",
            "time_in_force":"weird_tif",
            "order_qty":-99
        }]
    })");
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-FOREIGN-EXOTIC",
            "exec_type":"canceled",
            "order_qty":-99
        }]
    })");
    EXPECT_TRUE(updates.empty());
    EXPECT_EQ(logs.CountAtOrAbove(spdlog::level::warn), 0u);

    // 2. Resting limit order with lowercase "gtc", followed by two Kraken WS v2
    // trade updates that omit `order_status`, `cum_qty`, and `avg_price`.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-NOSTAT-1",
            "cl_ord_id":"kst-nostat-1",
            "exec_type":"new",
            "order_status":"new",
            "symbol":"BTC/USD",
            "side":"buy",
            "order_type":"limit",
            "time_in_force":"gtc",
            "order_qty":0.10,
            "limit_price":50100.0,
            "timestamp":"2023-11-14T22:13:20.000000Z"
        }]
    })");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].order->state, types::OrderState::kNew);
    EXPECT_EQ(updates[0].order->time_in_force, types::TimeInForce::kGtc);
    updates.clear();

    // First partial fill (0.04 of 0.10 @ 50000.0): no order_status/cum_qty/avg.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-NOSTAT-1",
            "exec_id":"T-NOSTAT-A",
            "exec_type":"trade",
            "last_qty":0.04,
            "last_price":50000.0,
            "cost":2000.0,
            "fees":[{"asset":"USD","qty":0.10}],
            "liquidity_ind":"m",
            "timestamp":"2023-11-14T22:13:21.000000Z"
        }]
    })");
    ASSERT_EQ(updates.size(), 1u);
    ASSERT_TRUE(updates[0].fill.has_value());
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->state, types::OrderState::kPartiallyFilled);
    EXPECT_EQ(updates[0].order->filled_quantity, D("0.04"));
    ASSERT_TRUE(updates[0].order->average_fill_price.has_value());
    EXPECT_EQ(*updates[0].order->average_fill_price, D("50000.0"));
    updates.clear();

    // Second fill completing the order (0.06 @ 50100.0 -> total 0.10 == qty):
    // weighted avg_price = (0.04*50000 + 0.06*50100) / 0.10 = 50060.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-NOSTAT-1",
            "exec_id":"T-NOSTAT-B",
            "exec_type":"trade",
            "last_qty":0.06,
            "last_price":50100.0,
            "fees":[{"asset":"USD","qty":0.15}],
            "liquidity_ind":"m",
            "timestamp":"2023-11-14T22:13:22.000000Z"
        }]
    })");
    ASSERT_EQ(updates.size(), 1u);
    ASSERT_TRUE(updates[0].order.has_value());
    EXPECT_EQ(updates[0].order->state, types::OrderState::kFilled);
    EXPECT_EQ(updates[0].order->filled_quantity, D("0.10"));
    ASSERT_TRUE(updates[0].order->average_fill_price.has_value());
    EXPECT_EQ(*updates[0].order->average_fill_price, D("50060"));
    updates.clear();

    // 3. Lowercase "ioc" and deprecated `cancel_reason: "Post only order"`
    // fallback map cleanly to kIoc and OrderState::kRejected.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[
            {
                "order_id":"O-LOWER-POST",
                "exec_type":"new",
                "order_status":"new",
                "symbol":"BTC/USD",
                "side":"sell",
                "order_type":"limit",
                "time_in_force":"ioc",
                "order_qty":0.02,
                "limit_price":49900.0,
                "timestamp":"2023-11-14T22:13:23.000000Z"
            },
            {
                "order_id":"O-LOWER-POST",
                "exec_type":"canceled",
                "order_status":"canceled",
                "cum_qty":0,
                "cancel_reason":"Post only order",
                "timestamp":"2023-11-14T22:13:23.001000Z"
            }
        ]
    })");
    ASSERT_EQ(updates.size(), 2u);
    EXPECT_EQ(updates[0].order->time_in_force, types::TimeInForce::kIoc);
    EXPECT_EQ(updates[1].order->state, types::OrderState::kRejected);
    EXPECT_EQ(updates[1].order->reason, "Post only order");

    (*sub)->Stop();
}

TEST_F(KrakenExecutionsTest,
       WatchdogArmsAfterTokenFetchAndDeduplicatesHandshakeFailureAlerts) {
    AllLogLines logs;
    failure_backoff = 60ms;
    auto venue = MakeWs({"BTC/USD"}, 150ms);
    http->Push(R"({"error":[],"result":{"token":"tok-init","expires":900}})");

    auto sub = venue->StreamExecutions([](const trading::ExecutionUpdate&) {});
    ASSERT_OK(sub);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    wire->Fire(ExecWire::Event::kClose, "1006 drop");

    // 1. Slow token fetch (240 ms > 150 ms silence timeout) on reconnect must
    // NOT be prematurely closed by the watchdog before subscribe is sent!
    http->PushDelay(240ms);
    http->Push(R"({"error":[],"result":{"token":"tok-slow","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 0);
        ASSERT_EQ(wire->sent.size(), 2u);
        EXPECT_EQ(wire->sent[1]["params"]["token"], "tok-slow");
    }
    // Now that subscribe is sent, post-subscribe silence closes after 150 ms.
    EXPECT_TRUE(wire->WaitForCloses(1));
    wire->Fire(ExecWire::Event::kClose, "1006 silence");

    // 2. Consecutive handshake failures (subscribe rejection + kAuth token
    // failures) log spdlog::error only ONCE, downgrading repeats to warn, and
    // pace 2nd+ failures on the watchdog thread without blocking socket
    // callbacks!
    http->Push(R"({"error":[],"result":{"token":"tok-rej-1","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":false,)"
               R"("error":"ESession:Invalid session"})");
    EXPECT_TRUE(wire->WaitForCloses(2));
    EXPECT_EQ(logs.CountAtOrAbove(spdlog::level::err), 1u);

    wire->Fire(ExecWire::Event::kClose, "1008 rejected");
    http->Push(R"({"error":["EAPI:Invalid key"]})");
    const auto t0 = std::chrono::steady_clock::now();
    wire->Fire(ExecWire::Event::kOpen);
    const auto cb_elapsed = std::chrono::steady_clock::now() - t0;
    EXPECT_LT(cb_elapsed, 40ms);
    EXPECT_TRUE(wire->WaitForCloses(3));
    const auto close_elapsed = std::chrono::steady_clock::now() - t0;
    EXPECT_GE(close_elapsed, 50ms);
    // Still only 1 error log across the consecutive failure streak!
    EXPECT_EQ(logs.CountAtOrAbove(spdlog::level::err), 1u);

    // Recovery resets the failure alert latch so a future distinct failure logs
    // one fresh error.
    wire->Fire(ExecWire::Event::kClose, "1008 retry");
    http->Push(R"({"error":[],"result":{"token":"tok-ok","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");

    wire->Fire(ExecWire::Event::kClose, "1006 later");
    http->Push(R"({"error":["EAPI:Invalid key"]})");
    wire->Fire(ExecWire::Event::kOpen);
    EXPECT_EQ(logs.CountAtOrAbove(spdlog::level::err), 2u);

    (*sub)->Stop();
}

TEST_F(KrakenExecutionsTest,
       StreamLivenessTransitionsAndNonBlockingHandshakeBackoff) {
    failure_backoff = 80ms;
    // Silence timeout is disabled (0ms), proving the watchdog still runs
    // non-blocking handshake-failure backoff and cancels promptly on Stop().
    auto venue = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-live-1","expires":900}})");

    std::mutex mu;
    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions([&](const trading::ExecutionUpdate& u) {
        std::lock_guard lock(mu);
        updates.push_back(u);
    });
    ASSERT_OK(sub);

    // 1. Initial kOpen has not subscribed yet; initial subscribe ack emits
    // live = true.
    wire->Fire(ExecWire::Event::kOpen);
    {
        std::lock_guard lock(mu);
        EXPECT_TRUE(updates.empty());
    }
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","result":{"channel":"executions"},)"
               R"("success":true})");
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].live, true);
        EXPECT_FALSE(updates[0].catch_up);
        updates.clear();
    }

    // 2. Closing a live subscribed socket emits live = false; a duplicate close
    // while already down does not re-emit live = false.
    wire->Fire(ExecWire::Event::kClose, "1006 network drop");
    wire->Fire(ExecWire::Event::kClose, "1006 duplicate");
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].live, false);
        EXPECT_FALSE(updates[0].catch_up);
        updates.clear();
    }

    // 3. Reconnect + rejected subscribe emits live = false (1st failure closes
    // immediately); 2nd consecutive rejected subscribe ALSO emits live = false
    // and returns from on_message immediately while scheduling the 80 ms close
    // backoff on the watchdog thread!
    http->Push(R"({"error":[],"result":{"token":"tok-rej-a","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":false,)"
               R"("error":"ESession:Invalid session"})");
    EXPECT_TRUE(wire->WaitForCloses(1));
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].live, false);
        updates.clear();
    }

    wire->Fire(ExecWire::Event::kClose, "1008 rejected");
    http->Push(R"({"error":[],"result":{"token":"tok-rej-b","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);
    const auto t0 = std::chrono::steady_clock::now();
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":false,)"
               R"("error":"ESession:Invalid session"})");
    const auto msg_elapsed = std::chrono::steady_clock::now() - t0;
    EXPECT_LT(msg_elapsed, 40ms);
    {
        std::lock_guard lock(wire->mutex);
        EXPECT_EQ(wire->closes, 1);
    }
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].live, false);
        updates.clear();
    }
    EXPECT_TRUE(wire->WaitForCloses(2));
    EXPECT_GE(std::chrono::steady_clock::now() - t0, 65ms);

    // 4. Reconnect + subscribe success: true emits live = true again!
    wire->Fire(ExecWire::Event::kClose, "1008 retry");
    http->Push(R"({"error":[],"result":{"token":"tok-live-2","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    {
        std::lock_guard lock(mu);
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_EQ(updates[0].live, true);
        EXPECT_FALSE(updates[0].catch_up);
    }
    (*sub)->Stop();

    // 5. Stop() during a multi-second failure backoff cancels immediately.
    auto wire2 = std::make_shared<ExecWire>();
    wire = wire2;
    failure_backoff = 10s;
    auto venue2 = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-s1","expires":900}})");
    auto sub2 =
        venue2->StreamExecutions([](const trading::ExecutionUpdate&) {});
    ASSERT_OK(sub2);
    wire2->Fire(ExecWire::Event::kOpen);
    wire2->Fire(ExecWire::Event::kMessage,
                R"({"method":"subscribe","success":false,"error":"bad"})");
    wire2->Fire(ExecWire::Event::kClose, "1008");
    http->Push(R"({"error":[],"result":{"token":"tok-s2","expires":900}})");
    wire2->Fire(ExecWire::Event::kOpen);
    wire2->Fire(ExecWire::Event::kMessage,
                R"({"method":"subscribe","success":false,"error":"bad"})");
    const auto stop_t0 = std::chrono::steady_clock::now();
    (*sub2)->Stop();
    EXPECT_LT(std::chrono::steady_clock::now() - stop_t0, 250ms);
}

TEST_F(KrakenExecutionsTest,
       DroppedExecutionFramesEmitCatchUpExceptIgnoredForeignSymbols) {
    AllLogLines logs;
    auto venue = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-catch","expires":900}})");

    std::vector<trading::ExecutionUpdate> updates;
    auto sub = venue->StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { updates.push_back(u); });
    ASSERT_OK(sub);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    ASSERT_EQ(updates.size(), 1u);
    EXPECT_EQ(updates[0].live, true);
    updates.clear();

    // 1. Ignored foreign symbol ("XDG/USD") — snapshot, delta, and even invalid
    // order_id on "XDG/USD" emit NO catch_up and NO warnings; control frames
    // ("heartbeat", "status") also emit nothing.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"snapshot",
        "data":[
            {
                "order_id":"O-FOREIGN-1",
                "symbol":"XDG/USD",
                "exec_type":"new",
                "order_status":"new",
                "side":"buy",
                "order_type":"limit",
                "order_qty":100,
                "limit_price":0.12
            },
            {
                "order_id":"",
                "symbol":"XDG/USD",
                "exec_type":"trade",
                "exec_id":"T-FOREIGN-BAD"
            }
        ]
    })");
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-FOREIGN-1",
            "exec_type":"trade",
            "exec_id":"T-FOREIGN-DELTA"
        }]
    })");
    wire->Fire(ExecWire::Event::kMessage, R"({"channel":"heartbeat"})");
    wire->Fire(ExecWire::Event::kMessage,
               R"({"channel":"status","type":"update","data":[]})");
    EXPECT_TRUE(updates.empty());
    EXPECT_EQ(logs.CountAtOrAbove(spdlog::level::warn), 0u);

    const auto expect_single_catch_up = [&] {
        ASSERT_EQ(updates.size(), 1u);
        EXPECT_TRUE(updates[0].catch_up);
        EXPECT_FALSE(updates[0].live.has_value());
        EXPECT_FALSE(updates[0].fill.has_value());
        EXPECT_FALSE(updates[0].order.has_value());
        updates.clear();
    };

    // 2. Uncached delta ("delta has no cached symbol") emits catch_up = true.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-UNCACHED-1",
            "exec_type":"canceled",
            "order_status":"canceled",
            "cum_qty":0,
            "timestamp":"2023-11-14T22:13:25.000000Z"
        }]
    })");
    expect_single_catch_up();
    EXPECT_TRUE(logs.Contains("delta has no cached symbol"));

    // 3. Trade with missing `side` emits catch_up = true.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-NO-SIDE",
            "symbol":"BTC/USD",
            "exec_id":"T-NO-SIDE",
            "exec_type":"trade",
            "last_qty":0.01,
            "last_price":50000.0,
            "timestamp":"2023-11-14T22:13:26.000000Z"
        }]
    })");
    expect_single_catch_up();
    EXPECT_TRUE(logs.Contains("has no side"));

    // 4. Trade missing `last_qty` / `last_price`, malformed JSON, and
    // unparseable order fields on a configured symbol each emit catch_up=true.
    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-NO-LQ",
            "symbol":"BTC/USD",
            "side":"buy",
            "exec_id":"T-NO-LQ",
            "exec_type":"trade",
            "last_price":50000.0
        }]
    })");
    expect_single_catch_up();

    wire->Fire(ExecWire::Event::kMessage, "{truncated-json");
    expect_single_catch_up();

    wire->Fire(ExecWire::Event::kMessage, R"({
        "channel":"executions",
        "type":"update",
        "data":[{
            "order_id":"O-BAD-TYPE",
            "symbol":"BTC/USD",
            "side":"buy",
            "order_type":"mystery_order_type",
            "order_qty":0.01
        }]
    })");
    expect_single_catch_up();

    (*sub)->Stop();
}

TEST_F(KrakenExecutionsTest, ExecutionSubscriptionCountsReconnectsAcrossStop) {
    auto venue = MakeWs({"BTC/USD"}, 0ms);
    http->Push(R"({"error":[],"result":{"token":"tok-1","expires":900}})");
    auto sub = venue->StreamExecutions([](const trading::ExecutionUpdate&) {});
    ASSERT_OK(sub);
    EXPECT_EQ((*sub)->ReconnectCount(), 0u);

    wire->Fire(ExecWire::Event::kOpen);
    wire->Fire(ExecWire::Event::kMessage,
               R"({"method":"subscribe","success":true})");
    EXPECT_EQ((*sub)->ReconnectCount(), 0u);

    wire->Fire(ExecWire::Event::kClose, "1006 dropped");
    http->Push(R"({"error":[],"result":{"token":"tok-2","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);
    EXPECT_EQ((*sub)->ReconnectCount(), 1u);

    wire->Fire(ExecWire::Event::kClose, "1001 rollover");
    http->Push(R"({"error":[],"result":{"token":"tok-3","expires":900}})");
    wire->Fire(ExecWire::Event::kOpen);
    EXPECT_EQ((*sub)->ReconnectCount(), 2u);

    (*sub)->Stop();
    EXPECT_EQ((*sub)->ReconnectCount(), 2u);
}

TEST_F(KrakenTradingVenueTest,
       GetFillsForSymbolsIncludesExtraAccountSymbolsWhileGetFillsStaysScoped) {
    auto venue = Make({"BTC/USD"});
    const auto since = types::FromEpochMillis(1'700'000'100'000);
    const std::string page = R"({"error":[],"result":{"trades":{
        "T-BTC":{"ordertxid":"O-1","pair":"XXBTZUSD","time":1700000101.0,
                 "type":"buy","price":"50000.0","vol":"0.1","fee":"1.0","maker":true},
        "T-ETH":{"ordertxid":"O-2","pair":"XETHZUSD","time":1700000102.0,
                 "type":"buy","price":"2000.0","vol":"0.5","fee":"0.8","maker":false},
        "T-ZEC":{"ordertxid":"O-3","pair":"ZECUSDT","time":1700000103.0,
                 "type":"sell","price":"40.0","vol":"2.0","fee":"0.2","maker":true},
        "T-SOL":{"ordertxid":"O-4","pair":"SOLUSD","time":1700000104.0,
                 "type":"buy","price":"100.0","vol":"1.0","fee":"0.3","maker":false}
    },"count":null,"cursor":{"next":null}}})";

    http->Push(page);
    const std::vector<types::Symbol> account_syms = {
        "BTC/USD", "eth/usd", "ZEC/USDT"};
    auto synced = venue->GetFillsForSymbols(account_syms, since);
    ASSERT_OK(synced);
    ASSERT_EQ(synced->size(), 3u);
    EXPECT_EQ((*synced)[0].symbol, "BTC/USD");
    EXPECT_EQ((*synced)[1].symbol, "ETH/USD");
    EXPECT_EQ((*synced)[2].symbol, "ZEC/USDT");

    http->Push(page);
    auto active_only = venue->GetFills(since);
    ASSERT_OK(active_only);
    ASSERT_EQ(active_only->size(), 1u);
    EXPECT_EQ((*active_only)[0].symbol, "BTC/USD");
}

}  // namespace
