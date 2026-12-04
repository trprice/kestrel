// Integration tests; run only when KESTREL_TEST_DBNAME is set (see
// bar_store_test.cpp).

#include "kestrel/db/trade_store.hpp"

#include "db_fixture.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/factory.hpp"

namespace {

using namespace kestrel;
using kestrel::OpenTradeLog;
using kestrel::testing::D;

class TradeStoreTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        kStrategy = kestrel::testing::CurrentTestPrefix("trade-store");
        auto database = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(database);
        mDatabase = *database;
        Clean();
        auto store = db::TradeStore::StartRun(
            mDatabase, {kStrategy, "paper-venue", "paper",
                        types::FromEpochSeconds(1'700'000'000)});
        ASSERT_OK(store);
        mStore = std::move(*store);
    }
    void TearDown() override {
        mStore.reset();
        if (mDatabase) {
            Clean();
        }
    }

    // Everything these tests wrote, children first.
    void Clean() {
        for (const char* table :
             {"run_orders", "fills", "pnl_snapshots", "venue_latency",
              "order_latency"}) {
            (void)mDatabase->Query(
                std::string("DELETE FROM ") + table +
                    " WHERE run_id IN (SELECT run_id FROM runs WHERE "
                    "strategy = $1)",
                {kStrategy});
        }
        (void)mDatabase->Query("DELETE FROM run_orders WHERE venue = $1",
                               {"trade-store-manual"});
        (void)mDatabase->Query("DELETE FROM runs WHERE strategy = $1",
                               {kStrategy});
    }

    static types::Fill FillOf(const char* id, int seconds) {
        types::Fill f;
        f.fill_id = id;
        f.order_id = "o-" + std::string(id);
        f.symbol = "ZEC/USDT";
        f.side = types::Side::kSell;
        f.quantity = D("0.043");
        f.price = D("1144.16");
        f.fee = D("0.0098");
        f.fee_asset = "USDT";
        f.liquidity = types::Liquidity::kMaker;
        f.time = types::FromEpochSeconds(1'700'000'000 + seconds);
        return f;
    }

    std::string kStrategy;
    std::shared_ptr<db::Database> mDatabase;
    std::unique_ptr<db::TradeStore> mStore;
};

TEST_F(TradeStoreTest, FillsRoundTrip) {
    const std::vector<types::Fill> fills = {FillOf("b", 20), FillOf("a", 10)};
    ASSERT_OK(mStore->WriteFills(fills));
    auto loaded = mStore->LoadFills();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2u);
    EXPECT_EQ((*loaded)[0].fill_id, "a");  // oldest first
    EXPECT_EQ((*loaded)[1].fill_id, "b");
    const auto& f = (*loaded)[0];
    EXPECT_EQ(f.order_id, "o-a");
    EXPECT_EQ(f.symbol, "ZEC/USDT");
    EXPECT_EQ(f.side, types::Side::kSell);
    EXPECT_EQ(f.quantity, D("0.043"));
    EXPECT_EQ(f.price, D("1144.16"));
    EXPECT_EQ(f.fee, D("0.0098"));
    EXPECT_EQ(f.fee_asset, "USDT");
    EXPECT_EQ(f.liquidity, types::Liquidity::kMaker);
    EXPECT_EQ(f.time, types::FromEpochSeconds(1'700'000'010));
}

TEST_F(TradeStoreTest, WritingAFillTwiceStoresItOnce) {
    const std::vector<types::Fill> fills = {FillOf("a", 10)};
    ASSERT_OK(mStore->WriteFills(fills));
    ASSERT_OK(mStore->WriteFills(fills));
    auto loaded = mStore->LoadFills();
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->size(), 1u);
}

TEST_F(TradeStoreTest, RunsKeepTheirOwnFills) {
    auto other = db::TradeStore::StartRun(
        mDatabase, {kStrategy, "paper-venue", "paper",
                    types::FromEpochSeconds(1'700'000'100)});
    ASSERT_OK(other);
    EXPECT_NE((*other)->RunId(), mStore->RunId());
    const std::vector<types::Fill> fills = {FillOf("a", 10)};
    ASSERT_OK(mStore->WriteFills(fills));
    ASSERT_OK((*other)->WriteFills(fills));  // same fill id, other run
    EXPECT_EQ(mStore->LoadFills()->size(), 1u);
    EXPECT_EQ((*other)->LoadFills()->size(), 1u);
}

TEST_F(TradeStoreTest, PnlSnapshotsRoundTripWithNulls) {
    trading::PnlRow priced;
    priced.symbol = "ZEC/USDT";
    priced.quantity = D("0.5");
    priced.average_price = D("100");
    priced.mark_price = D("101");
    priced.realized = D("-0.25");
    priced.unrealized = D("0.5");
    trading::PnlRow unpriced;
    unpriced.symbol = "ETH/USDT";
    const std::vector<trading::PnlRow> rows = {priced, unpriced};
    ASSERT_OK(mStore->WritePnl(types::FromEpochSeconds(1'700'000'060), rows));

    auto loaded = mStore->LoadPnl();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2u);
    EXPECT_EQ((*loaded)[0].row.symbol, "ETH/USDT");  // ordered by symbol
    EXPECT_FALSE((*loaded)[0].row.mark_price.has_value());
    EXPECT_FALSE((*loaded)[0].row.unrealized.has_value());
    const auto& p = (*loaded)[1];
    EXPECT_EQ(p.time, types::FromEpochSeconds(1'700'000'060));
    EXPECT_EQ(p.row.quantity, D("0.5"));
    EXPECT_EQ(p.row.average_price, D("100"));
    EXPECT_EQ(p.row.mark_price, D("101"));
    EXPECT_EQ(p.row.realized, D("-0.25"));
    EXPECT_EQ(p.row.unrealized, D("0.5"));
}

TEST_F(TradeStoreTest, TheTotalsViewSumsTheSymbols) {
    trading::PnlRow a;
    a.symbol = "A/USDT";
    a.realized = D("1.5");
    a.unrealized = D("0.5");
    trading::PnlRow b;
    b.symbol = "B/USDT";
    b.realized = D("-1");  // no mark: counts as zero unrealized
    ASSERT_OK(mStore->WritePnl(types::FromEpochSeconds(1'700'000'060),
                               std::vector<trading::PnlRow>{a, b}));
    auto rows = mDatabase->Query(
        "SELECT realized, unrealized, total FROM pnl_totals WHERE run_id = $1",
        {std::to_string(*mStore->RunId())});
    ASSERT_OK(rows);
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ(D((*rows)[0][0]->c_str()), D("0.5"));
    EXPECT_EQ(D((*rows)[0][1]->c_str()), D("0.5"));
    EXPECT_EQ(D((*rows)[0][2]->c_str()), D("1"));
}

TEST_F(TradeStoreTest, LatencyWindowsRoundTrip) {
    types::EndpointLatency a;
    a.endpoint = "GET https://api.binance.us/api/v3/account";
    a.count = 60;
    a.errors = 3;
    a.rate_limited = 1;
    a.min_ms = 80.5;
    a.p50_ms = 120.25;
    a.p95_ms = 300;
    a.p99_ms = 450.75;
    a.max_ms = 900;
    types::EndpointLatency b = a;
    b.endpoint = "GET https://api.binance.us/api/v3/openOrders";
    b.count = 120;
    const std::vector<types::EndpointLatency> rows = {b, a};
    const auto start = types::FromEpochSeconds(1'700'000'000);
    const auto end = types::FromEpochSeconds(1'700'000'060);
    ASSERT_OK(mStore->WriteLatency(start, end, rows));
    ASSERT_OK(mStore->WriteLatency(end, end + std::chrono::seconds(60),
                                   std::span(rows).first(1)));
    // The same window twice stores it once.
    ASSERT_OK(mStore->WriteLatency(start, end, rows));

    auto loaded = mStore->LoadLatency();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 3u);
    EXPECT_EQ((*loaded)[0].row.endpoint, a.endpoint);  // by window, endpoint
    EXPECT_EQ((*loaded)[0].start, start);
    EXPECT_EQ((*loaded)[0].end, end);
    EXPECT_EQ((*loaded)[0].row.count, 60u);
    EXPECT_EQ((*loaded)[0].row.errors, 3u);
    EXPECT_EQ((*loaded)[0].row.rate_limited, 1u);
    EXPECT_DOUBLE_EQ((*loaded)[0].row.min_ms, 80.5);
    EXPECT_DOUBLE_EQ((*loaded)[0].row.p50_ms, 120.25);
    EXPECT_DOUBLE_EQ((*loaded)[0].row.p99_ms, 450.75);
    EXPECT_DOUBLE_EQ((*loaded)[0].row.max_ms, 900);
    EXPECT_EQ((*loaded)[1].row.endpoint, b.endpoint);
    EXPECT_EQ((*loaded)[1].row.count, 120u);
    EXPECT_EQ((*loaded)[2].start, end);
}

TEST_F(TradeStoreTest, OrderLatencyWindowsRoundTripWithSignedValues) {
    types::OrderLatency skew;
    skew.metric = "clock_skew";
    skew.count = 45;
    skew.errors = 0;
    skew.min_ms = -125.5;
    skew.p50_ms = -18.25;
    skew.p95_ms = 4.0;
    skew.p99_ms = 12.75;
    skew.max_ms = 30.0;

    types::OrderLatency ack;
    ack.metric = "order_ack";
    ack.count = 8;
    ack.errors = 1;
    ack.min_ms = 90.0;
    ack.p50_ms = 132.5;
    ack.p95_ms = 280.0;
    ack.p99_ms = 410.0;
    ack.max_ms = 410.0;

    const std::vector<types::OrderLatency> rows = {ack, skew};
    const auto start = types::FromEpochSeconds(1'700'000'000);
    const auto end = types::FromEpochSeconds(1'700'000'060);
    ASSERT_OK(mStore->WriteOrderLatency(start, end, rows));
    ASSERT_OK(mStore->WriteOrderLatency(end, end + std::chrono::seconds(60),
                                        std::span(rows).first(1)));
    // Idempotent ON CONFLICT DO NOTHING.
    ASSERT_OK(mStore->WriteOrderLatency(start, end, rows));

    auto loaded = mStore->LoadOrderLatency();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 3u);
    EXPECT_EQ((*loaded)[0].row.metric, "clock_skew");  // ordered by metric
    EXPECT_EQ((*loaded)[0].start, start);
    EXPECT_EQ((*loaded)[0].end, end);
    EXPECT_EQ((*loaded)[0].row.count, 45u);
    EXPECT_EQ((*loaded)[0].row.errors, 0u);
    EXPECT_DOUBLE_EQ((*loaded)[0].row.min_ms, -125.5);
    EXPECT_DOUBLE_EQ((*loaded)[0].row.p50_ms, -18.25);
    EXPECT_DOUBLE_EQ((*loaded)[0].row.max_ms, 30.0);
    EXPECT_EQ((*loaded)[1].row.metric, "order_ack");
    EXPECT_EQ((*loaded)[1].row.count, 8u);
    EXPECT_EQ((*loaded)[1].row.errors, 1u);
    EXPECT_EQ((*loaded)[2].start, end);
}

TEST_F(TradeStoreTest, FinishSetsTheEndTime) {
    auto before =
        mDatabase->Query("SELECT ended_at IS NULL FROM runs WHERE run_id = $1",
                         {std::to_string(*mStore->RunId())});
    ASSERT_OK(before);
    EXPECT_EQ(*(*before)[0][0], "t");
    ASSERT_OK(mStore->Finish(types::FromEpochSeconds(1'700'000'500)));
    auto after = mDatabase->Query(
        "SELECT (extract(epoch FROM ended_at))::bigint FROM runs "
        "WHERE run_id = $1",
        {std::to_string(*mStore->RunId())});
    ASSERT_OK(after);
    EXPECT_EQ(*(*after)[0][0], "1700000500");
}

TEST_F(TradeStoreTest, RunOrdersRoundTripUpsertAndKeepManualNullRunIds) {
    types::RecordedOrder first;
    first.venue = "trade-store-manual";
    first.order_id = "ord-2";
    first.client_order_id = "kst-2";
    first.symbol = "ZEC/USDT";
    first.side = types::Side::kSell;
    first.type = types::OrderType::kStop;
    first.placed_at = types::FromEpochSeconds(1'700'000'020);

    types::RecordedOrder second = first;
    second.order_id = "ord-1";
    second.client_order_id = "kst-1";
    second.side = types::Side::kBuy;
    second.type = types::OrderType::kLimit;
    second.placed_at = types::FromEpochSeconds(1'700'000'010);

    // Duplicate key in one batch merges using COALESCE / non-empty rules; a
    // different symbol sharing the same numeric order_id stays distinct.
    types::RecordedOrder updated_second = second;
    updated_second.client_order_id = "kst-1-updated";
    types::RecordedOrder blank_second = second;
    blank_second.run_id.reset();
    blank_second.client_order_id.clear();
    types::RecordedOrder same_id_other_symbol = second;
    same_id_other_symbol.symbol = "BTC/USDT";
    same_id_other_symbol.client_order_id = "kst-btc-1";
    ASSERT_OK(db::SaveRunOrders(
        *mDatabase,
        std::vector<types::RecordedOrder>{
            first, second, updated_second, blank_second,
            same_id_other_symbol}));
    ASSERT_OK(mStore->WriteOrders(
        std::vector<types::RecordedOrder>{first, blank_second}));
    // Idempotent repeat.
    ASSERT_OK(mStore->WriteOrders(std::vector<types::RecordedOrder>{first}));

    types::RecordedOrder missing_symbol = first;
    missing_symbol.symbol.clear();
    auto bad = db::SaveRunOrders(
        *mDatabase, std::span<const types::RecordedOrder>(&missing_symbol, 1));
    ASSERT_FALSE(bad.has_value());
    EXPECT_EQ(bad.error().category, types::ErrorCategory::kInvalidArgument);

    auto loaded = mStore->LoadOrders();
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2u);
    EXPECT_EQ((*loaded)[0].order_id, "ord-1");
    EXPECT_EQ((*loaded)[0].symbol, "ZEC/USDT");
    EXPECT_EQ((*loaded)[0].run_id, mStore->RunId());
    EXPECT_EQ((*loaded)[0].client_order_id, "kst-1-updated");
    EXPECT_EQ((*loaded)[0].side, types::Side::kBuy);
    EXPECT_EQ((*loaded)[0].type, types::OrderType::kLimit);
    EXPECT_EQ((*loaded)[1].order_id, "ord-2");
    EXPECT_EQ((*loaded)[1].type, types::OrderType::kStop);

    // One-shot `order --confirm` records with run_id = NULL.
    types::OrderRequest manual_req;
    manual_req.symbol = "zec/usdt";
    manual_req.side = types::Side::kBuy;
    manual_req.type = types::OrderType::kMarket;
    manual_req.quantity = D("0.01");
    types::OrderAcknowledgement manual_ack{
        "ord-manual", "kst-manual-1", types::OrderState::kFilled,
        types::FromEpochSeconds(1'700'000'030)};
    ASSERT_OK(db::RecordPlacedOrder(*mDatabase, "trade-store-manual",
                                    manual_req, manual_ack));

    auto venue_orders = db::LoadRunOrders(*mDatabase, "trade-store-manual");
    ASSERT_OK(venue_orders);
    ASSERT_EQ(venue_orders->size(), 4u);
    EXPECT_EQ((*venue_orders)[0].symbol, "BTC/USDT");
    EXPECT_EQ((*venue_orders)[0].order_id, "ord-1");
    EXPECT_FALSE((*venue_orders)[0].run_id.has_value());
    EXPECT_EQ((*venue_orders)[0].client_order_id, "kst-btc-1");
    EXPECT_EQ((*venue_orders)[1].symbol, "ZEC/USDT");
    EXPECT_EQ((*venue_orders)[1].order_id, "ord-1");
    EXPECT_EQ((*venue_orders)[1].run_id, mStore->RunId());
    EXPECT_EQ((*venue_orders)[3].order_id, "ord-manual");
    EXPECT_FALSE((*venue_orders)[3].run_id.has_value());
    EXPECT_EQ((*venue_orders)[3].symbol, "ZEC/USDT");
}

TEST_F(TradeStoreTest, OpenTradeLogStartsARunFromTheConfiguration) {
    const auto options = kestrel::testing::TestConnectionOptions();
    ASSERT_OK(options);
    config::LoadOptions load;
    load.getenv = [&](const std::string& name) -> std::optional<std::string> {
        if (name == "KESTREL_DATABASE_PASSWORD") return options->password;
        return std::nullopt;
    };
    auto cfg = config::BinanceUSConfiguration::Parse(
        "[general]\nmode='paper'\nsymbols=['BTC/USD']\n[database]\ndbname='" +
            options->dbname + "'\nhost='" + options->host + "'\nuser='" +
            options->user + "'\n",
        load);
    ASSERT_OK(cfg);
    auto log = OpenTradeLog(*cfg, kStrategy, "a-venue");
    ASSERT_OK(log);
    ASSERT_OK((*log)->Finish(types::FromEpochSeconds(1'700'000'900)));

    auto rows = mDatabase->Query(
        "SELECT venue, mode, ended_at IS NOT NULL FROM runs "
        "WHERE strategy = $1 AND venue = 'a-venue'",
        {kStrategy});
    ASSERT_OK(rows);
    ASSERT_EQ(rows->size(), 1u);
    EXPECT_EQ(*(*rows)[0][1], "paper");
    EXPECT_EQ(*(*rows)[0][2], "t");
}

}  // namespace
