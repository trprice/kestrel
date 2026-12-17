#include "kestrel/strategy/single_order_position.hpp"

#include <memory>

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
using types::OrderType;
using types::Side;

class FakeContext : public strategy::Context {
   public:
    FakeContext() {
        venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    }
    types::Timestamp Now() const override { return types::FromEpochSeconds(0); }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(const types::Symbol&) override {
        if (symbol_info) {
            return *symbol_info;
        }
        if (lot.Sign() > 0) {
            return types::SymbolInfo{"BTC/USD", D("0.01"), lot, lot, {}};
        }
        return types::MakeError(types::ErrorCategory::kNotFound, "none");
    }
    std::span<const types::Bar> Bars(const types::Symbol&,
                                     types::Timeframe) const override {
        return {};
    }
    bool MarketOpen() const override { return market_open; }
    void TrackOrder(const types::OrderStatus& order) override {
        tracked.push_back(order);
    }

    const strategy::LogContext& Log() const override { return log; }

    std::unique_ptr<RecordingVenue> venue_box =
        std::make_unique<RecordingVenue>();
    RecordingVenue& venue = *venue_box;
    types::Decimal lot;
    std::optional<types::SymbolInfo> symbol_info;
    bool market_open = true;
    std::vector<types::OrderStatus> tracked;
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

TEST(SingleOrderPositionTest, AnotherOrdersPartSellStaysLongWithoutAStop) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "1"));
    // Another order sells part of the holding without a stop: stays long in
    // what is left until the remainder is sold too.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.4", "90", "manual-1")),
        Change::kNone);
    EXPECT_TRUE(position.Long());
    EXPECT_EQ(position.Held(), D("0.6"));
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.6", "90", "manual-2")),
        Change::kExited);
    EXPECT_FALSE(position.Long());
    EXPECT_TRUE(position.Held().IsZero());
    EXPECT_FALSE(position.Busy());
    EXPECT_EQ(context.venue.orders.size(), 1u);
}

TEST(SingleOrderPositionTest, AnotherOrdersPartSellResizesARestingStop) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "1"));
    position.SetStop(context, D("90"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].quantity, D("1"));

    // Part of it is sold by another order: still long, and the stop is
    // cancelled and placed again for what is left.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.4", "95", "manual-1")),
        Change::kNone);
    EXPECT_TRUE(position.Long());
    EXPECT_EQ(position.Held(), D("0.6"));
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-2"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, OrderType::kStop);
    EXPECT_EQ(context.venue.orders[2].quantity, D("0.6"));
    EXPECT_EQ(context.venue.orders[2].stop_price, D("90"));

    // The rest sold by it too: flat, and the stop is cancelled.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.6", "95", "manual-1")),
        Change::kExited);
    EXPECT_FALSE(position.Long());
    EXPECT_EQ(context.venue.cancels.back(), "order-3");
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

        EXPECT_EQ(
            pos.OnFill(context, Part(Side::kBuy, "1", "102", "late-buy-1")),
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
        EXPECT_EQ(
            pos.OnFill(context, Part(Side::kSell, "1", "105", "late-sell-1")),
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

TEST(SingleOrderPositionTest,
     RestingStopSizesToLotsDefersWhileClosedAndUpdatesPrice) {
    FakeContext ctx;
    ctx.lot = D("0.01");
    ctx.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    ctx.market_open = false;

    auto pos = Position();
    ASSERT_TRUE(pos.Buy(ctx));
    auto buy = Part(Side::kBuy, "1", "100.123");
    buy.fee = D("0.004");
    buy.fee_asset = "BTC";
    EXPECT_EQ(pos.OnFill(ctx, buy), Change::kEntered);
    EXPECT_EQ(pos.Held(), D("0.996"));

    // Market closed: stop level is rounded to tick (0.01) and deferred.
    pos.SetStop(ctx, D("88.459"));
    EXPECT_EQ(pos.StopPrice(), D("88.45"));
    EXPECT_FALSE(pos.HasStop());
    EXPECT_EQ(ctx.venue.orders.size(), 1u);

    // Market opens: places kStop for 0.99 @ 88.45.
    ctx.market_open = true;
    pos.SyncStop(ctx);
    ASSERT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_EQ(ctx.venue.orders[1].type, OrderType::kStop);
    EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(ctx.venue.orders[1].quantity, D("0.99"));
    EXPECT_EQ(ctx.venue.orders[1].stop_price, D("88.45"));
    EXPECT_TRUE(pos.HasStop());

    // Moving stop price cancels order-2 and places order-3; clearing cancels.
    pos.SetStop(ctx, D("90"));
    EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-2"});
    ASSERT_EQ(ctx.venue.orders.size(), 3u);
    EXPECT_EQ(ctx.venue.orders[2].stop_price, D("90"));

    pos.SetStop(ctx, D("0"));
    EXPECT_FALSE(pos.HasStop());
    EXPECT_EQ(ctx.venue.cancels.back(), "order-3");
}

TEST(SingleOrderPositionTest,
     SellCancelsStopFirstAndHandlesAlreadyFilledPartialAndCancelFailure) {
    // 1. CancelOutcome::kAlreadyFilled waits for stop fill without market sell.
    {
        FakeContext ctx;
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kAlreadyFilled);
        auto pos = Position();
        pos.Buy(ctx);
        pos.OnFill(ctx, Part(Side::kBuy, "1"));
        pos.SetStop(ctx, D("88"));
        ASSERT_EQ(ctx.venue.orders.size(), 2u);

        EXPECT_FALSE(pos.Sell(ctx));
        EXPECT_TRUE(pos.Busy());
        EXPECT_EQ(ctx.venue.orders.size(), 2u);
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "1", "88", "order-2")),
                  Change::kExited);
        EXPECT_FALSE(pos.Long());
        EXPECT_FALSE(pos.Busy());
    }

    // 2. Out-of-order OnOrderUpdate(kCancelled, filled=0.4) before OnFill(0.4)
    // waits for the partial stop fill and then market-sells the remaining 0.6.
    {
        FakeContext ctx;
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
        auto pos = Position();
        pos.Buy(ctx);
        pos.OnFill(ctx, Part(Side::kBuy, "1"));
        pos.SetStop(ctx, D("88"));

        types::OrderStatus cancelled;
        cancelled.order_id = "order-2";
        cancelled.symbol = "BTC/USD";
        cancelled.side = Side::kSell;
        cancelled.type = OrderType::kStop;
        cancelled.state = OrderState::kCancelled;
        cancelled.quantity = D("1");
        cancelled.filled_quantity = D("0.4");
        EXPECT_EQ(pos.OnOrderUpdate(ctx, cancelled), Change::kNone);
        EXPECT_TRUE(pos.Busy());
        EXPECT_FALSE(pos.Sell(ctx));  // queued behind closing stop
        EXPECT_EQ(ctx.venue.orders.size(), 2u);

        // Partial stop fill arrives -> market-sells remaining 0.6.
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.4", "88", "order-2")),
                  Change::kNone);
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kMarket);
        EXPECT_EQ(ctx.venue.orders[2].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[2].quantity, D("0.6"));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.6", "95", "order-3")),
                  Change::kExited);
        EXPECT_FALSE(pos.Long());
    }

    // 3. Transient CancelOrder kNetwork error sets RetrySell without selling.
    {
        FakeContext ctx;
        ctx.venue.cancel_error = types::ErrorCategory::kNetwork;
        auto pos = Position();
        pos.Buy(ctx);
        pos.OnFill(ctx, Part(Side::kBuy, "1"));
        pos.SetStop(ctx, D("88"));

        EXPECT_FALSE(pos.Sell(ctx));
        EXPECT_TRUE(pos.RetrySell());
        EXPECT_TRUE(pos.HasStop());
        EXPECT_EQ(ctx.venue.orders.size(), 2u);

        ctx.venue.cancel_error.reset();
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
        EXPECT_TRUE(pos.Sell(ctx));
        EXPECT_FALSE(pos.RetrySell());
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kMarket);
    }
}

TEST(SingleOrderPositionTest,
     TickSettlesMissingStopFillViaGetOrderProtectingWalletExcessAndDedupsFill) {
    FakeContext ctx;
    ctx.venue.cancel_result.emplace(trading::CancelOutcome::kAlreadyFilled);
    // Wallet has 6 BTC (5 pre-existing + 1 strategy -> 5 remaining after stop).
    ctx.venue.balances = {types::Balance{"BTC", D("5"), D("5"), D("0")}};
    auto pos = Position();
    pos.Buy(ctx);
    pos.OnFill(ctx, Part(Side::kBuy, "1"));
    pos.SetStop(ctx, D("88"));
    EXPECT_FALSE(pos.Sell(ctx));
    EXPECT_TRUE(pos.Busy());

    types::OrderStatus filled_stop;
    filled_stop.order_id = "order-2";
    filled_stop.symbol = "BTC/USD";
    filled_stop.side = Side::kSell;
    filled_stop.type = OrderType::kStop;
    filled_stop.state = OrderState::kFilled;
    filled_stop.quantity = D("1");
    filled_stop.filled_quantity = D("1");
    ctx.venue.order_states["order-2"] = filled_stop;

    EXPECT_EQ(pos.Tick(ctx), Change::kNone);
    EXPECT_EQ(pos.Tick(ctx), Change::kNone);
    EXPECT_EQ(pos.Tick(ctx), Change::kExited);
    EXPECT_FALSE(pos.Long());
    EXPECT_EQ(pos.Held(), D("0"));

    // Re-enter 1 BTC, then late OnFill for already-counted order-2 is skipped.
    ctx.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    ASSERT_TRUE(pos.Buy(ctx));
    EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "90", "order-3")),
              Change::kEntered);
    EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "1", "88", "order-2")),
              Change::kNone);
    EXPECT_EQ(pos.Held(), D("1"));

    // Synchronous OnFill delivered inside GetOrder (PaperTradingVenue Prologue)
    // settles cleanly without dangling mStop dereference.
    class SyncGetOrderVenue : public RecordingVenue {
       public:
        std::function<void()> on_get_order;
        types::Result<types::OrderStatus> GetOrder(
            const std::string& order_id) override {
            if (on_get_order) on_get_order();
            return RecordingVenue::GetOrder(order_id);
        }
    };
    class SyncContext : public FakeContext {
       public:
        std::unique_ptr<SyncGetOrderVenue> box =
            std::make_unique<SyncGetOrderVenue>();
        SyncGetOrderVenue& sync_venue = *box;
        trading::TradingVenue& Venue() override { return sync_venue; }
    };
    SyncContext sctx;
    sctx.sync_venue.cancel_result.emplace(
        trading::CancelOutcome::kAlreadyFilled);
    auto spos = Position();
    spos.Buy(sctx);
    spos.OnFill(sctx, Part(Side::kBuy, "1"));
    spos.SetStop(sctx, D("88"));
    EXPECT_FALSE(spos.Sell(sctx));
    sctx.sync_venue.order_states["order-2"] = filled_stop;
    Change sync_change = Change::kNone;
    sctx.sync_venue.on_get_order = [&] {
        sync_change =
            spos.OnFill(sctx, Part(Side::kSell, "1", "88", "order-2"));
    };
    EXPECT_EQ(spos.Tick(sctx), Change::kNone);
    EXPECT_EQ(spos.Tick(sctx), Change::kNone);
    EXPECT_EQ(spos.Tick(sctx), Change::kNone);
    EXPECT_EQ(sync_change, Change::kExited);
    EXPECT_FALSE(spos.Long());
    EXPECT_EQ(spos.Held(), D("0"));
}

TEST(SingleOrderPositionTest,
     RestoreClampsHoldingsAdoptsOrReplacesStopAndFailsClosedOnReadErrors) {
    // 1. Clamps to venue balance, records Adopted(), adopts matching kStop.
    {
        FakeContext ctx;
        ctx.lot = D("0.01");
        ctx.venue.balances = {
            types::Balance{"BTC", D("0.6"), D("0.6"), D("0")}};
        types::OrderStatus open_stop;
        open_stop.order_id = "saved-stop";
        open_stop.symbol = "btc-usd";
        open_stop.side = Side::kSell;
        open_stop.type = OrderType::kStop;
        open_stop.state = OrderState::kNew;
        open_stop.quantity = D("0.6");
        open_stop.stop_price = D("88");
        ctx.venue.open_orders = {open_stop};

        auto pos = Position();
        ASSERT_TRUE(pos.Restore(ctx, D("1"), D("100"), D("88")));
        EXPECT_TRUE(pos.Long());
        EXPECT_EQ(pos.Held(), D("0.6"));
        EXPECT_EQ(pos.Adopted(), D("0.6"));
        EXPECT_TRUE(pos.HasStop());
        EXPECT_EQ(ctx.tracked.size(), 1u);
        EXPECT_TRUE(ctx.venue.orders.empty());
        EXPECT_TRUE(ctx.venue.cancels.empty());
    }

    // 2. Excess wallet balance clamps to saved_held; stale orders are cancelled
    // and failed cancel blocks Buy() until RetryPendingCancels clears it.
    {
        FakeContext ctx;
        ctx.lot = D("0.01");
        ctx.venue.balances = {
            types::Balance{"BTC", D("0.004"), D("0.004"), D("0")}};
        types::OrderStatus stale;
        stale.order_id = "stale-1";
        stale.symbol = "BTC/USD";
        stale.side = Side::kSell;
        stale.type = OrderType::kStop;
        stale.state = OrderState::kNew;
        stale.quantity = D("1");
        stale.stop_price = D("88");
        ctx.venue.open_orders = {stale};
        ctx.venue.cancel_error = types::ErrorCategory::kNetwork;

        auto pos = Position();
        ASSERT_TRUE(pos.Restore(ctx, D("1"), D("100"), D("88")));
        EXPECT_FALSE(pos.Long());  // 0.004 < 0.01 lot -> dust -> flat
        EXPECT_TRUE(pos.Busy());   // stale-1 cancel still pending!
        EXPECT_FALSE(pos.Buy(ctx));

        ctx.venue.cancel_error.reset();
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_FALSE(pos.Busy());
        EXPECT_TRUE(pos.Buy(ctx));
    }

    // 3. Venue read failure returns false without mutating state.
    {
        FakeContext ctx;
        ctx.venue.fail_balances = true;
        auto pos = Position();
        EXPECT_FALSE(pos.Restore(ctx, D("1"), D("100"), D("88")));
        EXPECT_FALSE(pos.Long());
        EXPECT_EQ(pos.Adopted(), D("0"));
    }
}

using OrderAck = types::OrderAcknowledgement;

class CallbackVenue : public RecordingVenue {
   public:
    std::function<std::optional<OrderAck>(const types::OrderRequest&)> on_place;

    types::Result<OrderAck> PlaceOrder(
        const types::OrderRequest& req) override {
        if (on_place) {
            orders.push_back(req);
            if (auto ack = on_place(req)) return *ack;
            orders.pop_back();
        }
        return RecordingVenue::PlaceOrder(req);
    }
};

class CallbackContext : public FakeContext {
   public:
    std::unique_ptr<CallbackVenue> box = std::make_unique<CallbackVenue>();
    CallbackVenue& cb_venue = *box;
    trading::TradingVenue& Venue() override { return cb_venue; }
};

TEST(SingleOrderPositionTest,
     PartialStopFillLeavingDustCancelsRemainingLiveStopOnExit) {
    FakeContext ctx;
    ctx.symbol_info =
        types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.10"), {}};
    ctx.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);

    auto pos = Position();
    ASSERT_TRUE(pos.Buy(ctx));
    EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1")),
              Change::kEntered);
    pos.SetStop(ctx, D("88"));
    ASSERT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_TRUE(pos.HasStop());

    // 0.95 of 1.00 fills, leaving 0.05 < min_order_size (0.10) dust while 0.05
    // is still live on order-2: Exit must cancel order-2.
    EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.95", "88", "order-2")),
              Change::kExited);
    EXPECT_FALSE(pos.Long());
    EXPECT_FALSE(pos.HasStop());
    EXPECT_FALSE(pos.Busy());
    EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-2"});
}

TEST(SingleOrderPositionTest,
     SynchronousPartialStopFillDuringPlaceOrderPreservesFilledCount) {
    // 1. Active stop ack after synchronous partial OnFill(0.4) does not
    // double-subtract 0.4 when order-2 later cancels with filled_quantity=0.4.
    {
        CallbackContext ctx;
        ctx.cb_venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1")),
                  Change::kEntered);

        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            if (req.type != OrderType::kStop) return std::nullopt;
            EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.4", "88", "stop-1")),
                      Change::kNone);
            return OrderAck{"stop-1", req.client_order_id,
                            OrderState::kPartiallyFilled,
                            types::FromEpochSeconds(0)};
        };
        pos.SetStop(ctx, D("88"));
        ctx.cb_venue.on_place = nullptr;
        EXPECT_TRUE(pos.Long());
        EXPECT_EQ(pos.Held(), D("0.6"));
        EXPECT_TRUE(pos.HasStop());

        types::OrderStatus cancelled;
        cancelled.order_id = "stop-1";
        cancelled.symbol = "BTC/USD";
        cancelled.side = Side::kSell;
        cancelled.type = OrderType::kStop;
        cancelled.state = OrderState::kCancelled;
        cancelled.quantity = D("1");
        cancelled.filled_quantity = D("0.4");
        ctx.cb_venue.order_states["stop-1"] = cancelled;
        EXPECT_EQ(pos.OnOrderUpdate(ctx, cancelled), Change::kNone);
        for (int i = 0; i < 3; ++i) EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(pos.Held(), D("0.6"));
        ASSERT_EQ(ctx.cb_venue.orders.size(), 3u);
        EXPECT_EQ(ctx.cb_venue.orders[2].type, OrderType::kStop);
        EXPECT_EQ(ctx.cb_venue.orders[2].quantity, D("0.6"));
    }

    // 2. ClosedUnfilled ack after synchronous partial OnFill(0.4) preserves
    // mLastStopFilled = 0.4 so late OnOrderUpdate(filled=0.4) is not recounted.
    {
        CallbackContext ctx;
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1")),
                  Change::kEntered);

        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            if (req.type != OrderType::kStop) return std::nullopt;
            EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.4", "88", "stop-2")),
                      Change::kNone);
            return OrderAck{"stop-2", req.client_order_id,
                            OrderState::kCancelled, types::FromEpochSeconds(0)};
        };
        pos.SetStop(ctx, D("88"));
        ctx.cb_venue.on_place = nullptr;
        EXPECT_FALSE(pos.HasStop());
        EXPECT_EQ(pos.Held(), D("0.6"));

        types::OrderStatus cancelled;
        cancelled.order_id = "stop-2";
        cancelled.symbol = "BTC/USD";
        cancelled.side = Side::kSell;
        cancelled.type = OrderType::kStop;
        cancelled.state = OrderState::kCancelled;
        cancelled.quantity = D("1");
        cancelled.filled_quantity = D("0.4");
        ctx.cb_venue.order_states["stop-2"] = cancelled;
        EXPECT_EQ(pos.OnOrderUpdate(ctx, cancelled), Change::kNone);
        EXPECT_FALSE(pos.Busy());
        for (int i = 0; i < 3; ++i) EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(pos.Held(), D("0.6"));
    }
}

TEST(SingleOrderPositionTest,
     TickVenueHeldFallbackDeduplicatesLateStopFillAndConvertsQueuedSell) {
    // 1. GetOrder returning kNotFound falls back to VenueHeld and books the
    // settled stop ID so a delayed OnFill after re-entry does not touch the
    // new position.
    {
        FakeContext ctx;
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kAlreadyFilled);
        ctx.venue.balances = {types::Balance{"BTC", D("0"), D("0"), D("0")}};
        auto pos = Position();
        pos.Buy(ctx);
        pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1"));
        pos.SetStop(ctx, D("88"));
        EXPECT_FALSE(pos.Sell(ctx));
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(pos.Tick(ctx), Change::kExited);
        EXPECT_FALSE(pos.Long());

        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "90", "order-3")),
                  Change::kEntered);
        pos.SetStop(ctx, D("80"));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "1", "88", "order-2")),
                  Change::kNone);
        EXPECT_TRUE(pos.Long());
        EXPECT_EQ(pos.Held(), D("1"));
        EXPECT_TRUE(pos.HasStop());
        EXPECT_TRUE(ctx.venue.cancels.size() == 1u);
    }

    // 2. Queued mSellAfterStop converts to RetrySell() if GetOrder discovers
    // the closing stop is still active on the venue.
    {
        FakeContext ctx;
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kAlreadyFilled);
        auto pos = Position();
        pos.Buy(ctx);
        pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1"));
        pos.SetStop(ctx, D("88"));
        pos.SetStop(ctx, D("90"));  // cancel returns kAlreadyFilled -> closing
        EXPECT_FALSE(pos.RetrySell());
        EXPECT_FALSE(pos.Sell(ctx));  // queues mSellAfterStop behind closing
        EXPECT_FALSE(pos.RetrySell());

        types::OrderStatus still_open;
        still_open.order_id = "order-2";
        still_open.symbol = "BTC/USD";
        still_open.side = Side::kSell;
        still_open.type = OrderType::kStop;
        still_open.state = OrderState::kNew;
        still_open.quantity = D("1");
        still_open.stop_price = D("88");
        ctx.venue.order_states["order-2"] = still_open;
        for (int i = 0; i < 3; ++i) EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_TRUE(pos.RetrySell());
        EXPECT_TRUE(pos.HasStop());
    }
}

TEST(SingleOrderPositionTest,
     PendingOrderLocksFirstIdFlatSellReturnsFalseAndFlatTickCancelsOrphanStop) {
    // 1. Flat Sell() returns false; dust leftover after exit returns false.
    {
        FakeContext ctx;
        ctx.lot = D("0.01");
        auto pos = Position();
        EXPECT_FALSE(pos.Sell(ctx));
        pos.Buy(ctx);
        auto buy = Part(Side::kBuy, "1", "100", "order-1");
        buy.fee = D("0.004");
        buy.fee_asset = "BTC";
        pos.OnFill(ctx, buy);
        ASSERT_TRUE(pos.Sell(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.99", "100", "order-2")),
                  Change::kExited);
        EXPECT_FALSE(pos.Sell(ctx));
    }

    // 2. Synchronous callback setting mOrder->id during Buy() prevents a second
    // synchronous event with empty client_order_id from overwriting mOrder->id.
    {
        CallbackContext ctx;
        auto pos = Position();
        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            types::OrderStatus first;
            first.order_id = "buy-1";
            first.symbol = "BTC/USD";
            first.side = Side::kBuy;
            first.type = OrderType::kMarket;
            first.state = OrderState::kNew;
            EXPECT_EQ(pos.OnOrderUpdate(ctx, first), Change::kNone);

            types::OrderStatus stray;
            stray.order_id = "stray-9";
            stray.symbol = "BTC/USD";
            stray.side = Side::kBuy;
            stray.type = OrderType::kMarket;
            stray.state = OrderState::kCancelled;
            EXPECT_EQ(pos.OnOrderUpdate(ctx, stray), Change::kNone);
            return OrderAck{"buy-1", req.client_order_id, OrderState::kNew,
                            types::FromEpochSeconds(0)};
        };
        ASSERT_TRUE(pos.Buy(ctx));
        ctx.cb_venue.on_place = nullptr;
        EXPECT_TRUE(pos.Busy());
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "buy-1")),
                  Change::kEntered);
    }

    // 3. Exit preserves mUnansweredStop so flat Tick cancels an orphaned stop
    // even while market is closed; kAlreadyFilled unanswered stop is tracked.
    {
        FakeContext ctx;
        auto pos = Position();
        pos.Buy(ctx);
        pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1"));
        ctx.venue.reject_category = types::ErrorCategory::kNetwork;
        pos.SetStop(ctx, D("88"));
        ctx.venue.reject_category.reset();
        EXPECT_TRUE(pos.Busy());

        // Foreign sell exits while unanswered stop is still live on venue.
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "1", "95", "manual-sell")),
                  Change::kExited);
        EXPECT_FALSE(pos.Long());
        EXPECT_TRUE(pos.Busy());

        types::OrderStatus orphan;
        orphan.order_id = "orphan-stop";
        orphan.symbol = "BTC/USD";
        orphan.side = Side::kSell;
        orphan.type = OrderType::kStop;
        orphan.state = OrderState::kNew;
        orphan.quantity = D("1");
        orphan.stop_price = D("88");
        ctx.venue.open_orders = {orphan};
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
        ctx.market_open = false;
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_FALSE(pos.Busy());
        EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"orphan-stop"});

        // Long position reconciling kAlreadyFilled unanswered stops tracks both
        // and keeps the first closing stop without overwriting it.
        ctx.market_open = true;
        ctx.venue.open_orders.clear();
        ASSERT_TRUE(pos.Buy(ctx));
        pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-2"));
        ctx.venue.reject_category = types::ErrorCategory::kNetwork;
        pos.SetStop(ctx, D("88"));
        ctx.venue.reject_category.reset();
        types::OrderStatus s1 = orphan;
        s1.order_id = "stop-a";
        s1.quantity = D("0.5");
        types::OrderStatus s2 = s1;
        s2.order_id = "stop-b";
        ctx.venue.open_orders = {s1, s2};
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kAlreadyFilled);
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(ctx.tracked.size(), 2u);
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.5", "88", "stop-a")),
                  Change::kNone);
        EXPECT_FALSE(pos.Busy());
    }
}

TEST(SingleOrderPositionTest,
     ForeignFillDuringPlaceOrderCancelsResizesOrRejectsCleanly) {
    // 1. Foreign full sell during PlaceOrder(kStop) + active ack cancels the
    // newly placed stop instead of leaving it orphaned while flat.
    {
        CallbackContext ctx;
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1"));

        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            if (req.type != OrderType::kStop) return std::nullopt;
            EXPECT_EQ(
                pos.OnFill(ctx, Part(Side::kSell, "1", "95", "manual-sell")),
                Change::kExited);
            return OrderAck{"stop-2", req.client_order_id, OrderState::kNew,
                            types::FromEpochSeconds(0)};
        };
        pos.SetStop(ctx, D("88"));
        ctx.cb_venue.on_place = nullptr;
        EXPECT_FALSE(pos.Long());
        EXPECT_FALSE(pos.HasStop());
        EXPECT_FALSE(pos.Busy());
        EXPECT_EQ(ctx.cb_venue.cancels, std::vector<std::string>{"stop-2"});
    }

    // 2. Foreign partial sell during PlaceOrder(kStop) + active ack resets
    // mStop->filled and immediately replaces the oversized stop for 0.8.
    {
        CallbackContext ctx;
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1"));

        bool injected = false;
        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            if (req.type != OrderType::kStop || injected) return std::nullopt;
            injected = true;
            EXPECT_EQ(
                pos.OnFill(ctx, Part(Side::kSell, "0.2", "95", "manual-sell")),
                Change::kNone);
            return OrderAck{"stop-2", req.client_order_id, OrderState::kNew,
                            types::FromEpochSeconds(0)};
        };
        pos.SetStop(ctx, D("88"));
        ctx.cb_venue.on_place = nullptr;
        EXPECT_TRUE(pos.Long());
        EXPECT_EQ(pos.Held(), D("0.8"));
        EXPECT_TRUE(pos.HasStop());
        EXPECT_EQ(ctx.cb_venue.cancels, std::vector<std::string>{"stop-2"});
        ASSERT_EQ(ctx.cb_venue.orders.size(), 3u);
        EXPECT_EQ(ctx.cb_venue.orders[2].type, OrderType::kStop);
        EXPECT_EQ(ctx.cb_venue.orders[2].quantity, D("0.8"));
    }

    // 3. Foreign partial sell during PlaceOrder(kStop) + kRejected does not
    // falsely adopt manual-sell as mStop.
    {
        CallbackContext ctx;
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1"));

        ctx.cb_venue.reject_orders = true;
        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            if (req.type == OrderType::kStop) {
                EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.2", "95",
                                               "manual-sell")),
                          Change::kNone);
            }
            return std::nullopt;
        };
        pos.SetStop(ctx, D("88"));
        ctx.cb_venue.on_place = nullptr;
        ctx.cb_venue.reject_orders = false;
        EXPECT_TRUE(pos.Long());
        EXPECT_EQ(pos.Held(), D("0.8"));
        EXPECT_FALSE(pos.HasStop());
        EXPECT_FALSE(pos.Busy());
    }

    // 4. Symmetric foreign partial buy during Buy() resets mOrder->filled when
    // sub.ack returns a different order_id.
    {
        CallbackContext ctx;
        auto pos = Position();
        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            EXPECT_EQ(
                pos.OnFill(ctx, Part(Side::kBuy, "0.3", "100", "manual-buy")),
                Change::kNone);
            return OrderAck{"buy-2", req.client_order_id, OrderState::kNew,
                            types::FromEpochSeconds(0)};
        };
        ASSERT_TRUE(pos.Buy(ctx));
        ctx.cb_venue.on_place = nullptr;
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "0.7", "100", "buy-2")),
                  Change::kNone);
        EXPECT_TRUE(pos.Busy());
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "0.3", "100", "buy-2")),
                  Change::kEntered);
        EXPECT_FALSE(pos.Busy());
        EXPECT_EQ(pos.Held(), D("1.3"));
    }
}

TEST(SingleOrderPositionTest, ALateFillOfItsOwnSellLeavesItLongForTheRest) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "1"));
    ASSERT_TRUE(position.Sell(context));  // order-2
    // The venue closes the sell reporting nothing filled, ahead of a fill.
    EXPECT_EQ(position.OnOrderUpdate(
                  context, Closed("order-2", OrderState::kCancelled, "0")),
              Change::kNone);
    EXPECT_TRUE(position.Long());
    EXPECT_TRUE(position.RetrySell());

    // The fill arrives late. It is the position's own sell, not another
    // order's: still long in what is left, for the strategy to sell again.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.4", "100", "order-2")),
        Change::kNone);
    EXPECT_TRUE(position.Long());
    EXPECT_TRUE(position.RetrySell());
    EXPECT_EQ(position.Held(), D("0.6"));
    ASSERT_TRUE(position.Sell(context));
    EXPECT_EQ(context.venue.orders.back().quantity, D("0.6"));
}

TEST(SingleOrderPositionTest, AReplacedStopThatFillsAtOnceReportsTheExit) {
    CallbackContext context;
    auto position = Position();
    ASSERT_TRUE(position.Buy(context));
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1")),
              Change::kEntered);
    position.SetStop(context, D("88"));
    ASSERT_EQ(context.cb_venue.orders.size(), 2u);

    // The venue cancels the stop. Its replacement goes in with the price
    // already through it and fills inside PlaceOrder.
    context.cb_venue.on_place =
        [&](const types::OrderRequest& request) -> std::optional<OrderAck> {
        if (request.type != OrderType::kStop) {
            return std::nullopt;
        }
        EXPECT_EQ(
            position.OnFill(context, Part(Side::kSell, "1", "87", "stop-2")),
            Change::kExited);
        return OrderAck{"stop-2", request.client_order_id, OrderState::kFilled,
                        types::FromEpochSeconds(0)};
    };
    types::OrderStatus cancelled;
    cancelled.order_id = "order-2";
    cancelled.symbol = "BTC/USD";
    cancelled.side = Side::kSell;
    cancelled.type = OrderType::kStop;
    cancelled.state = OrderState::kCancelled;
    cancelled.quantity = D("1");
    // The update itself must say the position ended, though the fill that
    // ended it came inside the call.
    EXPECT_EQ(position.OnOrderUpdate(context, cancelled), Change::kExited);
    context.cb_venue.on_place = nullptr;
    EXPECT_FALSE(position.Long());
    EXPECT_FALSE(position.Busy());
    EXPECT_TRUE(position.Held().IsZero());
}

TEST(SingleOrderPositionTest, AnExitAlreadyReportedIsNotReportedAgain) {
    FakeContext context;
    context.symbol_info =
        types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.8"), {}};
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "1"));
    ASSERT_TRUE(position.Sell(context));  // order-2
    // Another order sells enough that what remains (0.7 < 0.8 min_order_size)
    // is unsellable: flat at once.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.3", "100", "gate-1")),
        Change::kExited);
    // The position's own sell then closes part filled, with some still
    // held. It was flat already: no second exit.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.5", "100", "order-2")),
        Change::kNone);
    EXPECT_EQ(position.OnOrderUpdate(
                  context, Closed("order-2", OrderState::kCancelled, "0.5")),
              Change::kNone);
    EXPECT_FALSE(position.Long());
    EXPECT_FALSE(position.Busy());
    EXPECT_EQ(position.Held(), D("0.2"));
    // And no sell is owed: the next entry must not be sold straight away.
    EXPECT_FALSE(position.RetrySell());
    ASSERT_TRUE(position.Buy(context));
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1", "100", "order-3")),
              Change::kEntered);
    EXPECT_FALSE(position.RetrySell());
}

TEST(SingleOrderPositionTest, AStopSettledByTheVenuesHoldingStaysSettled) {
    FakeContext context;
    context.venue.cancel_result.emplace(trading::CancelOutcome::kAlreadyFilled);
    context.venue.balances = {types::Balance{"BTC", D("0"), D("0"), D("0")}};
    auto position = Position();
    position.Buy(context);
    position.OnFill(context, Part(Side::kBuy, "1", "100", "order-1"));
    position.SetStop(context, D("88"));  // order-2
    // The stop has filled, its fill never comes, and the venue no longer
    // has the order: after the wait it is settled by the holding, which is
    // nothing.
    EXPECT_FALSE(position.Sell(context));
    EXPECT_EQ(position.Tick(context), Change::kNone);
    EXPECT_EQ(position.Tick(context), Change::kNone);
    EXPECT_EQ(position.Tick(context), Change::kExited);

    // A new position, with no stop yet. The old stop's closing update turns
    // up late: what it says filled was counted, so nothing is waited on and
    // the new position is untouched.
    context.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    ASSERT_TRUE(position.Buy(context));
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1", "90", "order-3")),
              Change::kEntered);
    types::OrderStatus late;
    late.order_id = "order-2";
    late.symbol = "BTC/USD";
    late.side = Side::kSell;
    late.type = OrderType::kStop;
    late.state = OrderState::kFilled;
    late.quantity = D("1");
    late.filled_quantity = D("1");
    EXPECT_EQ(position.OnOrderUpdate(context, late), Change::kNone);
    EXPECT_FALSE(position.Busy());
    for (int i = 0; i < 3; ++i) {
        EXPECT_EQ(position.Tick(context), Change::kNone);
    }
    EXPECT_TRUE(position.Long());
    EXPECT_EQ(position.Held(), D("1"));
}

TEST(SingleOrderPositionTest, ASellClosedPartFilledInsidePlaceOrderIsRetried) {
    CallbackContext context;
    auto position = Position();
    ASSERT_TRUE(position.Buy(context));
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1")),
              Change::kEntered);
    // The venue fills part of the sell and cancels the rest before
    // PlaceOrder returns.
    context.cb_venue.on_place =
        [&](const types::OrderRequest& request) -> std::optional<OrderAck> {
        EXPECT_EQ(
            position.OnFill(context, Part(Side::kSell, "0.4", "100", "sell-1")),
            Change::kNone);
        return OrderAck{"sell-1", request.client_order_id,
                        OrderState::kCancelled, types::FromEpochSeconds(0)};
    };
    EXPECT_FALSE(position.Sell(context));
    context.cb_venue.on_place = nullptr;
    EXPECT_TRUE(position.Long());
    EXPECT_FALSE(position.Busy());
    EXPECT_EQ(position.Held(), D("0.6"));
    EXPECT_TRUE(position.RetrySell());  // the rest is still to sell
}

TEST(SingleOrderPositionTest, AnotherOrdersSellDuringTheEntryKeepsItsPrice) {
    FakeContext context;
    auto position = Position();
    position.Buy(context);
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.5", "100")),
              Change::kNone);
    // Another order sells some of it while the buy is still filling: not
    // long yet, so there is no exit, and the price paid so far is kept.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.2", "100", "manual-1")),
        Change::kNone);
    EXPECT_FALSE(position.Long());
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "0.5", "110")),
              Change::kEntered);
    EXPECT_EQ(position.Held(), D("0.8"));
    EXPECT_EQ(position.EntryPrice(), D("105"));

    // Even if another order sells all 0.5 bought so far before the second part
    // of the entry arrives, the entry's price paid so far is preserved.
    auto full_trim = Position();
    ASSERT_TRUE(full_trim.Buy(context));  // order-2
    EXPECT_EQ(
        full_trim.OnFill(context, Part(Side::kBuy, "0.5", "100", "order-2")),
        Change::kNone);
    EXPECT_EQ(
        full_trim.OnFill(context, Part(Side::kSell, "0.5", "95", "manual-2")),
        Change::kNone);
    EXPECT_FALSE(full_trim.Long());
    EXPECT_EQ(
        full_trim.OnFill(context, Part(Side::kBuy, "0.5", "110", "order-2")),
        Change::kEntered);
    EXPECT_EQ(full_trim.Held(), D("0.5"));
    EXPECT_EQ(full_trim.EntryPrice(), D("105"));

    // If the buy instead cancels after its first part was already sold out,
    // Finish resets entry price and stays flat.
    auto cancelled = Position();
    ASSERT_TRUE(cancelled.Buy(context));  // order-3
    EXPECT_EQ(
        cancelled.OnFill(context, Part(Side::kBuy, "0.5", "100", "order-3")),
        Change::kNone);
    EXPECT_EQ(
        cancelled.OnFill(context, Part(Side::kSell, "0.5", "95", "manual-3")),
        Change::kNone);
    EXPECT_EQ(cancelled.OnOrderUpdate(
                  context, Closed("order-3", OrderState::kCancelled, "0.5")),
              Change::kNone);
    EXPECT_FALSE(cancelled.Long());
    EXPECT_EQ(cancelled.EntryPrice(), D("0"));
}

TEST(SingleOrderPositionTest,
     AnUnansweredStopIsPutRightOnceTheVenuesCloseIsOver) {
    FakeContext ctx;
    auto pos = Position();
    ASSERT_TRUE(pos.Buy(ctx));
    pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1"));
    ctx.venue.reject_category = types::ErrorCategory::kTimeout;
    pos.SetStop(ctx, D("88"));  // no answer: it may or may not rest
    ctx.venue.reject_category.reset();

    // The venue closes the position, sells 0.4 of it and stops there. The
    // unanswered stop cannot be looked for meanwhile.
    ctx.venue.closing_symbols.insert("BTC/USD");
    EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.4", "89", "gate-1")),
              Change::kNone);
    pos.SyncStop(ctx);
    EXPECT_EQ(pos.Tick(ctx), Change::kNone);
    const std::size_t sent = ctx.venue.orders.size();

    // With the close over, the next Tick finds the stop is not at the venue
    // and places one for the 0.6 left, without waiting for the strategy.
    ctx.venue.closing_symbols.clear();
    EXPECT_EQ(pos.Tick(ctx), Change::kNone);
    EXPECT_TRUE(pos.HasStop());
    ASSERT_EQ(ctx.venue.orders.size(), sent + 1);
    EXPECT_EQ(ctx.venue.orders.back().type, OrderType::kStop);
    EXPECT_EQ(ctx.venue.orders.back().quantity, D("0.6"));
    EXPECT_EQ(ctx.venue.orders.back().stop_price, D("88"));
}

TEST(SingleOrderPositionTest,
     DefersSellAndStopWhileVenueIsClosingPositionAndResumesIfStoppedPartway) {
    // 1. Without a stop: multi-part gate close completes -> RetrySell clears.
    {
        FakeContext ctx;
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1")),
                  Change::kEntered);

        ctx.venue.closing_symbols.insert("BTC/USD");
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.4", "85", "gate-1")),
                  Change::kNone);
        EXPECT_TRUE(pos.Long());
        EXPECT_EQ(pos.Held(), D("0.6"));

        // Competing strategy exit defers without placing an order.
        EXPECT_FALSE(pos.Sell(ctx));
        EXPECT_TRUE(pos.RetrySell());
        EXPECT_EQ(ctx.venue.orders.size(), 1u);

        // Final gate fill exits and clears RetrySell.
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.6", "85", "gate-1")),
                  Change::kExited);
        EXPECT_FALSE(pos.Long());
        EXPECT_FALSE(pos.RetrySell());
        EXPECT_EQ(ctx.venue.orders.size(), 1u);
    }

    // 2. With a resting stop: gate cancels stop and fills 0.4; neither
    // OnOrderUpdate, OnFill, SyncStop, Tick nor Sell sends a replacement stop
    // or market sell while ClosingPosition is true.
    {
        FakeContext ctx;
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1")),
                  Change::kEntered);
        pos.SetStop(ctx, D("88"));  // order-2
        ASSERT_EQ(ctx.venue.orders.size(), 2u);

        ctx.venue.closing_symbols.insert("BTC/USD");
        types::OrderStatus stop_cancelled;
        stop_cancelled.order_id = "order-2";
        stop_cancelled.symbol = "BTC/USD";
        stop_cancelled.side = Side::kSell;
        stop_cancelled.type = OrderType::kStop;
        stop_cancelled.state = OrderState::kCancelled;
        stop_cancelled.quantity = D("1");
        EXPECT_EQ(pos.OnOrderUpdate(ctx, stop_cancelled), Change::kNone);
        EXPECT_FALSE(pos.HasStop());
        EXPECT_EQ(ctx.venue.orders.size(), 2u);

        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "0.4", "89", "gate-1")),
                  Change::kNone);
        pos.SyncStop(ctx);
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(ctx.venue.orders.size(), 2u);

        // Gate close ends partway (ClosingPosition becomes false) with no exit
        // signal: the very next Tick puts the protective stop back for 0.6.
        ctx.venue.closing_symbols.clear();
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_TRUE(pos.HasStop());
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[2].quantity, D("0.6"));
        EXPECT_EQ(ctx.venue.orders[2].stop_price, D("88"));

        // Another gate close starts, cancels order-3, and an exit signal
        // arrives before the close cancels partway: Tick does not place a stop
        // ahead of the deferred market sell, and Sell sells the remaining 0.6.
        ctx.venue.closing_symbols.insert("BTC/USD");
        stop_cancelled.order_id = "order-3";
        stop_cancelled.quantity = D("0.6");
        EXPECT_EQ(pos.OnOrderUpdate(ctx, stop_cancelled), Change::kNone);
        EXPECT_FALSE(pos.Sell(ctx));
        EXPECT_TRUE(pos.RetrySell());
        EXPECT_EQ(ctx.venue.orders.size(), 3u);

        ctx.venue.closing_symbols.clear();
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(ctx.venue.orders.size(), 3u);
        ASSERT_TRUE(pos.Sell(ctx));
        EXPECT_FALSE(pos.RetrySell());
        ASSERT_EQ(ctx.venue.orders.size(), 4u);
        EXPECT_EQ(ctx.venue.orders[3].type, OrderType::kMarket);
        EXPECT_EQ(ctx.venue.orders[3].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[3].quantity, D("0.6"));
    }

    // 3. An unanswered stop does not cause Tick to cancel the gate's own active
    // market close order while ClosingPosition is true.
    {
        FakeContext ctx;
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1"));
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        pos.SetStop(ctx, D("88"));
        ctx.venue.reject_category.reset();

        types::OrderStatus gate_close;
        gate_close.order_id = "gate-close-1";
        gate_close.symbol = "BTC/USD";
        gate_close.side = Side::kSell;
        gate_close.type = OrderType::kMarket;
        gate_close.state = OrderState::kPartiallyFilled;
        gate_close.quantity = D("1");
        gate_close.filled_quantity = D("0.4");
        ctx.venue.open_orders = {gate_close};
        ctx.venue.closing_symbols.insert("BTC/USD");

        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_TRUE(ctx.venue.cancels.empty());
    }

    // 4. Sell() whose PlaceOrder trips a gate close inside Admit (so
    // ClosingPosition turns true during PlaceOrder and the sell is refused)
    // latches RetrySell and does not put a stop back ahead of the owed exit.
    {
        CallbackContext ctx;
        ctx.cb_venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1")),
                  Change::kEntered);
        pos.SetStop(ctx, D("88"));  // order-2
        ASSERT_EQ(ctx.cb_venue.orders.size(), 2u);

        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            EXPECT_EQ(req.side, Side::kSell);
            EXPECT_EQ(req.type, OrderType::kMarket);
            ctx.cb_venue.closing_symbols.insert("BTC/USD");
            ctx.cb_venue.reject_orders = true;
            return std::nullopt;
        };
        EXPECT_FALSE(pos.Sell(ctx));
        ctx.cb_venue.on_place = nullptr;
        ctx.cb_venue.reject_orders = false;
        EXPECT_TRUE(pos.Long());
        EXPECT_TRUE(pos.RetrySell());
        EXPECT_FALSE(pos.HasStop());
        EXPECT_EQ(ctx.cb_venue.orders.size(), 2u);

        // Once the gate close clears partway, Tick still keeps the stop off
        // while RetrySell is owed, and Sell places the market exit.
        ctx.cb_venue.closing_symbols.clear();
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_FALSE(pos.HasStop());
        EXPECT_EQ(ctx.cb_venue.orders.size(), 2u);
        ASSERT_TRUE(pos.Sell(ctx));
        EXPECT_FALSE(pos.RetrySell());
        ASSERT_EQ(ctx.cb_venue.orders.size(), 3u);
        EXPECT_EQ(ctx.cb_venue.orders[2].type, OrderType::kMarket);
        EXPECT_EQ(ctx.cb_venue.orders[2].side, Side::kSell);
    }

    // 5. Deferred stop replacement waits until the market is open before
    // clearing mDeferredStop on Tick.
    {
        FakeContext ctx;
        auto pos = Position();
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1")),
                  Change::kEntered);
        pos.SetStop(ctx, D("88"));  // order-2
        ASSERT_EQ(ctx.venue.orders.size(), 2u);

        ctx.venue.closing_symbols.insert("BTC/USD");
        types::OrderStatus stop_cancelled;
        stop_cancelled.order_id = "order-2";
        stop_cancelled.symbol = "BTC/USD";
        stop_cancelled.side = Side::kSell;
        stop_cancelled.type = OrderType::kStop;
        stop_cancelled.state = OrderState::kCancelled;
        stop_cancelled.quantity = D("1");
        EXPECT_EQ(pos.OnOrderUpdate(ctx, stop_cancelled), Change::kNone);
        EXPECT_FALSE(pos.HasStop());

        // Gate close finishes while market is shut: Tick keeps mDeferredStop.
        ctx.venue.closing_symbols.clear();
        ctx.market_open = false;
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_FALSE(pos.HasStop());
        EXPECT_EQ(ctx.venue.orders.size(), 2u);

        // Market opens: next Tick places the deferred protective stop.
        ctx.market_open = true;
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_TRUE(pos.HasStop());
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[2].stop_price, D("88"));
    }
}

TEST(SingleOrderPositionTest,
     QuoteBudgetHandlesOverdueStopsUnansweredSellsRestoreAndFees) {
    // 1. SettleOverdueStop via GetOrder clamps unseen > mHeld (after a base
    // buy fee), prorates late-fill quote fee, and ignores extra calls once
    // reconciled.
    {
        FakeContext ctx;
        ctx.lot = D("0.01");
        ctx.venue.balances = {{"USD", D("5000"), D("5000"), D("0")}};
        SingleOrderPosition pos("BTC/USD", D("0"),
                                strategy::QuoteBudget("USD", D("1000")));

        // Configured quantity == 0: Buy(ctx, 2) sets mLastBuyQuantity = 2;
        // a refused Buy does not clobber mLastBuyQuantity.
        ASSERT_TRUE(pos.Buy(ctx, D("2")));
        types::Fill buy = Part(Side::kBuy, "0", "100", "order-1");
        buy.fee = D("0.1");
        buy.fee_asset = "BTC";  // base fee leaves 1.90 held; 200 USD spent
        EXPECT_EQ(pos.OnFill(ctx, buy), Change::kEntered);
        EXPECT_EQ(pos.Held(), D("1.9"));
        EXPECT_EQ(pos.Budget().NetQuoteSpent(), D("200"));

        pos.SetStop(ctx, D("80"));  // order-2 for 1.9
        ASSERT_EQ(ctx.venue.orders.size(), 2u);

        // Stop closes as kFilled with filled_quantity=0 while GetOrder reports
        // overfilled quantity=2.0 (> 1.9 held) and average_fill_price=75.
        types::OrderStatus closing;
        closing.order_id = "order-2";
        closing.symbol = "BTC/USD";
        closing.side = Side::kSell;
        closing.type = OrderType::kStop;
        closing.state = OrderState::kFilled;
        closing.quantity = D("2");
        EXPECT_EQ(pos.OnOrderUpdate(ctx, closing), Change::kNone);
        closing.average_fill_price = D("75");
        ctx.venue.order_states["order-2"] = closing;

        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(pos.Tick(ctx), Change::kExited);
        // Estimated credit clamps to 1.9 * 75 = 142.5 -> net loss 57.5 ->
        // remaining allocation 942.5 (NOT 2.0 * 75 = 150).
        EXPECT_EQ(pos.Budget().AvailableCapital(ctx, ctx.log), D("942.5"));

        // Refused Buy(ctx, 9) while flat preserves mLastBuyQuantity = 2.
        ctx.venue.reject_orders = true;
        EXPECT_FALSE(pos.Buy(ctx, D("9")));
        ctx.venue.reject_orders = false;
        types::Fill stray_zero = Part(Side::kBuy, "0", "50", "ext-buy");
        EXPECT_EQ(pos.OnFill(ctx, stray_zero), Change::kEntered);
        EXPECT_EQ(pos.Held(), D("2"));
        // Sell out the 2 external shares at 50 (0 net P&L on ext-buy).
        ASSERT_TRUE(pos.Sell(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kSell, "2", "50", "order-3")),
                  Change::kExited);

        // Late stop fill for order-2 arrives: 2.0 units at actual 70 with 2 USD
        // fee -> matched 1.9/2.0 prorates fee to 1.9 USD -> actual proceeds
        // 1.9 * 70 - 1.9 = 131.1 -> net loss 200 - 131.1 = 68.9 -> 931.1 left.
        types::Fill late_stop = Part(Side::kSell, "2", "70", "order-2");
        late_stop.fee = D("2");
        late_stop.fee_asset = "USD";
        EXPECT_EQ(pos.OnFill(ctx, late_stop), Change::kNone);
        EXPECT_EQ(pos.Budget().NetQuoteSpent(), D("68.9"));
        EXPECT_EQ(pos.Budget().AvailableCapital(ctx, ctx.log), D("931.1"));
    }

    // 2. SettleOverdueStop via VenueHeld (GetOrder kNotFound) + external sell
    // > mHeld fee proration.
    {
        FakeContext ctx;
        ctx.lot = D("0.01");
        ctx.venue.balances = {
            {"USD", D("5000"), D("5000"), D("0")},
            {"BTC", D("0"), D("0"), D("0")},
        };
        SingleOrderPosition pos("BTC/USD", D("1"),
                                strategy::QuoteBudget("USD", D("1000")));
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-1")),
                  Change::kEntered);
        // External sell of 4 BTC (> 1 held) at 90 with 4 USD fee credits only
        // 1 BTC and 1 USD prorated fee -> net spent 100 - 90 + 1 = 11.
        types::Fill ext_sell = Part(Side::kSell, "4", "90", "manual-sell");
        ext_sell.fee = D("4");
        ext_sell.fee_asset = "USD";
        EXPECT_EQ(pos.OnFill(ctx, ext_sell), Change::kExited);
        EXPECT_EQ(pos.Budget().NetQuoteSpent(), D("11"));

        // Second trade settles overdue stop via VenueHeld (GetOrder kNotFound)
        // at mStopPrice = 80.
        ASSERT_TRUE(pos.Buy(ctx));
        EXPECT_EQ(pos.OnFill(ctx, Part(Side::kBuy, "1", "100", "order-2")),
                  Change::kEntered);
        pos.SetStop(ctx, D("80"));  // order-3
        types::OrderStatus closing;
        closing.order_id = "order-3";
        closing.symbol = "BTC/USD";
        closing.side = Side::kSell;
        closing.type = OrderType::kStop;
        closing.state = OrderState::kFilled;
        closing.quantity = D("1");
        EXPECT_EQ(pos.OnOrderUpdate(ctx, closing), Change::kNone);
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(pos.Tick(ctx), Change::kNone);
        EXPECT_EQ(pos.Tick(ctx), Change::kExited);
        // Net loss = 11 + (100 - 80) = 31 -> remaining allocation = 969.
        EXPECT_EQ(pos.Budget().AvailableCapital(ctx, ctx.log), D("969"));
    }

    // 3. Unanswered market Sell settled via VenueHeld on both an unpriced
    // restored position (locked via NoteReferencePrice) and a priced position
    // marked at a lower close, plus Restore sold_out resetting budget.
    {
        FakeContext ctx;
        ctx.lot = D("1");
        ctx.venue.balances = {
            {"USD", D("5000"), D("5000"), D("0")},
            {"BTC", D("3"), D("3"), D("0")},
        };
        SingleOrderPosition pos("BTC/USD", D("1"),
                                strategy::QuoteBudget("USD", D("1000")));
        // Restore with entry_price == 0, then lock at 200 (600 deployed).
        ASSERT_TRUE(pos.Restore(ctx, D("3"), D("0"), D("0")));
        pos.NoteReferencePrice(D("200"));
        EXPECT_EQ(pos.Budget().NetQuoteSpent(), D("600"));

        // Unanswered market sell after price drops to 180, then venue shows 0
        // BTC held and order closes unfilled: marks exit at 180 (loss = 60,
        // NOT leaking 600!).
        pos.NoteReferencePrice(D("180"));
        ctx.venue.reject_category = types::ErrorCategory::kTimeout;
        EXPECT_FALSE(pos.Sell(ctx));
        ctx.venue.reject_category.reset();
        ctx.venue.balances[1].total = D("0");
        ctx.venue.balances[1].available = D("0");
        types::OrderStatus closed_unanswered;
        closed_unanswered.symbol = "BTC/USD";
        closed_unanswered.side = Side::kSell;
        closed_unanswered.type = OrderType::kMarket;
        closed_unanswered.state = OrderState::kExpired;
        EXPECT_EQ(pos.OnOrderUpdate(ctx, closed_unanswered), Change::kExited);
        EXPECT_EQ(pos.Budget().NetQuoteSpent(), D("60"));
        EXPECT_EQ(pos.Budget().AvailableCapital(ctx, ctx.log), D("940"));

        // Restore where stray startup sell returned kAlreadyFilled and
        // VenueHeld is 0 (sold_out) resets the budget cleanly.
        ctx.venue.balances[1].total = D("2");
        bool first_read = true;
        ctx.venue.on_get_positions = [&] {
            if (!first_read) {
                ctx.venue.balances[1].total = D("0");
            }
            first_read = false;
        };
        types::OrderStatus stray_sell;
        stray_sell.order_id = "stray-1";
        stray_sell.symbol = "BTC/USD";
        stray_sell.side = Side::kSell;
        stray_sell.type = OrderType::kLimit;
        stray_sell.state = OrderState::kNew;
        stray_sell.quantity = D("2");
        ctx.venue.open_orders = {stray_sell};
        ctx.venue.cancel_result.emplace(trading::CancelOutcome::kAlreadyFilled);
        ASSERT_TRUE(pos.Restore(ctx, D("2"), D("200"), D("0")));
        EXPECT_FALSE(pos.Long());
        EXPECT_EQ(pos.Budget().NetQuoteSpent(), D("0"));
    }
}

// --- Shorts -----------------------------------------------------------------

TEST(SingleOrderPositionShortTest, EntersProtectsAndCoversWithTheSidesSwapped) {
    std::vector<std::string> lines;
    FakeContext context;
    context.log = strategy::LogContext(
        "noise_breakout",
        [&](strategy::LogContext::Level, std::string_view line) {
            lines.emplace_back(line);
        });
    context.lot = D("0.01");
    auto position = Position();
    ASSERT_TRUE(position.EnterShort(context, D("1")));
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[0].type, OrderType::kMarket);
    EXPECT_NE(lines.back().find("sell short 1"), std::string::npos)
        << lines.back();

    // The venue's sell is the entry.
    EXPECT_EQ(position.OnFill(context, Part(Side::kSell, "1", "100")),
              Change::kEntered);
    EXPECT_TRUE(position.Short());
    EXPECT_TRUE(position.InPosition());
    EXPECT_FALSE(position.Long());
    EXPECT_EQ(position.Held(), D("1"));
    EXPECT_EQ(position.SignedHeld(), D("-1"));
    EXPECT_EQ(position.EntryPrice(), D("100"));

    // The stop is a buy-stop above, its price rounded up to the tick.
    position.SetStop(context, D("110.004"));
    EXPECT_EQ(position.StopPrice(), D("110.01"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[1].type, OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("110.01"));
    EXPECT_EQ(context.venue.orders[1].quantity, D("1"));
    EXPECT_TRUE(position.HasStop());

    // Lowering it (the trail) replaces it.
    position.SetStop(context, D("105"));
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-2"});
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[2].stop_price, D("105"));

    // Closing cancels the stop and buys to cover.
    ASSERT_TRUE(position.Close(context));
    EXPECT_EQ(context.venue.cancels.back(), "order-3");
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[3].type, OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[3].quantity, D("1"));
    EXPECT_NE(lines.back().find("buy to cover 1"), std::string::npos)
        << lines.back();
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1", "95", "order-4")),
              Change::kExited);
    EXPECT_FALSE(position.InPosition());
    EXPECT_EQ(position.SignedHeld(), D("0"));
}

TEST(SingleOrderPositionShortTest, TheBuyStopFillingEndsTheShort) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    ASSERT_TRUE(position.EnterShort(context, D("2")));
    position.OnFill(context, Part(Side::kSell, "2", "100"));
    position.SetStop(context, D("104"));
    ASSERT_EQ(context.venue.orders.size(), 2u);

    // Part of it fills: still short in the rest.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kBuy, "0.5", "104", "order-2")),
        Change::kNone);
    EXPECT_TRUE(position.Short());
    EXPECT_EQ(position.Held(), D("1.5"));
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kBuy, "1.5", "104", "order-2")),
        Change::kExited);
    EXPECT_FALSE(position.InPosition());
    EXPECT_TRUE(context.venue.cancels.empty());  // nothing left to cancel
}

TEST(SingleOrderPositionShortTest, AClosedStopIsPlacedAgainOnTheSameSide) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    position.EnterShort(context, D("1"));
    position.OnFill(context, Part(Side::kSell, "1", "100"));
    position.SetStop(context, D("104"));
    auto expired = Closed("order-2", OrderState::kExpired, "0");
    expired.side = Side::kBuy;
    expired.type = OrderType::kStop;
    EXPECT_EQ(position.OnOrderUpdate(context, expired), Change::kNone);
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[2].stop_price, D("104"));
}

TEST(SingleOrderPositionShortTest, TheSideChangesOnlyFromFlat) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    position.EnterShort(context, D("1"));
    position.OnFill(context, Part(Side::kSell, "1", "100"));
    EXPECT_FALSE(position.EnterLong(context, D("1")));  // still short
    EXPECT_EQ(context.venue.orders.size(), 1u);
    // Adding to the short is a sale.
    ASSERT_TRUE(position.EnterShort(context, D("1")));
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(position.OnFill(context, Part(Side::kSell, "1", "98", "order-2")),
              Change::kNone);
    EXPECT_EQ(position.Held(), D("2"));
    EXPECT_EQ(position.EntryPrice(), D("99"));

    ASSERT_TRUE(position.Close(context));
    position.OnFill(context, Part(Side::kBuy, "2", "95", "order-3"));
    ASSERT_FALSE(position.InPosition());
    // Flat: long next, with the sides back as they are.
    ASSERT_TRUE(position.Buy(context));
    EXPECT_EQ(context.venue.orders.back().side, Side::kBuy);
    EXPECT_EQ(position.OnFill(context, Part(Side::kBuy, "1", "96", "order-4")),
              Change::kEntered);
    EXPECT_TRUE(position.Long());
    position.SetStop(context, D("90.009"));
    EXPECT_EQ(position.StopPrice(), D("90"));  // down for a long
    EXPECT_EQ(context.venue.orders.back().side, Side::kSell);
}

TEST(SingleOrderPositionShortTest, ABudgetAllocationCannotGoShort) {
    FakeContext context;
    SingleOrderPosition position("BTC/USD", D("1"),
                                 strategy::QuoteBudget("USD", D("1000")));
    EXPECT_FALSE(position.EnterShort(context, D("1")));
    EXPECT_TRUE(context.venue.orders.empty());
    EXPECT_TRUE(position.Buy(context));  // long is as before
}

TEST(SingleOrderPositionShortTest, RestoreTakesUpWhatTheVenueOwes) {
    {
        FakeContext ctx;
        ctx.lot = D("0.01");
        ctx.venue.positions = {types::Position{"BTC/USD", D("-0.6"), {}, {}}};
        types::OrderStatus open_stop;
        open_stop.order_id = "saved-stop";
        open_stop.symbol = "BTC/USD";
        open_stop.side = Side::kBuy;
        open_stop.type = OrderType::kStop;
        open_stop.state = OrderState::kNew;
        open_stop.quantity = D("0.6");
        open_stop.stop_price = D("112");
        ctx.venue.open_orders = {open_stop};

        auto pos = Position();
        ASSERT_TRUE(pos.Restore(ctx, D("1"), D("100"), D("112"), true));
        EXPECT_TRUE(pos.Short());
        EXPECT_EQ(pos.Held(), D("0.6"));
        EXPECT_EQ(pos.SignedHeld(), D("-0.6"));
        EXPECT_TRUE(pos.HasStop());  // its buy-stop adopted
        EXPECT_TRUE(ctx.venue.orders.empty());
        EXPECT_TRUE(ctx.venue.cancels.empty());
    }
    {
        // The venue is long, not short: nothing to take up.
        FakeContext ctx;
        ctx.lot = D("0.01");
        ctx.venue.positions = {types::Position{"BTC/USD", D("0.6"), {}, {}}};
        auto pos = Position();
        ASSERT_TRUE(pos.Restore(ctx, D("1"), D("100"), D("112"), true));
        EXPECT_FALSE(pos.InPosition());
    }
    {
        // A short with no stop resting gets one placed: a buy-stop.
        FakeContext ctx;
        ctx.lot = D("0.01");
        ctx.venue.positions = {types::Position{"BTC/USD", D("-1"), {}, {}}};
        auto pos = Position();
        ASSERT_TRUE(pos.Restore(ctx, D("1"), D("100"), D("112"), true));
        ASSERT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
        EXPECT_EQ(ctx.venue.orders[0].stop_price, D("112"));
    }
}

TEST(SingleOrderPositionShortTest, TheLongOnlyNamesNeverActOnAShort) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    ASSERT_TRUE(position.EnterShort(context, D("1")));
    // An entry filled in part: the long-only name leaves a short's alone.
    position.OnFill(context, Part(Side::kSell, "0.4", "100"));
    EXPECT_EQ(position.FinishIncompleteBuy(context), Change::kNone);
    EXPECT_FALSE(position.InPosition());
    EXPECT_EQ(position.FinishIncompleteEntry(context), Change::kEntered);
    ASSERT_TRUE(position.Short());
    EXPECT_FALSE(position.Long());
    position.SetStop(context, D("105"));
    const auto sent = context.venue.orders.size();

    // Buy does not cover and Sell does not buy: nothing goes out.
    EXPECT_FALSE(position.Buy(context));
    EXPECT_FALSE(position.Sell(context));
    EXPECT_EQ(context.venue.orders.size(), sent);
    EXPECT_TRUE(context.venue.cancels.empty());
    EXPECT_TRUE(position.Short());

    // A close the stop's failed cancel holds up is RetryClose's, not
    // RetrySell's.
    context.venue.cancel_error = types::ErrorCategory::kNetwork;
    EXPECT_FALSE(position.Close(context));
    EXPECT_TRUE(position.RetryClose());
    EXPECT_FALSE(position.RetrySell());

    // Close covers.
    context.venue.cancel_error.reset();
    context.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    EXPECT_TRUE(position.Close(context));
    EXPECT_EQ(context.venue.orders.back().side, Side::kBuy);
    EXPECT_EQ(context.venue.orders.back().type, OrderType::kMarket);
    EXPECT_EQ(context.venue.orders.back().quantity, D("0.4"));
}

TEST(SingleOrderPositionShortTest, TheOldNamesAreTheNewOnesForALong) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    ASSERT_TRUE(position.Buy(context));
    position.OnFill(context, Part(Side::kBuy, "0.4", "100"));
    EXPECT_EQ(position.FinishIncompleteBuy(context), Change::kEntered);
    EXPECT_TRUE(position.Long());
    EXPECT_TRUE(position.InPosition());
    position.SetStop(context, D("90"));
    context.venue.cancel_error = types::ErrorCategory::kNetwork;
    EXPECT_FALSE(position.Sell(context));
    EXPECT_TRUE(position.RetrySell());
    EXPECT_TRUE(position.RetryClose());
    context.venue.cancel_error.reset();
    context.venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    EXPECT_TRUE(position.Sell(context));
    EXPECT_EQ(context.venue.orders.back().side, Side::kSell);
}

TEST(SingleOrderPositionShortTest, LateFillsOfTheOldSidesOrdersAreNotCounted) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    ASSERT_TRUE(position.EnterLong(context, D("1")));
    position.OnFill(context, Part(Side::kBuy, "1", "100", "order-1"));
    position.SetStop(context, D("90"));    // order-2
    ASSERT_TRUE(position.Close(context));  // order-3
    ASSERT_EQ(
        position.OnFill(context, Part(Side::kSell, "1", "101", "order-3")),
        Change::kExited);

    ASSERT_TRUE(position.EnterShort(context, D("1")));  // order-4
    // A late sell of the old exit, and of the old stop: in the new side's
    // terms each would read as more sold short. Neither is counted.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.5", "101", "order-3")),
        Change::kNone);
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.5", "90", "order-2")),
        Change::kNone);
    EXPECT_EQ(position.Held(), D("0"));
    auto update = Closed("order-3", OrderState::kFilled, "1.5");
    update.side = Side::kSell;
    update.type = OrderType::kMarket;
    EXPECT_EQ(position.OnOrderUpdate(context, update), Change::kNone);
    EXPECT_TRUE(position.Busy());  // the short's own entry still works
    // The short's own sale is.
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "1", "100", "order-4")),
        Change::kEntered);
    EXPECT_EQ(position.Held(), D("1"));
    EXPECT_EQ(position.SignedHeld(), D("-1"));
}

TEST(SingleOrderPositionShortTest, DustLeftFromALongDoesNotBlockAShort) {
    FakeContext context;
    context.lot = D("0.01");
    auto position = Position();
    ASSERT_TRUE(position.Buy(context));
    auto buy = Part(Side::kBuy, "1", "100", "order-1");
    buy.fee = D("0.004");
    buy.fee_asset = "BTC";  // a fee in the coin: 0.996 held
    position.OnFill(context, buy);
    ASSERT_EQ(position.Held(), D("0.996"));
    ASSERT_TRUE(position.Sell(context));  // 0.99, in lots
    EXPECT_EQ(
        position.OnFill(context, Part(Side::kSell, "0.99", "100", "order-2")),
        Change::kExited);
    ASSERT_EQ(position.Held(), D("0.006"));  // dust

    ASSERT_TRUE(position.EnterShort(context, D("1")));
    EXPECT_EQ(context.venue.orders.back().side, Side::kSell);
    EXPECT_EQ(position.OnFill(context, Part(Side::kSell, "1", "99", "order-3")),
              Change::kEntered);
    EXPECT_EQ(position.Held(), D("1"));  // the dust is not the short's
}

}  // namespace
