// Integration tests against a real PostgreSQL + TimescaleDB. They run only
// when KESTREL_TEST_DBNAME names a database (host/user/password come from the
// usual PG* variables or KESTREL_TEST_DB{HOST,PORT,USER,PASSWORD}); otherwise
// they skip.

#include "kestrel/db/bar_store.hpp"

#include <cstdlib>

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
        auto options = kestrel::testing::TestConnectionOptions();
        ASSERT_OK(options);
        auto database = db::Database::Connect(*options);
        ASSERT_OK(database);
        mDatabase = std::move(*database);
        ASSERT_OK(mDatabase->Migrate());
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

    static constexpr const char* kVenue = "kestrel-test";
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
          mStore->Any("elsewhere", "BTC/USD", types::Timeframe::kM1)}) {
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

    ASSERT_OK(mStore->SaveFlag(kVenue, "BTC/USD", types::Timeframe::kM1,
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
