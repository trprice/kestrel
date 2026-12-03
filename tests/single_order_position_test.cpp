#include "kestrel/strategy/single_order_position.hpp"

#include "kestrel/strategy/orders.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::RecordingVenue;
using strategy::SingleOrderPosition;
using Change = SingleOrderPosition::Change;
using types::OrderState;
using types::Side;

class FakeContext : public strategy::Context {
   public:
    types::Timestamp Now() const override { return types::FromEpochSeconds(0); }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(const types::Symbol&) override {
        if (lot.Sign() > 0) {
            return types::SymbolInfo{"BTC/USD", D("0.01"), lot, lot, {}};
        }
        return types::MakeError(types::ErrorCategory::kNotFound, "none");
    }
    std::span<const types::Bar> Bars(const types::Symbol&,
                                     types::Timeframe) const override {
        return {};
    }

    const strategy::LogContext& Log() const override { return log; }

    RecordingVenue venue;
    types::Decimal lot;
    strategy::LogContext log;
};

types::Fill Part(Side side, const char* quantity, const char* price = "100",
                 const std::string& order = "order-1") {
    types::Fill fill;
    fill.order_id = order;
    fill.symbol = "BTC/USD";
    fill.side = side;
    fill.quantity = D(quantity);
    fill.price = D(price);
    return fill;
}

types::OrderStatus Closed(const std::string& order, OrderState state,
                          const char* filled) {
    types::OrderStatus status;
    status.order_id = order;
    status.symbol = "BTC/USD";
    status.state = state;
    status.filled_quantity = D(filled);
    return status;
}

SingleOrderPosition Position() {
    return SingleOrderPosition("BTC/USD", D("1"));
}

TEST(SingleOrderPositionTest, LogsWithTheSymbolInTheContextOnce) {
    std::vector<std::string> lines;
    const auto sink = [&](strategy::LogContext::Level, std::string_view line) {
        lines.emplace_back(line);
    };
    FakeContext context;
    // Added when the context lacks it, as outside a runner.
    context.log = strategy::LogContext("ma_crossover", sink);
    auto position = Position();
    ASSERT_TRUE(position.Buy(context));
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_TRUE(lines[0].starts_with("ma_crossover symbol=BTC/USD: buy 1 "))
        << lines[0];

    // Kept as it is when the runner has set it.
    lines.clear();
    context.log = context.log.With("symbol", "BTC/USD").With("run", "7");
    auto other = Position();
    ASSERT_TRUE(other.Buy(context));
    ASSERT_EQ(lines.size(), 1u);
    EXPECT_TRUE(
        lines[0].starts_with("ma_crossover symbol=BTC/USD run=7: buy 1 "))
        << lines[0];
}

TEST(SingleOrderPositionTest, AnOrderFilledInOnePieceEntersAndExits) {
    FakeContext context;
    auto position = Position();
    ASSERT_TRUE(position.Buy(context));
    EXPECT_TRUE(position.Busy());
    EXPECT_FALSE(position.Buy(context));  // one order at a time
    EXPECT_EQ(context.venue.orders.size(), 1u);

    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1")),
              Change::kEntered);
    EXPECT_FALSE(position.Busy());
    EXPECT_TRUE(position.Long());
    EXPECT_EQ(position.Held(), D("1"));
    EXPECT_EQ(position.EntryPrice(), D("100"));

    ASSERT_TRUE(position.Sell(context));
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].quantity, D("1"));
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "1", "110", "order-2")),
        Change::kExited);
    EXPECT_FALSE(position.Long());
    EXPECT_EQ(position.EntryPrice(), D("0"));
}

TEST(SingleOrderPositionTest, AnEntryFilledInPartsIsOneEntryAtTheAveragePrice) {
    FakeContext context;
    auto position = Position();
    ASSERT_TRUE(position.Buy(context));
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.4", "100")),
              Change::kNone);
    EXPECT_TRUE(position.Busy());
    EXPECT_FALSE(position.Long());
    EXPECT_FALSE(position.Sell(context));  // still buying
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.6", "105")),
              Change::kEntered);
    EXPECT_FALSE(position.Busy());
    EXPECT_EQ(position.Held(), D("1"));
    EXPECT_EQ(position.EntryPrice(), D("103"));
}

TEST(SingleOrderPositionTest, AnExitFilledInPartsStaysBusyUntilTheLastPart) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "1"));
    position.Sell(context);
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.3", "100", "order-2")),
        Change::kNone);
    // Not flat yet, and nothing new can be sent: no buy against the rest of
    // the sell.
    EXPECT_TRUE(position.Long());
    EXPECT_TRUE(position.Busy());
    EXPECT_FALSE(position.Buy(context));
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.7", "100", "order-2")),
        Change::kExited);
    EXPECT_FALSE(position.Long());
    EXPECT_EQ(position.Held(), D("0"));
}

TEST(SingleOrderPositionTest, AnEntryClosedPartlyFilledHoldsWhatItBought) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    // The close can come before its fill, or after.
    EXPECT_EQ(position.OnOrderUpdate(
                  context, Closed("order-1", OrderState::kCancelled, "0.25")),
              Change::kNone);
    EXPECT_TRUE(position.Busy());
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.25")),
              Change::kEntered);
    EXPECT_EQ(position.Held(), D("0.25"));

    position.Sell(context);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.25"));

    auto after = Position();
    after.Buy(context);
    EXPECT_EQ(after.OnFill(context, Part(Side::kBuy, "0.25", "100", "order-3")),
              Change::kNone);
    EXPECT_EQ(after.OnOrderUpdate(
                  context, Closed("order-3", OrderState::kExpired, "0.25")),
              Change::kEntered);
    EXPECT_FALSE(after.Busy());
}

TEST(SingleOrderPositionTest, ACloseReportingLessThanHasFilledGoesByTheFills) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "0.4"));
    // The venue's cancel says nothing filled, though 0.4 has.
    EXPECT_EQ(position.OnOrderUpdate(
                  context, Closed("order-1", OrderState::kCancelled, "0")),
              Change::kEntered);
    EXPECT_FALSE(position.Busy());
    EXPECT_EQ(position.Held(), D("0.4"));
}

TEST(SingleOrderPositionTest, AnExitClosedPartlyFilledStaysLongForTheRest) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "1"));
    position.Sell(context);
    position.OnFill(context, Part(Side::kSell, "0.4", "100", "order-2"));
    EXPECT_EQ(position.OnOrderUpdate(
                  context, Closed("order-2", OrderState::kCancelled, "0.4")),
              Change::kNone);
    EXPECT_FALSE(position.Busy());
    EXPECT_TRUE(position.Long());
    EXPECT_EQ(position.Held(), D("0.6"));

    ASSERT_TRUE(position.Sell(context));
    EXPECT_EQ(context.venue.orders[2].quantity, D("0.6"));
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.6", "100", "order-3")),
        Change::kExited);
}

TEST(SingleOrderPositionTest, AnOrderClosedWithoutAFillLeavesItWhereItWas) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    EXPECT_EQ(position.OnOrderUpdate(
                  context, Closed("order-1", OrderState::kRejected, "0")),
              Change::kNone);
    EXPECT_FALSE(position.Busy());
    EXPECT_FALSE(position.Long());

    // Only a close counts, and only of its own order.
    position.Buy(context);
    position.OnOrderUpdate(context, Closed("order-2", OrderState::kNew, "0"));
    position.OnOrderUpdate(context,
                           Closed("order-9", OrderState::kCancelled, "0"));
    EXPECT_TRUE(position.Busy());
}

TEST(SingleOrderPositionTest, OrdersTheVenueRefusesAreNotWaitedOn) {
    FakeContext context;
    auto position = Position();
    context.venue.reject_orders = true;
    EXPECT_FALSE(position.Buy(context));
    EXPECT_FALSE(position.Busy());

    context.venue.reject_orders = false;
    context.venue.ack_state = OrderState::kExpired;  // closed at once
    EXPECT_FALSE(position.Buy(context));
    EXPECT_FALSE(position.Busy());
}

TEST(SingleOrderPositionTest, ACoinFeeIsOffWhatIsHeldAndTheSellIsInLots) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    position.Buy(context);
    auto fill = Part(Side::kBuy, "1");
    fill.fee = D("0.001");
    fill.fee_asset = "BTC";
    position.OnFill(context, fill);
    EXPECT_EQ(position.Held(), D("0.999"));
    position.Sell(context);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.99"));
    position.OnFill(context, Part(Side::kSell, "0.99", "100", "order-2"));
    EXPECT_FALSE(position.Long());
    EXPECT_EQ(position.Held(), D("0.009"));  // goes with the next exit
}

TEST(SingleOrderPositionTest, LessThanALotIsDustAndCountsAsFlat) {
    FakeContext context;
    context.lot = D("0.01");
    SingleOrderPosition position("BTC/USD", D("0.01"));
    position.Buy(context);
    auto fill = Part(Side::kBuy, "0.01");
    fill.fee = D("0.00001");
    fill.fee_asset = "BTC";
    position.OnFill(context, fill);
    EXPECT_FALSE(position.Sell(context));
    EXPECT_EQ(context.venue.orders.size(), 1u);
    EXPECT_FALSE(position.Long());
    EXPECT_FALSE(position.Busy());
}

TEST(SingleOrderPositionTest, AnOrderTheVenueFilledShortIsDoneAtWhatItFilled) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    position.OnFill(context,
                    Part(Side::kBuy, "0.99"));  // the venue sized it to 0.99
    EXPECT_TRUE(position.Busy());
    // The update can come before the fill, or after.
    EXPECT_EQ(position.OnOrderUpdate(
                  context, Closed("order-1", OrderState::kFilled, "0.99")),
              Change::kEntered);
    EXPECT_FALSE(position.Busy());

    position.Sell(context);
    EXPECT_EQ(position.OnOrderUpdate(
                  context, Closed("order-2", OrderState::kFilled, "0.99")),
              Change::kNone);
    EXPECT_TRUE(position.Busy());
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.99", "100", "order-2")),
        Change::kExited);
}

TEST(SingleOrderPositionTest, TheBuyIsInLots) {
    FakeContext context;
    context.lot = D("0.01");
    SingleOrderPosition position("BTC/USD", D("0.129"));
    ASSERT_TRUE(position.Buy(context));
    EXPECT_EQ(context.venue.orders[0].quantity, D("0.12"));

    SingleOrderPosition tiny("BTC/USD", D("0.009"));
    EXPECT_FALSE(tiny.Buy(context));
    EXPECT_EQ(context.venue.orders.size(), 1u);
}

TEST(SingleOrderPositionTest, AnotherOrdersFillsMoveThePositionToo) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "1"));
    // A risk gate closes it at market.
    EXPECT_EQ(position.OnFill(context, Part(Side::kSell, "1", "90", "gate-1")),
              Change::kExited);
    EXPECT_FALSE(position.Long());
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1", "90", "other-1")),
              Change::kEntered);
    EXPECT_TRUE(position.Long());
    EXPECT_FALSE(position.Busy());
}

TEST(SingleOrderPositionTest, AFillWithoutAnOrderIdIsTheWorkingOrders) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1", "100", "")),
              Change::kEntered);
    EXPECT_FALSE(position.Busy());

    // Nor a quantity: the rest of the order.
    position.Sell(context);
    EXPECT_EQ(position.OnFill(context, Part(Side::kSell, "0", "100", "")),
              Change::kExited);
    EXPECT_FALSE(position.Busy());
    EXPECT_EQ(position.Held(), D("0"));
}

TEST(SingleOrderPositionTest,
     RejectsImpossibleFillValuesAndLogsErrorOnOverfill) {
    FakeContext context;
    std::vector<std::string> errors;
    context.log = strategy::LogContext(
        "test", [&](strategy::LogContext::Level level, std::string_view line) {
            if (level == strategy::LogContext::Level::kError) {
                errors.emplace_back(line);
            }
        });
    auto position = Position();
    ASSERT_TRUE(position.Buy(context));

    // Zero or negative price, negative quantity, and negative fee are rejected.
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.5", "0")),
              Change::kNone);
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.5", "-10")),
              Change::kNone);
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "-0.5", "100")),
              Change::kNone);
    auto neg_fee = Part(Side::kBuy, "0.5", "100");
    neg_fee.fee = D("-0.01");
    EXPECT_EQ(position.OnFill(context, neg_fee), Change::kNone);
    EXPECT_EQ(errors.size(), 4u);
    EXPECT_EQ(position.Held(), D("0"));
    EXPECT_TRUE(position.Busy());

    // Overfill while order-1 is still working (0.6 + 0.7 > 1.0 requested).
    errors.clear();
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.6", "100")),
              Change::kNone);
    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.7", "100")),
              Change::kEntered);
    EXPECT_EQ(errors.size(), 1u);
    EXPECT_NE(errors[0].find("overfilled"), std::string::npos);

    // Overfill arriving after the order already finished (sell 1.3 + extra 0.2
    // on order-2).
    errors.clear();
    ASSERT_TRUE(position.Sell(context));
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "1.3", "100", "order-2")),
        Change::kExited);
    EXPECT_TRUE(errors.empty());
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.2", "100", "order-2")),
        Change::kNone);
    ASSERT_EQ(errors.size(), 1u);
    EXPECT_NE(errors[0].find("overfilled"), std::string::npos);
}

TEST(OrderHelpersTest, SplitFeesAndRound) {
    EXPECT_EQ(strategy::BaseAsset("ETH/USDT"), "ETH");
    EXPECT_TRUE(strategy::ClosedUnfilled(OrderState::kCancelled));
    EXPECT_FALSE(strategy::ClosedUnfilled(OrderState::kFilled));
    EXPECT_FALSE(strategy::ClosedUnfilled(OrderState::kPartiallyFilled));

    auto fill = Part(Side::kBuy, "1");
    fill.fee = D("0.002");
    fill.fee_asset = "USD";
    EXPECT_FALSE(strategy::FeeInBase(fill, "BTC"));
    EXPECT_EQ(strategy::ReceivedOnBuy(fill, "BTC"), D("1"));
    fill.fee_asset = "BTC";
    EXPECT_EQ(strategy::ReceivedOnBuy(fill, "BTC"), D("0.998"));
    EXPECT_FALSE(strategy::FeeInBase(fill, ""));

    FakeContext context;
    EXPECT_EQ(strategy::RoundDownToLot(context, "BTC/USD", D("0.129")),
              D("0.129"));  // no lot size
    context.lot = D("0.01");
    EXPECT_EQ(strategy::RoundDownToLot(context, "BTC/USD", D("0.129")),
              D("0.12"));
}

TEST(SingleOrderPositionTest,
     UnansweredOrderStaysBusyAdoptsLateOrderOrFillAndClearsOnGraceExpiry) {
    // 1. Unanswered Buy stays Busy(), adopts active order ID on OnOrderUpdate,
    // and completes on OnFill.
    {
        FakeContext context;
        auto pos = Position();
        context.venue.reject_category = types::ErrorCategory::kTimeout;
        EXPECT_FALSE(pos.Buy(context));
        EXPECT_TRUE(pos.Busy());
        EXPECT_FALSE(pos.Long());

        // Duplicate Buy while unanswered is suppressed.
        context.venue.reject_category.reset();
        EXPECT_FALSE(pos.Buy(context));
        EXPECT_TRUE(context.venue.orders.empty());

        types::OrderStatus active;
        active.order_id = "late-buy-1";
        active.symbol = "BTC/USD";
        active.side = Side::kBuy;
        active.state = OrderState::kNew;
        active.quantity = D("1");
        EXPECT_EQ(pos.OnOrderUpdate(context, active), Change::kNone);
        EXPECT_TRUE(pos.Busy());

        EXPECT_EQ(pos.OnFill(context, Part(Side::kBuy, "1", "102",
                                           "late-buy-1")),
                  Change::kEntered);
        EXPECT_FALSE(pos.Busy());
        EXPECT_TRUE(pos.Long());
        EXPECT_EQ(pos.Held(), D("1"));
        EXPECT_EQ(pos.EntryPrice(), D("102"));

        // 2. Unanswered Sell adopted directly via OnFill (fill arrives before
        // status poll).
        context.venue.reject_category = types::ErrorCategory::kNetwork;
        EXPECT_FALSE(pos.Sell(context));
        EXPECT_TRUE(pos.Busy());
        context.venue.reject_category.reset();
        EXPECT_EQ(pos.OnFill(context, Part(Side::kSell, "1", "105",
                                           "late-sell-1")),
                  Change::kExited);
        EXPECT_FALSE(pos.Busy());
        EXPECT_FALSE(pos.Long());
    }

    // 3. Grace-period expiry (synthesized kExpired with empty order_id) clears
    // Busy(), while a very late fill arriving afterwards still enters Long()!
    {
        FakeContext context;
        auto pos = Position();
        context.venue.reject_category = types::ErrorCategory::kTimeout;
        EXPECT_FALSE(pos.Buy(context));
        EXPECT_TRUE(pos.Busy());

        types::OrderStatus expired;
        expired.symbol = "BTC/USD";
        expired.side = Side::kBuy;
        expired.state = OrderState::kExpired;
        expired.reason = "unanswered order was not found on the venue";
        EXPECT_EQ(pos.OnOrderUpdate(context, expired), Change::kNone);
        EXPECT_FALSE(pos.Busy());
        EXPECT_FALSE(pos.Long());

        // Very late fill arrives after grace expiry -> still enters cleanly!
        EXPECT_EQ(pos.OnFill(context, Part(Side::kBuy, "1", "101", "schwab-9")),
                  Change::kEntered);
        EXPECT_TRUE(pos.Long());
        EXPECT_EQ(pos.Held(), D("1"));
        EXPECT_EQ(pos.EntryPrice(), D("101"));
    }
}

}  // namespace
