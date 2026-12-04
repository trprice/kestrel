#include "kestrel/strategy/ma_crossover.hpp"

#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::RecordingVenue;
using strategy::MaCrossover;
using strategy::MaCrossoverParams;
using types::Side;
using types::Timeframe;

class FakeContext : public strategy::Context {
   public:
    types::Timestamp Now() const override { return types::FromEpochSeconds(0); }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(const types::Symbol&) override {
        return types::MakeError(types::ErrorCategory::kNotFound, "none");
    }
    std::span<const types::Bar> Bars(const types::Symbol&,
                                     Timeframe) const override {
        return bars;
    }

    // Appends a bar closing at `close` and returns it.
    const types::Bar& Add(const char* close) {
        types::Bar bar;
        bar.open_time = types::FromEpochSeconds(3600 * bars.size());
        bar.open = bar.high = bar.low = bar.close = D(close);
        bars.push_back(bar);
        return bars.back();
    }

    RecordingVenue venue;
    std::vector<types::Bar> bars;
};

MaCrossoverParams Params() {
    MaCrossoverParams p;
    p.symbol = "BTC/USD";
    p.timeframe = Timeframe::kH1;
    p.fast_period = 2;
    p.slow_period = 3;
    p.quantity = D("0.5");
    return p;
}

// Adds a bar and runs the strategy's hook on it.
void Feed(MaCrossover& strategy, FakeContext& context, const char* close,
          const types::Symbol& symbol = "BTC/USD") {
    const types::Bar& bar = context.Add(close);
    strategy.OnBar(context, symbol, Timeframe::kH1, bar);
}

types::Fill FillOf(Side side) {
    types::Fill fill;
    fill.symbol = "BTC/USD";
    fill.side = side;
    fill.price = D("100");
    return fill;
}

TEST(MaCrossoverTest, RejectsBadParameters) {
    auto p = Params();
    p.fast_period = 0;
    EXPECT_THROW(MaCrossover{p}, std::invalid_argument);
    p = Params();
    p.fast_period = 3;  // not below slow_period
    EXPECT_THROW(MaCrossover{p}, std::invalid_argument);
    p = Params();
    p.quantity = D("0");
    EXPECT_THROW(MaCrossover{p}, std::invalid_argument);
}

TEST(MaCrossoverTest, AsksForOneSeriesWithEnoughWarmup) {
    MaCrossover strategy(Params());
    auto needs = strategy.Needs();
    EXPECT_EQ(needs.symbols, std::vector<types::Symbol>{"BTC/USD"});
    EXPECT_EQ(needs.bar_timeframes, std::vector<Timeframe>{Timeframe::kH1});
    EXPECT_FALSE(needs.quotes);
    EXPECT_EQ(needs.warmup_bars, 4u);  // slow period + 1
}

TEST(MaCrossoverTest, BuysOnUpCrossAndSellsOnDownCross) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "10"}) {
        Feed(strategy, context, close);  // flat: averages are equal
    }
    EXPECT_EQ(context.venue.attempts, 0);

    Feed(strategy, context, "20");  // fast 15 crosses above slow 13.33
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[0].symbol, "BTC/USD");
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[0].quantity, D("0.5"));

    strategy.OnFill(context, FillOf(Side::kBuy));

    Feed(strategy, context, "20");  // still above: no second buy
    EXPECT_EQ(context.venue.orders.size(), 1u);

    Feed(strategy, context, "5");  // fast 12.5 crosses below slow 15
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

TEST(MaCrossoverTest, AnEmaCrossesWhereTheSmasDoNot) {
    // 10, 10, 10, 10, 4, 16: the simple averages end level at 10 and 10, so
    // no cross. Exponentially, the dip to 4 pulls the 2-bar EMA to 6 under
    // the 3-bar's 7, and 16 lifts it to 12.67 over 11.5: a cross.
    for (const auto average :
         {MaCrossoverParams::Average::kSma, MaCrossoverParams::Average::kEma}) {
        auto params = Params();
        params.average = average;
        MaCrossover strategy(params);
        FakeContext context;
        for (const char* close : {"10", "10", "10", "10", "4", "16"}) {
            Feed(strategy, context, close);
        }
        const bool ema = average == MaCrossoverParams::Average::kEma;
        ASSERT_EQ(context.venue.orders.size(), ema ? 1u : 0u);
        if (ema) {
            EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
        }
    }
}

TEST(MaCrossoverTest, AnEmaAsksForFourSlowPeriodsOfWarmup) {
    auto params = Params();
    params.average = MaCrossoverParams::Average::kEma;
    EXPECT_EQ(MaCrossover(params).Needs().warmup_bars, 13u);  // 4 * 3 + 1
}

TEST(MaCrossoverTest, PlacesNothingWhileAnOrderAwaitsItsFill) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);

    // No fill yet: the down cross must not trigger a sell.
    Feed(strategy, context, "20");
    Feed(strategy, context, "5");
    EXPECT_EQ(context.venue.orders.size(), 1u);
}

TEST(MaCrossoverTest, DoesNothingBeforeTheWindowIsFull) {
    MaCrossover strategy(Params());
    FakeContext context;
    Feed(strategy, context, "10");
    Feed(strategy, context, "10");
    Feed(strategy, context, "50");  // 3 bars, one short of slow period + 1
    EXPECT_EQ(context.venue.attempts, 0);
}

TEST(MaCrossoverTest, IgnoresOtherSymbols) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "10", "20"}) {
        Feed(strategy, context, close, "ETH/USD");
    }
    EXPECT_EQ(context.venue.attempts, 0);
}

TEST(MaCrossoverTest, RejectedBuyLeavesItFlat) {
    MaCrossover strategy(Params());
    FakeContext context;
    context.venue.reject_orders = true;
    for (const char* close : {"10", "10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    EXPECT_EQ(context.venue.attempts, 1);

    Feed(strategy, context, "20");
    Feed(strategy, context, "5");  // would be a sell if it thought it was long
    EXPECT_EQ(context.venue.attempts, 1);
}

TEST(MaCrossoverTest, OrderClosedWithoutAFillDoesNotLeaveItWaiting) {
    MaCrossover strategy(Params());
    FakeContext context;
    context.venue.ack_state = types::OrderState::kExpired;
    for (const char* close : {"10", "10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);

    // Not pending and still flat: the next up cross tries the buy again.
    for (const char* close : {"10", "10", "10", "30"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kBuy);
}

types::OrderStatus Update(const char* id, types::OrderState state,
                          const char* filled = "0") {
    types::OrderStatus status;
    status.order_id = id;
    status.state = state;
    status.filled_quantity = D(filled);
    return status;
}

TEST(MaCrossoverTest, OrderCancelledLaterDoesNotLeaveItWaiting) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);  // "order-1", accepted

    strategy.OnOrderUpdate(context,
                           Update("order-1", types::OrderState::kRejected));
    for (const char* close : {"10", "10", "10", "30"}) {
        Feed(strategy, context, close);
    }
    EXPECT_EQ(context.venue.orders.size(), 2u);  // tried again
}

TEST(MaCrossoverTest, IgnoresUpdatesThatAreNotAFailureOfItsOrder) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);

    // Someone else's order, a still-open one, and a filled one (its fill, not
    // this update, decides the position).
    strategy.OnOrderUpdate(context,
                           Update("other", types::OrderState::kCancelled));
    strategy.OnOrderUpdate(context, Update("order-1", types::OrderState::kNew));
    strategy.OnOrderUpdate(
        context, Update("order-1", types::OrderState::kFilled, "0.5"));
    strategy.OnOrderUpdate(
        context, Update("order-1", types::OrderState::kExpired, "0.2"));
    for (const char* close : {"10", "10", "10", "30"}) {
        Feed(strategy, context, close);
    }
    EXPECT_EQ(context.venue.orders.size(), 1u);  // still waiting for the fill
}

TEST(MaCrossoverTest, DeductsBaseAssetFeeFromSellQuantity) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);
    types::Fill buy = FillOf(Side::kBuy);
    buy.quantity = D("0.5");
    buy.fee = D("0.005");
    buy.fee_asset = "BTC";
    strategy.OnFill(context, buy);

    for (const char* close : {"20", "20", "20", "10"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.495"));
}

class AlwaysEnter : public strategy::EntryOverride {
   public:
    bool Enter(const types::Symbol&, bool signal) override {
        signals.push_back(signal);
        return true;
    }
    std::vector<bool> signals;
};

TEST(MaCrossoverTest, AnEntryOverrideStandsInForTheCross) {
    MaCrossover strategy(Params());
    AlwaysEnter entries;
    ASSERT_TRUE(strategy.SetEntryOverride(&entries));
    FakeContext context;
    for (const char* close : {"10", "10", "10"}) {
        Feed(strategy, context, close);
    }
    EXPECT_TRUE(entries.signals.empty());  // the window is not full yet
    Feed(strategy, context, "10");  // no cross, but the override enters
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(entries.signals, std::vector<bool>{false});

    // The exit is still the cross down, and the override is not asked while
    // long.
    strategy.OnFill(context, FillOf(Side::kBuy));
    Feed(strategy, context, "10");  // no cross: held
    EXPECT_EQ(context.venue.orders.size(), 1u);
    Feed(strategy, context, "5");  // fast 7.5 under slow 8.33: sells
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(entries.signals.size(), 1u);
}

class PassThrough : public strategy::EntryOverride {
   public:
    bool Enter(const types::Symbol&, bool signal) override { return signal; }
};

TEST(MaCrossoverTest, AnEntryOnTheCrossKeepsTheCrossDownUnderAnOverride) {
    // As the real run under backtest --random-entries, with its counter.
    MaCrossover strategy(Params());
    PassThrough entries;
    ASSERT_TRUE(strategy.SetEntryOverride(&entries));
    FakeContext context;
    for (const char* close : {"10", "10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);  // the cross up
    strategy.OnFill(context, FillOf(Side::kBuy));
    Feed(strategy, context, "5");  // fast 12.5 over slow 11.67: held
    Feed(strategy, context, "1");  // the cross down: sells
    ASSERT_EQ(context.venue.orders.size(), 2u);
    strategy.OnOrderUpdate(context,
                           Update("order-2", types::OrderState::kRejected));
    // Still long and still under, but no new cross down: held, as without
    // an override.
    Feed(strategy, context, "1");
    EXPECT_EQ(context.venue.orders.size(), 2u);
}

TEST(MaCrossoverTest, ARandomEntryUnderTheSlowAverageLeavesOnTheNextBarUnder) {
    MaCrossover strategy(Params());
    AlwaysEnter entries;
    ASSERT_TRUE(strategy.SetEntryOverride(&entries));
    FakeContext context;
    for (const char* close : {"10", "10", "10", "9"}) {
        Feed(strategy, context, close);
    }
    // Entered with the fast average (9.5) already under the slow (9.67).
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy));
    // Still under, with no cross down: without the override this would be
    // held until a cross up and back down.
    Feed(strategy, context, "8");
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

}  // namespace
