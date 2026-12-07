#include "kestrel/trading/risk_gate.hpp"

#include <condition_variable>
#include <future>
#include <mutex>

#include "error_lines.hpp"
#include "kestrel/trading/session_gated_venue.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::RecordingVenue;
using trading::RiskGatedVenue;
using trading::RiskLimits;
using types::ErrorCategory;
using types::OrderRequest;
using types::OrderType;
using types::Side;

constexpr const char* kSymbol = "BTC/USD";

types::Position PositionOf(const char* quantity, const char* realized = "0") {
    types::Position p;
    p.symbol = kSymbol;
    p.quantity = D(quantity);
    p.realized_pnl = D(realized);
    return p;
}

OrderRequest Market(Side side, const char* quantity,
                    const char* symbol = kSymbol) {
    OrderRequest r;
    r.symbol = symbol;
    r.side = side;
    r.type = OrderType::kMarket;
    r.quantity = D(quantity);
    return r;
}

OrderRequest Limit(Side side, const char* quantity, const char* price) {
    OrderRequest r = Market(side, quantity);
    r.type = OrderType::kLimit;
    r.limit_price = D(price);
    return r;
}

class RiskGateTest : public ::testing::Test {
   protected:
    void Build() {
        gate = std::make_unique<RiskGatedVenue>(venue, limits,
                                                [this] { return now; });
    }
    // With the US equity market's hours: the regular session alone, or the
    // extended hours around it too.
    void BuildWithHours(bool extended = false) {
        gate = std::make_unique<RiskGatedVenue>(
            venue, limits, [this] { return now; },
            std::make_shared<types::MarketHours>(
                std::make_shared<types::UsEquityCalendar>(), extended));
    }
    // Expects a rejection by the gate: kRejected, "risk:", venue untouched.
    void ExpectRejected(const OrderRequest& request) {
        const int before = venue->attempts;
        auto r = gate->PlaceOrder(request);
        ASSERT_FALSE(r);
        EXPECT_EQ(r.error().category, ErrorCategory::kRejected);
        EXPECT_EQ(r.error().message.rfind("risk:", 0), 0u) << r.error().message;
        EXPECT_EQ(venue->attempts, before);
    }

    RiskLimits limits;
    types::Timestamp now = types::FromEpochSeconds(86400 * 100 + 3600);
    std::shared_ptr<RecordingVenue> venue = std::make_shared<RecordingVenue>();
    std::unique_ptr<RiskGatedVenue> gate;
};

TEST_F(RiskGateTest, WithNoLimitsEverythingPasses) {
    Build();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1000000")));
    EXPECT_EQ(venue->orders.size(), 1u);
}

TEST_F(RiskGateTest, RejectsNonPositiveQuantityAsInvalid) {
    Build();
    auto r = gate->PlaceOrder(Market(Side::kBuy, "0"));
    ASSERT_FALSE(r);
    EXPECT_EQ(r.error().category, ErrorCategory::kInvalidArgument);
    EXPECT_EQ(venue->attempts, 0);
}

TEST_F(RiskGateTest, SymbolAllowlist) {
    limits.allowed_symbols = {"BTC/USD"};
    Build();
    ExpectRejected(Market(Side::kBuy, "1", "ETH/USD"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, OrderNotionalOfALimitOrderUsesItsLimitPrice) {
    limits.max_order_notional = D("1000");
    Build();
    ASSERT_OK(gate->PlaceOrder(Limit(Side::kBuy, "0.5", "2000")));  // = limit
    ExpectRejected(Limit(Side::kBuy, "0.5", "2000.01"));
}

TEST_F(RiskGateTest, OrderNotionalOfAMarketOrderUsesTheReferencePrice) {
    limits.max_order_notional = D("1000");
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "10")));
    ExpectRejected(Market(Side::kBuy, "11"));
}

TEST_F(RiskGateTest, MarketOrderWithoutAPriceFailsClosed) {
    limits.max_order_notional = D("1000");
    Build();
    ExpectRejected(Market(Side::kBuy, "1"));
    gate->NoteReferencePrice("ETH/USD", D("1"));  // a different symbol
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, StaleReferencePriceIsRefused) {
    limits.max_order_notional = D("1000");
    limits.max_price_age = std::chrono::seconds(30);
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    now += std::chrono::seconds(30);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    now += std::chrono::seconds(1);
    ExpectRejected(Market(Side::kBuy, "1"));
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, PositionNotionalCountsHoldingsAndOpenBuys) {
    limits.max_position_notional = D("1000");
    venue->positions = {PositionOf("4")};
    types::OrderStatus open;
    open.symbol = kSymbol;
    open.side = Side::kBuy;
    open.quantity = D("3");
    open.filled_quantity = D("1");  // 2 still to fill
    venue->open_orders = {open};
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));

    // 4 held + 2 working = 6; one more is 700, four more is exactly 1000.
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "4")));
    ExpectRejected(Market(Side::kBuy, "4.01"));
}

TEST_F(RiskGateTest, PositionNotionalNeverBlocksASell) {
    limits.max_position_notional = D("100");
    venue->positions = {PositionOf("50")};  // already far over the limit
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "50")));
}

TEST_F(RiskGateTest, MaxOpenOrders) {
    limits.max_open_orders = 2;
    venue->open_orders.resize(1);
    Build();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    venue->open_orders.resize(2);
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, AnOcoCountsAsTwoOrders) {
    types::OcoRequest pair;
    pair.symbol = kSymbol;
    pair.side = Side::kSell;
    pair.quantity = D("1");
    pair.limit_price = D("110");
    pair.stop_price = D("90");
    venue->oco = true;
    limits.max_open_orders = 2;
    limits.max_orders_per_minute = 3;
    venue->open_orders.resize(1);
    Build();
    auto refused = gate->PlaceOco(pair);  // 1 open + 2 is over 2
    ASSERT_FALSE(refused.has_value());
    EXPECT_EQ(refused.error().category, ErrorCategory::kRejected);
    EXPECT_TRUE(venue->ocos.empty());
    venue->open_orders.clear();
    ASSERT_OK(gate->PlaceOco(pair));
    EXPECT_EQ(venue->ocos.size(), 1u);
    // Two of the three this minute are used: one more order, not a pair.
    venue->open_orders.clear();
    EXPECT_FALSE(gate->PlaceOco(pair).has_value());
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, OrderRateIsASlidingMinute) {
    limits.max_orders_per_minute = 2;
    Build();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    now += std::chrono::seconds(30);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    ExpectRejected(Market(Side::kBuy, "1"));

    now += std::chrono::seconds(30);  // the first order is 60 s old
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, OrdersTheVenueRefusesStillCountTowardsTheRate) {
    limits.max_orders_per_minute = 1;
    venue->reject_orders = true;
    Build();
    EXPECT_FALSE(gate->PlaceOrder(Market(Side::kBuy, "1")));
    EXPECT_EQ(venue->attempts, 1);
    ExpectRejected(Market(Side::kBuy, "1"));
}

types::Position HoldingOf(const char* quantity, const char* average_price) {
    types::Position p = PositionOf(quantity);
    p.average_price = D(average_price);
    return p;
}

// A fill `seconds` after the gate's clock reads `now`, fee in USD.
types::Fill FillOf(const char* id, Side side, const char* quantity,
                   const char* price, types::Timestamp time,
                   const char* fee = "0") {
    types::Fill f;
    f.fill_id = id;
    f.symbol = kSymbol;
    f.side = side;
    f.quantity = D(quantity);
    f.price = D(price);
    f.fee = D(fee);
    f.fee_asset = "USD";
    f.time = time;
    return f;
}

TEST_F(RiskGateTest, DailyLossHaltsNewPositionsButNotExits) {
    limits.max_daily_loss = D("100");
    venue->positions = {HoldingOf("2", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));

    // Sells one at 1: realizes (1 - 100) = -99, under the limit.
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("f1", Side::kSell, "1", "1", now)};
    venue->positions = {HoldingOf("1", "100")};
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));

    // A buy whose fee is 1 takes the loss to exactly the limit.
    now += std::chrono::seconds(1);
    venue->fills.push_back(FillOf("f2", Side::kBuy, "0.1", "10", now, "1"));
    venue->positions = {HoldingOf("1.1", "100")};
    ExpectRejected(Market(Side::kBuy, "1"));
    ExpectRejected(Market(Side::kSell, "1.11"));  // would go short
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1.1")));
}

TEST_F(RiskGateTest, OrdersPerDayBlocksEntriesButNotExitsUntilTomorrow) {
    limits.max_orders_per_day = 2;
    Build();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    ExpectRejected(Market(Side::kBuy, "1"));

    venue->positions = {PositionOf("2")};
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "2")));  // exit still works
    ExpectRejected(Market(Side::kBuy, "1"));

    now += std::chrono::hours(24);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, ConsecutiveLossesBlockEntriesUntilAWinOrANewDay) {
    limits.max_consecutive_losses = 2;
    Build();  // starts flat
    ASSERT_OK(gate->ResetDailyBaseline());

    auto trade = [&](const char* id, Side side, const char* price) {
        now += std::chrono::seconds(1);
        venue->fills.push_back(FillOf(id, side, "1", price, now));
    };
    trade("b1", Side::kBuy, "100");
    trade("s1", Side::kSell, "90");  // loss 1
    trade("b2", Side::kBuy, "100");
    trade("s2", Side::kSell, "110");  // a win resets the count
    trade("b3", Side::kBuy, "100");
    trade("s3", Side::kSell, "95");  // loss 1 again
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));

    trade("b4", Side::kBuy, "100");
    trade("s4", Side::kSell, "99");  // loss 2: at the limit
    ExpectRejected(Market(Side::kBuy, "1"));

    // The count lapses with the UTC day.
    now += std::chrono::hours(24);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, ConsecutiveLossesStillAllowAnExit) {
    limits.max_consecutive_losses = 1;
    venue->positions = {HoldingOf("1", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("s1", Side::kSell, "1", "90", now)};
    venue->positions = {HoldingOf("1", "100")};  // still holds some
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));
}

TEST_F(RiskGateTest, DrawdownIsMeasuredFromThePeakIncludingUnrealized) {
    limits.max_drawdown = D("50");
    venue->positions = {HoldingOf("1", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());

    gate->NoteReferencePrice(kSymbol, D("130"));  // +30 unrealized: new peak
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    gate->NoteReferencePrice(kSymbol, D("85"));  // -15; 45 below the peak
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    gate->NoteReferencePrice(kSymbol, D("79"));  // 51 below the peak
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));  // exit is allowed
}

TEST_F(RiskGateTest, DrawdownCountsRealizedLossesAndDoesNotResetAtMidnight) {
    limits.max_drawdown = D("20");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("b1", Side::kBuy, "1", "100", now),
                    FillOf("s1", Side::kSell, "1", "85", now)};  // lost 15
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));

    now += std::chrono::hours(24);
    venue->fills.push_back(FillOf("b2", Side::kBuy, "1", "100", now));
    venue->fills.push_back(FillOf("s2", Side::kSell, "1", "95", now));  // -5
    ExpectRejected(Market(Side::kBuy, "1"));  // 20 down in all, over two days
}

TEST_F(RiskGateTest, DrawdownFailsClosedWithoutAPriceForWhatIsHeld) {
    limits.max_drawdown = D("50");
    venue->positions = {HoldingOf("1", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, LossesOnPositionsThatAreNowClosedStillCount) {
    limits.max_daily_loss = D("50");
    Build();  // starts flat
    ASSERT_OK(gate->ResetDailyBaseline());

    // Bought at 100 and sold at 40: lost 60. The venue reports no position.
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("b", Side::kBuy, "1", "100", now),
                    FillOf("s", Side::kSell, "1", "40", now)};
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, ProfitsOffsetLosses) {
    limits.max_daily_loss = D("50");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("b1", Side::kBuy, "1", "100", now),
                    FillOf("s1", Side::kSell, "1", "40", now),  // -60
                    FillOf("b2", Side::kBuy, "1", "100", now),
                    FillOf("s2", Side::kSell, "1", "130", now)};  // +30
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));         // net -30
}

TEST_F(RiskGateTest, EachFillIsCountedOnce) {
    limits.max_daily_loss = D("100");
    venue->positions = {HoldingOf("1", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    // Lost 60. The venue returns this fill on every poll.
    venue->fills = {FillOf("f1", Side::kSell, "1", "40", now)};
    for (int i = 0; i < 3; ++i) {
        ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    }
}

TEST_F(RiskGateTest, FillsBeforeTheBaselineAreNotCounted) {
    limits.max_daily_loss = D("100");
    venue->positions = {HoldingOf("1", "100")};
    venue->fills = {
        FillOf("old", Side::kSell, "1", "1", now - std::chrono::hours(1))};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, TheLossCountRestartsEachUtcDay) {
    limits.max_daily_loss = D("100");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("b", Side::kBuy, "1", "200", now),
                    FillOf("s", Side::kSell, "1", "50", now)};  // -150
    ExpectRejected(Market(Side::kBuy, "1"));

    now += std::chrono::hours(24);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, ACostBasisCarriesAcrossDays) {
    limits.max_daily_loss = D("100");
    venue->positions = {HoldingOf("1", "200")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());

    now += std::chrono::hours(24);  // a day later, the position is still open
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("s", Side::kSell, "1", "50", now)};  // -150 today
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, FirstOrderStartsTheCountIfNoneWasStarted) {
    limits.max_daily_loss = D("100");
    venue->fills = {FillOf("old", Side::kSell, "1", "1", now)};  // not counted
    Build();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, FailsClosedWhenFillsCannotBeRead) {
    limits.max_daily_loss = D("100");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    venue->fail_fills = true;
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, DailyLossAloneDoesNotReadPositions) {
    limits.max_daily_loss = D("100");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    venue->fail_reads = true;  // would reject if the gate asked
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, HaltCancelsEverythingAndStopsNewPositions) {
    venue->positions = {PositionOf("3")};
    Build();
    ASSERT_OK(gate->Halt("test"));
    EXPECT_TRUE(gate->IsHalted());
    EXPECT_EQ(venue->cancel_all_calls, 2);  // see the in-flight test below

    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "3")));  // exit is fine

    gate->Resume();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

// Binance.US spot reports no positions: the gate's own count of what filled
// since it started tells what can be sold.
TEST_F(RiskGateTest, AHaltLetsAnExitThroughOnAVenueWithoutPositions) {
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("f1", Side::kBuy, "2", "100", now)};
    ASSERT_OK(gate->Halt("test"));

    ExpectRejected(Market(Side::kBuy, "1"));
    ExpectRejected(Market(Side::kSell, "2.5"));  // more than was bought
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "2")));
}

TEST_F(RiskGateTest, ALossLimitLetsAnExitThroughOnAVenueWithoutPositions) {
    limits.max_daily_loss = D("50");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("f1", Side::kBuy, "2", "100", now),
                    FillOf("f2", Side::kSell, "1", "40", now)};  // -60
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));
}

TEST_F(RiskGateTest, PositionNotionalCountsWhatFilledOnAVenueWithoutPositions) {
    limits.max_position_notional = D("150");
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("f1", Side::kBuy, "1", "100", now)};
    ExpectRejected(Market(Side::kBuy, "1"));  // 2 held would be 200
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "0.5")));
}

TEST_F(RiskGateTest, ABuyFeeInTheBaseAssetIsTakenOffWhatIsHeld) {
    limits.max_position_notional = D("150");
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    types::Fill fill = FillOf("f1", Side::kBuy, "1", "100", now);
    fill.fee = D("0.01");
    fill.fee_asset = "BTC";
    venue->fills = {fill};  // 0.99 BTC held, worth 99

    ExpectRejected(Market(Side::kBuy, "0.52"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "0.51")));  // 150

    ASSERT_OK(gate->Halt("test"));
    ExpectRejected(Market(Side::kSell, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "0.99")));
}

TEST_F(RiskGateTest, WithoutFillsAHaltStillLetsTheVenuesPositionOut) {
    venue->positions = {PositionOf("3")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    ASSERT_OK(gate->Halt("test"));
    venue->fail_fills = true;
    ExpectRejected(Market(Side::kSell, "3.5"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "3")));
}

TEST_F(RiskGateTest, WithoutFillsPositionNotionalFailsClosed) {
    limits.max_position_notional = D("1000");
    Build();
    gate->NoteReferencePrice(kSymbol, D("1"));
    ASSERT_OK(gate->ResetDailyBaseline());
    venue->fail_fills = true;
    ExpectRejected(Market(Side::kBuy, "1"));
}

// A venue whose PlaceOrder waits for the test, and which notes how many
// orders had landed at each CancelAll.
class SlowVenue : public RecordingVenue {
   public:
    types::Result<types::OrderAcknowledgement> PlaceOrder(
        const OrderRequest& request) override {
        entered.set_value();
        release.get_future().wait();
        return RecordingVenue::PlaceOrder(request);
    }
    types::Result<std::vector<std::string>> CancelAll() override {
        {
            std::lock_guard lock(mutex);
            orders_at_cancel.push_back(orders.size());
        }
        cancelled.notify_all();
        return RecordingVenue::CancelAll();
    }

    std::promise<void> entered;
    std::promise<void> release;
    std::mutex mutex;
    std::condition_variable cancelled;
    std::vector<std::size_t> orders_at_cancel;
};

TEST_F(RiskGateTest, HaltCancelsAnOrderThatWasInFlight) {
    auto slow = std::make_shared<SlowVenue>();
    gate =
        std::make_unique<RiskGatedVenue>(slow, limits, [this] { return now; });

    auto placing = std::async(std::launch::async, [&] {
        return gate->PlaceOrder(Market(Side::kBuy, "1"));
    });
    slow->entered.get_future().wait();  // the order is inside the venue call

    auto halting =
        std::async(std::launch::async, [&] { return gate->Halt("test"); });
    {
        // The first cancel goes out without waiting for the order.
        std::unique_lock lock(slow->mutex);
        ASSERT_TRUE(slow->cancelled.wait_for(
            lock, std::chrono::seconds(5),
            [&] { return !slow->orders_at_cancel.empty(); }));
    }
    EXPECT_EQ(halting.wait_for(std::chrono::milliseconds(50)),
              std::future_status::timeout);  // now waiting for the order

    slow->release.set_value();
    ASSERT_OK(placing.get());
    ASSERT_OK(halting.get());

    // The second cancel ran after the order landed.
    ASSERT_EQ(slow->orders_at_cancel.size(), 2u);
    EXPECT_EQ(slow->orders_at_cancel[0], 0u);
    EXPECT_EQ(slow->orders_at_cancel[1], 1u);
}

TEST_F(RiskGateTest, HaltHoldsEvenIfTheCancelFails) {
    Build();
    // RecordingVenue's CancelAll succeeds; the halt flag must not depend on it
    // and must apply to the next order regardless.
    ASSERT_OK(gate->Halt("test"));
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, FailsClosedWhenPositionsCannotBeRead) {
    limits.max_position_notional = D("1000");
    venue->fail_reads = true;
    Build();
    gate->NoteReferencePrice(kSymbol, D("1"));
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, FailsClosedWhenOpenOrdersCannotBeRead) {
    limits.max_open_orders = 5;
    venue->fail_reads = true;
    Build();
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, DoesNotReadWhatNoLimitNeeds) {
    limits.max_order_notional = D("1000");
    venue->fail_reads = true;  // would fail if the gate asked
    Build();
    ASSERT_OK(gate->PlaceOrder(Limit(Side::kBuy, "1", "10")));
}

TEST_F(RiskGateTest, QueriesAndCancelsPassThrough) {
    limits.allowed_symbols = {"NOPE"};
    Build();
    EXPECT_EQ(gate->Name(), "recording");
    ASSERT_OK(gate->GetOpenOrders());
    ASSERT_OK(gate->GetPositions());
    ASSERT_OK(gate->GetBalances());
    ASSERT_OK(gate->GetFills(types::FromEpochSeconds(0)));
    ASSERT_OK(gate->CancelAll());
    EXPECT_EQ(venue->cancel_all_calls, 1);
}

TEST_F(RiskGateTest, WithShortsAHaltLetsACoverThrough) {
    limits.shorts = true;
    venue->positions = {PositionOf("-2")};
    Build();
    ASSERT_OK(gate->Halt("test"));
    ExpectRejected(Market(Side::kSell, "1"));   // deeper
    ExpectRejected(Market(Side::kBuy, "2.5"));  // more than is short
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "2")));
}

TEST_F(RiskGateTest, WithoutShortsABuyNeverReducesAPosition) {
    venue->positions = {PositionOf("-2")};
    Build();
    ASSERT_OK(gate->Halt("test"));
    ExpectRejected(Market(Side::kBuy, "1"));
}

TEST_F(RiskGateTest, WithShortsPositionNotionalCountsAShort) {
    limits.shorts = true;
    limits.max_position_notional = D("1000");
    venue->positions = {PositionOf("2")};
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    // Selling 12 leaves 10 short: 1,000, at the limit.
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "12")));
    ExpectRejected(Market(Side::kSell, "12.01"));
}

TEST_F(RiskGateTest, WithShortsALosingCoverCountsAsALoss) {
    limits.shorts = true;
    limits.max_consecutive_losses = 1;
    Build();  // starts flat
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("s1", Side::kSell, "1", "100", now)};
    // A short sale is no loss, though it pays a fee.
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    now += std::chrono::seconds(1);
    venue->fills.push_back(FillOf("b1", Side::kBuy, "1", "110", now));
    ExpectRejected(Market(Side::kSell, "1"));
}

TEST_F(RiskGateTest, WithShortsTheVenuesLargerShortCounts) {
    limits.shorts = true;
    limits.max_position_notional = D("1000");
    venue->positions = {PositionOf("-5")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "5")));  // 10 short
    ExpectRejected(Market(Side::kSell, "5.01"));
}

TEST_F(RiskGateTest, WithShortsPositionNotionalNeverBlocksAnExit) {
    limits.shorts = true;
    limits.max_position_notional = D("100");
    venue->positions = {PositionOf("50")};
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "50")));
}

types::OrderStatus OpenOrder(const char* id, const char* symbol, Side side,
                             const char* quantity) {
    types::OrderStatus o;
    o.order_id = id;
    o.symbol = symbol;
    o.side = side;
    o.type = OrderType::kLimit;
    o.quantity = D(quantity);
    return o;
}

types::Balance BalanceOf(const char* asset, const char* total) {
    return types::Balance{asset, D(total), D(total), D("0")};
}

TEST_F(RiskGateTest, TotalNotionalCountsEverySymbolAndOpenBuys) {
    limits.max_total_notional = D("300");
    venue->positions = {PositionOf("1")};  // BTC at 100
    venue->open_orders = {OpenOrder("o1", "ETH/USD", Side::kBuy, "1")};
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    gate->NoteReferencePrice("ETH/USD", D("50"));
    // 100 of BTC and 50 of ETH on order: 150 more of ETH is 300.
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "3", "ETH/USD")));
    ExpectRejected(Market(Side::kBuy, "3.01", "ETH/USD"));
    ExpectRejected(Market(Side::kBuy, "1.51"));  // 151 more of BTC
}

TEST_F(RiskGateTest, TotalNotionalFailsClosedWithoutAPriceForAHolding) {
    limits.max_total_notional = D("1000");
    venue->positions = {PositionOf("1")};  // BTC, never priced
    Build();
    gate->NoteReferencePrice("ETH/USD", D("50"));
    ExpectRejected(Market(Side::kBuy, "1", "ETH/USD"));
}

TEST_F(RiskGateTest, SymbolShareIsMeasuredAgainstEquity) {
    limits.max_symbol_share = D("0.5");
    venue->positions = {PositionOf("1")};
    // 1,000 of cash and 100 of BTC; DOGE has no price, so is left out.
    venue->balances = {BalanceOf("USD", "1000"), BalanceOf("BTC", "1"),
                       BalanceOf("DOGE", "500")};
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    ExpectRejected(Market(Side::kBuy, "4.51"));  // 551 of 1,100
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "4.5")));
}

TEST_F(RiskGateTest, SymbolShareFailsClosed) {
    limits.max_symbol_share = D("0.5");
    venue->balances = {BalanceOf("USD", "-10")};
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    ExpectRejected(Market(Side::kBuy, "0.01"));  // equity below zero
    venue->fail_balances = true;
    ExpectRejected(Market(Side::kBuy, "0.01"));
}

TEST_F(RiskGateTest, DrawdownPeaksBetweenOrdersAreSeen) {
    limits.max_drawdown = D("50");
    venue->positions = {HoldingOf("1", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("160"));  // a peak of +60, no order
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("105"));  // 55 below it
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));
}

TEST_F(RiskGateTest, PricesMeasureTheLossesAtMostOnceASecond) {
    limits.max_drawdown = D("50");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    const int before = venue->get_fills_calls;
    gate->NoteReferencePrice(kSymbol, D("100"));
    gate->NoteReferencePrice(kSymbol, D("101"));
    EXPECT_EQ(venue->get_fills_calls, before + 1);
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("102"));
    EXPECT_EQ(venue->get_fills_calls, before + 2);
}

// Each measurement reads the fills: a venue whose requests are scarce is
// read less often.
TEST_F(RiskGateTest, TheWatchIntervalSetsHowOftenPricesMeasureTheLosses) {
    limits.max_drawdown = D("50");
    limits.watch_interval = std::chrono::seconds(10);
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    const int before = venue->get_fills_calls;
    gate->NoteReferencePrice(kSymbol, D("100"));
    now += std::chrono::seconds(9);
    gate->NoteReferencePrice(kSymbol, D("101"));
    EXPECT_EQ(venue->get_fills_calls, before + 1);
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("102"));
    EXPECT_EQ(venue->get_fills_calls, before + 2);
}

// With no fill for hours, a read still reaches back only an hour, not to the
// last fill (on Binance.US, a request for each day of history).
TEST_F(RiskGateTest, AFillReadReachesBackAnHourWhenNoFillHasCome) {
    limits.max_drawdown = D("50");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    const types::Timestamp start = now;
    now += std::chrono::hours(3);
    gate->NoteReferencePrice(kSymbol, D("100"));
    EXPECT_EQ(venue->last_fills_since.load(), start);
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("101"));
    EXPECT_EQ(venue->last_fills_since.load(), start + std::chrono::hours(2));
}

TEST_F(RiskGateTest, DrawdownCloseHaltsAndClosesEverything) {
    limits.max_drawdown_close = D("50");
    venue->positions = {HoldingOf("2", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("80"));  // -40
    EXPECT_FALSE(gate->IsHalted());
    EXPECT_TRUE(venue->orders.empty());

    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("74"));  // -52
    EXPECT_TRUE(gate->IsHalted());
    EXPECT_EQ(venue->cancel_all_calls, 1);
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].type, OrderType::kMarket);
    EXPECT_EQ(venue->orders[0].quantity, D("2"));

    ExpectRejected(Market(Side::kBuy, "1"));
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("70"));  // closing already
    EXPECT_EQ(venue->orders.size(), 1u);

    // Still held a minute on (the close did not fill): closed again, without
    // a second halt.
    now += std::chrono::minutes(1);
    gate->NoteReferencePrice(kSymbol, D("70"));
    EXPECT_EQ(venue->cancel_all_calls, 1);
    ASSERT_EQ(venue->orders.size(), 2u);
    EXPECT_EQ(venue->orders[1].side, Side::kSell);

    // Resume halts again while the fall stands.
    gate->Resume();
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("70"));
    EXPECT_TRUE(gate->IsHalted());
}

TEST_F(RiskGateTest, ADrawdownAtTheLimitClosesAtMostOnceAMinute) {
    kestrel::testing::Notices notices;
    limits.max_drawdown_close = D("50");
    venue->positions = {HoldingOf("2", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    // The fall crosses the limit back and forth; the close has not filled.
    for (const char* price : {"74", "76", "74", "76", "74"}) {
        gate->NoteReferencePrice(kSymbol, D(price));
        now += std::chrono::seconds(1);
    }
    EXPECT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->cancel_all_calls, 3);  // at each breach
    // Noticed once while halted, not on every tick across the limit.
    EXPECT_EQ(notices.Count("risk: trading halted: drawdown close limit"), 1u);
    now += std::chrono::minutes(1);
    gate->NoteReferencePrice(kSymbol, D("74"));
    EXPECT_EQ(venue->orders.size(), 2u);
    EXPECT_EQ(notices.Count("risk: trading halted: drawdown close limit"), 1u);

    // Resuming re-arms the halt notice if the fall still stands or trips again,
    // without re-cancelling protective exits placed meanwhile.
    gate->Resume();
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("74"));
    EXPECT_EQ(venue->cancel_all_calls, 3);
    EXPECT_EQ(notices.Count("risk: trading halted: drawdown close limit"), 2u);
}

TEST_F(RiskGateTest, DrawdownCloseClosesAGateHaltedBefore) {
    limits.max_drawdown_close = D("50");
    venue->positions = {HoldingOf("2", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    ASSERT_OK(gate->Halt("by hand"));
    gate->NoteReferencePrice(kSymbol, D("74"));  // -52
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
}

TEST_F(RiskGateTest, WithShortsTheSizeLimitsDoNotBlockACover) {
    limits.shorts = true;
    limits.max_total_notional = D("100");
    limits.max_symbol_share = D("0.1");
    venue->positions = {PositionOf("-2")};
    venue->balances = {BalanceOf("USD", "-50")};  // equity below zero
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "2")));
    ExpectRejected(Market(Side::kBuy, "3"));  // past the short: a long
}

TEST_F(RiskGateTest, DrawdownCloseAlsoTripsAtAnOrder) {
    limits.max_drawdown_close = D("50");
    venue->positions = {HoldingOf("1", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("100"));
    // Within the second: the price is noted but the losses not measured.
    gate->NoteReferencePrice(kSymbol, D("49"));
    EXPECT_FALSE(gate->IsHalted());
    auto r = gate->PlaceOrder(Market(Side::kBuy, "1"));
    ASSERT_FALSE(r);
    EXPECT_TRUE(gate->IsHalted());
    ASSERT_EQ(venue->orders.size(), 1u);  // the close, not the buy
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
}

TEST_F(RiskGateTest, PositionLossClosesThatSymbolAndBlocksItForTheDay) {
    limits.max_loss_per_position = D("30");
    venue->positions = {HoldingOf("1", "100")};
    venue->open_orders = {OpenOrder("stop", kSymbol, Side::kSell, "1"),
                          OpenOrder("eth", "ETH/USD", Side::kBuy, "1")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("71"));  // -29
    EXPECT_TRUE(venue->orders.empty());

    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("70"));  // -30
    EXPECT_EQ(venue->cancels, std::vector<std::string>{"stop"});
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].quantity, D("1"));
    EXPECT_FALSE(gate->IsHalted());

    // Not again while it closes, though the venue still shows it held.
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("69"));
    EXPECT_EQ(venue->orders.size(), 1u);

    venue->fills = {FillOf("close", Side::kSell, "1", "69", now)};
    venue->positions.clear();
    venue->open_orders.clear();
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", "ETH/USD")));
    now += std::chrono::hours(24);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

// What the gate does on its own reaches the alerts as notices: a halt, a
// close at market, and a loss limit's refusals (once a day, as a strategy
// may try at every bar).
TEST_F(RiskGateTest, HaltsClosesAndLossRefusalsAreNotices) {
    kestrel::testing::Notices notices;
    limits.max_daily_loss = D("50");
    limits.max_drawdown = D("100");
    limits.max_loss_per_position = D("30");
    venue->positions = {HoldingOf("1", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    // A missing price fails closed ("drawdown unknown") without spending the
    // day's loss-limit notice.
    ExpectRejected(Market(Side::kBuy, "1", "ETH/USD"));
    EXPECT_EQ(notices.Count("risk: refusing orders"), 0u);

    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("70"));  // -30
    EXPECT_EQ(notices.Count("risk: closing 1 BTC/USD at market (position "
                            "loss limit reached"),
              1u);

    venue->fills = {FillOf("close", Side::kSell, "1", "40", now)};  // -60
    venue->positions.clear();
    ExpectRejected(Market(Side::kBuy, "1", "ETH/USD"));
    ExpectRejected(Market(Side::kBuy, "1", "ETH/USD"));
    EXPECT_EQ(notices.Count("risk: refusing orders that add to a position: "
                            "daily loss limit reached"),
              1u);

    ASSERT_OK(gate->Halt("test"));
    EXPECT_EQ(notices.Count("risk: trading halted: test"), 1u);
}

TEST_F(RiskGateTest, AFailedCloseIsTriedAgainAfterAMinute) {
    limits.max_loss_per_position = D("30");
    venue->positions = {HoldingOf("1", "100")};
    venue->reject_orders = true;
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("50"));
    EXPECT_EQ(venue->attempts, 1);
    now += std::chrono::seconds(30);
    gate->NoteReferencePrice(kSymbol, D("50"));
    EXPECT_EQ(venue->attempts, 1);
    now += std::chrono::seconds(30);
    venue->reject_orders = false;
    gate->NoteReferencePrice(kSymbol, D("50"));
    EXPECT_EQ(venue->orders.size(), 1u);
}

TEST_F(RiskGateTest, ACloseIsRoundedDownToTheLot) {
    limits.max_loss_per_position = D("1");
    Build();
    types::SymbolInfo info;
    info.symbol = kSymbol;
    info.lot_size = D("0.01");
    gate->SetSymbolInfo([info](const types::Symbol&) {
        return types::Result<types::SymbolInfo>(info);
    });
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    // Bought 1, less a fee of 0.005 in the coin; no positions or balances.
    types::Fill fill = FillOf("f1", Side::kBuy, "1", "100", now);
    fill.fee = D("0.005");
    fill.fee_asset = "BTC";
    venue->fills = {fill};
    gate->NoteReferencePrice(kSymbol, D("90"));
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].quantity, D("0.99"));
}

TEST_F(RiskGateTest, ACloseSubtractsABaseAssetFeeWithoutBalancesOrLotSize) {
    limits.max_loss_per_position = D("1");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    types::Fill fill = FillOf("f1", Side::kBuy, "1", "100", now);
    fill.fee = D("0.01");
    fill.fee_asset = "BTC";
    venue->fills = {fill};
    gate->NoteReferencePrice(kSymbol, D("50"));
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].quantity, D("0.99"));
}

TEST_F(RiskGateTest, ACloseIsCappedAtTheCoinsBalance) {
    limits.max_loss_per_position = D("1");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("f1", Side::kBuy, "1", "100", now)};
    venue->balances = {BalanceOf("BTC", "0.9")};
    gate->NoteReferencePrice(kSymbol, D("50"));
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].quantity, D("0.9"));
}

TEST_F(RiskGateTest, WithShortsAPositionLossBuysTheShortBack) {
    limits.shorts = true;
    limits.max_loss_per_position = D("30");
    venue->positions = {HoldingOf("-1", "100")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("131"));
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kBuy);
    EXPECT_EQ(venue->orders[0].quantity, D("1"));
}

TEST_F(RiskGateTest, StaleQuotesBlockEntriesButNotExits) {
    limits.max_quote_age = std::chrono::minutes(1);
    venue->positions = {PositionOf("1")};
    Build();
    gate->SetQuotesStale(kSymbol, true);
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", "ETH/USD")));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));
    gate->SetQuotesStale(kSymbol, false);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, MarketOrderIgnoresLeftoverLimitPriceField) {
    limits.max_order_notional = D("100");
    Build();
    gate->NoteReferencePrice(kSymbol, D("200"));
    OrderRequest req = Market(Side::kBuy, "1");
    req.limit_price = D("1");  // ignored for kMarket
    ExpectRejected(req);
}

TEST_F(RiskGateTest, BuyOcoChecksHigherStopPriceAgainstMaxOrderNotional) {
    limits.shorts = true;
    limits.max_order_notional = D("100");
    venue->oco = true;
    Build();
    types::OcoRequest pair;
    pair.symbol = kSymbol;
    pair.side = Side::kBuy;
    pair.quantity = D("1");
    pair.limit_price = D("90");
    pair.stop_price = D("110");  // 1 * 110 > 100
    auto r = gate->PlaceOco(pair);
    ASSERT_FALSE(r.has_value());
    EXPECT_EQ(r.error().category, ErrorCategory::kRejected);
}

TEST_F(RiskGateTest, ABlockedExitSkipsTheOpenOrderLimitAndAFailedRead) {
    limits.max_orders_per_day = 1;
    limits.max_open_orders = 1;
    Build();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "2")));
    venue->positions = {PositionOf("2")};
    venue->open_orders = {OpenOrder("eth", "ETH/USD", Side::kBuy, "1")};
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));  // at the limit
    venue->fail_open_orders = true;
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));
}

TEST_F(RiskGateTest, HaltedExitSubtractsOpenReducingOrders) {
    venue->positions = {PositionOf("2")};
    venue->open_orders = {OpenOrder("o1", kSymbol, Side::kSell, "1.5")};
    Build();
    ASSERT_OK(gate->Halt("test"));
    venue->open_orders = {OpenOrder("o1", kSymbol, Side::kSell, "1.5")};
    // 2 held, 1.5 already working to sell -> at most 0.5 more can pass.
    ExpectRejected(Market(Side::kSell, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "0.5")));
}

// Monday 2026-11-02: the US equity pre-market runs from 12:00 UTC and the
// regular session from 14:30 UTC.
types::Timestamp At(const char* iso) {
    return types::ParseIso8601(iso).value();
}
const types::Timestamp kPreMarket = At("2026-11-02T13:00:00Z");
const types::Timestamp kOpen = At("2026-11-02T14:30:00Z");
const types::Timestamp kClose = At("2026-11-02T21:00:00Z");
const types::Timestamp kNextOpen = At("2026-11-03T14:30:00Z");

TEST_F(RiskGateTest, DrawdownCloseWaitsForTheMarketToOpen) {
    limits.max_drawdown_close = D("50");
    venue->positions = {HoldingOf("2", "100")};
    now = kPreMarket;
    BuildWithHours();
    ASSERT_OK(gate->ResetDailyBaseline());

    gate->NoteReferencePrice(kSymbol, D("74"));  // -52 while shut
    EXPECT_TRUE(gate->IsHalted());
    EXPECT_EQ(venue->cancel_all_calls, 1);
    ExpectRejected(Market(Side::kBuy, "1"));
    gate->SendPendingClose();  // still shut
    EXPECT_TRUE(venue->orders.empty());

    now = kOpen;
    gate->SendPendingClose();
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].quantity, D("2"));

    // Another price within a minute sends nothing more.
    now += std::chrono::seconds(30);
    gate->NoteReferencePrice(kSymbol, D("70"));
    EXPECT_EQ(venue->orders.size(), 1u);
    // After it, what is still held is closed again.
    now += std::chrono::seconds(30);
    gate->NoteReferencePrice(kSymbol, D("70"));
    EXPECT_EQ(venue->orders.size(), 2u);
}

TEST_F(RiskGateTest, DrawdownCloseStillRunsAtTheOpenAfterTheFallEases) {
    limits.max_drawdown_close = D("50");
    venue->positions = {HoldingOf("2", "100")};
    now = kPreMarket;
    BuildWithHours();
    ASSERT_OK(gate->ResetDailyBaseline());

    gate->NoteReferencePrice(kSymbol, D("74"));  // -52 while shut
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("95"));  // eased, still shut
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("74"));  // and back
    EXPECT_EQ(venue->cancel_all_calls, 1);       // cancelled once
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("95"));
    EXPECT_TRUE(venue->orders.empty());

    // The open orders are gone, so the close is still sent: here by the
    // watch an order runs. The order itself is refused, the gate halted.
    now = kOpen;
    EXPECT_FALSE(gate->PlaceOrder(Market(Side::kBuy, "1")));
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].quantity, D("2"));
    EXPECT_TRUE(gate->IsHalted());

    // Once: the fall has eased, so nothing more is closed a minute later.
    now += std::chrono::minutes(1);
    gate->NoteReferencePrice(kSymbol, D("95"));
    EXPECT_EQ(venue->orders.size(), 1u);
}

TEST_F(RiskGateTest, DrawdownCloseAtTheOpenDoesNotWaitForTheFills) {
    limits.max_drawdown_close = D("50");
    venue->positions = {HoldingOf("2", "100")};
    now = kPreMarket;
    BuildWithHours();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("74"));  // -52 while shut
    EXPECT_EQ(venue->cancel_all_calls, 1);

    // The orders are cancelled, so the close goes though the watch fails.
    venue->fail_fills = true;
    now = kOpen;
    gate->SendPendingClose();
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].quantity, D("2"));
}

TEST_F(RiskGateTest, PositionLossWhileTheMarketIsShutOnlyPausesTheSymbol) {
    limits.max_loss_per_position = D("30");
    venue->positions = {HoldingOf("1", "100")};
    venue->open_orders = {OpenOrder("stop", kSymbol, Side::kSell, "1")};
    now = kPreMarket;
    BuildWithHours();
    ASSERT_OK(gate->ResetDailyBaseline());

    gate->NoteReferencePrice(kSymbol, D("70"));  // -30 while shut
    EXPECT_TRUE(venue->cancels.empty());
    EXPECT_TRUE(venue->orders.empty());
    ExpectRejected(Market(Side::kBuy, "1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", "ETH/USD")));
    venue->orders.clear();

    // The open alone closes nothing, here at the watch an order runs: the
    // price is from the shut market.
    now = kOpen;
    gate->SendPendingClose();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", "ETH/USD")));
    EXPECT_TRUE(venue->cancels.empty());
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].symbol, "ETH/USD");
    venue->orders.clear();

    // The loss stands at a price from the open market: closed.
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("69"));
    EXPECT_EQ(venue->cancels, std::vector<std::string>{"stop"});
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].quantity, D("1"));

    // Another price within a minute sends nothing more.
    now += std::chrono::seconds(30);
    gate->NoteReferencePrice(kSymbol, D("65"));
    EXPECT_EQ(venue->orders.size(), 1u);
}

TEST_F(RiskGateTest, PositionLossThatEasesByTheOpenIsNotClosed) {
    limits.max_loss_per_position = D("30");
    venue->positions = {HoldingOf("1", "100")};
    venue->open_orders = {OpenOrder("stop", kSymbol, Side::kSell, "1")};
    now = kPreMarket;
    BuildWithHours();
    ASSERT_OK(gate->ResetDailyBaseline());

    gate->NoteReferencePrice(kSymbol, D("70"));  // -30 while shut
    now = kOpen;
    gate->NoteReferencePrice(kSymbol, D("95"));  // opens down 5
    EXPECT_TRUE(venue->cancels.empty());
    EXPECT_TRUE(venue->orders.empty());

    // The symbol stays paused for the UTC day.
    ExpectRejected(Market(Side::kBuy, "1"));
    now += std::chrono::hours(24);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
}

TEST_F(RiskGateTest, PositionLossAtTheLastSessionsPriceIsNotClosed) {
    limits.max_loss_per_position = D("30");
    venue->positions = {HoldingOf("1", "100")};
    venue->open_orders = {OpenOrder("stop", kSymbol, Side::kSell, "1")};
    now = kClose - std::chrono::seconds(2);
    BuildWithHours();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice(kSymbol, D("71"));  // -29
    // The session's last price reaches the limit, too soon after the last
    // watch to be measured.
    now += std::chrono::milliseconds(500);
    gate->NoteReferencePrice(kSymbol, D("70"));
    EXPECT_TRUE(venue->orders.empty());

    // Measured once the market has shut, at the watch an order runs: paused.
    now = kClose + std::chrono::seconds(30);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", "ETH/USD")));
    ExpectRejected(Market(Side::kBuy, "1"));
    // Nor at the next open, at a price that is the last session's.
    now = kNextOpen;
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", "ETH/USD")));
    EXPECT_TRUE(venue->cancels.empty());
    ASSERT_EQ(venue->orders.size(), 2u);
    EXPECT_EQ(venue->orders[1].symbol, "ETH/USD");

    // Closed when the loss stands at a price from this session.
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("70"));
    EXPECT_EQ(venue->cancels, std::vector<std::string>{"stop"});
    ASSERT_EQ(venue->orders.size(), 3u);
    EXPECT_EQ(venue->orders[2].symbol, kSymbol);
    EXPECT_EQ(venue->orders[2].side, Side::kSell);
}

TEST_F(RiskGateTest, ClosesWaitForTheRegularSessionWithExtendedHoursToo) {
    // A market order waits for the regular session, so a thin pre-market
    // price must not cancel the stop and queue a sale for the open.
    limits.max_loss_per_position = D("30");
    venue->positions = {HoldingOf("1", "100")};
    venue->open_orders = {OpenOrder("stop", kSymbol, Side::kSell, "1")};
    now = kPreMarket;
    BuildWithHours(true);
    ASSERT_OK(gate->ResetDailyBaseline());

    gate->NoteReferencePrice(kSymbol, D("70"));  // -30 in the pre-market
    EXPECT_TRUE(venue->cancels.empty());
    EXPECT_TRUE(venue->orders.empty());
    ExpectRejected(Market(Side::kBuy, "1"));

    now = kOpen;
    gate->NoteReferencePrice(kSymbol, D("70"));
    EXPECT_EQ(venue->cancels, std::vector<std::string>{"stop"});
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].quantity, D("1"));
}

TEST_F(RiskGateTest,
       SeededPositionsEnforceDrawdownAndPositionLossAndSkipSeenFills) {
    // Spot venue reports no GetPositions(); ResetDailyBaseline(positions, ...)
    // seeds an underwater starting holding (2 BTC @ 100) and skips boundary
    // fill "b0" returned again by GetFills(now).
    limits.max_drawdown = D("35");
    limits.max_drawdown_close = D("50");
    limits.max_loss_per_position = D("45");
    venue->fills = {FillOf("b0", Side::kBuy, "1", "100", now)};
    Build();
    const std::vector<std::string> seen = {"b0"};
    gate->ResetDailyBaseline({HoldingOf("2", "100")}, now, seen);

    // At 85 (-30 vs cost basis): below all three limits; "b0" is not
    // double-counted.
    gate->NoteReferencePrice(kSymbol, D("85"));
    EXPECT_FALSE(gate->IsHalted());
    EXPECT_TRUE(venue->orders.empty());
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "0.5")));
    venue->orders.clear();

    // At 80 (-40 vs cost basis): trips max_drawdown (35), blocking entries,
    // while still under max_loss_per_position (45) and max_drawdown_close (50).
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("80"));
    EXPECT_FALSE(gate->IsHalted());
    EXPECT_TRUE(venue->orders.empty());
    ExpectRejected(Market(Side::kBuy, "0.1"));

    // At 77 (-46 vs cost basis): trips max_loss_per_position (45) and closes 2.
    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("77"));
    EXPECT_FALSE(gate->IsHalted());
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].quantity, D("2"));

    // At 74 (-52 vs cost basis): trips max_drawdown_close (50) and halts.
    now += std::chrono::minutes(1);
    gate->NoteReferencePrice(kSymbol, D("74"));
    EXPECT_TRUE(gate->IsHalted());
    ASSERT_EQ(venue->orders.size(), 2u);
}

TEST_F(RiskGateTest, DailyLossValuesThirdAssetFeeAtReferencePrice) {
    limits.max_daily_loss = D("10");
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    gate->NoteReferencePrice("BNB/USD", D("600"));

    // 0.02 BNB @ 600 USD/BNB = 12 USD fee >= 10 USD daily loss limit
    // (valuing 1:1 as 0.02 USD would wrongly let new entries pass).
    now += std::chrono::seconds(1);
    types::Fill f = FillOf("f1", Side::kBuy, "0.1", "50000", now, "0.02");
    f.fee_asset = "BNB";
    venue->fills = {f};
    venue->positions = {HoldingOf("0.1", "50000")};

    ExpectRejected(Market(Side::kBuy, "0.1"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "0.1")));  // exit allowed
}

TEST_F(RiskGateTest, HaltSymbolBlocksEntriesAllowsExitsAndSparesOtherSymbols) {
    kestrel::testing::Notices notices;
    limits.max_daily_loss = D("100");
    venue->positions = {PositionOf("2")};
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());

    gate->HaltSymbol(kSymbol, "venue returned wrong quantity");
    // Second call on the same symbol does not duplicate the notice.
    gate->HaltSymbol("btc/usd", "again");
    EXPECT_TRUE(gate->IsSymbolHalted(kSymbol));
    EXPECT_FALSE(gate->IsHalted());
    EXPECT_FALSE(gate->IsSymbolHalted("ETH/USD"));
    EXPECT_EQ(notices.Count("risk: symbol BTC/USD halted:"), 1u);

    // Entries on BTC/USD are refused, while ETH/USD trades normally.
    ExpectRejected(Market(Side::kBuy, "0.5", kSymbol));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "0.5", "ETH/USD")));

    // Position-reducing exit on BTC/USD still passes, even when GetFills fails.
    venue->fail_fills = true;
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1.5", kSymbol)));
    ExpectRejected(Market(Side::kSell, "2.5", kSymbol));
}

TEST_F(RiskGateTest,
       AckMismatchCancelsActiveOrderHaltsSymbolAndReturnsParseError) {
    kestrel::testing::ErrorLines errors;
    kestrel::testing::Notices notices;
    Build();

    // 1. Venue returning an OrderAcknowledgement with mismatched client ID:
    // gate cancels the active order, halts BTC/USD, and returns AckMismatch.
    venue->ack_override = types::OrderAcknowledgement{
        "bad-ord-1", "wrong-cid", types::OrderState::kNew, now};
    OrderRequest req = Market(Side::kBuy, "1", kSymbol);
    req.client_order_id = "expected-cid";
    auto res = gate->PlaceOrder(req);
    ASSERT_FALSE(res);
    EXPECT_TRUE(trading::IsAckMismatch(res.error()));
    EXPECT_EQ(venue->cancels, std::vector<std::string>{"bad-ord-1"});
    EXPECT_TRUE(gate->IsSymbolHalted(kSymbol));
    EXPECT_GE(errors.Count("acknowledgement mismatch"), 1u);
    EXPECT_EQ(notices.Count("risk: symbol BTC/USD halted:"), 1u);

    // 2. Venue itself returning AckMismatchError on ETH/USD halts ETH/USD too.
    venue->ack_override.reset();
    venue->place_error =
        trading::AckMismatchError("binanceus", "quantity mismatch");
    auto eth_res = gate->PlaceOrder(Market(Side::kBuy, "1", "ETH/USD"));
    ASSERT_FALSE(eth_res);
    EXPECT_TRUE(gate->IsSymbolHalted("ETH/USD"));
    EXPECT_EQ(notices.Count("risk: symbol ETH/USD halted:"), 1u);

    // 3. PlaceOco with duplicate leg IDs cancels and halts SOL/USD.
    venue->place_error.reset();
    venue->oco = true;
    venue->oco_ack_override = types::OcoAcknowledgement{
        {"dup-1", "", types::OrderState::kNew, now},
        {"dup-1", "", types::OrderState::kNew, now},
    };
    types::OcoRequest oco;
    oco.symbol = "SOL/USD";
    oco.side = Side::kSell;
    oco.quantity = D("1");
    oco.limit_price = D("200");
    oco.stop_price = D("150");
    venue->positions = {{types::Symbol("SOL/USD"), D("2"), D("180"), D("0")}};
    auto oco_res = gate->PlaceOco(oco);
    ASSERT_FALSE(oco_res);
    EXPECT_TRUE(trading::IsAckMismatch(oco_res.error()));
    EXPECT_TRUE(gate->IsSymbolHalted("SOL/USD"));
}

TEST_F(RiskGateTest, SharedAccountVenueIgnoresForeignAndImpossibleFills) {
    kestrel::testing::ErrorLines errors;
    limits.max_daily_loss = D("10");
    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-thisrun-";
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());

    // Place a buy through the gate -> "order-1" is remembered as owned.
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", kSymbol)));

    types::Fill own_buy;
    own_buy.fill_id = "f-own-buy";
    own_buy.order_id = "order-1";
    own_buy.symbol = kSymbol;
    own_buy.side = Side::kBuy;
    own_buy.quantity = D("1");
    own_buy.price = D("100");
    own_buy.time = now + std::chrono::seconds(1);

    // A manual / other-run sell at a huge loss ("foreign-order" has no
    // kst-thisrun- client ID) and an impossible fill with price 0: neither
    // may corrupt P&L or trip max_daily_loss!
    types::Fill foreign_buy = own_buy;
    foreign_buy.fill_id = "f-foreign-buy";
    foreign_buy.order_id = "foreign-1";
    types::Fill foreign_sell = own_buy;
    foreign_sell.fill_id = "f-foreign-sell";
    foreign_sell.order_id = "foreign-2";
    foreign_sell.side = Side::kSell;
    foreign_sell.price = D("50");  // -50 loss if counted!

    types::Fill bad_fill = own_buy;
    bad_fill.fill_id = "f-bad";
    bad_fill.price = D("0");

    venue->fills = {own_buy, foreign_buy, foreign_sell, bad_fill};
    now += std::chrono::seconds(2);
    // Entry still allowed because foreign_sell and bad_fill were ignored!
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", kSymbol)));
    EXPECT_GE(errors.Count("impossible values"), 1u);

    // Now an owned sell with kst-thisrun- prefix realizes -20 loss -> blocks!
    types::Fill own_sell = own_buy;
    own_sell.fill_id = "f-own-sell";
    own_sell.order_id = "unseen-but-prefixed";
    own_sell.client_order_id = "kst-thisrun-9";
    own_sell.side = Side::kSell;
    own_sell.price = D("80");
    own_sell.time = now + std::chrono::seconds(1);
    venue->fills.push_back(own_sell);
    now += std::chrono::seconds(2);
    ExpectRejected(Market(Side::kBuy, "1", kSymbol));
}

TEST_F(RiskGateTest, OpenOcoQuantityCountsOnceInExposureAndHaltedExits) {
    limits.shorts = true;
    limits.max_position_notional = D("200");
    Build();
    gate->NoteReferencePrice(kSymbol, D("100"));

    // Open buy OCO of 1 BTC (two resting legs sharing oco_id "oco-1"):
    // SideExposure counts 1 BTC (100 notional), leaving room for another 1 BTC
    // buy (total 200 <= 200), whereas counting both legs would reject at 300.
    types::OrderStatus oco_buy_lim;
    oco_buy_lim.order_id = "b-lim";
    oco_buy_lim.oco_id = "oco-1";
    oco_buy_lim.symbol = kSymbol;
    oco_buy_lim.side = Side::kBuy;
    oco_buy_lim.type = OrderType::kLimit;
    oco_buy_lim.quantity = D("1");
    types::OrderStatus oco_buy_stp = oco_buy_lim;
    oco_buy_stp.order_id = "b-stp";
    oco_buy_stp.type = OrderType::kStop;
    venue->open_orders = {oco_buy_lim, oco_buy_stp};
    ASSERT_OK(gate->PlaceOrder(Limit(Side::kBuy, "1", "100")));
    ExpectRejected(Limit(Side::kBuy, "1.1", "100"));

    // Halted with 2 BTC held and a 1-BTC closing sell OCO resting: the OCO
    // exits at most 1 BTC, so selling the remaining 1 BTC passes, while 1.1 is
    // refused.
    ASSERT_OK(gate->Halt("manual"));
    venue->positions = {{kSymbol, D("2"), D("100"), D("0")}};
    types::OrderStatus oco_sell_lim = oco_buy_lim;
    oco_sell_lim.order_id = "s-lim";
    oco_sell_lim.oco_id = "oco-sell";
    oco_sell_lim.side = Side::kSell;
    types::OrderStatus oco_sell_stp = oco_sell_lim;
    oco_sell_stp.order_id = "s-stp";
    oco_sell_stp.type = OrderType::kStop;
    venue->open_orders = {oco_sell_lim, oco_sell_stp};
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));
    ExpectRejected(Market(Side::kSell, "1.1"));
}

TEST_F(RiskGateTest,
       StreamExecutionsForwardsLivenessAndCatchUpThroughRiskAndSessionGates) {
    venue->pushes = true;
    venue->pushes_live_on_subscribe = false;
    Build();
    // Wrap RiskGatedVenue inside SessionGatedVenue on a closed market to verify
    // both layers forward `.live` and `.catch_up` updates intact.
    auto shut_hours = std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false);
    trading::SessionGatedVenue session_gate(
        std::shared_ptr<trading::TradingVenue>(std::move(gate)), shut_hours,
        [] { return types::FromEpochSeconds(0); });

    std::vector<trading::ExecutionUpdate> seen;
    auto sub = session_gate.StreamExecutions(
        [&](const trading::ExecutionUpdate& u) { seen.push_back(u); });
    ASSERT_OK(sub);

    venue->Push(trading::ExecutionUpdate{.live = true});
    venue->Push(trading::ExecutionUpdate{.live = false});
    venue->Push(trading::ExecutionUpdate{.catch_up = true});
    types::Fill fill;
    fill.fill_id = "f-1";
    fill.order_id = "o-1";
    fill.symbol = kSymbol;
    fill.quantity = D("1");
    fill.price = D("100");
    types::OrderStatus status;
    status.order_id = "o-1";
    status.state = types::OrderState::kFilled;
    venue->Push(trading::ExecutionUpdate{fill, status, true, true});

    ASSERT_EQ(seen.size(), 4u);
    EXPECT_EQ(seen[0].live, std::optional<bool>(true));
    EXPECT_FALSE(seen[0].catch_up);
    EXPECT_FALSE(seen[0].fill.has_value());
    EXPECT_FALSE(seen[0].order.has_value());

    EXPECT_EQ(seen[1].live, std::optional<bool>(false));
    EXPECT_FALSE(seen[1].catch_up);

    EXPECT_FALSE(seen[2].live.has_value());
    EXPECT_TRUE(seen[2].catch_up);

    EXPECT_EQ(seen[3].live, std::optional<bool>(true));
    EXPECT_TRUE(seen[3].catch_up);
    ASSERT_TRUE(seen[3].fill.has_value());
    EXPECT_EQ(seen[3].fill->fill_id, "f-1");
    ASSERT_TRUE(seen[3].order.has_value());
    EXPECT_EQ(seen[3].order->order_id, "o-1");
    sub->reset();
}

TEST_F(RiskGateTest,
       UnansweredPlacementHoldsNewEntriesWhileAllowingExitsStopsAndCancels) {
    kestrel::testing::Notices notices;
    limits.max_daily_loss = D("500");
    venue->oco = true;
    venue->cancel_result = trading::CancelOutcome::kCancelled;
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());

    // 1. Unanswered entry (kTimeout) holds new entries on BTC/USD (emitting a
    // notice), while other symbols and cancels remain unaffected.
    venue->reject_category = ErrorCategory::kTimeout;
    auto unanswered = gate->PlaceOrder(Market(Side::kBuy, "1", kSymbol));
    ASSERT_FALSE(unanswered);
    EXPECT_TRUE(unanswered.error().MayHaveTakenEffect());
    EXPECT_TRUE(gate->IsEntryHeld(kSymbol));
    EXPECT_FALSE(gate->IsSymbolHalted(kSymbol));
    EXPECT_GE(notices.Count("holding new entries in BTC/USD"), 1u);
    ASSERT_TRUE(gate->LastPendingPlacement().has_value());
    const std::uint64_t hold_id = gate->LastPendingPlacement()->id;
    EXPECT_GT(hold_id, 0u);

    venue->reject_category.reset();
    // Duplicate entry on BTC/USD (PlaceOrder and buy PlaceOco) is blocked!
    ExpectRejected(Market(Side::kBuy, "1", kSymbol));
    types::OcoRequest buy_oco{kSymbol, Side::kBuy, D("1"), D("95"), D("105")};
    auto blocked_oco = gate->PlaceOco(buy_oco);
    ASSERT_FALSE(blocked_oco);
    EXPECT_EQ(blocked_oco.error().category, ErrorCategory::kRejected);

    // Other symbols and cancels are never blocked.
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", "ETH/USD")));
    ASSERT_OK(gate->CancelOrder("open-99"));
    ASSERT_OK(gate->CancelAll());

    // Without shorts, a sale passes the hold even with nothing held or the
    // holdings unreadable: it cannot add to a position (the venue refuses
    // what is not held), and an exit must never be blocked.
    venue->fail_balances = true;
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1", kSymbol)));
    venue->fail_balances = false;

    // 2. Adopted/starting spot balance on non-short pair allows market exit,
    // protective stop, and closing OCO even when GetPositions() is empty!
    venue->balances = {{"BTC", D("1.5"), D("1.5"), D("0")}};
    OrderRequest stop_close = Market(Side::kSell, "1", kSymbol);
    stop_close.type = OrderType::kStop;
    stop_close.stop_price = D("90");
    ASSERT_OK(gate->PlaceOrder(stop_close));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1.5", kSymbol)));
    types::OcoRequest sell_oco{kSymbol, Side::kSell, D("1"), D("120"), D("90")};
    ASSERT_OK(gate->PlaceOco(sell_oco));
    // So does selling more than held (the venue refuses the excess).
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "2", kSymbol)));

    // 3. Even if an exit/stop ITSELF fails with kTimeout while held, retrying
    // that exit/stop is NOT blocked!
    venue->reject_category = ErrorCategory::kNetwork;
    auto failed_exit = gate->PlaceOrder(Market(Side::kSell, "1", kSymbol));
    ASSERT_FALSE(failed_exit);
    const std::uint64_t exit_hold_id = gate->LastPendingPlacement()->id;
    venue->reject_category.reset();
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1", kSymbol)));
    ASSERT_OK(gate->PlaceOrder(stop_close));

    // Release the unanswered exit hold; the entry hold remains until its fill
    // arrives or ReleaseEntryHold is called.
    gate->ReleaseEntryHold(kSymbol, exit_hold_id);
    EXPECT_TRUE(gate->IsEntryHeld(kSymbol));

    // 4. When CatchUpFills observes the unanswered entry's full fill (matched
    // via OwnedOrders), the entry hold auto-releases inside Admit so the next
    // entry succeeds immediately!
    venue->shared_account_fills = true;
    types::OrderStatus claimed_st;
    claimed_st.order_id = "late-ord-1";
    claimed_st.symbol = kSymbol;
    claimed_st.side = Side::kBuy;
    claimed_st.type = OrderType::kMarket;
    claimed_st.quantity = D("1");
    claimed_st.filled_quantity = D("1");
    claimed_st.state = types::OrderState::kFilled;
    claimed_st.created_time = now;
    venue->order_states["late-ord-1"] = claimed_st;

    types::Fill late_fill;
    late_fill.fill_id = "f-late-1";
    late_fill.order_id = "late-ord-1";
    late_fill.symbol = kSymbol;
    late_fill.side = Side::kBuy;
    late_fill.quantity = D("1");
    late_fill.price = D("100");
    late_fill.time = now + std::chrono::seconds(1);
    venue->fills = {late_fill};
    now += std::chrono::seconds(2);

    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1", kSymbol)));
    EXPECT_FALSE(gate->IsEntryHeld(kSymbol));

    // 5. Short position cover is allowed while entry-held when shorts=true.
    RiskLimits short_limits;
    short_limits.shorts = true;
    auto svenue = std::make_shared<RecordingVenue>();
    svenue->positions = {{types::Symbol("SPY"), D("-10"), D("500"), D("0")}};
    RiskGatedVenue sgate(svenue, short_limits, [this] { return now; });
    svenue->reject_category = ErrorCategory::kTimeout;
    ASSERT_FALSE(sgate.PlaceOrder(Market(Side::kSell, "5", "SPY")));
    EXPECT_TRUE(sgate.IsEntryHeld("SPY"));
    svenue->reject_category.reset();
    // Adding to the short is blocked, covering <= 10 shares is allowed!
    auto add_short = sgate.PlaceOrder(Market(Side::kSell, "5", "SPY"));
    ASSERT_FALSE(add_short);
    EXPECT_EQ(add_short.error().category, ErrorCategory::kRejected);
    ASSERT_OK(sgate.PlaceOrder(Market(Side::kBuy, "10", "SPY")));
    auto over_cover = sgate.PlaceOrder(Market(Side::kBuy, "11", "SPY"));
    ASSERT_FALSE(over_cover);
    EXPECT_EQ(over_cover.error().category, ErrorCategory::kRejected);
}

// A spot venue reports no positions: what a strategy took over at its start
// (adopt_holdings) reaches the gate through AdoptPositions, at its cost.
TEST_F(RiskGateTest, AnAdoptedHoldingIsClosedByThePositionLossLimit) {
    limits.max_loss_per_position = D("30");
    Build();
    gate->ResetDailyBaseline({}, now);
    ASSERT_OK(gate->AdoptPositions({HoldingOf("1", "100")}));
    gate->NoteReferencePrice(kSymbol, D("71"));  // -29
    EXPECT_TRUE(venue->orders.empty());

    now += std::chrono::seconds(1);
    gate->NoteReferencePrice(kSymbol, D("70"));  // -30
    ASSERT_EQ(venue->orders.size(), 1u);
    EXPECT_EQ(venue->orders[0].side, Side::kSell);
    EXPECT_EQ(venue->orders[0].type, OrderType::kMarket);
    EXPECT_EQ(venue->orders[0].quantity, D("1"));
}

TEST_F(RiskGateTest, AnAdoptedHoldingCanBeSoldWhileHalted) {
    Build();
    gate->ResetDailyBaseline({}, now);
    ASSERT_OK(gate->AdoptPositions({HoldingOf("2", "100")}));
    ASSERT_OK(gate->Halt("test"));
    ExpectRejected(Market(Side::kBuy, "1"));
    ExpectRejected(Market(Side::kSell, "2.5"));  // more than was adopted
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "2")));
}

TEST_F(RiskGateTest, AnAdoptedHoldingsSaleCountsTowardsTheDailyLossAtItsCost) {
    limits.max_daily_loss = D("50");
    Build();
    gate->ResetDailyBaseline({}, now);
    ASSERT_OK(gate->AdoptPositions({HoldingOf("1", "100")}));
    // Taking it over is not a fill: no loss, though it is far below its cost.
    gate->NoteReferencePrice(kSymbol, D("10"));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "0.1")));

    now += std::chrono::seconds(1);
    venue->fills = {FillOf("s", Side::kSell, "1", "40", now)};  // -60 on 100
    auto refused = gate->PlaceOrder(Market(Side::kBuy, "0.1"));
    ASSERT_FALSE(refused);
    EXPECT_NE(refused.error().message.find("daily loss limit reached"),
              std::string::npos)
        << refused.error().message;
}

TEST_F(RiskGateTest, AdoptingStartsTheLossCountIfNoneWasStarted) {
    limits.max_daily_loss = D("50");
    Build();
    ASSERT_OK(gate->AdoptPositions({HoldingOf("1", "100")}));
    now += std::chrono::seconds(1);
    venue->fills = {FillOf("s", Side::kSell, "1", "40", now)};
    ExpectRejected(Market(Side::kBuy, "0.1"));
}

// The runner starts the count a lead before the start, as a venue whose clock
// is behind ours can stamp a fill of an order placed just after the start
// before it.
TEST_F(RiskGateTest, TheLeadCountsTheRunsOwnFillStampedBeforeTheStartOnce) {
    limits.max_daily_loss = D("15");
    Build();
    const types::Timestamp start = now;
    gate->ResetDailyBaseline({}, start, {}, std::chrono::seconds(30));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));  // order-1
    EXPECT_EQ(venue->last_fills_since.load(),
              start - std::chrono::seconds(30));

    types::Fill early = FillOf("early", Side::kBuy, "1", "100",
                               start - std::chrono::seconds(5), "10");
    early.order_id = "order-1";
    venue->fills = {early};
    now += std::chrono::seconds(1);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));  // lost 10 of 15
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));  // not 20

    types::Fill later = FillOf("later", Side::kBuy, "1", "100", now, "5");
    later.order_id = "order-1";
    venue->fills.push_back(later);
    ExpectRejected(Market(Side::kBuy, "1"));  // 15: the early fee counted
}

TEST_F(RiskGateTest,
       TheLeadDoesNotCountAnotherOrdersFillStampedBeforeTheStart) {
    limits.max_daily_loss = D("10");
    Build();
    const types::Timestamp start = now;
    gate->ResetDailyBaseline({}, start, {}, std::chrono::seconds(30));
    // An earlier run's order and a manual one: a venue that does not share
    // its fills reports them as the run's, but the gate placed neither.
    types::Fill earlier = FillOf("earlier", Side::kBuy, "1", "100",
                                 start - std::chrono::seconds(5), "10");
    earlier.order_id = "earlier-run-order";
    types::Fill manual = FillOf("manual", Side::kBuy, "1", "100",
                                start - std::chrono::seconds(1), "10");
    venue->fills = {earlier, manual};
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));

    // Once the lead has passed after the start too, they are dropped: still
    // not counted.
    now += std::chrono::seconds(30);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));

    // Nor are their coins held: a halted gate does not let them be sold.
    ASSERT_OK(gate->Halt("test"));
    ExpectRejected(Market(Side::kSell, "1"));
}

// A lead fill whose ownership cannot be checked (GetOrder keeps failing) is
// read again only until the lead has passed after the start, then dropped:
// not counted, and no longer looked up.
TEST_F(RiskGateTest, AnUncheckableLeadFillIsDroppedOnceTheLeadHasPassed) {
    limits.max_daily_loss = D("10");
    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-1-";
    Build();
    const types::Timestamp start = now;
    gate->ResetDailyBaseline({}, start, {}, std::chrono::seconds(30));
    types::Fill early = FillOf("early", Side::kBuy, "1", "100",
                               start - std::chrono::seconds(5), "10");
    early.order_id = "x";
    venue->fills = {early};
    venue->per_order_errors["x"] = ErrorCategory::kRateLimit;
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    const int first = venue->get_order_calls;
    EXPECT_GT(first, 0);

    now += std::chrono::seconds(30);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));  // dropped
    const int dropped = venue->get_order_calls;
    // It could be checked now, but it is gone.
    venue->per_order_errors.erase("x");
    types::OrderStatus x;
    x.order_id = "x";
    x.symbol = kSymbol;
    x.client_order_id = "kst-1-9";
    venue->order_states["x"] = x;
    now += std::chrono::seconds(1);
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));
    EXPECT_EQ(venue->get_order_calls, dropped);
}

// The venue can report a fill before the gate has its order's ID (here,
// read while checking that very order): it is read again until the lead has
// passed after the start, and counted once the order is known.
TEST_F(RiskGateTest, ALeadFillReadBeforeItsOrderIsKnownCountsOnceItIs) {
    limits.max_daily_loss = D("10");
    Build();
    const types::Timestamp start = now;
    gate->ResetDailyBaseline({}, start, {}, std::chrono::seconds(30));
    types::Fill early = FillOf("early", Side::kBuy, "1", "100",
                               start - std::chrono::seconds(5), "10");
    early.order_id = "order-1";
    venue->fills = {early};
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));  // becomes order-1

    now += std::chrono::seconds(1);
    ExpectRejected(Market(Side::kBuy, "1"));  // its fee, 10, counted now
}

// The day never goes back: yesterday's fill read after midnight (here, one
// whose order could not be checked at first) counts towards today rather
// than restarting today's count.
TEST_F(RiskGateTest, AFillFromYesterdayReadAfterMidnightKeepsTodaysLoss) {
    limits.max_daily_loss = D("15");
    venue->shared_account_fills = true;
    venue->client_id_prefix = "kst-1-";
    const auto midnight = std::chrono::floor<std::chrono::days>(now) +
                          std::chrono::days(1);
    now = midnight - std::chrono::minutes(1);
    Build();
    ASSERT_OK(gate->ResetDailyBaseline());
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));  // order-1

    types::Fill late = FillOf("late", Side::kBuy, "1", "100",
                              midnight - std::chrono::seconds(30), "5");
    late.order_id = "x";
    venue->per_order_errors["x"] = ErrorCategory::kRateLimit;
    now = midnight + std::chrono::minutes(1);
    types::Fill today = FillOf("today", Side::kBuy, "1", "100", now, "10");
    today.order_id = "order-1";
    venue->fills = {late, today};
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "1")));  // 10 of 15 today

    venue->per_order_errors.erase("x");
    types::OrderStatus x;
    x.order_id = "x";
    x.symbol = kSymbol;
    x.client_order_id = "kst-1-9";
    venue->order_states["x"] = x;
    now += std::chrono::seconds(1);
    ExpectRejected(Market(Side::kBuy, "1"));  // 15: today's 10 not reset
}

TEST_F(RiskGateTest, AdoptedDustIsIgnoredByLimitsHaltAndPositionCloses) {
    limits.max_loss_per_position = D("0.0001");
    limits.max_drawdown_close = D("0.0001");
    limits.max_position_notional = D("100");
    Build();
    types::SymbolInfo info;
    info.symbol = kSymbol;
    info.lot_size = D("0.00001");
    info.min_order_size = D("0.0001");
    info.min_notional = D("10");
    gate->SetSymbolInfo([info](const types::Symbol&) {
        return types::Result<types::SymbolInfo>(info);
    });
    gate->ResetDailyBaseline({}, now);
    gate->NoteReferencePrice(kSymbol, D("90000"));

    // Below lot_size (0.00000995), below min_order_size (0.00005), and below
    // min_notional at current price 90000 (0.0001 * 90000 = 9 < 10, even with
    // higher historical cost 200000).
    for (const char* qty : {"0.00000995", "0.00005", "0.0001"}) {
        ASSERT_OK(gate->AdoptPositions({HoldingOf(qty, "200000")}));
    }

    // Price drop triggers neither max_loss_per_position nor max_drawdown_close.
    now += std::chrono::seconds(2);
    gate->NoteReferencePrice(kSymbol, D("10000"));
    EXPECT_FALSE(gate->IsHalted());
    EXPECT_TRUE(venue->orders.empty());

    // Dust was not added to position notional (0.01 * 10000 == 100 limit).
    ASSERT_OK(gate->PlaceOrder(Market(Side::kBuy, "0.01")));
    EXPECT_EQ(venue->orders.size(), 1u);

    // While halted, adopted dust does not authorize a position-reducing sell.
    ASSERT_OK(gate->Halt("test"));
    ExpectRejected(Market(Side::kSell, "0.0001"));
}

TEST_F(RiskGateTest, StartingAndPostExitDustAreIgnoredByCloseChecks) {
    limits.max_loss_per_position = D("0.01");
    limits.max_drawdown_close = D("0.01");
    venue->positions = {HoldingOf("0.00005", "90000")};
    Build();
    types::SymbolInfo info;
    info.symbol = kSymbol;
    info.lot_size = D("0.00001");
    info.min_order_size = D("0.0001");
    info.min_notional = D("10");
    gate->SetSymbolInfo([info](const types::Symbol&) {
        return types::Result<types::SymbolInfo>(info);
    });
    gate->NoteReferencePrice(kSymbol, D("90000"));
    ASSERT_OK(gate->ResetDailyBaseline());

    now += std::chrono::seconds(2);
    gate->NoteReferencePrice(kSymbol, D("10000"));
    EXPECT_FALSE(gate->IsHalted());
    EXPECT_TRUE(venue->orders.empty());
}

TEST_F(RiskGateTest, MinNotionalDustIsIgnoredBeforeAnyReferencePriceIsNoted) {
    for (const bool via_adopt : {false, true}) {
        limits = RiskLimits{};
        limits.max_drawdown = D("50");
        venue = std::make_shared<kestrel::testing::RecordingVenue>();
        Build();
        types::SymbolInfo info;
        info.symbol = kSymbol;
        info.lot_size = D("0.00001");
        info.min_order_size = D("0.0001");
        info.min_notional = D("10");
        gate->SetSymbolInfo([info](const types::Symbol&) {
            return types::Result<types::SymbolInfo>(info);
        });

        // 0.0001 * 90000 = 9 < 10 min_notional, before NoteReferencePrice runs
        // on kSymbol.
        if (via_adopt) {
            gate->ResetDailyBaseline({}, now);
            ASSERT_OK(gate->AdoptPositions({HoldingOf("0.0001", "90000")}));
        } else {
            gate->ResetDailyBaseline({HoldingOf("0.0001", "90000")}, now);
        }

        // Another symbol can still trade under max_drawdown even while kSymbol
        // has no reference price in mPrices.
        gate->NoteReferencePrice("ETH/USD", D("2000"));
        types::OrderRequest eth_buy;
        eth_buy.symbol = "ETH/USD";
        eth_buy.side = Side::kBuy;
        eth_buy.type = OrderType::kMarket;
        eth_buy.quantity = D("0.1");
        ASSERT_OK(gate->PlaceOrder(eth_buy));

        ASSERT_OK(gate->Halt("test"));
        ExpectRejected(Market(Side::kSell, "0.0001"));
    }
}

TEST_F(RiskGateTest, EntryHoldDoesNotTreatDustAsAReduciblePosition) {
    limits.shorts = true;
    venue->positions = {HoldingOf("0.00005", "90000")};
    Build();
    types::SymbolInfo info;
    info.symbol = kSymbol;
    info.lot_size = D("0.00001");
    info.min_order_size = D("0.0001");
    info.min_notional = D("10");
    gate->SetSymbolInfo([info](const types::Symbol&) {
        return types::Result<types::SymbolInfo>(info);
    });
    gate->NoteReferencePrice(kSymbol, D("90000"));
    ASSERT_OK(gate->ResetDailyBaseline());

    // Trigger an unanswered-order entry hold on kSymbol.
    venue->reject_category = ErrorCategory::kTimeout;
    EXPECT_FALSE(gate->PlaceOrder(Market(Side::kBuy, "1")));
    venue->reject_category.reset();
    ASSERT_TRUE(gate->IsEntryHeld(kSymbol));

    // Dust on the venue does not let a sell bypass the unanswered-order hold,
    // whereas a non-dust long position still allows a reducing exit.
    ExpectRejected(Market(Side::kSell, "0.00005"));
    venue->positions = {HoldingOf("1", "90000")};
    ASSERT_OK(gate->PlaceOrder(Market(Side::kSell, "1")));
}

}  // namespace
