// Integration tests for db::StrategyStateStore run only when
// KESTREL_TEST_DBNAME is set; ScopedStateStore unit tests run offline.

#include "kestrel/db/strategy_state_store.hpp"

#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>

#include "db_fixture.hpp"
#include "kestrel/strategy/state_store.hpp"

namespace {

using namespace kestrel;

class MemoryStateStore final : public strategy::StateStore {
   public:
    types::Result<std::optional<std::string>> Load(
        const std::string& key) override {
        if (fail_load) {
            return std::unexpected(*fail_load);
        }
        const auto it = entries.find(key);
        if (it == entries.end()) {
            return std::optional<std::string>{};
        }
        return std::optional<std::string>{it->second};
    }
    types::Result<void> Save(const std::string& key,
                             const std::string& value) override {
        if (fail_save) {
            return std::unexpected(*fail_save);
        }
        entries[key] = value;
        return {};
    }
    types::Result<void> Erase(const std::string& key) override {
        if (fail_erase) {
            return std::unexpected(*fail_erase);
        }
        entries.erase(key);
        return {};
    }

    std::map<std::string, std::string> entries;
    std::optional<types::Error> fail_load;
    std::optional<types::Error> fail_save;
    std::optional<types::Error> fail_erase;
};

TEST(ScopedStateStore, RejectsNullInnerStore) {
    EXPECT_THROW(strategy::ScopedStateStore(nullptr, "slot/spy_mr/"),
                 std::invalid_argument);
}

TEST(ScopedStateStore, PrefixesKeysAndComposesWithVenueModeScope) {
    auto raw = std::make_shared<MemoryStateStore>();
    auto venue_mode =
        std::make_shared<strategy::ScopedStateStore>(raw, "schwab/live/");
    strategy::ScopedStateStore slot(venue_mode, "slot/spy_mr/");
    EXPECT_EQ(slot.Prefix(), "slot/spy_mr/");

    auto missing = slot.Load("mean_reversion/SPY");
    ASSERT_OK(missing);
    EXPECT_FALSE(*missing);

    ASSERT_OK(slot.Save("mean_reversion/SPY", R"({"qty":"15"})"));
    ASSERT_EQ(raw->entries.size(), 1u);
    EXPECT_EQ(raw->entries.at("schwab/live/slot/spy_mr/mean_reversion/SPY"),
              R"({"qty":"15"})");

    ASSERT_OK(slot.Save("mean_reversion/SPY", R"({"qty":"10"})"));
    auto loaded = slot.Load("mean_reversion/SPY");
    ASSERT_OK(loaded);
    ASSERT_TRUE(*loaded);
    EXPECT_EQ(**loaded, R"({"qty":"10"})");

    ASSERT_OK(slot.Erase("mean_reversion/SPY"));
    EXPECT_TRUE(raw->entries.empty());
    auto after_erase = slot.Load("mean_reversion/SPY");
    ASSERT_OK(after_erase);
    EXPECT_FALSE(*after_erase);
    ASSERT_OK(slot.Erase("mean_reversion/SPY"));
}

TEST(ScopedStateStore, IsolatesDuplicateStrategyTypesAndSymbolLessKeys) {
    auto raw = std::make_shared<MemoryStateStore>();
    auto base =
        std::make_shared<strategy::ScopedStateStore>(raw, "schwab/live/");
    strategy::ScopedStateStore spy_slot(base, "slot/spy_mr/");
    strategy::ScopedStateStore qqq_slot(base, "slot/qqq_mr/");

    // Legacy single-strategy key in the same base store stays distinct.
    ASSERT_OK(base->Save("mean_reversion/SPY", "legacy"));
    ASSERT_OK(spy_slot.Save("mean_reversion/SPY", "spy-slot"));
    ASSERT_OK(qqq_slot.Save("mean_reversion/QQQ", "qqq-slot"));

    // Identical symbol-less and empty keys across duplicate strategy slots
    // never collide or overwrite one another.
    ASSERT_OK(spy_slot.Save("regime_state", "risk-on"));
    ASSERT_OK(qqq_slot.Save("regime_state", "risk-off"));
    ASSERT_OK(spy_slot.Save("", "spy-root"));
    ASSERT_OK(qqq_slot.Save("", "qqq-root"));

    EXPECT_EQ(raw->entries.at("schwab/live/mean_reversion/SPY"), "legacy");
    EXPECT_EQ(raw->entries.at("schwab/live/slot/spy_mr/mean_reversion/SPY"),
              "spy-slot");
    EXPECT_EQ(raw->entries.at("schwab/live/slot/qqq_mr/mean_reversion/QQQ"),
              "qqq-slot");
    EXPECT_EQ(raw->entries.at("schwab/live/slot/spy_mr/regime_state"),
              "risk-on");
    EXPECT_EQ(raw->entries.at("schwab/live/slot/qqq_mr/regime_state"),
              "risk-off");

    auto qqq_missing = qqq_slot.Load("mean_reversion/SPY");
    ASSERT_OK(qqq_missing);
    EXPECT_FALSE(*qqq_missing);

    auto spy_regime = spy_slot.Load("regime_state");
    auto qqq_regime = qqq_slot.Load("regime_state");
    ASSERT_OK(spy_regime);
    ASSERT_OK(qqq_regime);
    EXPECT_EQ(*spy_regime, std::optional<std::string>("risk-on"));
    EXPECT_EQ(*qqq_regime, std::optional<std::string>("risk-off"));

    auto spy_root = spy_slot.Load("");
    auto qqq_root = qqq_slot.Load("");
    ASSERT_OK(spy_root);
    ASSERT_OK(qqq_root);
    EXPECT_EQ(*spy_root, std::optional<std::string>("spy-root"));
    EXPECT_EQ(*qqq_root, std::optional<std::string>("qqq-root"));

    // Erasing in spy_mr leaves qqq_mr and legacy keys untouched.
    ASSERT_OK(spy_slot.Erase("regime_state"));
    ASSERT_OK(spy_slot.Erase("mean_reversion/SPY"));
    ASSERT_OK(spy_slot.Erase(""));

    auto spy_erased = spy_slot.Load("regime_state");
    ASSERT_OK(spy_erased);
    EXPECT_FALSE(*spy_erased);

    auto qqq_intact = qqq_slot.Load("regime_state");
    ASSERT_OK(qqq_intact);
    EXPECT_EQ(*qqq_intact, std::optional<std::string>("risk-off"));

    auto legacy_intact = base->Load("mean_reversion/SPY");
    ASSERT_OK(legacy_intact);
    EXPECT_EQ(*legacy_intact, std::optional<std::string>("legacy"));
}

TEST(ScopedStateStore, PropagatesInnerLoadSaveAndEraseErrors) {
    auto raw = std::make_shared<MemoryStateStore>();
    strategy::ScopedStateStore slot(raw, "slot/mm/");

    raw->fail_load =
        types::MakeError(types::ErrorCategory::kNetwork, "load failed").error();
    auto load_res = slot.Load("market_maker/ZEC/USDT");
    ASSERT_FALSE(load_res.has_value());
    EXPECT_EQ(load_res.error().category, types::ErrorCategory::kNetwork);
    EXPECT_EQ(load_res.error().message, "load failed");
    raw->fail_load.reset();

    raw->fail_save =
        types::MakeError(types::ErrorCategory::kTimeout, "save failed").error();
    auto save_res = slot.Save("market_maker/ZEC/USDT", "{}");
    ASSERT_FALSE(save_res.has_value());
    EXPECT_EQ(save_res.error().category, types::ErrorCategory::kTimeout);
    EXPECT_EQ(save_res.error().message, "save failed");
    raw->fail_save.reset();

    raw->fail_erase =
        types::MakeError(types::ErrorCategory::kInternal, "erase failed")
            .error();
    auto erase_res = slot.Erase("market_maker/ZEC/USDT");
    ASSERT_FALSE(erase_res.has_value());
    EXPECT_EQ(erase_res.error().category, types::ErrorCategory::kInternal);
    EXPECT_EQ(erase_res.error().message, "erase failed");
}

class StrategyStateStoreTest : public ::testing::Test {
   protected:
    void SetUp() override {
        if (!kestrel::testing::DatabaseConfigured()) {
            GTEST_SKIP() << "KESTREL_TEST_DBNAME not set";
        }
        mPrefix = kestrel::testing::CurrentTestPrefix("state") + "/";
        kScope = mPrefix + "paper/";
        kOtherScope = mPrefix + "live/";
        auto database = kestrel::testing::ConnectTestDatabase();
        ASSERT_OK(database);
        mDatabase = *database;
        Clean();
    }
    void TearDown() override {
        if (mDatabase) {
            Clean();
        }
    }
    void Clean() {
        (void)mDatabase->Query(
            "DELETE FROM strategy_state WHERE starts_with(key, $1)",
            {mPrefix});
    }

    std::string mPrefix;
    std::string kScope;
    std::string kOtherScope;
    std::shared_ptr<db::Database> mDatabase;
};

TEST_F(StrategyStateStoreTest, SavesReplacesLoadsAndErases) {
    db::StrategyStateStore store(mDatabase, kScope);
    auto none = store.Load("market_maker/ZEC/USDT");
    ASSERT_OK(none);
    EXPECT_FALSE(*none);

    ASSERT_OK(store.Save("market_maker/ZEC/USDT", R"({"halted":false})"));
    ASSERT_OK(store.Save("market_maker/ZEC/USDT", R"({"halted":true})"));
    auto loaded = store.Load("market_maker/ZEC/USDT");
    ASSERT_OK(loaded);
    ASSERT_TRUE(*loaded);
    EXPECT_EQ(**loaded, R"({"halted":true})");  // the newest, once

    ASSERT_OK(store.Erase("market_maker/ZEC/USDT"));
    auto erased = store.Load("market_maker/ZEC/USDT");
    ASSERT_OK(erased);
    EXPECT_FALSE(*erased);
    ASSERT_OK(store.Erase("market_maker/ZEC/USDT"));  // nothing to erase
}

TEST_F(StrategyStateStoreTest, ScopesKeepVenuesAndModesApart) {
    db::StrategyStateStore paper(mDatabase, kScope);
    db::StrategyStateStore live(mDatabase, kOtherScope);
    ASSERT_OK(paper.Save("market_maker/ZEC/USDT", "paper"));
    auto loaded = live.Load("market_maker/ZEC/USDT");
    ASSERT_OK(loaded);
    EXPECT_FALSE(*loaded);
}

}  // namespace
