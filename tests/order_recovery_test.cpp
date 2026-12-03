#include "kestrel/trading/order_recovery.hpp"

#include <gtest/gtest.h>

#include <filesystem>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "binanceus_trading_test_support.hpp"
#include "error_lines.hpp"
#include "kestrel/data/schwab_auth.hpp"
#include "kestrel/trading/binanceus_trading_venue.hpp"
#include "kestrel/trading/kraken_trading_venue.hpp"
#include "kestrel/trading/schwab_trading_venue.hpp"
#include "test_helpers.hpp"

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

TEST(OwnedOrdersTest,
     ClaimsEmptyClientIdSchwabOrdersOneForOneFromPendingPlacement) {
    struct ClaimRecordingVenue : SharedFillVenue {
        std::vector<std::tuple<std::string, std::string, std::string>> claimed;
        void ClaimPendingOrder(const std::string& order_id,
                               const std::string& client_order_id,
                               const std::string& oco_id) override {
            claimed.emplace_back(order_id, client_order_id, oco_id);
        }
    };

    ClaimRecordingVenue venue;
    venue.prefix.clear();  // Schwab has no client_order_id prefix
    OwnedOrders owned;

    const types::Timestamp t0 = types::FromEpochSeconds(100000);
    types::OrderRequest req;
    req.symbol = "AAPL";
    req.side = types::Side::kBuy;
    req.type = types::OrderType::kMarket;
    req.quantity = types::Decimal::FromInt(10);

    PendingPlacement pending = BuildPendingPlacement(req, t0);
    pending.known_before.insert("pre-existing");
    const std::uint64_t pid = owned.RememberPending(pending);
    EXPECT_GT(pid, 0u);
    EXPECT_FALSE(owned.HasClaimedPlacement(pid));

    auto make_status = [&](const std::string& oid, types::Decimal qty,
                           types::Timestamp created,
                           types::Side side = types::Side::kBuy) {
        OrderStatus st;
        st.order_id = oid;
        st.symbol = "AAPL";
        st.side = side;
        st.type = types::OrderType::kMarket;
        st.time_in_force = types::TimeInForce::kDay;  // Schwab market DAY TIF
        st.quantity = qty;
        st.filled_quantity = qty;
        st.state = types::OrderState::kFilled;
        st.created_time = created;
        return st;
    };

    auto make_fill = [&](const std::string& fid, const std::string& oid) {
        types::Fill f;
        f.fill_id = fid;
        f.order_id = oid;
        f.symbol = "AAPL";
        f.side = types::Side::kBuy;
        f.quantity = types::Decimal::FromInt(10);
        f.price = types::Decimal::FromInt(200);
        f.time = t0 + std::chrono::seconds(20);
        return f;
    };

    // 1. Orders in known_before, older than kPendingClockSkew, or with wrong
    // quantity/side are NOT claimed and are marked foreign.
    venue.orders["AAPL:pre-existing"] =
        make_status("pre-existing", types::Decimal::FromInt(10), t0);
    EXPECT_EQ(
        owned.Classify(make_fill("f-pre", "pre-existing"), venue).ownership,
        FillOwnership::kForeign);

    venue.orders["AAPL:too-old"] = make_status(
        "too-old", types::Decimal::FromInt(10), t0 - std::chrono::seconds(61));
    EXPECT_EQ(owned.Classify(make_fill("f-old", "too-old"), venue).ownership,
              FillOwnership::kForeign);

    // Created well after the placement (past kPendingMatchWindow), or with
    // no creation time at all: a later manual order of the same size, not
    // the unanswered one, so not claimed.
    venue.orders["AAPL:too-late"] =
        make_status("too-late", types::Decimal::FromInt(10),
                    t0 + kPendingMatchWindow + std::chrono::seconds(1));
    EXPECT_EQ(owned.Classify(make_fill("f-late", "too-late"), venue).ownership,
              FillOwnership::kForeign);
    venue.orders["AAPL:no-time"] =
        make_status("no-time", types::Decimal::FromInt(10), types::Timestamp{});
    EXPECT_EQ(owned.Classify(make_fill("f-nt", "no-time"), venue).ownership,
              FillOwnership::kForeign);

    venue.orders["AAPL:wrong-qty"] =
        make_status("wrong-qty", types::Decimal::FromInt(5), t0);
    EXPECT_EQ(owned.Classify(make_fill("f-qty", "wrong-qty"), venue).ownership,
              FillOwnership::kForeign);
    EXPECT_FALSE(owned.HasClaimedPlacement(pid));
    EXPECT_TRUE(venue.claimed.empty());

    // 2. Matching Schwab order within clock-skew window (even arriving well
    // after any poll grace period!) claims the pending slot 1-for-1 and
    // notifies the venue via ClaimPendingOrder.
    venue.orders["AAPL:schwab-900"] =
        make_status("schwab-900", types::Decimal::FromInt(10),
                    t0 - std::chrono::seconds(5));
    const int calls_before = venue.get_order_calls;
    EXPECT_EQ(
        owned.Classify(make_fill("f-900-a", "schwab-900"), venue).ownership,
        FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, calls_before + 1);
    EXPECT_TRUE(owned.HasClaimedPlacement(pid));
    ASSERT_EQ(venue.claimed.size(), 1u);
    EXPECT_EQ(std::get<0>(venue.claimed[0]), "schwab-900");

    auto claimed_info = owned.FindClaimedByOrder("schwab-900", "AAPL");
    ASSERT_TRUE(claimed_info.has_value());
    EXPECT_EQ(claimed_info->placement_id, pid);
    EXPECT_EQ(claimed_info->leg_index, 0u);
    EXPECT_EQ(claimed_info->request.quantity, types::Decimal::FromInt(10));

    // Second fill leg of the SAME order uses mOwned cache without GetOrder.
    EXPECT_EQ(
        owned.Classify(make_fill("f-900-b", "schwab-900"), venue).ownership,
        FillOwnership::kOwned);
    EXPECT_EQ(venue.get_order_calls, calls_before + 1);

    // 3. Another identical manual order arriving AFTER the single pending slot
    // was consumed is classified as foreign (strict 1-for-1 consumption).
    venue.orders["AAPL:schwab-901"] =
        make_status("schwab-901", types::Decimal::FromInt(10), t0);
    EXPECT_EQ(
        owned.Classify(make_fill("f-901", "schwab-901"), venue).ownership,
        FillOwnership::kForeign);
    EXPECT_EQ(venue.claimed.size(), 1u);

    // 4. OCO PendingPlacement claims limit and stop legs independently.
    types::OcoRequest oco;
    oco.symbol = "AAPL";
    oco.side = types::Side::kSell;
    oco.quantity = types::Decimal::FromInt(10);
    oco.limit_price = types::Decimal::FromInt(220);
    oco.stop_price = types::Decimal::FromInt(190);
    PendingPlacement pend_oco = BuildPendingOcoPlacement(oco, t0);
    const std::uint64_t oco_pid = owned.RememberPending(pend_oco);

    OrderStatus stop_leg;
    stop_leg.order_id = "oco-stop-1";
    stop_leg.oco_id = "parent-77";
    stop_leg.symbol = "AAPL";
    stop_leg.side = types::Side::kSell;
    stop_leg.type = types::OrderType::kStop;
    stop_leg.time_in_force = types::TimeInForce::kGtc;
    stop_leg.quantity = types::Decimal::FromInt(10);
    stop_leg.stop_price = types::Decimal::FromInt(190);
    stop_leg.created_time = t0;
    auto claimed_leg = owned.TryClaimStatus(stop_leg, venue);
    ASSERT_TRUE(claimed_leg.has_value());
    EXPECT_EQ(claimed_leg->placement_id, oco_pid);
    EXPECT_EQ(claimed_leg->leg_index, 1u);
    ASSERT_EQ(venue.claimed.size(), 2u);
    EXPECT_EQ(std::get<0>(venue.claimed[1]), "oco-stop-1");
    EXPECT_EQ(std::get<2>(venue.claimed[1]), "parent-77");
}

TEST(OwnedOrdersTest, DropsUnclaimedPendingSlotsAfterTheirLifetime) {
    SharedFillVenue venue;
    venue.prefix.clear();  // Schwab: no client order IDs
    OwnedOrders owned;
    const types::Timestamp t0 = types::FromEpochSeconds(100000);
    types::OrderRequest req;
    req.symbol = "AAPL";
    req.side = types::Side::kBuy;
    req.type = types::OrderType::kMarket;
    req.quantity = types::Decimal::FromInt(10);
    PendingPlacement old_one = BuildPendingPlacement(req, t0);
    owned.RememberPending(old_one);

    // A placement a day and more later drops the old, unclaimed slot, so an
    // order created just after the old placement no longer finds it.
    types::OrderRequest other = req;
    other.symbol = "MSFT";
    PendingPlacement new_one = BuildPendingPlacement(
        other, t0 + kPendingSlotLifetime + std::chrono::seconds(1));
    owned.RememberPending(new_one);

    OrderStatus st;
    st.order_id = "late-match";
    st.symbol = "AAPL";
    st.side = types::Side::kBuy;
    st.type = types::OrderType::kMarket;
    st.time_in_force = types::TimeInForce::kDay;
    st.quantity = types::Decimal::FromInt(10);
    st.filled_quantity = st.quantity;
    st.state = types::OrderState::kFilled;
    st.created_time = t0 + std::chrono::seconds(5);
    venue.orders["AAPL:late-match"] = st;
    types::Fill f;
    f.fill_id = "f-late-match";
    f.order_id = "late-match";
    f.symbol = "AAPL";
    f.side = types::Side::kBuy;
    f.quantity = types::Decimal::FromInt(10);
    f.price = types::Decimal::FromInt(200);
    f.time = t0 + kPendingSlotLifetime + std::chrono::seconds(2);
    EXPECT_EQ(owned.Classify(f, venue).ownership, FillOwnership::kForeign);
}

TEST(VenuePendingLookupTest,
     RecoversBinanceKrakenAndSchwabUnansweredPlacementsWithoutClockSkewTrap) {
    using kestrel::testing::D;
    using kestrel::testing::RoutedHttp;

    class RulesData : public data::DataSource {
       public:
        std::string_view Name() const override { return "rules"; }
        Result<std::vector<types::Bar>> GetBars(const types::Symbol&,
                                                types::Timeframe,
                                                types::Timestamp,
                                                types::Timestamp) override {
            return std::vector<types::Bar>{};
        }
        Result<std::unique_ptr<data::Subscription>> StreamQuotes(
            const std::vector<types::Symbol>&, data::QuoteCallback) override {
            return std::unique_ptr<data::Subscription>{};
        }
        Result<types::SymbolInfo> GetSymbolInfo(
            const types::Symbol& sym) override {
            if (sym == "NOPE") {
                return MakeError(ErrorCategory::kNetwork, "symbol info down");
            }
            return types::SymbolInfo{sym, D("0.01"), D("0.001"), D("0.001"),
                                     D("0")};
        }
    };
    auto rules = std::make_shared<RulesData>();

    // 1. KrakenTradingVenue: generated cl_ord_id keeps
    // caller_supplied_client_id false so ClosedOrders matches even when
    // Kraken's opentm is 30 s behind local clock, whereas caller-supplied IDs
    // still enforce kClosedLookupSlack.
    {
        constexpr const char* kSecret =
            "kQH5HW/8p1uGOVjbgWA7FunAmGO8lsSUXNsu3eow76sz84Q18fWxnyRzBHCd3pd5n"
            "E9qa99HAZtuZuj6F1huXg==";
        auto http = std::make_shared<RoutedHttp>();
        const types::Timestamp local_now = types::FromEpochSeconds(1700000100);
        KrakenTradingVenue::Options kopts;
        kopts.clock = [=] { return local_now; };
        kopts.sleeper = [](std::chrono::milliseconds) {};
        kopts.counter_per_second = 1000;
        kopts.counter_burst = 1000;
        kopts.orders_per_second = 1000;
        kopts.order_burst = 1000;
        KrakenTradingVenue kraken({"key", kSecret}, rules, {"BTC/USD"}, http,
                                  kopts);

        // Pre-send failure (GetSymbolInfo fails with kNetwork) must NOT publish
        // a PendingPlacement!
        types::OrderRequest bad_req;
        bad_req.symbol = "NOPE";
        bad_req.side = types::Side::kBuy;
        bad_req.type = types::OrderType::kMarket;
        bad_req.quantity = D("0.1");
        ASSERT_FALSE(kraken.PlaceOrder(bad_req));
        EXPECT_FALSE(kraken.LastPendingPlacement().has_value());

        // AddOrder times out and initial OpenOrders/ClosedOrders x2 find
        // nothing.
        http->PushError(
            "/0/private/AddOrder",
            MakeError(ErrorCategory::kTimeout, "timed out").error());
        for (int i = 0; i < 2; ++i) {
            http->Push("/0/private/OpenOrders",
                       R"({"error":[],"result":{"open":{}}})");
            http->Push("/0/private/ClosedOrders",
                       R"({"error":[],"result":{"closed":{}}})");
        }
        types::OrderRequest gen_req;
        gen_req.symbol = "BTC/USD";
        gen_req.side = types::Side::kBuy;
        gen_req.type = types::OrderType::kMarket;
        gen_req.quantity = D("0.1");
        ASSERT_FALSE(kraken.PlaceOrder(gen_req));

        auto pending = kraken.LastPendingPlacement();
        ASSERT_TRUE(pending.has_value());
        ASSERT_EQ(pending->legs.size(), 1u);
        EXPECT_FALSE(pending->legs[0].caller_client_id);
        const std::string cid = pending->legs[0].client_order_id;
        EXPECT_FALSE(cid.empty());

        // Later poll: ClosedOrders reports opentm = local_now - 10m (well past
        // the 5m kClosedLookupSlack) -> still recovered because ID was minted
        // by KrakenTradingVenue!
        http->Push("/0/private/OpenOrders",
                   R"({"error":[],"result":{"open":{}}})");
        http->Push("/0/private/ClosedOrders",
                   "{\"error\":[],\"result\":{\"closed\":{\"O-KRK-1\":{"
                   "\"status\":\"closed\",\"opentm\":1699999500,"
                   "\"closetm\":1699999501,\"cl_ord_id\":\"" +
                       cid +
                       "\",\"descr\":{\"pair\":\"XBTUSD\",\"type\":\"buy\","
                       "\"ordertype\":\"market\",\"price\":\"0\"},"
                       "\"vol\":\"0.1\",\"vol_exec\":\"0.1\","
                       "\"price\":\"35000\"}}}}");
        auto recovered = kraken.LookupPendingPlacement(*pending);
        ASSERT_OK(recovered);
        ASSERT_EQ(recovered->found.size(), 1u);
        EXPECT_EQ(recovered->found[0].order_id, "O-KRK-1");
        EXPECT_EQ(recovered->found[0].state, types::OrderState::kFilled);

        // Caller-supplied client_order_id with stale opentm (local_now - 10m)
        // IS filtered out by kClosedLookupSlack (5m).
        PendingPlacement caller_pend = *pending;
        caller_pend.legs[0].client_order_id = "my-custom-id";
        caller_pend.legs[0].caller_client_id = true;
        http->Push("/0/private/OpenOrders",
                   R"({"error":[],"result":{"open":{}}})");
        http->Push("/0/private/ClosedOrders",
                   R"({"error":[],"result":{"closed":{"O-OLD":{
                       "status":"closed","opentm":1699999500,
                       "closetm":1699999501,"cl_ord_id":"my-custom-id",
                       "descr":{"pair":"XBTUSD","type":"buy",
                                "ordertype":"market","price":"0"},
                       "vol":"0.1","vol_exec":"0.1","price":"35000"
                   }}}})");
        auto stale_res = kraken.LookupPendingPlacement(caller_pend);
        ASSERT_OK(stale_res);
        EXPECT_TRUE(stale_res->found.empty());
    }

    // 2. BinanceUSTradingVenue: unanswered PlaceOrder publishes minted client
    // order ID and LookupPendingPlacement recovers it on poll.
    {
        auto http = std::make_shared<RoutedHttp>();
        http->Push("/api/v3/time", R"({"serverTime":1700000000000})");
        BinanceUSApi::Options bopts;
        bopts.clock = [] { return types::FromEpochMillis(1700000000000); };
        bopts.sleeper = [](std::chrono::milliseconds) {};
        bopts.weight_per_second = 100000;
        bopts.weight_burst = 100000;
        bopts.orders_per_second = 100000;
        bopts.order_burst = 100000;
        BinanceUSTradingVenue binance({"key", "secret"}, rules, {"BTC/USD"},
                                      http, bopts);

        http->PushError(
            "/api/v3/order",
            MakeError(ErrorCategory::kTimeout, "timed out").error());
        http->PushStatus("/api/v3/order", 400,
                         R"({"code":-2013,"msg":"Order does not exist."})");
        http->PushStatus("/api/v3/order", 400,
                         R"({"code":-2013,"msg":"Order does not exist."})");

        types::OrderRequest req;
        req.symbol = "BTC/USD";
        req.side = types::Side::kBuy;
        req.type = types::OrderType::kLimit;
        req.quantity = D("0.5");
        req.limit_price = D("35000");
        ASSERT_FALSE(binance.PlaceOrder(req));

        auto pending = binance.LastPendingPlacement();
        ASSERT_TRUE(pending.has_value());
        ASSERT_EQ(pending->legs.size(), 1u);
        const std::string cid = pending->legs[0].client_order_id;
        EXPECT_FALSE(cid.empty());

        http->Push("/api/v3/order",
                   "{\"symbol\":\"BTCUSD\",\"orderId\":555,"
                   "\"clientOrderId\":\"" +
                       cid +
                       "\",\"price\":\"35000.00\",\"origQty\":\"0.500\","
                       "\"executedQty\":\"0.000\","
                       "\"cummulativeQuoteQty\":\"0\","
                       "\"status\":\"NEW\",\"timeInForce\":\"GTC\","
                       "\"type\":\"LIMIT\",\"side\":\"BUY\","
                       "\"stopPrice\":\"0.00\",\"time\":1700000000000,"
                       "\"updateTime\":1700000000000}");
        auto found = binance.LookupPendingPlacement(*pending);
        ASSERT_OK(found);
        ASSERT_EQ(found->found.size(), 1u);
        EXPECT_EQ(found->found[0].order_id, "555");
        EXPECT_EQ(found->found[0].client_order_id, cid);
    }

    // 3. SchwabTradingVenue: unanswered PlaceOrder publishes conformed request
    // and known_before IDs; LookupPendingPlacement matches without sleeping.
    {
        const auto dir = std::filesystem::temp_directory_path() /
                         "kestrel-order-rec-schwab-test";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const config::SchwabTokenStore store(dir / "tokens.json");
        const auto t_now = *types::ParseIso8601("2026-11-05T15:00:00Z");
        const auto wall_now = types::Now();
        ASSERT_OK(store.Save({"acc", "ref", wall_now + std::chrono::hours(1),
                              wall_now + std::chrono::hours(72)}));

        auto http = std::make_shared<RoutedHttp>();
        auto auth = std::make_shared<data::SchwabAuth>(
            config::SchwabCredentials{"k", "s"}, store,
            std::make_shared<RoutedHttp>(), "https://127.0.0.1:8182");
        ASSERT_OK(auth->Load());

        SchwabTradingVenue::Options sopts;
        sopts.base_url = "https://api.test/trader/v1";
        sopts.symbols = {"AAPL"};
        sopts.orders_per_second = 1000;
        sopts.order_burst = 1000;
        sopts.clock = [=] { return t_now; };
        int sleeps = 0;
        sopts.sleeper = [&](std::chrono::milliseconds) { ++sleeps; };
        auto equity_rules = std::make_shared<RulesData>();
        SchwabTradingVenue schwab(
            std::make_shared<data::SchwabApi>(
                auth, http, data::SchwabApi::Options{1000, 1000}),
            equity_rules, sopts);

        http->Push("/trader/v1/accounts/accountNumbers",
                   R"([{"accountNumber":"1","hashValue":"H1"}])");
        // POST /orders fails with timeout, initial 2 recovery GETs return [].
        http->PushError("/trader/v1/accounts/H1/orders",
                        MakeError(ErrorCategory::kTimeout, "timeout").error());
        http->Push("/trader/v1/accounts/H1/orders", "[]");
        http->Push("/trader/v1/accounts/H1/orders", "[]");

        types::OrderRequest req;
        req.symbol = "AAPL";
        req.side = types::Side::kBuy;
        req.type = types::OrderType::kMarket;
        req.quantity = D("10");
        ASSERT_FALSE(schwab.PlaceOrder(req));
        EXPECT_EQ(sleeps, 1);  // initial RecoverPlacedOrder slept once

        auto pending = schwab.LastPendingPlacement();
        ASSERT_TRUE(pending.has_value());
        sleeps = 0;

        http->Push("/trader/v1/accounts/H1/orders", R"([{
            "orderId": 8801,
            "status": "WORKING",
            "orderType": "MARKET",
            "duration": "DAY",
            "quantity": 10,
            "filledQuantity": 0,
            "enteredTime": "2026-11-05T15:00:01+0000",
            "orderLegCollection": [{
                "instruction": "BUY",
                "quantity": 10,
                "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
            }]
        }])");
        auto found = schwab.LookupPendingPlacement(*pending);
        ASSERT_OK(found);
        EXPECT_EQ(sleeps, 0);  // single-pass poll lookup never sleeps!
        ASSERT_EQ(found->found.size(), 1u);
        EXPECT_EQ(found->found[0].order_id, "8801");
        std::filesystem::remove_all(dir);
    }

    // 4. SchwabTradingVenue::PlaceOco: if RecoverPlacedOco hits kRateLimit
    // (HTTP 429) after a POST timeout OR after HTTP 201 Created, PlaceOco must
    // still record LastPendingPlacement and return MayHaveTakenEffect() == true
    // so Runner/RiskGatedVenue/Breakout hold and recover the live OCO!
    {
        using kestrel::testing::D;
        const auto dir = std::filesystem::temp_directory_path() /
                         "kestrel-order-rec-schwab-oco-rl-test";
        std::filesystem::remove_all(dir);
        std::filesystem::create_directories(dir);
        const config::SchwabTokenStore store(dir / "tokens.json");
        const auto t_now = *types::ParseIso8601("2026-11-05T15:00:00Z");
        const auto wall_now = types::Now();
        ASSERT_OK(store.Save({"acc", "ref", wall_now + std::chrono::hours(1),
                              wall_now + std::chrono::hours(72)}));

        class CallbackHttp : public net::HttpClient {
           public:
            std::function<types::Result<net::HttpResponse>(
                const net::HttpRequest&)>
                fn;
            types::Result<net::HttpResponse> Send(
                const net::HttpRequest& r) override {
                return fn(r);
            }
        };
        auto http = std::make_shared<CallbackHttp>();
        auto auth = std::make_shared<data::SchwabAuth>(
            config::SchwabCredentials{"k", "s"}, store,
            std::make_shared<CallbackHttp>(), "https://127.0.0.1:8182");
        ASSERT_OK(auth->Load());

        SchwabTradingVenue::Options sopts;
        sopts.base_url = "https://api.test/trader/v1";
        sopts.symbols = {"AAPL"};
        sopts.orders_per_second = 1000;
        sopts.order_burst = 1000;
        sopts.clock = [=] { return t_now; };
        sopts.sleeper = [](std::chrono::milliseconds) {};
        auto equity_rules = std::make_shared<RulesData>();
        SchwabTradingVenue schwab(
            std::make_shared<data::SchwabApi>(
                auth, http, data::SchwabApi::Options{1000, 1000}),
            equity_rules, sopts);

        types::OcoRequest oco;
        oco.symbol = "AAPL";
        oco.side = types::Side::kSell;
        oco.quantity = D("10");
        oco.limit_price = D("150");
        oco.stop_price = D("130");

        // (a) POST /orders times out and GET /orders returns 429 rate limit.
        http->fn = [](const net::HttpRequest& r)
            -> types::Result<net::HttpResponse> {
            if (r.url.ends_with("/accounts/accountNumbers")) {
                return net::HttpResponse{
                    200, R"([{"accountNumber":"1","hashValue":"H1"}])", {}};
            }
            if (r.method == net::HttpMethod::kPost) {
                return MakeError(ErrorCategory::kTimeout, "post timed out");
            }
            return std::unexpected(net::ErrorFromHttpStatus(
                net::HttpResponse{429, R"({"message":"Too Many Requests"})",
                                  {}}));
        };
        auto res_a = schwab.PlaceOco(oco);
        ASSERT_FALSE(res_a);
        EXPECT_TRUE(res_a.error().MayHaveTakenEffect());
        ASSERT_TRUE(schwab.LastPendingPlacement().has_value());
        EXPECT_TRUE(schwab.LastPendingPlacement()->is_oco);

        // (b) POST /orders succeeds (201 + Location parent 8800), and both
        // GET /orders/8800 and RecoverPlacedOco GET /orders hit 429 rate limit.
        http->fn = [](const net::HttpRequest& r)
            -> types::Result<net::HttpResponse> {
            if (r.method == net::HttpMethod::kPost) {
                return net::HttpResponse{
                    201,
                    "",
                    {{"Location",
                      "https://api.test/trader/v1/accounts/H1/orders/8800"}}};
            }
            return std::unexpected(net::ErrorFromHttpStatus(
                net::HttpResponse{429, R"({"message":"Too Many Requests"})",
                                  {}}));
        };
        auto res_b = schwab.PlaceOco(oco);
        ASSERT_FALSE(res_b);
        EXPECT_TRUE(res_b.error().MayHaveTakenEffect());
        auto pending_b = schwab.LastPendingPlacement();
        ASSERT_TRUE(pending_b.has_value());
        EXPECT_TRUE(pending_b->is_oco);
        EXPECT_EQ(pending_b->expected_parent_id, "8800");

        // Once the rate limit clears, LookupPendingPlacement recovers 8801/8802
        // under parent 8800!
        http->fn = [](const net::HttpRequest&)
            -> types::Result<net::HttpResponse> {
            return net::HttpResponse{200, R"([{
                "orderId": 8800,
                "orderStrategyType": "OCO",
                "status": "WORKING",
                "childOrderStrategies": [
                  {
                    "orderId": 8801,
                    "orderStrategyType": "SINGLE",
                    "orderType": "LIMIT",
                    "duration": "GOOD_TILL_CANCEL",
                    "status": "WORKING",
                    "quantity": 10,
                    "filledQuantity": 0,
                    "price": 150,
                    "enteredTime": "2026-11-05T15:00:01+0000",
                    "orderLegCollection": [{
                      "instruction": "SELL",
                      "quantity": 10,
                      "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
                    }]
                  },
                  {
                    "orderId": 8802,
                    "orderStrategyType": "SINGLE",
                    "orderType": "STOP",
                    "duration": "GOOD_TILL_CANCEL",
                    "status": "AWAITING_STOP_CONDITION",
                    "quantity": 10,
                    "filledQuantity": 0,
                    "stopPrice": 130,
                    "enteredTime": "2026-11-05T15:00:01+0000",
                    "orderLegCollection": [{
                      "instruction": "SELL",
                      "quantity": 10,
                      "instrument": {"symbol": "AAPL", "assetType": "EQUITY"}
                    }]
                  }
                ]
            }])", {}};
        };
        auto found_oco = schwab.LookupPendingPlacement(*pending_b);
        ASSERT_OK(found_oco);
        ASSERT_EQ(found_oco->found.size(), 2u);
        EXPECT_EQ(found_oco->found[0].order_id, "8801");
        EXPECT_EQ(found_oco->found[1].order_id, "8802");
        std::filesystem::remove_all(dir);
    }
}

}  // namespace
}  // namespace kestrel::trading
