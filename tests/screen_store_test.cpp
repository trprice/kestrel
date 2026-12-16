// Integration tests; run only when KESTREL_TEST_DBNAME is set (see
// bar_store_test.cpp).
#include "kestrel/db/screen_store.hpp"

#include <gtest/gtest.h>

#include <memory>
#include <string>

#include "db_fixture.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;

class ScreenStoreTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        mVenue = kestrel::testing::CurrentTestPrefix("screen");
        auto database = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(database);
        mDatabase = *database;
        Clean();
        mStore = std::make_unique<db::ScreenStore>(mDatabase);
    }

    void TearDown() override {
        if (mDatabase) {
            Clean();
        }
    }

    // Rows go with their screen (ON DELETE CASCADE).
    void Clean() {
        EXPECT_TRUE(
            mDatabase->Query("DELETE FROM screens WHERE venue = $1", {mVenue})
                .has_value());
    }

    db::ScreenRecord Screen() const {
        db::ScreenRecord s;
        s.taken_at = types::FromEpochMillis(1'797'443'100'123);
        s.venue = mVenue;
        s.request = "movers of EQUITY_ALL by VOLUME (frequency 0)";
        s.filters = "min_price=5 order=change";
        s.session_elapsed = 0.5;
        db::ScreenRecordRow kept;
        kept.symbol = "BIG";
        kept.kept = true;
        kept.rank = 1;
        kept.quote_time = types::FromEpochMillis(1'797'443'000'456);
        kept.last = D("60.125");
        kept.bid = D("60.12");
        kept.ask = D("60.13");
        kept.previous_close = D("50");
        kept.open = D("55");
        kept.high_52w = D("61.5");
        kept.volume = 4'000'000;
        kept.avg_volume_10d = 2'000'000;
        kept.change_pct = 20.25;
        kept.gap_pct = 10.0;
        kept.below_high_pct = 1.0 / 3.0;  // not exact in decimal
        kept.spread_bps = 1.6629;
        kept.relative_volume = 2.0;
        kept.pace = 4.0;
        kept.dollar_volume = 120'250'000;
        db::ScreenRecordRow cheap;
        cheap.symbol = "CHEAP";
        cheap.reason = "price under 5 (2)";
        cheap.last = D("2");
        cheap.change_pct = 100.0;
        db::ScreenRecordRow gone;
        gone.symbol = "GONE";
        gone.reason = "no quote";
        s.rows = {gone, kept, cheap};
        return s;
    }

    std::string mVenue;
    std::shared_ptr<db::Database> mDatabase;
    std::unique_ptr<db::ScreenStore> mStore;
};

TEST_F(ScreenStoreTest, AScreenRoundTripsWithEveryRowAndFigure) {
    const auto screen = Screen();
    auto id = mStore->Save(screen);
    ASSERT_OK(id);
    EXPECT_GT(*id, 0);
    auto loaded = mStore->Load(*id);
    ASSERT_OK(loaded);
    ASSERT_TRUE(*loaded);
    const auto& l = **loaded;
    EXPECT_EQ(l.screen_id, *id);
    EXPECT_EQ(l.taken_at, screen.taken_at);
    EXPECT_EQ(l.venue, mVenue);
    EXPECT_EQ(l.request, screen.request);
    EXPECT_EQ(l.filters, screen.filters);
    EXPECT_EQ(l.session_elapsed, 0.5);
    // Kept first by rank, then the dropped by symbol.
    ASSERT_EQ(l.rows.size(), 3u);
    EXPECT_EQ(l.rows[0], screen.rows[1]);
    EXPECT_EQ(l.rows[1], screen.rows[2]);
    EXPECT_EQ(l.rows[2], screen.rows[0]);
}

TEST_F(ScreenStoreTest, AScreenBeforeTheOpenAndWithoutRowsRoundTrips) {
    auto screen = Screen();
    screen.session_elapsed.reset();
    screen.rows.clear();
    auto id = mStore->Save(screen);
    ASSERT_OK(id);
    auto loaded = mStore->Load(*id);
    ASSERT_OK(loaded);
    ASSERT_TRUE(*loaded);
    EXPECT_FALSE((*loaded)->session_elapsed);
    EXPECT_TRUE((*loaded)->rows.empty());
}

TEST_F(ScreenStoreTest, AnUnknownScreenIsNone) {
    auto loaded = mStore->Load(-1);
    ASSERT_OK(loaded);
    EXPECT_FALSE(*loaded);
}

TEST_F(ScreenStoreTest, ABadRowSavesNothingOfTheScreen) {
    auto screen = Screen();
    screen.rows[0].rank = 3;  // a dropped row with a rank: refused
    auto id = mStore->Save(screen);
    EXPECT_FALSE(id);
    auto count = mDatabase->Query(
        "SELECT count(*) FROM screens WHERE venue = $1", {mVenue});
    ASSERT_OK(count);
    EXPECT_EQ((*count)[0][0], std::optional<std::string>("0"));
    // So is a rank of 0.
    screen = Screen();
    screen.rows[1].rank = 0;
    EXPECT_FALSE(mStore->Save(screen));
    // A repeated symbol is refused the same way.
    screen = Screen();
    screen.rows.push_back(screen.rows[1]);
    EXPECT_FALSE(mStore->Save(screen));
    count = mDatabase->Query("SELECT count(*) FROM screens WHERE venue = $1",
                             {mVenue});
    ASSERT_OK(count);
    EXPECT_EQ((*count)[0][0], std::optional<std::string>("0"));
}

}  // namespace
