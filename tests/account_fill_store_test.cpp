// Integration tests; run only when KESTREL_TEST_DBNAME is set (see
// bar_store_test.cpp).

#include "kestrel/db/account_fill_store.hpp"

#include <spdlog/sinks/ostream_sink.h>

#include <sstream>
#include <stop_token>

#include "../app/commands/account.hpp"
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
        EXPECT_TRUE(mDatabase
                        ->Query("DELETE FROM account_fill_syncs WHERE venue = "
                                "$1 OR venue = $2",
                                {kVenue, kOtherVenue})
                        .has_value());
        (void)mDatabase->Query(
            "DELETE FROM fills WHERE run_id IN (SELECT run_id FROM runs "
            "WHERE strategy = 'account-fill-store-test')");
        EXPECT_TRUE(mDatabase
                        ->Query(
                            "DELETE FROM pnl_snapshots WHERE run_id IN "
                            "(SELECT run_id FROM runs WHERE strategy = "
                            "'account-fill-store-test')")
                        .has_value());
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

    auto first = db::SyncAccountFills(venue, *mStore, {"ZEC/USDT"}, At(0),
                                      [] { return At(25); });
    ASSERT_OK(first);
    EXPECT_EQ(first->since, At(0));  // nothing stored: first_since
    EXPECT_EQ(first->through, At(25) - db::kLateFillMargin);
    EXPECT_EQ(first->fetched, 2u);   // "old" is before it
    EXPECT_EQ(first->stored, 2u);

    venue.fills.push_back(FillOf("c", 30));
    auto second = db::SyncAccountFills(venue, *mStore, {"ZEC/USDT"}, At(0),
                                       [] { return At(40); });
    ASSERT_OK(second);
    // An hour before the last sync's mark: old, a and b again, and c.
    EXPECT_EQ(second->since, At(25 - 300 - 3600));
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

// A symbol that never trades, or last traded long ago, does not pull every
// sync back: each starts from the last successful one. A failed sync leaves
// the start where it was.
TEST_F(AccountFillStoreTest, SyncsCarryOnFromTheLastSuccessfulSync) {
    RecordingVenue venue = MakeVenue();
    venue.fills = {FillOf("long-ago", -80'000)};
    const std::vector<types::Symbol> symbols = {"ZEC/USDT", "ETH/USDT"};
    auto first = db::SyncAccountFills(venue, *mStore, symbols, At(-90'000),
                                      [] { return At(1000); });
    ASSERT_OK(first);
    EXPECT_EQ(first->since, At(-90'000));

    auto second = db::SyncAccountFills(venue, *mStore, symbols, At(-90'000),
                                       [] { return At(5000); });
    ASSERT_OK(second);
    EXPECT_EQ(second->since, At(1000 - 300 - 3600));
    EXPECT_EQ(second->fetched, 0u);

    venue.fail_fills = true;
    ASSERT_FALSE(db::SyncAccountFills(venue, *mStore, symbols, At(-90'000),
                                      [] { return At(9000); })
                     .has_value());
    venue.fail_fills = false;
    auto after_failure = db::SyncAccountFills(
        venue, *mStore, symbols, At(-90'000), [] { return At(12'000); });
    ASSERT_OK(after_failure);
    EXPECT_EQ(after_failure->since, At(5000 - 300 - 3600));

    const auto marks = mStore->SyncedThrough(kVenue, symbols);
    ASSERT_OK(marks);
    EXPECT_EQ(marks->at("ZEC/USDT"), At(12'000 - 300));
    EXPECT_EQ(marks->at("ETH/USDT"), At(12'000 - 300));
}

// A sync that failed part way may have stored newer fills than older ones it
// lost, and left no mark: the next starts from the mark, not the newest fill.
// A symbol never marked falls back to its newest fill.
TEST_F(AccountFillStoreTest, SyncStartsFromTheMarkNotANewerStoredFill) {
    const std::vector<types::Symbol> zec = {"ZEC/USDT"};
    ASSERT_OK(mStore->MarkSynced(kVenue, zec, At(1000)));
    ASSERT_OK(mStore->Save(kVenue, std::vector<types::Fill>{
                                       FillOf("newer", 5000),
                                       FillOf("btc", 8000, "BTC/USDT")}));
    EXPECT_EQ(db::SyncStart(*mStore, kVenue, zec, At(0)).value(),
              At(1000 - 300 - 3600));
    EXPECT_EQ(
        db::SyncStart(*mStore, kVenue, {"BTC/USDT"}, At(0)).value(),
        At(8000 - 3600));
}

TEST_F(AccountFillStoreTest, ASyncMarkNeverMovesBack) {
    const std::vector<types::Symbol> zec = {"ZEC/USDT"};
    EXPECT_EQ(mStore->MarkSynced(kVenue, zec, At(100)).value(), At(-200));
    ASSERT_OK(mStore->MarkSynced(kVenue, zec, At(50)));
    const std::vector<types::Symbol> both = {"ZEC/USDT", "BTC/USDT"};
    const auto marks = mStore->SyncedThrough(kVenue, both);
    ASSERT_OK(marks);
    EXPECT_EQ(marks->at("ZEC/USDT"), At(100 - 300));
    EXPECT_FALSE(marks->contains("BTC/USDT"));  // never synced
    EXPECT_TRUE(mStore->SyncedThrough(kOtherVenue, zec)->empty());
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


// --- Checking a run against account_fills ---

std::vector<std::string> Ids(const std::vector<types::Fill>& fills) {
    std::vector<std::string> ids;
    ids.reserve(fills.size());
    for (const auto& f : fills) {
        ids.push_back(f.fill_id);
    }
    return ids;
}

TEST(RunFillCheckTest, PairsByFillIdAndSortsTheRest) {
    const types::Fill a = FillOf("a", 10);
    types::Fill b_run = FillOf("b", 20);
    types::Fill b_venue = b_run;
    b_venue.quantity = D("0.02");
    b_venue.fee = D("0.01");
    const types::Fill gone = FillOf("gone", 50);   // before the last sync
    const types::Fill late = FillOf("late", 200);  // after the last sync
    const types::Fill missed = FillOf("missed", 60);
    const types::Fill after = FillOf("after", 160);  // after the end
    const std::vector<types::Fill> run = {a, b_run, gone, late};
    const std::vector<types::Fill> venue = {a, b_venue, missed, after};
    const std::map<types::Symbol, types::Timestamp> synced = {
        {"ZEC/USDT", At(160)}};

    const auto c = db::CompareRunFills(run, venue, At(150), synced);
    EXPECT_EQ(c.matched, 1u);
    ASSERT_EQ(c.mismatched.size(), 1u);
    EXPECT_EQ(c.mismatched[0].run.fill_id, "b");
    EXPECT_EQ(c.mismatched[0].venue.quantity, D("0.02"));
    EXPECT_EQ(c.mismatched[0].fields,
              (std::vector<db::FillField>{db::FillField::kQuantity,
                                          db::FillField::kFee}));
    EXPECT_EQ(Ids(c.missed), std::vector<std::string>{"missed"});
    EXPECT_EQ(Ids(c.after_end), std::vector<std::string>{"after"});
    EXPECT_EQ(Ids(c.not_on_venue), std::vector<std::string>{"gone"});
    EXPECT_EQ(Ids(c.unsynced), std::vector<std::string>{"late"});
    EXPECT_FALSE(c.Clean());
}

TEST(RunFillCheckTest, ComparesEachFieldButNotTimesLabelsOrClientIds) {
    const types::Fill run = FillOf("x", 10);
    const std::map<types::Symbol, types::Timestamp> synced = {
        {"ZEC/USDT", At(100)}};

    // The same numbers written differently, another time, maker/taker label
    // and client order ID: still the same fill.
    types::Fill same = run;
    same.quantity = D("0.0150");
    same.price = D("1236.40");
    same.time = At(11);
    same.liquidity = types::Liquidity::kTaker;
    same.client_order_id.clear();
    auto c = db::CompareRunFills(std::vector<types::Fill>{run},
                                 std::vector<types::Fill>{same}, At(100),
                                 synced);
    EXPECT_EQ(c.matched, 1u);
    EXPECT_TRUE(c.Clean());

    types::Fill other = run;
    other.symbol = "ZEC/USD";
    other.order_id = "o-other";
    other.side = types::Side::kSell;
    other.price = D("1236.5");
    other.fee_asset = "USDT";
    c = db::CompareRunFills(std::vector<types::Fill>{run},
                            std::vector<types::Fill>{other}, At(100), synced);
    ASSERT_EQ(c.mismatched.size(), 1u);
    using db::FillField;
    EXPECT_EQ(c.mismatched[0].fields,
              (std::vector<FillField>{FillField::kSymbol, FillField::kOrderId,
                                      FillField::kSide, FillField::kPrice,
                                      FillField::kFeeAsset}));
    EXPECT_EQ(db::ToString(FillField::kFeeAsset), "fee_asset");
    EXPECT_FALSE(c.Clean());
}

TEST(RunFillCheckTest, WhileARunHasNoEndEveryUnpairedVenueFillIsMissed) {
    const auto c = db::CompareRunFills(
        {}, std::vector<types::Fill>{FillOf("v", 1'000'000)}, std::nullopt,
        {});
    EXPECT_EQ(Ids(c.missed), std::vector<std::string>{"v"});
    EXPECT_TRUE(c.after_end.empty());
}

TEST(RunFillCheckTest, AFillOnASymbolNotSyncedPastItIsUnsynced) {
    const auto c = db::CompareRunFills(
        std::vector<types::Fill>{FillOf("r", 10, "BTC/USDT"),
                                 FillOf("at-mark", 500)},
        {}, At(1000), {{"ZEC/USDT", At(500)}});
    // BTC/USDT was never synced; a fill at the mark itself may have come
    // after the fetch started.
    EXPECT_EQ(Ids(c.unsynced), (std::vector<std::string>{"r", "at-mark"}));
    EXPECT_TRUE(c.not_on_venue.empty());
    EXPECT_TRUE(c.Clean());  // incomplete rather than failed
}

TEST(RunFillCheckTest, ACheckIsVerifiableOnlyWhenSyncedThroughTheEnd) {
    db::RunFillCheck check;
    check.run.ended_at = At(1000);
    check.symbols = {"ZEC/USDT", "BTC/USDT"};
    check.synced_through = {{"ZEC/USDT", At(1000)}, {"BTC/USDT", At(2000)}};
    EXPECT_TRUE(check.Verifiable());
    EXPECT_EQ(check.CheckedThrough(), At(1000));

    check.synced_through["ZEC/USDT"] = At(999);  // a fill at 999.5 unseen
    EXPECT_FALSE(check.Verifiable());
    EXPECT_EQ(check.CheckedThrough(), At(999));

    check.synced_through.erase("ZEC/USDT");
    EXPECT_FALSE(check.Verifiable());
    EXPECT_FALSE(check.CheckedThrough().has_value());

    check.synced_through["ZEC/USDT"] = At(5000);
    check.comparison.unsynced.push_back(FillOf("u", 10));
    EXPECT_FALSE(check.Verifiable());
    check.comparison.unsynced.clear();
    check.run.ended_at.reset();  // running, or died
    EXPECT_FALSE(check.Verifiable());
    EXPECT_EQ(check.CheckedThrough(), At(2000));

    db::RunFillCheck idle;  // no symbols recorded: cannot verify sync marks
    idle.run.ended_at = At(10);
    EXPECT_FALSE(idle.Verifiable());
    idle.symbols = {"ZEC/USDT"};
    EXPECT_FALSE(idle.Verifiable());
    idle.synced_through["ZEC/USDT"] = At(10);
    EXPECT_TRUE(idle.Verifiable());
}

TEST(RunFillCheckTest, GetFillsUntilStoppedAbortsBetweenSymbolsOnCancel) {
    auto http = std::make_shared<kestrel::testing::RoutedHttp>();
    http->Push("/api/v3/time", "{\"serverTime\":1700000000000}");
    std::stop_source stop_source;
    http->PushBodyFn("/api/v3/myTrades", [&](const net::HttpRequest&) {
        stop_source.request_stop();
        return "[]";
    });
    trading::BinanceUSApi::Options opts;
    opts.clock = [] { return At(100); };
    opts.sleeper = [](std::chrono::milliseconds) {};
    opts.weight_per_second = 100'000;
    opts.weight_burst = 100'000;
    trading::BinanceUSTradingVenue venue(
        {"key", "secret"}, nullptr, {"ZEC/USDT", "BTC/USDT"}, http, opts);

    auto cancelled =
        venue.GetFillsUntilStopped(At(0), stop_source.get_token());
    ASSERT_FALSE(cancelled.has_value());
    EXPECT_EQ(cancelled.error().category, types::ErrorCategory::kInternal);
    // Stopped before querying BTC/USDT.
    EXPECT_EQ(http->To("/api/v3/myTrades").size(), 1u);
}

TEST_F(AccountFillStoreTest,
       SyncAccountFillsFetchesExtraGeneralSymbolsBeyondSlotActiveSet) {
    // Scoped BinanceUSTradingVenue whose active slot symbol is only ZEC/USDT,
    // while [general] symbols also lists BTC/USDT for account reconciliation.
    class NamedBinanceVenue final : public trading::BinanceUSTradingVenue {
       public:
        using BinanceUSTradingVenue::BinanceUSTradingVenue;
        explicit NamedBinanceVenue(
            std::string venue_name, config::BinanceUSCredentials creds,
            std::vector<types::Symbol> active_symbols,
            std::shared_ptr<net::HttpClient> http,
            const trading::BinanceUSApi::Options& opts)
            : BinanceUSTradingVenue(std::move(creds), nullptr,
                                    std::move(active_symbols), std::move(http),
                                    opts),
              mName(std::move(venue_name)) {}
        std::string_view Name() const override { return mName; }

       private:
        std::string mName;
    };

    auto http = std::make_shared<kestrel::testing::RoutedHttp>();
    http->Push("/api/v3/time", "{\"serverTime\":1700000100000}");
    http->Push(
        "/api/v3/myTrades",
        "[{\"symbol\":\"ZECUSDT\",\"id\":1,\"orderId\":10,"
        "\"price\":\"40.00\",\"qty\":\"1.0\",\"quoteQty\":\"40\","
        "\"commission\":\"0\",\"commissionAsset\":\"USDT\","
        "\"time\":1700000050000,\"isBuyer\":true,\"isMaker\":true,"
        "\"isBestMatch\":true}]");
    http->Push(
        "/api/v3/myTrades",
        "[{\"symbol\":\"BTCUSDT\",\"id\":2,\"orderId\":20,"
        "\"price\":\"50000.00\",\"qty\":\"0.01\",\"quoteQty\":\"500\","
        "\"commission\":\"0\",\"commissionAsset\":\"USDT\","
        "\"time\":1700000060000,\"isBuyer\":true,\"isMaker\":false,"
        "\"isBestMatch\":true}]");

    trading::BinanceUSApi::Options opts;
    opts.clock = [] { return At(100); };
    opts.sleeper = [](std::chrono::milliseconds) {};
    opts.weight_per_second = 100'000;
    opts.weight_burst = 100'000;
    NamedBinanceVenue venue(kVenue, {"key", "secret"}, {"ZEC/USDT"}, http,
                            opts);

    const std::vector<types::Symbol> general_symbols = {"ZEC/USDT", "BTC/USDT"};
    auto synced = db::SyncAccountFills(venue, *mStore, general_symbols, At(0),
                                       [] { return At(100); });
    ASSERT_OK(synced);
    EXPECT_EQ(synced->fetched, 2u);
    EXPECT_EQ(synced->stored, 2u);

    auto stored = mStore->Load(kVenue, At(0), At(200));
    ASSERT_OK(stored);
    ASSERT_EQ(stored->size(), 2u);
    EXPECT_EQ((*stored)[0].symbol, "ZEC/USDT");
    EXPECT_EQ((*stored)[1].symbol, "BTC/USDT");
}

types::Result<config::BinanceUSConfiguration> ParseLiveBinanceConfig() {
    const std::string toml =
        "[general]\n"
        "provider = \"binanceus\"\n"
        "mode = \"live\"\n"
        "symbols = [\"ZEC/USDT\"]\n"
        "[database]\n"
        "host = \"localhost\"\n";
    config::LoadOptions opts;
    opts.getenv = [](const std::string& key) -> std::optional<std::string> {
        if (key == "KESTREL_BINANCEUS_API_KEY") return "k";
        if (key == "KESTREL_BINANCEUS_API_SECRET") return "s";
        return std::nullopt;
    };
    return config::BinanceUSConfiguration::Parse(toml, opts);
}

TEST(RunFillCheckTest, BackfillOrdersWithCheckRunExecutesBothSteps) {
    auto cfg = ParseLiveBinanceConfig();
    ASSERT_OK(cfg);

    int backfills = 0;
    int checks = 0;
    int balances_seen = -1;
    int fills_seen = -1;
    app::AccountDeps deps;
    deps.open_database = [](const config::Configuration&) {
        return types::Result<std::shared_ptr<db::Database>>(nullptr);
    };
    deps.create_components = [](const config::Configuration&) {
        auto venue = std::make_unique<RecordingVenue>("binanceus");
        venue->fail_balances = true;  // must not be called on fast path
        return types::Result<Components>(Components{nullptr, std::move(venue)});
    };
    deps.backfill_orders = [&](trading::TradingVenue& v,
                               const std::shared_ptr<db::Database>&) {
        ++backfills;
        auto& rec = dynamic_cast<RecordingVenue&>(v);
        balances_seen = rec.get_balances_calls;
        fills_seen = rec.get_fills_calls.load();
        db::OrderBackfill summary;
        summary.checked = 3;
        summary.kestrel = 2;
        summary.matched_runs = 2;
        summary.external = 1;
        return types::Result<db::OrderBackfill>(summary);
    };
    deps.check_run = [&](const std::shared_ptr<db::Database>&,
                         std::int64_t id) {
        ++checks;
        EXPECT_EQ(id, 42);
        db::RunFillCheck check;
        check.run.run_id = id;
        check.run.strategy = "ma_crossover";
        check.run.venue = "binanceus";
        check.run.mode = "live";
        check.run.started_at = At(0);
        check.run.ended_at = At(100);
        check.symbols = {"ZEC/USDT"};
        check.synced_through["ZEC/USDT"] = At(100);
        return types::Result<db::RunFillCheck>(std::move(check));
    };

    app::AccountOptions opts;
    opts.backfill_orders = true;
    opts.check_run = 42;
    std::ostringstream out;
    EXPECT_EQ(app::RunAccountCommand(*cfg, opts, deps, out), app::kCheckClean);
    EXPECT_EQ(backfills, 1);
    EXPECT_EQ(checks, 1);
    EXPECT_EQ(balances_seen, 0);
    EXPECT_EQ(fills_seen, 0);
    EXPECT_NE(out.str().find("backfilled orders: checked 3"),
              std::string::npos);
    EXPECT_NE(out.str().find("the run's fills agree with the venue's"),
              std::string::npos);

    // When backfill fails, return 1 without running CheckRun.
    deps.backfill_orders = [&](trading::TradingVenue&,
                               const std::shared_ptr<db::Database>&) {
        ++backfills;
        db::OrderBackfill summary;
        summary.checked = 1;
        summary.failed = 1;
        return types::Result<db::OrderBackfill>(summary);
    };
    std::ostringstream fail_out;
    EXPECT_EQ(app::RunAccountCommand(*cfg, opts, deps, fail_out), 1);
    EXPECT_EQ(backfills, 2);
    EXPECT_EQ(checks, 1);
}

TEST(RunFillCheckTest, StoreFailureDoesNotWarnAsIfSynced) {
    auto cfg = ParseLiveBinanceConfig();
    ASSERT_OK(cfg);

    std::ostringstream log_stream;
    auto sink =
        std::make_shared<spdlog::sinks::ostream_sink_mt>(log_stream);
    auto logger = spdlog::default_logger();
    logger->sinks().push_back(sink);
    const struct RemoveSink {
        std::shared_ptr<spdlog::logger> log;
        std::shared_ptr<spdlog::sinks::sink> target;
        ~RemoveSink() {
            auto& sinks = log->sinks();
            std::erase(sinks, target);
        }
    } guard{logger, sink};

    bool fail_save = true;
    app::AccountDeps deps;
    deps.open_database = [](const config::Configuration&) {
        return types::Result<std::shared_ptr<db::Database>>(nullptr);
    };
    deps.create_components = [](const config::Configuration&) {
        auto venue = std::make_unique<RecordingVenue>("binanceus");
        return types::Result<Components>(Components{nullptr, std::move(venue)});
    };
    deps.sync_start = [](const std::shared_ptr<db::Database>&,
                         const std::string&,
                         const std::vector<types::Symbol>&,
                         types::Timestamp since) {
        return types::Result<types::Timestamp>(since);
    };
    deps.save_and_mark = [&](const std::shared_ptr<db::Database>&,
                             const std::string&,
                             const std::vector<types::Symbol>&,
                             std::span<const types::Fill>, types::Timestamp)
        -> types::Result<std::size_t> {
        if (fail_save) {
            return types::MakeError(types::ErrorCategory::kNetwork, "db down");
        }
        return std::size_t{0};
    };
    deps.check_run = [](const std::shared_ptr<db::Database>&,
                        std::int64_t id) {
        db::RunFillCheck check;
        check.run.run_id = id;
        check.run.strategy = "ma_crossover";
        check.run.venue = "kraken";  // differs from configured binanceus
        check.run.mode = "live";
        check.run.started_at = At(0);
        check.run.ended_at = At(100);
        check.symbols = {"BTC/USD"};
        check.synced_through["BTC/USD"] = At(100);
        return types::Result<db::RunFillCheck>(std::move(check));
    };

    app::AccountOptions opts;
    opts.store = true;
    opts.check_run = 7;
    std::ostringstream out;
    EXPECT_EQ(app::RunAccountCommand(*cfg, opts, deps, out), 1);
    EXPECT_EQ(log_stream.str().find("not synced here"), std::string::npos);

    fail_save = false;
    log_stream.str("");
    log_stream.clear();
    EXPECT_EQ(app::RunAccountCommand(*cfg, opts, deps, out), app::kCheckClean);
    EXPECT_NE(log_stream.str().find("not synced here"), std::string::npos);
}

TEST(RunFillCheckTest, PrintRunCheckDistinguishesEmptyAndUnsyncedSymbols) {
    db::RunFillCheck running_empty;
    running_empty.run.run_id = 1;
    running_empty.run.strategy = "ma_crossover";
    running_empty.run.venue = "kraken";
    running_empty.run.started_at = At(0);
    std::ostringstream out1;
    app::PrintRunCheck(out1, running_empty);
    EXPECT_NE(out1.str().find("the run has no end, and recorded no symbols"),
              std::string::npos);
    EXPECT_EQ(out1.str().find("a symbol was never synced"), std::string::npos);

    db::RunFillCheck ended_empty = running_empty;
    ended_empty.run.ended_at = At(100);
    std::ostringstream out2;
    app::PrintRunCheck(out2, ended_empty);
    EXPECT_NE(out2.str().find("the run recorded no symbols to check"),
              std::string::npos);

    db::RunFillCheck unsynced_sym = ended_empty;
    unsynced_sym.symbols = {"BTC/USD"};
    std::ostringstream out3;
    app::PrintRunCheck(out3, unsynced_sym);
    EXPECT_NE(out3.str().find("a symbol was never synced"), std::string::npos);
}

TEST(RunFillCheckTest, OnlyFillsAfterTheEndLeaveARunClean) {
    const auto c = db::CompareRunFills(
        {}, std::vector<types::Fill>{FillOf("stop", 200)}, At(100), {});
    EXPECT_EQ(Ids(c.after_end), std::vector<std::string>{"stop"});
    EXPECT_TRUE(c.Clean());
    EXPECT_TRUE(db::CompareRunFills({}, {}, std::nullopt, {}).Clean());
}

types::RecordedOrder OrderOf(const std::string& venue, const char* order_id,
                             std::optional<std::int64_t> run_id,
                             const std::string& client_order_id,
                             const char* symbol = "ZEC/USDT") {
    types::RecordedOrder order;
    order.venue = venue;
    order.order_id = order_id;
    order.run_id = run_id;
    order.client_order_id = client_order_id;
    order.symbol = symbol;
    order.side = types::Side::kBuy;
    order.type = types::OrderType::kLimit;
    order.placed_at = At(5);
    return order;
}

types::Fill OfOrder(types::Fill fill, const char* order_id,
                    std::string client_order_id = "") {
    fill.order_id = order_id;
    fill.client_order_id = std::move(client_order_id);
    return fill;
}

TEST_F(AccountFillStoreTest, CheckRunFindsTheRunsOrdersAndTheirDifferences) {
    auto run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "live", At(0)});
    ASSERT_OK(run);
    const std::int64_t run_id = *(*run)->RunId();
    const std::string kst = "kst-" + std::to_string(run_id) + "-ab12-";
    ASSERT_OK((*run)->Finish(At(1000)));
    auto other_run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "live", At(0)});
    ASSERT_OK(other_run);

    const std::vector<types::RecordedOrder> orders = {
        OrderOf(kVenue, "o-1", run_id, kst + "1"),
        OrderOf(kVenue, "o-2", run_id, kst + "2"),
        OrderOf(kVenue, "o-btc", run_id, kst + "3", "BTC/USDT"),
        // Another run's order, though its client ID names this run.
        OrderOf(kVenue, "o-y", (*other_run)->RunId(), kst + "4")};
    ASSERT_OK(db::SaveRunOrders(*mDatabase, orders));

    // What the run recorded. o-3 is in its fills but not in run_orders.
    types::Fill two = OfOrder(FillOf("2", 20), "o-2");
    const std::vector<types::Fill> recorded = {
        OfOrder(FillOf("1", 10), "o-1"), two, OfOrder(FillOf("3", 30), "o-3"),
        OfOrder(FillOf("4", 500), "o-1"),  // not on the venue
        OfOrder(FillOf("u", 40, "BTC/USDT"), "o-btc")};  // BTC never synced
    ASSERT_OK((*run)->WriteFills(recorded));

    // What the venue has.
    types::Fill two_venue = two;
    two_venue.quantity = D("0.03");
    const std::vector<types::Fill> account = {
        OfOrder(FillOf("1", 10), "o-1"),
        two_venue,
        OfOrder(FillOf("3", 30), "o-3"),
        OfOrder(FillOf("3b", 400), "o-3"),           // missed, via its fills
        OfOrder(FillOf("5", 1500), "o-1"),           // after the end
        OfOrder(FillOf("6", 600), "o-k", kst + "9"),  // missed, via its ID
        // Its client ID names the run, but it filled days after the run.
        OfOrder(FillOf("7", 1000 + 5 * 86'400), "o-late", kst + "10"),
        OfOrder(FillOf("8", 700), "o-ext", "web_1"),  // not Kestrel's
        OfOrder(FillOf("9", 800), "o-y", kst + "4"),  // another run's
    };
    ASSERT_OK(mStore->Save(kVenue, account));
    // The same fills on another venue are not this run's.
    ASSERT_OK(mStore->Save(kOtherVenue,
                           std::vector<types::Fill>{
                               OfOrder(FillOf("3c", 450), "o-3"),
                               OfOrder(FillOf("4", 500), "o-1")}));

    const std::vector<types::Symbol> zec = {"ZEC/USDT"};
    ASSERT_OK(mStore->MarkSynced(kVenue, zec, At(2000)));

    auto check = mStore->CheckRun(run_id);
    ASSERT_OK(check);
    EXPECT_EQ(check->run.venue, kVenue);
    EXPECT_EQ(check->run.strategy, "account-fill-store-test");
    EXPECT_EQ(check->run.started_at, At(0));
    EXPECT_EQ(check->run.ended_at, At(1000));
    EXPECT_EQ(check->run_fills, 5u);
    EXPECT_EQ(check->venue_fills, 6u);  // 1, 2, 3, 3b, 5, 6
    EXPECT_EQ(check->symbols,
              (std::set<types::Symbol>{"BTC/USDT", "ZEC/USDT"}));
    EXPECT_EQ(check->synced_through.at("ZEC/USDT"), At(2000 - 300));
    EXPECT_FALSE(check->synced_through.contains("BTC/USDT"));
    EXPECT_FALSE(check->Verifiable());  // BTC/USDT never synced

    const auto& c = check->comparison;
    EXPECT_EQ(c.matched, 2u);  // 1 and 3
    ASSERT_EQ(c.mismatched.size(), 1u);
    EXPECT_EQ(c.mismatched[0].run.fill_id, "2");
    EXPECT_EQ(c.mismatched[0].fields,
              std::vector<db::FillField>{db::FillField::kQuantity});
    EXPECT_EQ(Ids(c.missed), (std::vector<std::string>{"3b", "6"}));
    EXPECT_EQ(Ids(c.after_end), std::vector<std::string>{"5"});
    EXPECT_EQ(Ids(c.not_on_venue), std::vector<std::string>{"4"});
    EXPECT_EQ(Ids(c.unsynced), std::vector<std::string>{"u"});
    EXPECT_FALSE(c.Clean());
}

TEST_F(AccountFillStoreTest, CheckRunLooksUpTheRunsFillsByIdWhateverTheOrder) {
    auto run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "live", At(0)});
    ASSERT_OK(run);
    ASSERT_OK((*run)->WriteFills(
        std::vector<types::Fill>{OfOrder(FillOf("f", 10), "o-run")}));
    // The venue has the fill under another order: a mismatch, not a fill
    // missing from the venue.
    ASSERT_OK(mStore->Save(
        kVenue, std::vector<types::Fill>{OfOrder(FillOf("f", 10), "o-venue")}));
    auto check = mStore->CheckRun(*(*run)->RunId());
    ASSERT_OK(check);
    EXPECT_FALSE(check->run.ended_at.has_value());
    ASSERT_EQ(check->comparison.mismatched.size(), 1u);
    EXPECT_EQ(check->comparison.mismatched[0].fields,
              std::vector<db::FillField>{db::FillField::kOrderId});
    EXPECT_TRUE(check->comparison.not_on_venue.empty());
}

// A client order ID naming the run counts by when the order was placed
// (run_orders.placed_at) where a row says so, not by when it filled.
TEST_F(AccountFillStoreTest, CheckRunTimesAClientIdOrderByItsPlacement) {
    auto run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "live", At(0)});
    ASSERT_OK(run);
    const std::int64_t run_id = *(*run)->RunId();
    const std::string kst = "kst-" + std::to_string(run_id) + "-ab12-";
    ASSERT_OK((*run)->Finish(At(1000)));

    // Backfilled rows with no run_id: one placed during the run that filled
    // days later, one placed days before the run that filled during it.
    types::RecordedOrder in_run = OrderOf(kVenue, "o-in", std::nullopt,
                                          kst + "1");
    in_run.placed_at = At(500);
    types::RecordedOrder before = OrderOf(kVenue, "o-before", std::nullopt,
                                          kst + "2");
    before.placed_at = At(-3 * 86'400);
    ASSERT_OK(db::SaveRunOrders(
        *mDatabase, std::vector<types::RecordedOrder>{in_run, before}));
    ASSERT_OK(mStore->Save(
        kVenue, std::vector<types::Fill>{
                    OfOrder(FillOf("late-stop", 1000 + 3 * 86'400), "o-in"),
                    OfOrder(FillOf("old-order", 600), "o-before")}));

    auto check = mStore->CheckRun(run_id);
    ASSERT_OK(check);
    EXPECT_EQ(Ids(check->comparison.after_end),
              std::vector<std::string>{"late-stop"});
    EXPECT_TRUE(check->comparison.missed.empty());
}

TEST_F(AccountFillStoreTest, CheckRunIsVerifiableOnceSyncedThroughTheEnd) {
    auto run = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "live", At(0)});
    ASSERT_OK(run);
    const std::int64_t run_id = *(*run)->RunId();
    ASSERT_OK(db::SaveRunOrders(
        *mDatabase,
        std::vector<types::RecordedOrder>{OrderOf(kVenue, "o-1", run_id, "")}));
    const std::vector<types::Fill> fills = {OfOrder(FillOf("1", 10), "o-1")};
    ASSERT_OK((*run)->WriteFills(fills));
    ASSERT_OK(mStore->Save(kVenue, fills));
    ASSERT_OK((*run)->Finish(At(1000)));

    const std::vector<types::Symbol> zec = {"ZEC/USDT"};
    // A sync started just after the run ended marks 5 minutes before it.
    ASSERT_OK(mStore->MarkSynced(kVenue, zec, At(1001)));
    auto early = mStore->CheckRun(run_id);
    ASSERT_OK(early);
    EXPECT_TRUE(early->comparison.Clean());
    EXPECT_FALSE(early->Verifiable());  // 701..1000 not checked
    EXPECT_EQ(early->CheckedThrough(), At(701));

    ASSERT_OK(mStore->MarkSynced(kVenue, zec, At(1300)));
    auto done = mStore->CheckRun(run_id);
    ASSERT_OK(done);
    EXPECT_EQ(done->comparison.matched, 1u);
    EXPECT_TRUE(done->comparison.Clean());
    EXPECT_TRUE(done->Verifiable());
}

TEST_F(AccountFillStoreTest, CheckRunRefusesAPaperRunAndAMissingOne) {
    auto paper = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test", kVenue, "paper", At(0)});
    ASSERT_OK(paper);
    auto refused = mStore->CheckRun(*(*paper)->RunId());
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().category, types::ErrorCategory::kInvalidArgument);

    auto missing = mStore->CheckRun(*(*paper)->RunId() + 1'000'000);
    ASSERT_FALSE(missing.has_value());
    EXPECT_EQ(missing.error().category, types::ErrorCategory::kNotFound);
}

TEST_F(AccountFillStoreTest,
       CheckRunCountsAnAdoptedOrdersFillsFromTheStart) {
    auto first_run = db::TradeStore::StartRun(
        mDatabase,
        {"account-fill-store-test", kVenue, "live", At(0), {"ZEC/USDT"}});
    ASSERT_OK(first_run);
    const std::int64_t first_id = *(*first_run)->RunId();
    ASSERT_OK((*first_run)->Finish(At(480)));

    auto second_run = db::TradeStore::StartRun(
        mDatabase,
        {"account-fill-store-test", kVenue, "live", At(500), {"ZEC/USDT"}});
    ASSERT_OK(second_run);
    const std::int64_t second_id = *(*second_run)->RunId();
    ASSERT_OK((*second_run)->Finish(At(1000)));

    // o-adopted was placed by first_run, partially filled at At(460) (inside
    // second_run's 5-minute pre-start window!), left open at shutdown, and
    // adopted by second_run which recorded f2 at At(600) but missed f5 at
    // At(500), its start, and f4 at At(800); f6 at At(499), just before the
    // start, is first_run's though first_run did not record it. o-unrecorded had no run_orders row, partially filled at
    // At(100) (< 500 - 300), and filled again at At(700) during second_run.
    ASSERT_OK(db::SaveRunOrders(
        *mDatabase,
        std::vector<types::RecordedOrder>{
            OrderOf(kVenue, "o-adopted", first_id, "")}));
    const types::Fill f1 = OfOrder(FillOf("f1", 460), "o-adopted");
    const types::Fill f2 = OfOrder(FillOf("f2", 600), "o-adopted");
    const types::Fill f0 = OfOrder(FillOf("f0", 100), "o-unrecorded");
    const types::Fill f3 = OfOrder(FillOf("f3", 700), "o-unrecorded");
    const types::Fill f4 = OfOrder(FillOf("f4", 800), "o-adopted");
    const types::Fill f5 = OfOrder(FillOf("f5", 500), "o-adopted");
    const types::Fill f6 = OfOrder(FillOf("f6", 499), "o-adopted");
    ASSERT_OK((*first_run)->WriteFills(std::vector<types::Fill>{f1}));
    ASSERT_OK((*second_run)->WriteFills(std::vector<types::Fill>{f2, f3}));
    ASSERT_OK(mStore->Save(
        kVenue, std::vector<types::Fill>{f0, f1, f2, f3, f4, f5, f6}));
    ASSERT_OK(mStore->MarkSynced(kVenue, std::vector<types::Symbol>{"ZEC/USDT"},
                                 At(1500)));

    // f1 and f6 are first_run's, f0 before second_run could have placed
    // anything; f5 and f4, of the adopted order from the start on, are
    // second_run's to have seen.
    auto check = mStore->CheckRun(second_id);
    ASSERT_OK(check);
    EXPECT_EQ(check->comparison.matched, 2u);
    ASSERT_EQ(check->comparison.missed.size(), 2u);
    EXPECT_EQ(check->comparison.missed[0].fill_id, "f5");
    EXPECT_EQ(check->comparison.missed[1].fill_id, "f4");
    EXPECT_FALSE(check->comparison.Clean());
    EXPECT_TRUE(check->Verifiable());
}

TEST_F(AccountFillStoreTest,
       CheckRunRequiresConfiguredSymbolsToBeSyncedWhenRunTradedNothing) {
    auto quiet = db::TradeStore::StartRun(
        mDatabase, {"account-fill-store-test",
                    kVenue,
                    "live",
                    At(0),
                    {"zec/usdt", "BTC/USDT"}});
    ASSERT_OK(quiet);
    const std::int64_t run_id = *(*quiet)->RunId();
    ASSERT_OK((*quiet)->Finish(At(1000)));

    auto unsynced = mStore->CheckRun(run_id);
    ASSERT_OK(unsynced);
    EXPECT_EQ(unsynced->symbols,
              (std::set<types::Symbol>{"BTC/USDT", "ZEC/USDT"}));
    EXPECT_TRUE(unsynced->comparison.Clean());
    EXPECT_FALSE(unsynced->Verifiable());

    ASSERT_OK(mStore->MarkSynced(
        kVenue, std::vector<types::Symbol>{"ZEC/USDT"}, At(1300)));
    EXPECT_FALSE(mStore->CheckRun(run_id)->Verifiable());

    ASSERT_OK(mStore->MarkSynced(
        kVenue, std::vector<types::Symbol>{"BTC/USDT"}, At(1300)));
    auto synced = mStore->CheckRun(run_id);
    ASSERT_OK(synced);
    EXPECT_TRUE(synced->comparison.Clean());
    EXPECT_TRUE(synced->Verifiable());
}

TEST_F(AccountFillStoreTest, SyncAccountFillsLeavesMarkUnwrittenWhenCancelled) {
    RecordingVenue venue = MakeVenue();
    venue.fills = {FillOf("a", 10)};
    std::stop_source stop_source;
    venue.before_get_fills = [&] { stop_source.request_stop(); };

    auto cancelled =
        db::SyncAccountFills(venue, *mStore, {"ZEC/USDT"}, At(0),
                             [] { return At(100); }, stop_source.get_token());
    ASSERT_FALSE(cancelled.has_value());
    const auto marks =
        mStore->SyncedThrough(kVenue, std::vector<types::Symbol>{"ZEC/USDT"});
    ASSERT_OK(marks);
    EXPECT_TRUE(marks->empty());
}

}  // namespace
