#include "kestrel/trading/order_recovery.hpp"

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "error_lines.hpp"

namespace kestrel::trading {
namespace {

using types::ErrorCategory;
using types::MakeError;
using types::OrderStatus;
using types::Result;

OrderStatus Status(const std::string& id) {
    OrderStatus status;
    status.order_id = "venue-" + id;
    status.client_order_id = id;
    return status;
}

// A venue whose orders show up after `shows_after` lookups each.
struct Venue {
    std::map<std::string, int> shows_after;
    std::map<std::string, ErrorCategory> fails;
    std::vector<std::string> asked;
    int pauses = 0;

    Result<OrderStatus> Lookup(const std::string& id) {
        asked.push_back(id);
        if (auto f = fails.find(id); f != fails.end()) {
            return MakeError(f->second, "lookup failed");
        }
        auto it = shows_after.find(id);
        if (it == shows_after.end() || it->second-- > 0) {
            return MakeError(ErrorCategory::kNotFound, "no such order");
        }
        return Status(id);
    }
    PlacedLookup Look(const std::vector<std::string>& ids, int looks = 2) {
        return LookUpPlaced(
            ids, [this](const std::string& id) { return Lookup(id); }, looks,
            [this] { ++pauses; });
    }
};

TEST(LookUpPlaced, FindsAnOrderAtOnceWithoutPausing) {
    Venue venue;
    venue.shows_after["a"] = 0;
    auto looked = venue.Look({"a"});
    ASSERT_TRUE(looked.AllFound());
    EXPECT_EQ(looked.found[0]->order_id, "venue-a");
    EXPECT_FALSE(looked.failure);
    EXPECT_EQ(venue.pauses, 0);
    EXPECT_EQ(venue.asked.size(), 1u);
}

TEST(LookUpPlaced, PausesAndAsksAgainForOneThatShowsLate) {
    Venue venue;
    venue.shows_after["a"] = 1;
    auto looked = venue.Look({"a"});
    ASSERT_TRUE(looked.AllFound());
    EXPECT_EQ(venue.pauses, 1);
    EXPECT_EQ(venue.asked.size(), 2u);
}

TEST(LookUpPlaced, GivesUpAfterTheLastRoundWhenNotFound) {
    Venue venue;
    auto looked = venue.Look({"a"});
    EXPECT_FALSE(looked.found[0]);
    EXPECT_FALSE(looked.failure);  // not found, not failed
    EXPECT_EQ(venue.asked.size(), 2u);
    EXPECT_EQ(venue.pauses, 1);
}

TEST(LookUpPlaced, AsksAgainOnlyForTheLegsStillMissing) {
    Venue venue;
    venue.shows_after["limit"] = 0;
    venue.shows_after["stop"] = 1;
    auto looked = venue.Look({"limit", "stop"});
    ASSERT_TRUE(looked.AllFound());
    EXPECT_EQ(venue.asked, (std::vector<std::string>{"limit", "stop", "stop"}));
}

TEST(LookUpPlaced, StopsAtALookupThatFails) {
    Venue venue;
    venue.fails["limit"] = ErrorCategory::kTimeout;
    venue.shows_after["stop"] = 0;
    auto looked = venue.Look({"limit", "stop"});
    ASSERT_TRUE(looked.failure);
    EXPECT_EQ(looked.failure->category, ErrorCategory::kTimeout);
    EXPECT_FALSE(looked.found[0]);
    EXPECT_FALSE(looked.found[1]);  // not asked after the failure
    EXPECT_EQ(venue.asked, std::vector<std::string>{"limit"});
    EXPECT_EQ(venue.pauses, 0);
}

TEST(LookUpPlaced, KeepsALegFoundBeforeAFailure) {
    Venue venue;
    venue.shows_after["limit"] = 0;
    venue.fails["stop"] = ErrorCategory::kServer;
    auto looked = venue.Look({"limit", "stop"});
    EXPECT_TRUE(looked.found[0]);
    EXPECT_FALSE(looked.found[1]);
    EXPECT_TRUE(looked.failure);
    EXPECT_FALSE(looked.AllFound());
}

TEST(NoteLookup, SaysWhetherTheOrderMayExistOrMayStillAppear) {
    types::Error failed =
        MakeError(ErrorCategory::kTimeout, "timed out").error();
    NoteLookup(failed, "order kst1",
               MakeError(ErrorCategory::kNetwork, "down").error());
    EXPECT_NE(failed.message.find("order kst1 could not be looked up either"),
              std::string::npos);
    EXPECT_NE(failed.message.find("it may exist"), std::string::npos);

    types::Error missing =
        MakeError(ErrorCategory::kTimeout, "timed out").error();
    NoteLookup(missing, "OCO abc", std::nullopt);
    EXPECT_NE(missing.message.find(
                  "OCO abc was not found afterwards, but may still appear"),
              std::string::npos);
}

TEST(OrderVerification, ChecksAcknowledgementAndPlacedOrderFields) {
    types::OrderAcknowledgement ack{"o1", "kst-1", types::OrderState::kNew, {}};
    EXPECT_FALSE(CheckAcknowledgement(ack, "kst-1", true).has_value());

    types::OrderAcknowledgement empty_id = ack;
    empty_id.order_id.clear();
    EXPECT_TRUE(CheckAcknowledgement(empty_id).has_value());

    types::OrderAcknowledgement missing_cid = ack;
    missing_cid.client_order_id.clear();
    EXPECT_FALSE(CheckAcknowledgement(missing_cid, "kst-1", false).has_value());
    EXPECT_TRUE(CheckAcknowledgement(missing_cid, "kst-1", true).has_value());

    types::OrderAcknowledgement wrong_cid = ack;
    wrong_cid.client_order_id = "kst-2";
    EXPECT_TRUE(CheckAcknowledgement(wrong_cid, "kst-1", false).has_value());

    types::OrderRequest ruled;
    ruled.symbol = "BTC/USD";
    ruled.side = types::Side::kBuy;
    ruled.quantity = types::Decimal(15, 3);  // 0.015

    OrderStatus status;
    status.order_id = "101";
    status.client_order_id = "kst-run-1";
    status.symbol = "btc/usd";  // normalizes to BTC/USD
    status.side = types::Side::kBuy;
    status.quantity = types::Decimal(15, 3);
    EXPECT_FALSE(
        CheckPlacedOrder(status, ruled, "kst-run-1", true).has_value());

    OrderStatus wrong_sym = status;
    wrong_sym.symbol = "ETH/USD";
    EXPECT_TRUE(CheckPlacedOrder(wrong_sym, ruled, "kst-run-1").has_value());

    OrderStatus wrong_side = status;
    wrong_side.side = types::Side::kSell;
    EXPECT_TRUE(CheckPlacedOrder(wrong_side, ruled, "kst-run-1").has_value());

    OrderStatus wrong_qty = status;
    wrong_qty.quantity = types::Decimal(20, 3);
    EXPECT_TRUE(CheckPlacedOrder(wrong_qty, ruled, "kst-run-1").has_value());

    const auto err = AckMismatchError("binanceus", "side mismatch");
    EXPECT_TRUE(IsAckMismatch(err));
    EXPECT_FALSE(err.IsTransient());
    EXPECT_TRUE(err.MayHaveTakenEffect());
}

struct SharedFillVenue : TradingVenue {
    bool shared = true;
    std::string prefix = "kst-tag1-";
    std::map<std::string, Result<OrderStatus>> orders;
    int get_order_calls = 0;

    std::string_view Name() const override { return "shared-test"; }
    bool HasSharedAccountFills() const override { return shared; }
    std::string ClientOrderIdPrefix() const override { return prefix; }

    Result<types::OrderAcknowledgement> PlaceOrder(
        const types::OrderRequest&) override {
        return MakeError(ErrorCategory::kNotImplemented, "unused");
    }
    Result<CancelOutcome> CancelOrder(const std::string&) override {
        return MakeError(ErrorCategory::kNotImplemented, "unused");
    }
    Result<std::vector<std::string>> CancelAll() override {
        return std::vector<std::string>{};
    }
    Result<std::vector<OrderStatus>> GetOpenOrders() override {
        return std::vector<OrderStatus>{};
    }
    Result<OrderStatus> GetOrder(const std::string& id) override {
        ++get_order_calls;
        if (auto it = orders.find(id); it != orders.end()) {
            return it->second;
        }
        return MakeError(ErrorCategory::kNotFound, "not found");
    }
    Result<OrderStatus> GetOrder(std::string_view symbol,
                                 std::string_view id) override {
        const std::string scoped =
            std::string(symbol) + ":" + std::string(id);
        if (auto it = orders.find(scoped); it != orders.end()) {
            ++get_order_calls;
            return it->second;
        }
        return GetOrder(std::string(id));
    }
    Result<std::vector<types::Fill>> GetFills(types::Timestamp) override {
        return std::vector<types::Fill>{};
    }
    Result<std::vector<types::Position>> GetPositions() override {
        return std::vector<types::Position>{};
    }
    Result<std::vector<types::Balance>> GetBalances() override {
        return std::vector<types::Balance>{};
    }
};

TEST(OwnedOrdersTest, ClassifiesRememberedPrefixForeignAndTransientLookups) {
    SharedFillVenue venue;
    OwnedOrders owned;
    owned.RememberOrder("placed-1");
    owned.RememberClientId("custom-cid");

    types::Fill f;
    f.fill_id = "f1";
    f.order_id = "placed-1";
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, 0);

    // Fill carrying this run's client_order_id prefix needs no GetOrder call.
    f.order_id = "unseen-own";
    f.client_order_id = "kst-tag1-42";
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, 0);
    EXPECT_TRUE(owned.KnowsOrder("unseen-own"));

    // Unknown order_id with transient GetOrder failure returns kUnverified and
    // is NOT cached as foreign, so the next poll retries and succeeds.
    f.order_id = "timeout-placed";
    f.client_order_id.clear();
    venue.orders["timeout-placed"] =
        MakeError(ErrorCategory::kNetwork, "connection reset");
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kUnverified);
    EXPECT_EQ(venue.get_order_calls, 1);

    OrderStatus recovered;
    recovered.order_id = "timeout-placed";
    recovered.client_order_id = "kst-tag1-99";
    venue.orders["timeout-placed"] = recovered;
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, 2);
    // Subsequent fills on the same order use the cache without GetOrder.
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, 2);

    // Order from another run (different tag) is cached as kForeign after one
    // GetOrder lookup.
    OrderStatus other_run;
    other_run.order_id = "other-77";
    other_run.client_order_id = "kst-other-1";
    venue.orders["other-77"] = other_run;
    f.order_id = "other-77";
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kForeign);
    EXPECT_EQ(venue.get_order_calls, 3);
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kForeign);
    EXPECT_EQ(venue.get_order_calls, 3);

    // Foreign fill warning deduplication.
    EXPECT_TRUE(owned.NoteForeignFillWarned("foreign-fill-1"));
    EXPECT_FALSE(owned.NoteForeignFillWarned("foreign-fill-1"));

    // Cross-symbol order_id isolation (Binance.US orderIds are per-symbol):
    // owning BTC/USD order "100" never misclassifies a manual ETH/USD fill
    // that also happens to carry order_id "100".
    owned.RememberOrder("100", "BTC/USD");
    OrderStatus manual_eth;
    manual_eth.order_id = "100";
    manual_eth.symbol = "ETH/USD";
    venue.orders["ETH/USD:100"] = manual_eth;

    types::Fill btc_fill;
    btc_fill.fill_id = "f-btc";
    btc_fill.symbol = "BTC/USD";
    btc_fill.order_id = "100";
    EXPECT_EQ(owned.Classify(btc_fill, venue).ownership, FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, 3);

    types::Fill eth_fill;
    eth_fill.fill_id = "f-eth";
    eth_fill.symbol = "ETH/USD";
    eth_fill.order_id = "100";
    EXPECT_EQ(owned.Classify(eth_fill, venue).ownership,
              FillOwnership::kForeign);
    EXPECT_EQ(venue.get_order_calls, 4);

    // Paper / non-shared venues treat all fills as owned without GetOrder.
    venue.shared = false;
    f.order_id = "anything";
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, 4);
}

TEST(OwnedOrdersTest,
     SupportsRunScopedPrefixAndBoundedSetEraseRemovesDequeKey) {
    // 1. Run-scoped prefix ("kst-<run_id>-<tag4>-") matches via starts_with
    // without matching other tags or longer run IDs.
    SharedFillVenue venue;
    venue.prefix = "kst-42-ab12-";
    OwnedOrders owned;

    types::Fill own_fill;
    own_fill.fill_id = "f-own";
    own_fill.symbol = "BTC/USD";
    own_fill.order_id = "201";
    own_fill.client_order_id = "kst-42-ab12-7";
    EXPECT_EQ(owned.Classify(own_fill, venue).ownership, FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, 0);

    OrderStatus diff_tag;
    diff_tag.order_id = "202";
    diff_tag.symbol = "BTC/USD";
    diff_tag.client_order_id = "kst-42-cd34-7";
    venue.orders["BTC/USD:202"] = diff_tag;
    types::Fill foreign1 = own_fill;
    foreign1.fill_id = "f-for1";
    foreign1.order_id = "202";
    foreign1.client_order_id.clear();
    EXPECT_EQ(owned.Classify(foreign1, venue).ownership,
              FillOwnership::kForeign);

    OrderStatus diff_run;
    diff_run.order_id = "203";
    diff_run.symbol = "BTC/USD";
    diff_run.client_order_id = "kst-420-ab12-1";
    venue.orders["BTC/USD:203"] = diff_run;
    types::Fill foreign2 = foreign1;
    foreign2.fill_id = "f-for2";
    foreign2.order_id = "203";
    EXPECT_EQ(owned.Classify(foreign2, venue).ownership,
              FillOwnership::kForeign);

    // 2. BoundedSet::Erase removes the key from the FIFO deque too, so a
    // re-inserted key is NOT prematurely evicted by a stale front entry when
    // the set reaches capacity and evicts its oldest element.
    OwnedOrders::BoundedSet set(3);
    EXPECT_TRUE(set.Insert("reused"));
    EXPECT_TRUE(set.Insert("oldest-remaining"));
    set.Erase("reused");
    EXPECT_FALSE(set.Contains("reused"));
    EXPECT_EQ(set.order.size(), 1u);

    EXPECT_TRUE(set.Insert("reused"));
    EXPECT_TRUE(set.Insert("third"));
    EXPECT_EQ(set.items.size(), 3u);
    EXPECT_EQ(set.order.size(), 3u);
    EXPECT_TRUE(set.Contains("reused"));

    // Inserting a 4th item evicts "oldest-remaining", while "reused" survives!
    EXPECT_TRUE(set.Insert("fourth"));
    EXPECT_EQ(set.items.size(), 3u);
    EXPECT_EQ(set.order.size(), 3u);
    EXPECT_FALSE(set.Contains("oldest-remaining"));
    EXPECT_TRUE(set.Contains("reused"));
    EXPECT_TRUE(set.Contains("third"));
    EXPECT_TRUE(set.Contains("fourth"));

    // 3. BadFillTracker logs an error and raises util::Notice once per fill ID.
    kestrel::testing::ErrorLines errors;
    kestrel::testing::Notices notices;
    BadFillTracker bad_fills;
    EXPECT_TRUE(
        bad_fills.ReportOnce("binanceus", "ZECUSDT:9", "ZEC/USDT", "qty 0"));
    EXPECT_FALSE(
        bad_fills.ReportOnce("binanceus", "ZECUSDT:9", "ZEC/USDT", "qty 0"));
    EXPECT_EQ(errors.Count("ZECUSDT:9"), 1u);
    EXPECT_EQ(notices.Count("ZECUSDT:9"), 1u);
}

}  // namespace
}  // namespace kestrel::trading
