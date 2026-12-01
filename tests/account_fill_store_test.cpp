// Integration tests; run only when KESTREL_TEST_DBNAME is set (see
// bar_store_test.cpp).

#include "kestrel/db/account_fill_store.hpp"

#include "binanceus_trading_test_support.hpp"
#include "db_fixture.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/db/trade_store.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "strategy_fakes.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::RecordingVenue;

types::Timestamp At(int seconds) {
    return types::FromEpochSeconds(1'700'000'000 + seconds);
}

types::Fill FillOf(const char* id, int seconds,
                   const char* symbol = "ZEC/USDT") {
    types::Fill f;
    f.fill_id = id;
    f.order_id = "o-" + std::string(id);
    f.client_order_id = "c-" + std::string(id);
    f.symbol = symbol;
    f.side = types::Side::kBuy;
    f.quantity = D("0.015");
    f.price = D("1236.4");
    f.fee = D("0");
    f.fee_asset = "BNB";
    f.liquidity = types::Liquidity::kMaker;
    f.time = At(seconds);
    return f;
}

class AccountFillStoreTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        kVenue = kestrel::testing::CurrentTestPrefix("acct-fill");
        kOtherVenue = kVenue + "-other";
        auto database = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(database);
        mDatabase = *database;
        Clean();
        mStore = std::make_unique<db::AccountFillStore>(mDatabase);
    }
    void TearDown() override {
        if (mDatabase) {
            Clean();
        }
    }
    void Clean() {
        (void)mDatabase->Query(
            "DELETE FROM account_fills WHERE venue = $1 OR venue = $2",
            {kVenue, kOtherVenue});
        (void)mDatabase->Query(
            "DELETE FROM run_orders WHERE venue = $1 OR venue = $2",
            {kVenue, kOtherVenue});
        (void)mDatabase->Query(
            "DELETE FROM fills WHERE run_id IN (SELECT run_id FROM runs "
            "WHERE strategy = 'account-fill-store-test')");
        (void)mDatabase->Query(
            "DELETE FROM runs WHERE strategy = 'account-fill-store-test'");
    }
    RecordingVenue MakeVenue() const { return RecordingVenue(kVenue); }

    std::string kVenue;
    std::string kOtherVenue;
    std::shared_ptr<db::Database> mDatabase;
    std::unique_ptr<db::AccountFillStore> mStore;
};

TEST_F(AccountFillStoreTest, FillsRoundTripOnceEach) {
    types::Fill taker = FillOf("b", 20);
    taker.side = types::Side::kSell;
    taker.fee = D("0.00297430");
    taker.fee_asset = "USDT";
    taker.liquidity = types::Liquidity::kTaker;
    const std::vector<types::Fill> fills = {FillOf("a", 10), taker};
    auto stored = mStore->Save(kVenue, fills);
    ASSERT_OK(stored);
    EXPECT_EQ(*stored, 2u);
    auto again = mStore->Save(kVenue, fills);
    ASSERT_OK(again);
    EXPECT_EQ(*again, 0u);  // already there

    auto loaded = mStore->Load(kVenue, At(0), At(100));
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2u);
    const auto& a = (*loaded)[0];
    EXPECT_EQ(a.fill_id, "a");
    EXPECT_EQ(a.order_id, "o-a");
    EXPECT_EQ(a.client_order_id, "c-a");
    EXPECT_EQ(a.quantity, D("0.015"));
    EXPECT_EQ(a.price, D("1236.4"));
    EXPECT_EQ(a.fee_asset, "BNB");
    EXPECT_EQ(a.liquidity, types::Liquidity::kMaker);
    EXPECT_EQ(a.time, At(10));
    const auto& b = (*loaded)[1];
    EXPECT_EQ(b.side, types::Side::kSell);
    EXPECT_EQ(b.fee, D("0.00297430"));
    EXPECT_EQ(b.liquidity, types::Liquidity::kTaker);
}

TEST_F(AccountFillStoreTest, LoadFiltersByTimeSymbolAndVenue) {
    const std::vector<types::Fill> fills = {
        FillOf("a", 10), FillOf("b", 20, "BTC/USDT"), FillOf("c", 30)};
    ASSERT_OK(mStore->Save(kVenue, fills));
    ASSERT_OK(mStore->Save(kOtherVenue, fills));

    auto window = mStore->Load(kVenue, At(10), At(30));  // end exclusive
    ASSERT_OK(window);
    ASSERT_EQ(window->size(), 2u);
    EXPECT_EQ((*window)[1].fill_id, "b");

    auto zec = mStore->Load(kVenue, At(0), At(100), "ZEC/USDT");
    ASSERT_OK(zec);
    ASSERT_EQ(zec->size(), 2u);
    EXPECT_EQ((*zec)[1].fill_id, "c");
}

TEST_F(AccountFillStoreTest, NewestIsPerVenueAndSymbol) {
    auto none = mStore->Newest(kVenue, "ZEC/USDT");
    ASSERT_OK(none);
    EXPECT_FALSE(none->has_value());

    const std::vector<types::Fill> fills = {FillOf("a", 10), FillOf("c", 30),
                                            FillOf("b", 50, "BTC/USDT")};
    ASSERT_OK(mStore->Save(kVenue, fills));
    EXPECT_EQ(mStore->Newest(kVenue, "ZEC/USDT").value(), At(30));
    EXPECT_EQ(mStore->Newest(kVenue, "BTC/USDT").value(), At(50));
    EXPECT_FALSE(mStore->Newest(kOtherVenue, "ZEC/USDT")->has_value());
}

TEST_F(AccountFillStoreTest, SyncStartsBackThenCarriesOnFromTheNewest) {
    RecordingVenue venue = MakeVenue();
    venue.fills = {FillOf("old", -100), FillOf("a", 10), FillOf("b", 20)};

    auto first = db::SyncAccountFills(venue, *mStore, {"ZEC/USDT"}, At(0));
    ASSERT_OK(first);
    EXPECT_EQ(first->since, At(0));  // nothing stored: first_since
    EXPECT_EQ(first->fetched, 2u);   // "old" is before it
    EXPECT_EQ(first->stored, 2u);

    venue.fills.push_back(FillOf("c", 30));
    auto second = db::SyncAccountFills(venue, *mStore, {"ZEC/USDT"}, At(0));
    ASSERT_OK(second);
    // An hour before the newest stored: old, a and b again, and c.
    EXPECT_EQ(second->since, At(20 - 3600));
    EXPECT_EQ(second->fetched, 4u);
    EXPECT_EQ(second->stored, 2u);  // c, and old (before the first sync)
    EXPECT_EQ(mStore->Load(kVenue, At(-1000), At(1000))->size(), 4u);
}

TEST_F(AccountFillStoreTest, ASymbolNotSyncedBeforeStartsBackFromFirstSince) {
    RecordingVenue venue = MakeVenue();
    venue.fills = {FillOf("a", 10)};
    ASSERT_OK(db::SyncAccountFills(venue, *mStore, {"ZEC/USDT"}, At(0)));

    venue.fills.push_back(FillOf("btc", -5000, "BTC/USDT"));
    auto sync = db::SyncAccountFills(venue, *mStore, {"ZEC/USDT", "BTC/USDT"},
                                     At(-9000));
    ASSERT_OK(sync);
    EXPECT_EQ(sync->since, At(-9000));  // BTC/USDT has nothing stored yet
    EXPECT_EQ(sync->stored, 1u);
}

TEST_F(AccountFillStoreTest, SyncReportsAVenueFailureAndStoresNothing) {
    RecordingVenue venue = MakeVenue();
    venue.fills = {FillOf("a", 10)};
    venue.fail_fills = true;
    auto sync = db::SyncAccountFills(venue, *mStore, {"ZEC/USDT"}, At(0));
    ASSERT_FALSE(sync.has_value());
    EXPECT_EQ(sync.error().category, types::ErrorCategory::kNetwork);
    EXPECT_TRUE(mStore->Load(kVenue, At(-1000), At(1000))->empty());
}

TEST_F(AccountFillStoreTest, SyncStartIsTheOldestNewestOrFirstSince) {
    const std::vector<types::Fill> fills = {FillOf("a", 30),
                                            FillOf("b", 50, "BTC/USDT")};
    ASSERT_OK(mStore->Save(kVenue, fills));
    EXPECT_EQ(db::SyncStart(*mStore, kVenue, {"ZEC/USDT"}, At(0)).value(),
              At(30 - 3600));
    EXPECT_EQ(
        db::SyncStart(*mStore, kVenue, {"ZEC/USDT", "BTC/USDT"}, At(0)).value(),
        At(30 - 3600));
    EXPECT_EQ(
        db::SyncStart(*mStore, kVenue, {"ZEC/USDT", "ETH/USDT"}, At(-9000))
            .value(),
        At(-9000));  // ETH/USDT has nothing stored
}

TEST_F(AccountFillStoreTest, ARowWithAnUnknownSideOrLiquidityIsAParseError) {
    for (const char* column : {"side", "liquidity"}) {
        Clean();
        ASSERT_OK(
            mStore->Save(kVenue, std::vector<types::Fill>{FillOf("a", 10)}));
        ASSERT_OK(mDatabase->Query(std::string("UPDATE account_fills SET ") +
                                       column +
                                       " = 'sideways' WHERE venue = $1",
                                   {kVenue}));
        auto loaded = mStore->Load(kVenue, At(0), At(100));
        ASSERT_FALSE(loaded.has_value()) << column;
        EXPECT_EQ(loaded.error().category, types::ErrorCategory::kParse);
        EXPECT_NE(loaded.error().message.find("sideways"), std::string::npos);
    }
}

TEST_F(AccountFillStoreTest,
       LoadUpToIncludesBoundaryOrdersByTimeAndIdAndIsolatesVenue) {
    const std::vector<types::Fill> fills = {
        FillOf("late", 31),
        FillOf("ZECUSDT:10", 20),
        FillOf("ZECUSDT:9", 20, "ZEC/USD"),
        FillOf("first", 10, "BTC/USDT"),
        FillOf("at-cutoff", 30),
    };
    ASSERT_OK(mStore->Save(kVenue, fills));
    const std::vector<types::Fill> other = {FillOf("other", 5)};
    ASSERT_OK(mStore->Save(kOtherVenue, other));

    // Sub-millisecond TIMESTAMPTZ inside the cutoff millisecond is included.
    const std::vector<types::Fill> boundary = {FillOf("subms", 30)};
    ASSERT_OK(mStore->Save(kVenue, boundary));
    const std::string subms =
        types::FormatIso8601(At(30)).substr(0, 23) + "750Z";
    ASSERT_OK(
        mDatabase->Query("UPDATE account_fills SET fill_time = $1::timestamptz "
                         "WHERE venue = $2 AND fill_id = 'subms'",
                         {subms, kVenue}));

    auto loaded = mStore->LoadUpTo(kVenue, At(30));
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 5u);
    EXPECT_EQ((*loaded)[0].fill_id, "first");
    EXPECT_EQ((*loaded)[1].fill_id, "ZECUSDT:9");
    EXPECT_EQ((*loaded)[2].fill_id, "ZECUSDT:10");
    EXPECT_EQ((*loaded)[3].fill_id, "at-cutoff");
    EXPECT_EQ((*loaded)[4].fill_id, "subms");

    // Base-asset filtering keeps every pair sharing ZEC while skipping BTC.
    const std::vector<std::string> zec_only = {"ZEC"};
    auto zec = mStore->LoadUpTo(kVenue, At(30), zec_only);
    ASSERT_OK(zec);
    ASSERT_EQ(zec->size(), 4u);
    EXPECT_EQ((*zec)[0].fill_id, "ZECUSDT:9");
    EXPECT_EQ((*zec)[1].fill_id, "ZECUSDT:10");
}

TEST_F(AccountFillStoreTest, StartingFillsSyncFirstThenLoadUpToTheStart) {
    // Stored: "a". The venue has "b" since (an unsynced trade), "during-sync"
    // arriving while GetFills is in flight (between t=30 before the sync and
    // t=32 when the sync finishes), and "late" at t=40 after the sync; `since`
    // is stamped after the sync at At(32), so a, b and during-sync are all
    // loaded into starting fills while "late" is excluded.
    ASSERT_OK(mStore->Save(kVenue, std::vector<types::Fill>{FillOf("a", 10)}));
    RecordingVenue venue = MakeVenue();
    venue.fills = {FillOf("a", 10), FillOf("b", 20), FillOf("late", 40)};
    types::Timestamp now = At(30);
    venue.before_get_fills = [&] {
        venue.fills.push_back(FillOf("during-sync", 31));
        now = At(32);
    };
    const std::vector<std::string> assets = {"ZEC"};
    auto loaded = db::SyncAndLoadStartingFills(venue, *mStore, {"ZEC/USDT"},
                                               assets, [&] { return now; });
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->since, At(32));
    ASSERT_EQ(loaded->fills.size(), 3u);
    EXPECT_EQ(loaded->fills[0].fill_id, "a");
    EXPECT_EQ(loaded->fills[1].fill_id, "b");
    EXPECT_EQ(loaded->fills[2].fill_id, "during-sync");
    EXPECT_EQ(mStore->Load(kVenue, At(0), At(100))->size(), 4u);

    // A failed sync falls back to what is stored up to `clock()`.
    venue.before_get_fills = nullptr;
    venue.fills.push_back(FillOf("c", 25));
    venue.fail_fills = true;
    auto fallback = db::SyncAndLoadStartingFills(
        venue, *mStore, {"ZEC/USDT"}, assets, [&] { return At(32); });
    ASSERT_OK(fallback);
    EXPECT_EQ(fallback->since, At(32));
    EXPECT_EQ(fallback->fills.size(), 3u);
}

TEST_F(AccountFillStoreTest, LoadUpToMatchesTheAssetAsBaseOrQuote) {
    const std::vector<types::Fill> fills = {
        FillOf("zec-btc", 10, "ZEC/BTC"),
        FillOf("btc-usdt", 20, "BTC/USDT"),
        FillOf("eth-usdt", 30, "ETH/USDT"),
    };
    ASSERT_OK(mStore->Save(kVenue, fills));
    const std::vector<std::string> assets = {"BTC"};
    auto loaded = mStore->LoadUpTo(kVenue, At(100), assets);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2u);
    EXPECT_EQ((*loaded)[0].fill_id, "zec-btc");
    EXPECT_EQ((*loaded)[1].fill_id, "btc-usdt");
}

// What `run` does without a prior `account --store`: the default loader from
// CreateRunner syncs the venue's fills into account_fills, then loads those
// for the configured coins up to the start.
TEST_F(AccountFillStoreTest, OpenAccountFillsSyncsWithoutAPriorAccountStore) {
    const auto options = kestrel::testing::TestConnectionOptions();
    ASSERT_OK(options);
    config::LoadOptions load;
    load.getenv = [&](const std::string& name) -> std::optional<std::string> {
        if (name == "KESTREL_DATABASE_PASSWORD") return options->password;
        return std::nullopt;
    };
    auto cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nmode='paper'\nsymbols=['ZEC/USDT']\n[database]\ndbname='" +
            options->dbname + "'\nhost='" + options->host + "'\nuser='" +
            options->user + "'\n",
        load);
    ASSERT_OK(cfg);
    auto loader = OpenAccountFills(*cfg, kVenue);
    ASSERT_OK(loader);

    RecordingVenue venue = MakeVenue();  // nothing stored yet for it
    venue.fills = {FillOf("zec", 10), FillOf("eth", 20, "ETH/USDT"),
                   FillOf("after", 200)};
    auto loaded = (*loader)(venue, [] { return At(100); });
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->since, At(100));
    // Only the configured coin, and only up to the start.
    ASSERT_EQ(loaded->fills.size(), 1u);
    EXPECT_EQ(loaded->fills[0].fill_id, "zec");
    // The sync stored what the venue returned.
    EXPECT_EQ(mStore->Load(kVenue, At(0), At(1000))->size(), 3u);
}

TEST_F(AccountFillStoreTest, LoadJoinsRunOrdersAndReportsOwnershipAndRunId) {
    auto run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "live", At(0)});
    ASSERT_OK(run);

    types::RecordedOrder run_order;
    run_order.venue = kVenue;
    run_order.order_id = "o-run";
    run_order.client_order_id =
        "kst-" + std::to_string(*(*run)->RunId()) + "-1";
    run_order.symbol = "ZEC/USDT";
    run_order.side = types::Side::kBuy;
    run_order.type = types::OrderType::kLimit;
    run_order.placed_at = At(5);
    ASSERT_OK(
        (*run)->WriteOrders(std::vector<types::RecordedOrder>{run_order}));

    types::RecordedOrder manual_kestrel = run_order;
    manual_kestrel.order_id = "o-cli";
    manual_kestrel.run_id.reset();
    manual_kestrel.client_order_id = "kst-manual-1";
    ASSERT_OK(db::SaveRunOrders(
        *mDatabase, std::span<const types::RecordedOrder>(&manual_kestrel, 1)));

    types::Fill f_run = FillOf("1", 10);
    f_run.order_id = "o-run";
    f_run.client_order_id.clear();
    types::Fill f_cli = FillOf("2", 20);
    f_cli.order_id = "o-cli";
    f_cli.client_order_id.clear();
    types::Fill f_ext = FillOf("3", 30);
    f_ext.order_id = "o-ext";
    f_ext.client_order_id = "web_abc";
    // Same order_id "o-run" on a different symbol must NOT inherit ZEC/USDT's
    // run_orders ownership or client_order_id.
    types::Fill f_other_sym = FillOf("4", 40, "BTC/USDT");
    f_other_sym.order_id = "o-run";
    f_other_sym.client_order_id.clear();
    ASSERT_OK(mStore->Save(
        kVenue, std::vector<types::Fill>{f_run, f_cli, f_ext, f_other_sym}));

    auto plain = mStore->Load(kVenue, At(0), At(100));
    ASSERT_OK(plain);
    ASSERT_EQ(plain->size(), 4u);
    EXPECT_EQ((*plain)[0].client_order_id, run_order.client_order_id);
    EXPECT_EQ((*plain)[1].client_order_id, "kst-manual-1");
    EXPECT_EQ((*plain)[2].client_order_id, "web_abc");
    EXPECT_TRUE((*plain)[3].client_order_id.empty());

    auto up_to = mStore->LoadUpTo(kVenue, At(45));
    ASSERT_OK(up_to);
    ASSERT_EQ(up_to->size(), 4u);
    EXPECT_EQ((*up_to)[0].client_order_id, run_order.client_order_id);
    EXPECT_TRUE((*up_to)[3].client_order_id.empty());

    auto joined = mStore->LoadWithRuns(kVenue, At(0), At(100));
    ASSERT_OK(joined);
    ASSERT_EQ(joined->size(), 4u);
    EXPECT_TRUE((*joined)[0].kestrel);
    EXPECT_EQ((*joined)[0].run_id, (*run)->RunId());
    EXPECT_TRUE((*joined)[1].kestrel);
    EXPECT_FALSE((*joined)[1].run_id.has_value());
    EXPECT_FALSE((*joined)[2].kestrel);
    EXPECT_FALSE((*joined)[2].run_id.has_value());
    EXPECT_FALSE((*joined)[3].kestrel);
    EXPECT_FALSE((*joined)[3].run_id.has_value());
}

TEST_F(AccountFillStoreTest,
       BackfillAccountOrdersIdempotentlyLinksRunsAndIsolatesSymbols) {
    auto live_run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "live", At(0)});
    ASSERT_OK(live_run);
    const std::int64_t run_id = *(*live_run)->RunId();

    // An old run that ended 3 days earlier: an order carrying its run_id from
    // another machine's database must NOT link to it.
    auto stale_run = db::TradeStore::StartRun(
        mDatabase,
        {"account-fill-store-test", kVenue, "live", At(-4 * 86'400)});
    ASSERT_OK(stale_run);
    ASSERT_OK((*stale_run)->Finish(At(-3 * 86'400)));
    const std::int64_t stale_run_id = *(*stale_run)->RunId();

    // Plausible-timestamp runs on a different venue or in paper mode must NOT
    // link to live kVenue orders either.
    auto other_venue_run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kOtherVenue, "live", At(0)});
    ASSERT_OK(other_venue_run);
    const std::int64_t other_venue_run_id = *(*other_venue_run)->RunId();

    auto paper_run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "paper", At(0)});
    ASSERT_OK(paper_run);
    const std::int64_t paper_run_id = *(*paper_run)->RunId();

    // Order "100" on ZEC/USDT was seen by live_run in `fills` under an older
    // random tag; BTC/USDT also has an unrelated manual order "100".
    types::Fill run_fill = FillOf("bf-1", 10);
    run_fill.order_id = "100";
    run_fill.client_order_id.clear();
    ASSERT_OK((*live_run)->WriteFills(std::vector<types::Fill>{run_fill}));

    // Order "200" carries kst-<run_id>-a1b2-2, order "300" is an older orphan
    // kst-random-9, order "400" is a manual web order, order "401" is a manual
    // API order with empty clientOrderId, order "500" already exists in
    // run_orders on ZEC/USDT (copied locally without an HTTP call), and orders
    // "600".."602" carry implausible-timestamp, wrong-venue, and paper-mode
    // run_ids (-> run_id NULL).
    types::RecordedOrder known;
    known.venue = kVenue;
    known.order_id = "500";
    known.run_id = run_id;
    known.client_order_id = "kst-" + std::to_string(run_id) + "-a1b2-5";
    known.symbol = "ZEC/USDT";
    known.side = types::Side::kBuy;
    known.type = types::OrderType::kLimit;
    known.placed_at = At(45);
    ASSERT_OK(db::SaveRunOrders(
        *mDatabase, std::span<const types::RecordedOrder>(&known, 1)));

    std::vector<types::Fill> stored;
    types::Fill btc_same_id = FillOf("btc-100", 48, "BTC/USDT");
    btc_same_id.order_id = "100";
    btc_same_id.client_order_id.clear();
    stored.push_back(std::move(btc_same_id));
    for (const char* oid :
         {"100", "200", "300", "400", "401", "500", "600", "601", "602"}) {
        types::Fill f = FillOf(oid, 50);
        f.order_id = oid;
        f.client_order_id.clear();
        stored.push_back(std::move(f));
    }
    ASSERT_OK(mStore->Save(kVenue, stored));

    auto http = std::make_shared<kestrel::testing::RoutedHttp>();
    http->Push("/api/v3/time", "{\"serverTime\":1700000000000}");
    const auto order_json = [](const char* sym, const char* id,
                               const std::string& cid,
                               const char* type = "LIMIT") {
        return std::string("{\"symbol\":\"") + sym + "\",\"orderId\":" + id +
               ",\"clientOrderId\":\"" + cid +
               "\",\"price\":\"1200.00\",\"origQty\":\"0.015\","
               "\"executedQty\":\"0.015\",\"cummulativeQuoteQty\":\"18.00\","
               "\"status\":\"FILLED\",\"timeInForce\":\"GTC\",\"type\":\"" +
               type +
               "\",\"side\":\"BUY\",\"stopPrice\":\"0.00\","
               "\"time\":1700000010000,\"updateTime\":1700000011000}";
    };
    // Ordered by (symbol, order_id): BTC/USDT:100 first, then ZEC/USDT.
    http->Push("/api/v3/order", order_json("BTCUSDT", "100", "web_btc_100"));
    http->Push("/api/v3/order", order_json("ZECUSDT", "100", "kst-a1b2c3d4-1"));
    http->Push("/api/v3/order",
               order_json("ZECUSDT", "200",
                          "kst-" + std::to_string(run_id) + "-a1b2-2"));
    http->Push("/api/v3/order",
               order_json("ZECUSDT", "300", "kst-deadbeef-9", "MARKET"));
    http->Push("/api/v3/order", order_json("ZECUSDT", "400", "web_manual_400"));
    http->Push("/api/v3/order", order_json("ZECUSDT", "401", ""));
    http->Push("/api/v3/order",
               order_json("ZECUSDT", "600",
                          "kst-" + std::to_string(stale_run_id) + "-z9y8-1"));
    http->Push("/api/v3/order",
               order_json("ZECUSDT", "601",
                          "kst-" + std::to_string(other_venue_run_id) +
                              "-z9y8-1"));
    http->Push("/api/v3/order",
               order_json("ZECUSDT", "602",
                          "kst-" + std::to_string(paper_run_id) + "-z9y8-1"));

    trading::BinanceUSApi::Options opts;
    opts.clock = [] { return At(0); };
    opts.sleeper = [](std::chrono::milliseconds) {};
    opts.weight_per_second = 100'000;
    opts.weight_burst = 100'000;
    trading::BinanceUSTradingVenue venue(
        {"key", "secret"}, nullptr, {"ZEC/USDT"}, http, opts);

    auto first = db::BackfillAccountOrders(venue, *mDatabase, kVenue);
    ASSERT_OK(first);
    EXPECT_EQ(first->from_run_orders, 1u);
    EXPECT_EQ(first->checked, 9u);
    EXPECT_EQ(first->kestrel, 6u);
    EXPECT_EQ(first->matched_runs, 2u);
    EXPECT_EQ(first->external, 3u);
    EXPECT_EQ(first->failed, 0u);
    EXPECT_EQ(http->To("/api/v3/order").size(), 9u);

    // Second run is a complete no-op with zero HTTP lookups.
    auto second = db::BackfillAccountOrders(venue, *mDatabase, kVenue);
    ASSERT_OK(second);
    EXPECT_EQ(second->from_run_orders, 0u);
    EXPECT_EQ(second->checked, 0u);
    EXPECT_EQ(http->To("/api/v3/order").size(), 9u);

    auto with_runs = mStore->LoadWithRuns(kVenue, At(0), At(100));
    ASSERT_OK(with_runs);
    ASSERT_EQ(with_runs->size(), 10u);
    EXPECT_FALSE((*with_runs)[0].kestrel);
    EXPECT_EQ((*with_runs)[0].fill.symbol, "BTC/USDT");
    EXPECT_EQ((*with_runs)[0].fill.client_order_id, "web_btc_100");
    EXPECT_TRUE((*with_runs)[1].kestrel);
    EXPECT_EQ((*with_runs)[1].run_id, run_id);
    EXPECT_TRUE((*with_runs)[2].kestrel);
    EXPECT_EQ((*with_runs)[2].run_id, run_id);
    EXPECT_TRUE((*with_runs)[3].kestrel);
    EXPECT_FALSE((*with_runs)[3].run_id.has_value());
    EXPECT_FALSE((*with_runs)[4].kestrel);
    EXPECT_EQ((*with_runs)[4].fill.client_order_id, "web_manual_400");
    // Order 401 had empty venue clientOrderId: stays "" (never "external").
    EXPECT_FALSE((*with_runs)[5].kestrel);
    EXPECT_TRUE((*with_runs)[5].fill.client_order_id.empty());
    EXPECT_TRUE((*with_runs)[6].kestrel);
    EXPECT_EQ((*with_runs)[6].run_id, run_id);
    // Orders 600..602 (stale, wrong venue, paper mode): kestrel=true,
    // run_id=NULL.
    EXPECT_TRUE((*with_runs)[7].kestrel);
    EXPECT_FALSE((*with_runs)[7].run_id.has_value());
    EXPECT_TRUE((*with_runs)[8].kestrel);
    EXPECT_FALSE((*with_runs)[8].run_id.has_value());
    EXPECT_TRUE((*with_runs)[9].kestrel);
    EXPECT_FALSE((*with_runs)[9].run_id.has_value());
}

}  // namespace
