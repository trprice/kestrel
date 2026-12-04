// Integration tests against a real PostgreSQL + TimescaleDB. They run only
// when KESTREL_TEST_DBNAME names a database (host/user/password come from the
// usual PG* variables or KESTREL_TEST_DB{HOST,PORT,USER,PASSWORD}); otherwise
// they skip.

#include "kestrel/db/bar_store.hpp"

#include <cstdlib>
#include <functional>

#include "db_fixture.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;

class BarStoreTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        kVenue = kestrel::testing::CurrentTestPrefix("bar-store");
        auto database = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(database);
        mDatabase = std::move(*database);
        ASSERT_OK(mDatabase->Migrate());  // idempotent
        mStore = std::make_unique<db::BarStore>(mDatabase);
        ASSERT_OK(
            mDatabase->Query("DELETE FROM bars WHERE venue = $1", {kVenue}));
        ASSERT_OK(mDatabase->Query("DELETE FROM bar_flags WHERE venue = $1",
                                   {kVenue}));
    }
    void TearDown() override {
        if (mDatabase) {
            (void)mDatabase->Query("DELETE FROM bars WHERE venue = $1",
                                   {kVenue});
            (void)mDatabase->Query("DELETE FROM bar_flags WHERE venue = $1",
                                   {kVenue});
        }
    }

    static types::Bar MakeBar(std::int64_t minute, const char* close) {
        types::Bar b;
        b.open_time =
            types::FromEpochMillis(1'700'000'000'000 + minute * 60'000);
        b.open = D("100.10");
        b.high = D("110");
        b.low = D("90.123456789");
        b.close = D(close);
        b.volume = D("12.5");
        return b;
    }

    std::string kVenue;
    std::shared_ptr<db::Database> mDatabase;
    std::unique_ptr<db::BarStore> mStore;
};

// Not about bars: the connection's statement timeout, on the same database.
TEST_F(BarStoreTest, TheStatementTimeoutCancelsALongStatement) {
    auto options = kestrel::testing::TestConnectionOptions();
    ASSERT_OK(options);
    options->statement_timeout = std::chrono::milliseconds(200);
    auto database = db::Database::Connect(*options);
    ASSERT_OK(database);
    auto shown = (*database)->Query("SHOW statement_timeout");
    ASSERT_OK(shown);
    EXPECT_EQ((*shown)[0][0], "200ms");
    const auto before = std::chrono::steady_clock::now();
    auto slept = (*database)->Query("SELECT pg_sleep(5)");
    EXPECT_FALSE(slept.has_value());
    EXPECT_LT(std::chrono::steady_clock::now() - before,
              std::chrono::seconds(3));
    ASSERT_OK((*database)->Query("SELECT 1"));  // still usable

    // The default is five minutes.
    auto shown_default = mDatabase->Query("SHOW statement_timeout");
    ASSERT_OK(shown_default);
    EXPECT_EQ((*shown_default)[0][0], "5min");
}

TEST_F(BarStoreTest, RoundTripsBarsExactly) {
    const std::vector<types::Bar> bars = {MakeBar(0, "105.5"),
                                          MakeBar(1, "106")};
    auto saved = mStore->Save(kVenue, "BTC/USD", types::Timeframe::kM1, bars);
    ASSERT_OK(saved);
    EXPECT_EQ(*saved, 2U);

    auto loaded = mStore->Load(
        kVenue, "BTC/USD", types::Timeframe::kM1, bars[0].open_time,
        bars[1].open_time + std::chrono::milliseconds(1));
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 2U);
    EXPECT_EQ((*loaded)[0].open_time, bars[0].open_time);
    EXPECT_EQ((*loaded)[0].low, D("90.123456789"));
    EXPECT_EQ((*loaded)[1].close, D("106"));
}

TEST_F(BarStoreTest, SavingAgainReplacesTheBar) {
    ASSERT_OK(mStore->Save(kVenue, "BTC/USD", types::Timeframe::kM1,
                           std::vector{MakeBar(0, "105")}));
    ASSERT_OK(mStore->Save(kVenue, "BTC/USD", types::Timeframe::kM1,
                           std::vector{MakeBar(0, "107")}));
    auto loaded =
        mStore->Load(kVenue, "BTC/USD", types::Timeframe::kM1,
                     MakeBar(0, "1").open_time, MakeBar(1, "1").open_time);
    ASSERT_OK(loaded);
    ASSERT_EQ(loaded->size(), 1U);
    EXPECT_EQ((*loaded)[0].close, D("107"));
}

TEST_F(BarStoreTest, TimeframesAndSymbolsAreSeparate) {
    ASSERT_OK(mStore->Save(kVenue, "BTC/USD", types::Timeframe::kM1,
                           std::vector{MakeBar(0, "105")}));
    auto other_tf =
        mStore->Load(kVenue, "BTC/USD", types::Timeframe::kM5,
                     MakeBar(0, "1").open_time, MakeBar(9, "1").open_time);
    ASSERT_OK(other_tf);
    EXPECT_TRUE(other_tf->empty());
    auto other_symbol =
        mStore->Load(kVenue, "ETH/USD", types::Timeframe::kM1,
                     MakeBar(0, "1").open_time, MakeBar(9, "1").open_time);
    ASSERT_OK(other_symbol);
    EXPECT_TRUE(other_symbol->empty());
}

TEST_F(BarStoreTest, AnyIsPerVenueSymbolAndTimeframe) {
    ASSERT_OK(mStore->Save(kVenue, "BTC/USD", types::Timeframe::kM1,
                           std::vector{MakeBar(0, "105")}));
    auto stored = mStore->Any(kVenue, "BTC/USD", types::Timeframe::kM1);
    ASSERT_OK(stored);
    EXPECT_TRUE(*stored);
    for (auto other :
         {mStore->Any(kVenue, "BTC/USD", types::Timeframe::kM5),
          mStore->Any(kVenue, "ETH/USD", types::Timeframe::kM1),
          mStore->Any(kVenue + "-elsewhere", "BTC/USD",
                      types::Timeframe::kM1)}) {
        ASSERT_OK(other);
        EXPECT_FALSE(*other);
    }
}

TEST_F(BarStoreTest, StreamSinkStoresBars) {
    auto sink = mStore->MakeStreamSink(kVenue);
    sink("ETH/USD", types::Timeframe::kM1, MakeBar(0, "105"));
    auto loaded =
        mStore->Load(kVenue, "ETH/USD", types::Timeframe::kM1,
                     MakeBar(0, "1").open_time, MakeBar(1, "1").open_time);
    ASSERT_OK(loaded);
    EXPECT_EQ(loaded->size(), 1U);
}

TEST_F(BarStoreTest, BarsTableIsAHypertable) {
    auto rows = mDatabase->Query(
        "SELECT hypertable_name FROM timescaledb_information.hypertables "
        "WHERE hypertable_name = 'bars'");
    ASSERT_OK(rows);
    EXPECT_EQ(rows->size(), 1U);
}

TEST_F(BarStoreTest, FlagsRoundTripAndLoadWhereTheyOverlap) {
    const auto t = [](std::int64_t minute) {
        return MakeBar(minute, "1").open_time;
    };
    ASSERT_OK(mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1,
                               {t(2), t(4), db::BarFlag::Kind::kBad,
                                "open 0.01, over 2x from the close"}));
    ASSERT_OK(mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1,
                               {t(5), t(6), db::BarFlag::Kind::kWick,
                                "high 138070, over twice the close"}));
    ASSERT_OK(mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1,
                               {t(10), t(20), db::BarFlag::Kind::kMissing,
                                "the venue was down"}));
    auto all = mStore->LoadFlags(kVenue, "BTC/USD", types::Timeframe::kM1,
                                 t(0), t(30));
    ASSERT_OK(all);
    ASSERT_EQ(all->size(), 3U);
    EXPECT_EQ((*all)[0].start, t(2));
    EXPECT_EQ((*all)[0].end, t(4));
    EXPECT_EQ((*all)[0].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ((*all)[0].reason, "open 0.01, over 2x from the close");
    EXPECT_EQ((*all)[1].kind, db::BarFlag::Kind::kWick);
    EXPECT_EQ((*all)[2].kind, db::BarFlag::Kind::kMissing);

    // A window that only overlaps the gap's middle still finds it; one that
    // ends where the bad flag starts does not.
    auto middle = mStore->LoadFlags(kVenue, "BTC/USD", types::Timeframe::kM1,
                                    t(12), t(13));
    ASSERT_OK(middle);
    ASSERT_EQ(middle->size(), 1U);
    EXPECT_EQ((*middle)[0].start, t(10));
    auto before = mStore->LoadFlags(kVenue, "BTC/USD", types::Timeframe::kM1,
                                    t(0), t(2));
    ASSERT_OK(before);
    EXPECT_TRUE(before->empty());

    // Other timeframes and symbols have their own flags.
    auto other = mStore->LoadFlags(kVenue, "BTC/USD", types::Timeframe::kH1,
                                   t(0), t(30));
    ASSERT_OK(other);
    EXPECT_TRUE(other->empty());
    other = mStore->LoadFlags(kVenue, "ETH/USD", types::Timeframe::kM1, t(0),
                              t(30));
    ASSERT_OK(other);
    EXPECT_TRUE(other->empty());
}

TEST_F(BarStoreTest, SavingAFlagAgainReplacesItOnlyWhenChanged) {
    const auto t0 = MakeBar(0, "1").open_time;
    const auto t1 = MakeBar(1, "1").open_time;
    const auto stamp = [&] {
        auto rows = mDatabase->Query(
            "SELECT flagged_at::text FROM bar_flags WHERE venue = $1",
            {kVenue});
        EXPECT_TRUE(rows.has_value());
        return *(*rows)[0][0];
    };
    ASSERT_OK(mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1,
                               {t0, t1, db::BarFlag::Kind::kBad, "first"}));
    const std::string t_first = stamp();
    // Saving the exact same flag again leaves flagged_at untouched.
    ASSERT_OK(mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1,
                               {t0, t1, db::BarFlag::Kind::kBad, "first"}));
    EXPECT_EQ(stamp(), t_first);

    ASSERT_OK(mStore->SaveFlag(
        kVenue, "BTC/USD", types::Timeframe::kM1,
        {t0, t1, db::BarFlag::Kind::kMissing, "second"}));
    auto flags = mStore->LoadFlags(kVenue, "BTC/USD", types::Timeframe::kM1,
                                   t0, t1);
    ASSERT_OK(flags);
    ASSERT_EQ(flags->size(), 1U);
    EXPECT_EQ((*flags)[0].kind, db::BarFlag::Kind::kMissing);
    EXPECT_EQ((*flags)[0].reason, "second");
}

TEST_F(BarStoreTest, AFlagMustEndAfterItStarts) {
    const auto t0 = MakeBar(0, "1").open_time;
    auto saved = mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1,
                                  {t0, t0, db::BarFlag::Kind::kBad, "empty"});
    ASSERT_FALSE(saved.has_value());
    EXPECT_EQ(saved.error().category, types::ErrorCategory::kInvalidArgument);
}

TEST_F(BarStoreTest,
       SaveChecksNeighborsStreamsRefetchesAndPreservesCuratedFlags) {
    const auto t = [](std::int64_t minute) {
        return types::FromEpochMillis(1'700'000'000'000 + minute * 60'000);
    };
    const auto bar = [&](std::int64_t m, const char* o, const char* h,
                         const char* l, const char* c) {
        return types::Bar{t(m), D(o), D(h), D(l), D(c), D("10")};
    };

    // Curated 2-bar bad range and kMissing gap saved beforehand stay intact.
    ASSERT_OK(mStore->SaveFlag(
        kVenue, "BTC/USD", types::Timeframe::kM1,
        {t(10), t(12), db::BarFlag::Kind::kBad,
         "high 2 and 13:00 close 1.35 on the series' first hour"}));
    ASSERT_OK(mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1,
                               {t(20), t(21), db::BarFlag::Kind::kMissing,
                                "1 minute gap"}));

    // Stream arrival 1 bar at a time: t(1)'s bogus close (250) is only unmasked
    // once t(2)'s clean open (101) arrives; raw stored bars stay unmodified.
    auto sink = mStore->MakeStreamSink(kVenue);
    sink("BTC/USD", types::Timeframe::kM1, bar(0, "100", "102", "99", "100"));
    sink("BTC/USD", types::Timeframe::kM1, bar(1, "100", "250", "100", "250"));
    auto before_next =
        mStore->LoadFlags(kVenue, "BTC/USD", types::Timeframe::kM1, t(0), t(5));
    ASSERT_OK(before_next);
    EXPECT_TRUE(before_next->empty());

    sink("BTC/USD", types::Timeframe::kM1, bar(2, "101", "103", "100", "102"));
    auto after_next =
        mStore->LoadFlags(kVenue, "BTC/USD", types::Timeframe::kM1, t(0), t(5));
    ASSERT_OK(after_next);
    ASSERT_EQ(after_next->size(), 1U);
    EXPECT_EQ((*after_next)[0].start, t(1));
    EXPECT_EQ((*after_next)[0].end, t(2));
    EXPECT_EQ((*after_next)[0].kind, db::BarFlag::Kind::kBad);

    auto raw =
        mStore->Load(kVenue, "BTC/USD", types::Timeframe::kM1, t(1), t(2));
    ASSERT_OK(raw);
    ASSERT_EQ(raw->size(), 1U);
    EXPECT_EQ((*raw)[0].close, D("250"));

    // A clean refetch of t(1) clears its auto-flag while curated/missing stay.
    ASSERT_OK(mStore->Save(
        kVenue, "BTC/USD", types::Timeframe::kM1,
        std::vector<types::Bar>{bar(1, "100", "103", "99", "101"),
                                bar(10, "100", "300", "99", "140"),
                                bar(11, "140", "141", "100", "101")}));
    auto all = mStore->LoadFlags(kVenue, "BTC/USD", types::Timeframe::kM1, t(0),
                                 t(30));
    ASSERT_OK(all);
    ASSERT_EQ(all->size(), 2U);
    EXPECT_EQ((*all)[0].start, t(10));
    EXPECT_EQ((*all)[0].end, t(12));
    EXPECT_EQ((*all)[0].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ((*all)[1].start, t(20));
    EXPECT_EQ((*all)[1].kind, db::BarFlag::Kind::kMissing);
}

TEST_F(BarStoreTest, SavingUnchangedBarsNeverClearsAFlag) {
    const auto t = [](std::int64_t minute) {
        return types::FromEpochMillis(1'700'000'000'000 + minute * 60'000);
    };
    std::vector<types::Bar> bars;
    bars.reserve(5);
    for (std::int64_t m = 0; m < 5; ++m) {
        bars.push_back({t(m), D("100"), D("101"), D("99"), D("100"), D("10")});
    }
    ASSERT_OK(mStore->Save(kVenue, "BTC/USD", types::Timeframe::kM1, bars));
    // A flag in the scanner's words that the scan here would not raise, as
    // scripts/bar_flags.sql's whole-series scan can write.
    const db::BarFlag curated{t(2), t(3), db::BarFlag::Kind::kWick,
                              "high 3.14, over twice the open, close and "
                              "previous close (at most 1.50001)"};
    ASSERT_OK(
        mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1, curated));
    const auto flags = [&] {
        auto loaded = mStore->LoadFlags(kVenue, "BTC/USD",
                                        types::Timeframe::kM1, t(0), t(10));
        EXPECT_TRUE(loaded.has_value());
        return loaded ? loaded->size() : 0U;
    };

    // The same bars again (a backtest's cache, an overlapping --store).
    ASSERT_OK(mStore->Save(kVenue, "BTC/USD", types::Timeframe::kM1, bars));
    EXPECT_EQ(flags(), 1U);
    // A new bar beside it (a stream).
    ASSERT_OK(mStore->Save(
        kVenue, "BTC/USD", types::Timeframe::kM1,
        std::vector<types::Bar>{
            {t(5), D("100"), D("101"), D("99"), D("100"), D("10")}}));
    EXPECT_EQ(flags(), 1U);
    // A bar of the same values at another scale is unchanged.
    ASSERT_OK(mStore->Save(
        kVenue, "BTC/USD", types::Timeframe::kM1,
        std::vector<types::Bar>{{t(2), D("100.00"), D("101.0"), D("99"),
                                 D("100"), D("10.000")}}));
    EXPECT_EQ(flags(), 1U);

    // A refetch that changes the bar resolves it.
    ASSERT_OK(mStore->Save(
        kVenue, "BTC/USD", types::Timeframe::kM1,
        std::vector<types::Bar>{
            {t(2), D("100"), D("101"), D("99"), D("100"), D("12")}}));
    EXPECT_EQ(flags(), 0U);
}

// A flag in the scanner's words that the check would not raise on a clean
// bar, as scripts/bar_flags.sql's whole-series scan can write.
db::BarFlag CuratedWick(types::Timestamp start, types::Timestamp end,
                        std::string_view parent = "") {
    return {start, end, db::BarFlag::Kind::kWick,
            parent.empty()
                ? std::string("high 3.14, over twice the open, close and "
                              "previous close (at most 1.50001)")
                : std::format("high 3.14, matching flagged {} bar at "
                              "2023-11-15T00:00:00Z",
                              parent)};
}

TEST_F(BarStoreTest, AChangedBarClearsFlagsTwoBarsAwayAlongTheSeries) {
    // Daily bars with a two-day gap (a weekend, say) between days 1 and 4.
    const auto day = [](int d) {
        return types::FromEpochSeconds(1'700'006'400 +
                                       std::int64_t{d} * 86'400);
    };
    const auto bar = [&](int d, const char* volume) {
        return types::Bar{day(d), D("100"), D("101"), D("99"), D("100"),
                          D(volume)};
    };
    std::vector<types::Bar> bars;
    for (int d : {0, 1, 4, 5, 6, 7, 8}) {
        bars.push_back(bar(d, "10"));
    }
    ASSERT_OK(mStore->Save(kVenue, "ETH/USD", types::Timeframe::kD1, bars));
    for (int d : {4, 5, 6}) {
        ASSERT_OK(mStore->SaveFlag(kVenue, "ETH/USD", types::Timeframe::kD1,
                                   CuratedWick(day(d), day(d + 1))));
    }
    // Day 1 refetched: days 4 and 5 are its next two bars, though four days
    // on; day 6 is three bars on and keeps its flag.
    ASSERT_OK(mStore->Save(kVenue, "ETH/USD", types::Timeframe::kD1,
                           std::vector<types::Bar>{bar(1, "11")}));
    auto flags = mStore->LoadFlags(kVenue, "ETH/USD", types::Timeframe::kD1,
                                   day(0), day(9));
    ASSERT_OK(flags);
    ASSERT_EQ(flags->size(), 1U);
    EXPECT_EQ((*flags)[0].start, day(6));
}

TEST_F(BarStoreTest, BackfillsAndFilledGapsClearTheirNeighborsFlags) {
    const auto t = [](std::int64_t minute) {
        return types::FromEpochMillis(1'700'000'000'000 + minute * 60'000);
    };
    const auto bar = [&](std::int64_t m) {
        return types::Bar{t(m), D("100"), D("101"), D("99"), D("100"),
                          D("10")};
    };
    // Stored: 10 to 16 but 14. Flags on 10 (the series' first bar until a
    // backfill) and 16 (two bars past the gap).
    ASSERT_OK(mStore->Save(kVenue, "SOL/USD", types::Timeframe::kM1,
                           std::vector<types::Bar>{bar(10), bar(11), bar(12),
                                                   bar(13), bar(15),
                                                   bar(16)}));
    for (std::int64_t m : {10, 16}) {
        ASSERT_OK(mStore->SaveFlag(kVenue, "SOL/USD", types::Timeframe::kM1,
                                   CuratedWick(t(m), t(m + 1))));
    }
    const auto flagged = [&] {
        auto loaded = mStore->LoadFlags(kVenue, "SOL/USD",
                                        types::Timeframe::kM1, t(0), t(30));
        std::vector<types::Timestamp> starts;
        if (loaded) {
            for (const auto& f : *loaded) {
                starts.push_back(f.start);
            }
        }
        return starts;
    };
    // The gap filled: 16's context changed, 10's (four bars back) did not.
    ASSERT_OK(mStore->Save(kVenue, "SOL/USD", types::Timeframe::kM1,
                           std::vector<types::Bar>{bar(14)}));
    EXPECT_EQ(flagged(), std::vector<types::Timestamp>{t(10)});
    // A backfill before 10: so did 10's.
    ASSERT_OK(mStore->Save(kVenue, "SOL/USD", types::Timeframe::kM1,
                           std::vector<types::Bar>{bar(8), bar(9)}));
    EXPECT_TRUE(flagged().empty());
}

TEST_F(BarStoreTest, AChangedCoarserBarClearsOnlyItsOwnLeaks) {
    const auto h0 = types::FromEpochSeconds(1'700'006'400);
    const auto m30 = std::chrono::minutes(30);
    // The 30m bars carry no extreme, so no leak is raised; the flags on them
    // name a 1h bar and a 4h bar.
    ASSERT_OK(mStore->Save(
        kVenue, "XRP/USD", types::Timeframe::kM30,
        std::vector<types::Bar>{
            {h0, D("0.50"), D("0.60"), D("0.50"), D("0.55"), D("10")},
            {h0 + m30, D("0.55"), D("0.80"), D("0.50"), D("0.78"), D("10")}}));
    ASSERT_OK(mStore->Save(
        kVenue, "XRP/USD", types::Timeframe::kH1,
        std::vector<types::Bar>{
            {h0, D("0.50"), D("0.90"), D("0.50"), D("0.78"), D("20")}}));
    ASSERT_OK(mStore->SaveFlag(kVenue, "XRP/USD", types::Timeframe::kM30,
                               CuratedWick(h0, h0 + m30, "1h")));
    ASSERT_OK(mStore->SaveFlag(kVenue, "XRP/USD", types::Timeframe::kM30,
                               CuratedWick(h0 + m30, h0 + 2 * m30, "4h")));
    // The 1h bar refetched with an extreme high: the 30m bars are rechecked,
    // and the 1h leak goes while the 4h one stays.
    ASSERT_OK(mStore->Save(
        kVenue, "XRP/USD", types::Timeframe::kH1,
        std::vector<types::Bar>{
            {h0, D("0.50"), D("2.00"), D("0.50"), D("0.78"), D("20")}}));
    auto flags = mStore->LoadFlags(kVenue, "XRP/USD", types::Timeframe::kM30,
                                   h0, h0 + 2 * m30);
    ASSERT_OK(flags);
    ASSERT_EQ(flags->size(), 1U);
    EXPECT_EQ((*flags)[0].start, h0 + m30);
}

TEST_F(BarStoreTest, CrossTimeframeSubBarLeaksFlagAndClearInEitherImportOrder) {
    const auto h0 = types::FromEpochSeconds(1'700'006'400);
    const auto m30 = std::chrono::minutes(30);
    const auto h1 = std::chrono::hours(1);

    // Finer 30m bars imported first (mid-hour 1.35 close masks high = 2.00).
    const std::vector<types::Bar> halves = {
        {h0, D("0.50"), D("2.00"), D("0.50"), D("1.35"), D("10")},
        {h0 + m30, D("1.35"), D("1.35"), D("0.78"), D("0.78"), D("10")},
    };
    ASSERT_OK(
        mStore->Save(kVenue, "XRP/USDT", types::Timeframe::kM30, halves));
    auto before_parent = mStore->LoadFlags(
        kVenue, "XRP/USDT", types::Timeframe::kM30, h0, h0 + h1);
    ASSERT_OK(before_parent);
    EXPECT_TRUE(before_parent->empty());

    // Saving the coarser 1h bar flags both 1h and the matching 30m sub-bar.
    const std::vector<types::Bar> parent = {
        {h0, D("0.50"), D("2.00"), D("0.50"), D("0.78"), D("20")},
    };
    ASSERT_OK(mStore->Save(kVenue, "XRP/USDT", types::Timeframe::kH1, parent));
    auto after_parent = mStore->LoadFlags(
        kVenue, "XRP/USDT", types::Timeframe::kM30, h0, h0 + h1);
    ASSERT_OK(after_parent);
    ASSERT_EQ(after_parent->size(), 1U);
    EXPECT_EQ((*after_parent)[0].start, h0);
    EXPECT_EQ((*after_parent)[0].end, h0 + m30);
    EXPECT_EQ((*after_parent)[0].kind, db::BarFlag::Kind::kWick);

    // Clean refetch of 1h clears both 1h and the propagated 30m sub-bar leak.
    const std::vector<types::Bar> clean_parent = {
        {h0, D("0.50"), D("0.90"), D("0.50"), D("0.78"), D("20")},
    };
    ASSERT_OK(
        mStore->Save(kVenue, "XRP/USDT", types::Timeframe::kH1, clean_parent));
    auto cleared = mStore->LoadFlags(kVenue, "XRP/USDT", types::Timeframe::kM30,
                                     h0, h0 + h1);
    ASSERT_OK(cleared);
    EXPECT_TRUE(cleared->empty());

    // Reverse order (`1h` parent saved first, then `30m` sub-bars) also flags.
    const auto h2 = h0 + std::chrono::hours(2);
    ASSERT_OK(mStore->Save(
        kVenue, "ETH/USDT", types::Timeframe::kH1,
        std::vector<types::Bar>{
            {h2, D("0.50"), D("2.00"), D("0.50"), D("0.78"), D("20")}}));
    ASSERT_OK(mStore->Save(
        kVenue, "ETH/USDT", types::Timeframe::kM30,
        std::vector<types::Bar>{
            {h2, D("0.50"), D("2.00"), D("0.50"), D("1.35"), D("10")},
            {h2 + m30, D("1.35"), D("1.35"), D("0.78"), D("0.78"), D("10")}}));
    auto reverse_flags = mStore->LoadFlags(
        kVenue, "ETH/USDT", types::Timeframe::kM30, h2, h2 + h1);
    ASSERT_OK(reverse_flags);
    ASSERT_EQ(reverse_flags->size(), 1U);
    EXPECT_EQ((*reverse_flags)[0].start, h2);
    EXPECT_EQ((*reverse_flags)[0].kind, db::BarFlag::Kind::kWick);

    // Coarser kBad bar (open 0.01) whose high (500) also leaked to 30m: when
    // refetched with high = 120 (keeping the same kBad kind and reason), the
    // stale 30m leak is still cleared.
    const auto h4 = h0 + std::chrono::hours(4);
    ASSERT_OK(mStore->Save(
        kVenue, "SOL/USDT", types::Timeframe::kH1,
        std::vector<types::Bar>{
            {h4 - h1, D("100"), D("102"), D("99"), D("100"), D("10")},
            {h4, D("0.01"), D("500"), D("0.01"), D("100"), D("10")}}));
    ASSERT_OK(mStore->Save(
        kVenue, "SOL/USDT", types::Timeframe::kM30,
        std::vector<types::Bar>{
            {h4, D("100"), D("500"), D("100"), D("260"), D("5")},
            {h4 + m30, D("260"), D("260"), D("100"), D("100"), D("5")}}));
    auto leaked_bad = mStore->LoadFlags(
        kVenue, "SOL/USDT", types::Timeframe::kM30, h4, h4 + h1);
    ASSERT_OK(leaked_bad);
    ASSERT_EQ(leaked_bad->size(), 1U);

    ASSERT_OK(mStore->Save(
        kVenue, "SOL/USDT", types::Timeframe::kH1,
        std::vector<types::Bar>{
            {h4, D("0.01"), D("120"), D("0.01"), D("100"), D("10")}}));
    auto cleared_bad_leak = mStore->LoadFlags(
        kVenue, "SOL/USDT", types::Timeframe::kM30, h4, h4 + h1);
    ASSERT_OK(cleared_bad_leak);
    EXPECT_TRUE(cleared_bad_leak->empty());
}

namespace {

types::Timestamp T(std::string_view iso) {
    auto parsed = types::ParseTimestamp(iso);
    if (!parsed) {
        throw std::runtime_error(parsed.error().ToString());
    }
    return *parsed;
}

types::Bar BarOf(std::string_view iso, const char* o, const char* h,
                 const char* l, const char* c, const char* v = "10") {
    return types::Bar{T(iso), D(o), D(h), D(l), D(c), D(v)};
}

const std::function<bool(const db::BarFlag&)> kAnyFlag =
    [](const db::BarFlag&) { return true; };

}  // namespace

TEST(BarScanTest, FlagsImpossibleOhlcvShapesAndRespectsExactTwoXBoundary) {
    const std::vector<types::Bar> shapes = {
        BarOf("2026-01-01T00:00:00Z", "100", "99.5", "95", "98"),
        BarOf("2026-01-01T01:00:00Z", "98", "101", "95", "102"),
        BarOf("2026-01-01T02:00:00Z", "100", "105", "100.1", "103"),
        BarOf("2026-01-01T03:00:00Z", "103", "105", "100.1", "100"),
        BarOf("2026-01-01T04:00:00Z", "0", "105", "95", "100"),
        BarOf("2026-01-01T05:00:00Z", "100", "105", "-1", "100"),
        BarOf("2026-01-01T06:00:00Z", "100", "105", "95", "100", "-0.1"),
    };
    const auto flags =
        db::ScanBars("binanceus", "BTC/USDT", types::Timeframe::kH1, shapes);
    ASSERT_EQ(flags.size(), 7U);
    for (const auto& f : flags) {
        EXPECT_EQ(f.kind, db::BarFlag::Kind::kBad);
        EXPECT_EQ(f.end - f.start, std::chrono::hours(1));
    }
    EXPECT_EQ(flags[0].reason, "high 99.5 under the open 100");
    EXPECT_EQ(flags[1].reason, "high 101 under the close 102");
    EXPECT_EQ(flags[2].reason, "low 100.1 above the open 100");
    EXPECT_EQ(flags[3].reason, "low 100.1 above the close 100");
    EXPECT_EQ(flags[4].reason, "open 0 at or under zero");
    EXPECT_EQ(flags[5].reason, "low -1 at or under zero");
    EXPECT_EQ(flags[6].reason, "volume -0.1 under zero");

    // Zero volume and exact 2x / 0.5x boundaries (including scale-18 precision)
    // are clean; 1e-18 past the 0.5x boundary flags wick.
    const std::vector<types::Bar> boundaries = {
        BarOf("2026-01-02T00:00:00Z", "1", "2", "0.5", "1", "0"),
        BarOf("2026-01-02T01:00:00Z", "1", "2", "0.500000000000000000", "1",
              "0"),
        BarOf("2026-01-02T02:00:00Z", "1", "2", "0.499999999999999999", "1",
              "0"),
    };
    const auto boundary_flags = db::ScanBars(
        "binanceus", "BTC/USDT", types::Timeframe::kH1, boundaries);
    ASSERT_EQ(boundary_flags.size(), 1U);
    EXPECT_EQ(boundary_flags[0].start, T("2026-01-02T02:00:00Z"));
    EXPECT_EQ(boundary_flags[0].kind, db::BarFlag::Kind::kWick);
}

TEST(BarScanTest, FlagsSchwabWeekendDailyBarsOnly) {
    // 2007-01-05 is Friday, 2007-01-06 Saturday, 2007-01-07 Sunday, 2007-01-08
    // Monday.
    const std::vector<types::Bar> days = {
        BarOf("2007-01-05", "100", "101", "99", "100"),
        BarOf("2007-01-06", "100", "101", "99", "100"),
        BarOf("2007-01-07", "100", "101", "99", "100"),
        BarOf("2007-01-08", "100", "101", "99", "100"),
    };
    const auto schwab_1d =
        db::ScanBars("schwab", "XLK", types::Timeframe::kD1, days);
    ASSERT_EQ(schwab_1d.size(), 2U);
    EXPECT_EQ(schwab_1d[0].start, T("2007-01-06"));
    EXPECT_EQ(schwab_1d[0].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(schwab_1d[0].reason,
              "dated on a Saturday, when the market was closed");
    EXPECT_EQ(schwab_1d[1].start, T("2007-01-07"));
    EXPECT_EQ(schwab_1d[1].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(schwab_1d[1].reason,
              "dated on a Sunday, when the market was closed");

    // Crypto daily bars and intraday bars are not subject to the 1d rule.
    EXPECT_TRUE(
        db::ScanBars("kraken", "BTC/USD", types::Timeframe::kD1, days).empty());
    EXPECT_TRUE(
        db::ScanBars("schwab", "XLK", types::Timeframe::kH1, days).empty());
}

TEST(BarScanTest, FlagsOutlierOpensClosesAndWicksWithoutFlaggingRealStepMoves) {
    const std::vector<types::Bar> series = {
        // First bar: judged on its own [min(open, close), max(open, close)].
        BarOf("2022-01-13", "125", "500", "50", "143.4"),
        // Clean bar.
        BarOf("2022-01-14", "143", "150", "135", "140"),
        // Bad low open (like Kraken XMR/USD 2018-01-13).
        BarOf("2022-01-15", "0.01", "145", "0.01", "142"),
        // Clean bar after dropped bad bar.
        BarOf("2022-01-16", "142", "146", "139", "141"),
        // Bad high close (> 2x both prev_close 141 and next_open 140).
        BarOf("2022-01-17", "141", "350", "140", "350"),
        // Two clean bars at 140, then a genuine 3x step-up that stays at 420.
        BarOf("2022-01-18", "140", "145", "138", "140"),
        BarOf("2022-01-19", "140", "144", "139", "140"),
        BarOf("2022-01-20", "420", "430", "415", "425"),
        BarOf("2022-01-21", "425", "440", "420", "430"),
        // Wick-only spike on a mid-series bar.
        BarOf("2022-01-22", "430", "1000", "425", "435"),
    };
    const auto flags =
        db::ScanBars("binanceus", "ZEC/USDT", types::Timeframe::kD1, series);
    ASSERT_EQ(flags.size(), 4U);

    EXPECT_EQ(flags[0].start, T("2022-01-13"));
    EXPECT_EQ(flags[0].kind, db::BarFlag::Kind::kWick);
    EXPECT_EQ(
        flags[0].reason,
        "high 500, over twice the open and close (at most 143.4); low 50, "
        "under half the open and close (at least 125); the series' first bar");

    EXPECT_EQ(flags[1].start, T("2022-01-15"));
    EXPECT_EQ(flags[1].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(flags[1].reason,
              "open 0.01, over 2x from the previous close 140 and its close "
              "142");

    EXPECT_EQ(flags[2].start, T("2022-01-17"));
    EXPECT_EQ(flags[2].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(flags[2].reason,
              "close 350, over 2x from the previous close 141 and the next "
              "open 140");

    EXPECT_EQ(flags[3].start, T("2022-01-22"));
    EXPECT_EQ(flags[3].kind, db::BarFlag::Kind::kWick);
    EXPECT_EQ(flags[3].reason,
              "high 1000, over twice the open, close and previous close (at "
              "most 435)");
}

TEST(BarScanTest, PassTwoUnmasksBarsShieldedByDroppedPassOneBadCloses) {
    // 1. ZEC/USDT 1m 2025-11-07 10:19..10:23: 10:20 and 10:21 are Pass-1 kBad;
    // 10:21's bogus close 1890 shields 10:22's open 1889.99 in Pass 1, and
    // Pass 2 catches 10:22 as kBad against 10:19's clean close 841.93.
    const std::vector<types::Bar> zec = {
        BarOf("2025-11-07T10:19:00Z", "850", "855", "840", "841.93"),
        BarOf("2025-11-07T10:20:00Z", "842", "2300", "840", "2300"),
        BarOf("2025-11-07T10:21:00Z", "754.21", "1890", "754.21", "1890"),
        BarOf("2025-11-07T10:22:00Z", "1889.99", "2000", "750", "750"),
        BarOf("2025-11-07T10:23:00Z", "750", "755", "745", "752"),
    };
    const auto zec_flags =
        db::ScanBars("binanceus", "ZEC/USDT", types::Timeframe::kM1, zec);
    ASSERT_EQ(zec_flags.size(), 3U);
    EXPECT_EQ(zec_flags[0].start, T("2025-11-07T10:20:00Z"));
    EXPECT_EQ(zec_flags[0].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(zec_flags[1].start, T("2025-11-07T10:21:00Z"));
    EXPECT_EQ(zec_flags[1].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(zec_flags[2].start, T("2025-11-07T10:22:00Z"));
    EXPECT_EQ(zec_flags[2].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(zec_flags[2].reason,
              "open 1889.99, over 2x from the previous close 841.93 and its "
              "close 750");

    // 2. Kraken LTC/USD 1d 2015-04-28..2015-05-01: 04-29's bogus close 4.5
    // shields 04-30's high 3.14 in Pass 1; Pass 2 flags 04-30 as kWick.
    const std::vector<types::Bar> ltc = {
        BarOf("2015-04-28", "1.40", "1.45", "1.38", "1.41028"),
        BarOf("2015-04-29", "1.41", "4.50", "1.40", "4.5"),
        BarOf("2015-04-30", "1.41", "3.14", "1.39", "1.50001"),
        BarOf("2015-05-01", "1.50", "1.52", "1.45", "1.48"),
    };
    const auto ltc_flags =
        db::ScanBars("kraken", "LTC/USD", types::Timeframe::kD1, ltc);
    ASSERT_EQ(ltc_flags.size(), 2U);
    EXPECT_EQ(ltc_flags[0].start, T("2015-04-29"));
    EXPECT_EQ(ltc_flags[0].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(ltc_flags[1].start, T("2015-04-30"));
    EXPECT_EQ(ltc_flags[1].kind, db::BarFlag::Kind::kWick);
}

TEST(BarScanTest, ExemptsDocumentedRealMarketEventsOnlyOnTheirVenueSymbolDay) {
    const std::vector<types::Bar> zec_launch = {
        BarOf("2016-10-29", "10", "5000", "8", "400"),
    };
    EXPECT_TRUE(
        db::ScanBars("kraken", "ZEC/USD", types::Timeframe::kD1, zec_launch)
            .empty());
    EXPECT_EQ(
        db::ScanBars("binanceus", "ZEC/USD", types::Timeframe::kD1, zec_launch)
            .size(),
        1U);

    const std::vector<types::Bar> doge_crash = {
        BarOf("2025-10-09", "0.24", "0.25", "0.23", "0.24"),
        BarOf("2025-10-10", "0.24", "0.24", "0.091", "0.19"),
    };
    EXPECT_TRUE(
        db::ScanBars("kraken", "DOGE/USD", types::Timeframe::kD1, doge_crash)
            .empty());
    EXPECT_EQ(
        db::ScanBars("kraken", "DOGE/USDT", types::Timeframe::kD1, doge_crash)
            .size(),
        1U);

    const std::vector<types::Bar> dki_squeeze = {
        BarOf("2026-10-07T14:00:00Z", "40", "182", "39", "85"),
    };
    EXPECT_TRUE(
        db::ScanBars("schwab", "DKI", types::Timeframe::kM30, dki_squeeze)
            .empty());
    const std::vector<types::Bar> dki_other_day = {
        BarOf("2026-10-08T14:00:00Z", "40", "182", "39", "85"),
    };
    EXPECT_EQ(
        db::ScanBars("schwab", "DKI", types::Timeframe::kM30, dki_other_day)
            .size(),
        1U);
}

TEST(BarScanTest, FlagsFinerSubBarsCarryingFlaggedCoarserBarExtremes) {
    // XRP/USDT 2023-07-14 13:00..14:00: 1h has high 2 over body [0.50, 0.7805];
    // 30m 13:00 closed at 1.35 (masking 2 <= 2 * 1.35 on 30m alone), so
    // ScanSubBarLeaks flags 13:00 as kWick while leaving 13:30 unflagged.
    const types::Bar parent_1h =
        BarOf("2023-07-14T13:00:00Z", "0.50", "2", "0.50", "0.7805");
    const std::vector<types::Bar> sub_30m = {
        BarOf("2023-07-14T13:00:00Z", "0.50", "2", "0.50", "1.35"),
        BarOf("2023-07-14T13:30:00Z", "1.35", "1.35", "0.7805", "0.7805"),
    };
    EXPECT_TRUE(
        db::ScanBars("binanceus", "XRP/USDT", types::Timeframe::kM30, sub_30m)
            .empty());

    const std::vector<db::CoarserBarAnomaly> parents = {
        {types::Timeframe::kH1, parent_1h, std::nullopt},
    };
    const auto leaks = db::ScanSubBarLeaks("binanceus", "XRP/USDT",
                                           types::Timeframe::kM30, sub_30m, {},
                                           parents);
    ASSERT_EQ(leaks.size(), 1U);
    EXPECT_EQ(leaks[0].start, T("2023-07-14T13:00:00Z"));
    EXPECT_EQ(leaks[0].end, T("2023-07-14T13:30:00Z"));
    EXPECT_EQ(leaks[0].kind, db::BarFlag::Kind::kWick);
    EXPECT_EQ(leaks[0].reason,
              "high 2, matching flagged 1h bar at 2023-07-14T13:00:00.000Z");

    // Sub-bars already covered by a bad/wick flag are not re-flagged.
    const std::vector<db::BarFlag> curated = {
        {T("2023-07-14T13:00:00Z"), T("2023-07-14T14:00:00Z"),
         db::BarFlag::Kind::kBad,
         "high 2 and 13:00 close 1.35 on the series' first hour"},
    };
    EXPECT_TRUE(db::ScanSubBarLeaks("binanceus", "XRP/USDT",
                                    types::Timeframe::kM30, sub_30m, curated,
                                    parents)
                    .empty());

    // Low extreme leak (< 0.5x), coarsest-first precedence (1d beats 1h even
    // when 1h is passed first), and real_events exemption.
    const types::Bar parent_1d =
        BarOf("2023-07-14T00:00:00Z", "100", "250", "20", "100");
    const types::Bar parent_1h_both =
        BarOf("2023-07-14T13:00:00Z", "100", "250", "20", "100");
    const std::vector<types::Bar> sub_low_and_high = {
        BarOf("2023-07-14T13:00:00Z", "100", "250", "60", "130"),
        BarOf("2023-07-14T13:30:00Z", "60", "100", "20", "100"),
    };
    const std::vector<db::CoarserBarAnomaly> unsorted_parents = {
        {types::Timeframe::kH1, parent_1h_both, D("100")},
        {types::Timeframe::kD1, parent_1d, D("100")},
    };
    const auto multi_leaks = db::ScanSubBarLeaks(
        "binanceus", "XRP/USDT", types::Timeframe::kM30, sub_low_and_high, {},
        unsorted_parents);
    ASSERT_EQ(multi_leaks.size(), 2U);
    EXPECT_EQ(multi_leaks[0].start, T("2023-07-14T13:00:00Z"));
    EXPECT_EQ(multi_leaks[0].reason,
              "high 250, matching flagged 1d bar at 2023-07-14T00:00:00.000Z");
    EXPECT_EQ(multi_leaks[1].start, T("2023-07-14T13:30:00Z"));
    EXPECT_EQ(multi_leaks[1].reason,
              "low 20, matching flagged 1d bar at 2023-07-14T00:00:00.000Z");

    // Documented real_events days never emit sub-bar leaks.
    const types::Bar dki_1d = BarOf("2026-10-07", "40", "182", "39", "80");
    const std::vector<types::Bar> dki_30m = {
        BarOf("2026-10-07T14:00:00Z", "80", "182", "75", "95"),
    };
    const std::vector<db::CoarserBarAnomaly> dki_parents = {
        {types::Timeframe::kD1, dki_1d, D("40")},
    };
    EXPECT_TRUE(db::ScanSubBarLeaks("schwab", "DKI", types::Timeframe::kM30,
                                    dki_30m, {}, dki_parents)
                    .empty());
}

TEST(BarScanTest,
     HonorsBoundaryContextAndShiftsFirstBarCheckWhenPassOneDropsFirstBar) {
    // 1. BarScanContext::prev_close suppresses a false first-bar wick (high
    // 500 <= 2 * prev_close 300) or catches a boundary bad open; next_open
    // catches a boundary bad close on the last bar of a slice.
    const std::vector<types::Bar> single = {
        BarOf("2026-04-01T00:00:00Z", "100", "500", "95", "105"),
    };
    EXPECT_EQ(
        db::ScanBars("binanceus", "BTC/USDT", types::Timeframe::kH1, single)
            .size(),
        1U);
    EXPECT_TRUE(db::ScanBars("binanceus", "BTC/USDT", types::Timeframe::kH1,
                             single, {.prev_close = D("300")})
                    .empty());

    const std::vector<types::Bar> boundary_slice = {
        BarOf("2026-04-01T01:00:00Z", "10", "105", "10", "100"),
        BarOf("2026-04-01T02:00:00Z", "100", "260", "99", "260"),
    };
    const auto ctx_flags = db::ScanBars(
        "binanceus", "BTC/USDT", types::Timeframe::kH1, boundary_slice,
        {.prev_close = D("100"), .next_open = D("102")});
    ASSERT_EQ(ctx_flags.size(), 2U);
    EXPECT_EQ(ctx_flags[0].start, T("2026-04-01T01:00:00Z"));
    EXPECT_EQ(ctx_flags[0].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(ctx_flags[1].start, T("2026-04-01T02:00:00Z"));
    EXPECT_EQ(ctx_flags[1].kind, db::BarFlag::Kind::kBad);

    // 2. When bar 0 is dropped as Pass-1 kBad (Saturday Schwab 1d with bogus
    // close 400) and prev_close is absent, Pass 2 evaluates Monday (bar 1) as
    // the series' first surviving bar on its own body ([100, 110] -> high 300
    // is a first-bar wick rather than being shielded by 400).
    const std::vector<types::Bar> sat_then_mon = {
        BarOf("2007-01-06", "100", "400", "100", "400"),
        BarOf("2007-01-08", "100", "300", "98", "110"),
    };
    const auto shifted =
        db::ScanBars("schwab", "DIA", types::Timeframe::kD1, sat_then_mon);
    ASSERT_EQ(shifted.size(), 2U);
    EXPECT_EQ(shifted[0].start, T("2007-01-06"));
    EXPECT_EQ(shifted[0].kind, db::BarFlag::Kind::kBad);
    EXPECT_EQ(shifted[1].start, T("2007-01-08"));
    EXPECT_EQ(shifted[1].kind, db::BarFlag::Kind::kWick);
    EXPECT_EQ(shifted[1].reason,
              "high 300, over twice the open and close (at most 110); the "
              "series' first bar");
}

TEST(BarScanTest,
     ReconcilesIncrementalStreamsAndCleanRefetchesWhileKeepingCuratedFlags) {
    constexpr auto kStep = std::chrono::minutes(1);
    const auto m = [](int min) {
        return T("2026-06-01T12:00:00Z") + std::chrono::minutes(min);
    };

    // Step 1: 12:00 clean; 12:01 close 250 with no next_open yet -> 0 flags.
    std::vector<types::Bar> stored = {
        {m(0), D("100"), D("102"), D("99"), D("100"), D("5")},
        {m(1), D("100"), D("250"), D("100"), D("250"), D("5")},
    };
    EXPECT_TRUE(
        db::ScanBars("binanceus", "BTC/USDT", types::Timeframe::kM1, stored)
            .empty());

    // Step 2: 12:02 arrives with open 101 -> 12:01 is now flagged kBad, and
    // 12:02 is judged against 12:00's clean close 100 in Pass 2.
    stored.push_back({m(2), D("101"), D("103"), D("100"), D("102"), D("5")});
    auto desired =
        db::ScanBars("binanceus", "BTC/USDT", types::Timeframe::kM1, stored);
    ASSERT_EQ(desired.size(), 1U);
    EXPECT_EQ(desired[0].start, m(1));
    EXPECT_EQ(desired[0].kind, db::BarFlag::Kind::kBad);

    auto step2 =
        db::ReconcileBarFlags(kStep, m(0), m(3), {}, desired, kAnyFlag);
    ASSERT_EQ(step2.upsert.size(), 1U);
    EXPECT_EQ(step2.newly_flagged, 1U);
    EXPECT_TRUE(step2.remove_starts.empty());

    // Re-saving unchanged bars is a no-op (0 upserts, 0 removals, 0 warnings).
    auto idempotent =
        db::ReconcileBarFlags(kStep, m(0), m(3), step2.upsert, desired,
                              kAnyFlag);
    EXPECT_TRUE(idempotent.upsert.empty());
    EXPECT_TRUE(idempotent.remove_starts.empty());
    EXPECT_EQ(idempotent.newly_flagged, 0U);

    // Step 3: Clean refetch of 12:01 clears its single-bar auto-flag, while
    // preserving single-bar and multi-bar kMissing flags, multi-bar curated
    // kBad flags, and single-bar manual flags.
    stored[1] = {m(1), D("100"), D("103"), D("99"), D("101"), D("5")};
    const std::vector<db::BarFlag> existing = {
        step2.upsert[0],
        {m(3), m(4), db::BarFlag::Kind::kMissing,
         "1 trading minute with no bar"},
        {m(5), m(8), db::BarFlag::Kind::kMissing, "3 minute outage"},
        {m(10), m(12), db::BarFlag::Kind::kBad,
         "high 2 and 13:00 close 1.35 on the series' first hour"},
        {m(15), m(16), db::BarFlag::Kind::kBad, "the venue's bad print"},
        {m(17), m(18), db::BarFlag::Kind::kBad,
         "open 1889.99 and high 2000, over 2x from 10:19's close 841.93 and "
         "its close 750"},
        {m(18), m(19), db::BarFlag::Kind::kWick,
         "high 3.14, over twice the open, close and 2015-04-28's close (at "
         "most 1.50001)"},
    };
    // Even if a desired auto-flag tries to write into [m(10), m(12)), m(3),
    // m(17), or m(18), protected flags block it without overwriting or churn.
    const std::vector<db::BarFlag> conflicting_desired = {
        {m(3), m(4), db::BarFlag::Kind::kBad, "open 0 at or under zero"},
        {m(10), m(11), db::BarFlag::Kind::kWick,
         "high 300, over twice the open, close and previous close (at most "
         "100)"},
        {m(11), m(12), db::BarFlag::Kind::kWick,
         "high 300, over twice the open, close and previous close (at most "
         "100)"},
        {m(17), m(18), db::BarFlag::Kind::kBad,
         "open 1889.99, over 2x from the previous close 841.93 and its close "
         "750"},
        {m(18), m(19), db::BarFlag::Kind::kWick,
         "high 3.14, over twice the open, close and previous close (at most "
         "1.50001)"},
    };
    auto step3 = db::ReconcileBarFlags(kStep, m(0), m(20), existing,
                                       conflicting_desired, kAnyFlag);
    EXPECT_TRUE(step3.upsert.empty());
    ASSERT_EQ(step3.remove_starts.size(), 1U);
    EXPECT_EQ(step3.remove_starts[0], m(1));
    // Unless the bar did not change: then the flag stays.
    auto unchanged = db::ReconcileBarFlags(
        kStep, m(0), m(20), existing, conflicting_desired,
        [](const db::BarFlag&) { return false; });
    EXPECT_TRUE(unchanged.remove_starts.empty());

    // Also verify prior_bad_flags excludes curated kBad bars from neighbor
    // checks: m(10)..m(12) has bogus close 900, and m(12) at 100 stays clean.
    const std::vector<db::BarFlag> prior_bad = {existing[3]};
    const std::vector<types::Bar> around_curated = {
        {m(9), D("100"), D("101"), D("99"), D("100"), D("5")},
        {m(10), D("100"), D("900"), D("100"), D("900"), D("5")},
        {m(11), D("900"), D("900"), D("100"), D("900"), D("5")},
        {m(12), D("100"), D("102"), D("99"), D("101"), D("5")},
    };
    const auto after_curated = db::ScanBars(
        "binanceus", "XRP/USDT", types::Timeframe::kM1, around_curated,
        {.prior_bad_flags = prior_bad});
    EXPECT_TRUE(after_curated.empty());
}

TEST(BarScanTest, SortsUnsortedInputDeduplicatesAndIgnoresCalendarTimeframe) {
    const std::vector<types::Bar> unsorted = {
        BarOf("2026-03-03", "100", "102", "99", "101"),
        // Duplicate timestamp: first copy is broken, second copy overwrites it.
        BarOf("2026-03-02", "100", "90", "95", "98"),
        BarOf("2026-03-02", "100", "300", "99", "101"),
        BarOf("2026-03-01", "100", "101", "99", "100"),
    };
    const auto flags =
        db::ScanBars("binanceus", "BTC/USDT", types::Timeframe::kD1, unsorted);
    ASSERT_EQ(flags.size(), 1U);
    EXPECT_EQ(flags[0].start, T("2026-03-02"));
    EXPECT_EQ(flags[0].kind, db::BarFlag::Kind::kWick);

    EXPECT_TRUE(
        db::ScanBars("binanceus", "BTC/USDT", types::Timeframe::kMo1, unsorted)
            .empty());
}

class ScopedEnv {
   public:
    ScopedEnv(const char* name, const char* value) : mName(name) {
        if (const char* old = std::getenv(name)) {
            mOld = old;
        }
        Set(value);
    }
    ~ScopedEnv() { Set(mOld ? mOld->c_str() : nullptr); }

    void Set(const char* value) {
        if (value) {
            setenv(mName, value, 1);
        } else {
            unsetenv(mName);
        }
    }

   private:
    const char* mName;
    std::optional<std::string> mOld;
};

TEST(TestDatabaseGuardTest, RefusesADatabaseWithoutTestSuffixUnlessAllowed) {
    ScopedEnv dbname("KESTREL_TEST_DBNAME", "kestrel");
    ScopedEnv allow("KESTREL_TEST_ALLOW_ANY_DB", nullptr);

    auto refused = kestrel::testing::TestConnectionOptions();
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().category, types::ErrorCategory::kInvalidArgument);
    EXPECT_NE(refused.error().message.find("_test"), std::string::npos);

    dbname.Set("kestrel_test");
    auto test_db = kestrel::testing::TestConnectionOptions();
    ASSERT_OK(test_db);
    EXPECT_EQ(test_db->dbname, "kestrel_test");

    dbname.Set("kestrel");
    allow.Set("1");
    auto allowed = kestrel::testing::TestConnectionOptions();
    ASSERT_OK(allowed);
    EXPECT_EQ(allowed->dbname, "kestrel");
}

}  // namespace
