#include "kestrel/strategy/ma_crossover.hpp"

#include <utility>
#include <vector>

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
          const types::Symbol& symbol = "BTC/USD",
          Timeframe timeframe = Timeframe::kH1) {
    const types::Bar& bar = context.Add(close);
    strategy.OnBar(context, symbol, timeframe, bar);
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
    p = Params();
    p.quantity = D("-0.5");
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

TEST(MaCrossoverTest, BuysWhenFastIsAboveSlowAndSellsWhenBelow) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "10"}) {
        Feed(strategy, context, close);  // flat: averages are equal
    }
    EXPECT_EQ(context.venue.attempts, 0);

    Feed(strategy, context, "20");  // fast 15 > slow 13.33
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[0].symbol, "BTC/USD");
    EXPECT_EQ(context.venue.orders[0].type, types::OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[0].quantity, D("0.5"));

    strategy.OnFill(context, FillOf(Side::kBuy));

    Feed(strategy, context, "20");  // still above: no second buy
    EXPECT_EQ(context.venue.orders.size(), 1u);

    Feed(strategy, context, "5");  // fast 12.5 < slow 15
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

TEST(MaCrossoverTest, EntersAnExistingTrendWithoutWaitingForACross) {
    MaCrossover strategy(Params());
    FakeContext context;
    // Fast (25) is already above slow (20) on the first full window.
    for (const char* close : {"10", "20", "30"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
}

TEST(MaCrossoverTest, DoesNothingWhenAveragesAreEqual) {
    MaCrossover strategy(Params());
    FakeContext context;
    // Flat with fast == slow == 10 on non-constant bars: no buy.
    for (const char* close : {"10", "4", "16"}) {
        Feed(strategy, context, close);
    }
    EXPECT_EQ(context.venue.attempts, 0);

    // Enter long on 20 (fast 18 > slow 13.33).
    Feed(strategy, context, "20");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy));

    // Long with closes [16, 20, 12]: fast == 16 == slow, so no sell.
    Feed(strategy, context, "12");
    EXPECT_EQ(context.venue.attempts, 1);
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Next drop to 11 puts fast (11.5) below slow (14.33): sells.
    Feed(strategy, context, "11");
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

TEST(MaCrossoverTest, AnEmaCrossesWhereTheSmasDoNot) {
    // 10, 10, 10, 10, 4, 16: the simple averages end level at 10 and 10, so
    // no buy. Exponentially, the dip to 4 pulls the 2-bar EMA to 6 under the
    // 3-bar's 7, and 16 lifts it to 12.67 over 11.5: fast > slow.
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

TEST(MaCrossoverTest, PlacesNothingWhileBusyThenExitsOnNextBarBelow) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);

    // No fill yet: the cross back below must not trigger a sell while busy.
    Feed(strategy, context, "20");
    Feed(strategy, context, "5");
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Once the buy fills, the next bar still has fast (5) below slow (10), so
    // the missed exit cross is sold right away without needing a new cross.
    strategy.OnFill(context, FillOf(Side::kBuy));
    Feed(strategy, context, "5");
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

TEST(MaCrossoverTest, MissedBuyWhileSellIsBusyBuysOnNextBarAbove) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy));

    // Cross down places a sell that stays working while fast crosses back up.
    Feed(strategy, context, "20");
    Feed(strategy, context, "5");  // fast 12.5 < slow 15: sell working
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);

    Feed(strategy, context, "40");  // fast 22.5 > slow 21.67 while still busy
    EXPECT_EQ(context.venue.orders.size(), 2u);

    // Once the sell fills, the next bar with fast (35) > slow (25) buys.
    strategy.OnFill(context, FillOf(Side::kSell));
    Feed(strategy, context, "30");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kBuy);
}

TEST(MaCrossoverTest, DoesNothingBeforeTheWindowIsFull) {
    MaCrossover strategy(Params());
    FakeContext context;
    Feed(strategy, context, "10");
    Feed(strategy, context, "50");  // 2 bars, one short of slow_period
    EXPECT_EQ(context.venue.attempts, 0);

    Feed(strategy, context, "50");  // 3rd bar completes slow_period: buys
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
}

TEST(MaCrossoverTest, IgnoresOtherSymbolsAndTimeframes) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close, "ETH/USD");
    }
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close, "BTC/USD", Timeframe::kM5);
    }
    EXPECT_EQ(context.venue.attempts, 0);
}

TEST(MaCrossoverTest, RefusedBuyLeavesItFlatAndRetriesWhileFastStaysAboveSlow) {
    MaCrossover strategy(Params());
    FakeContext context;
    context.venue.reject_orders = true;
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    EXPECT_EQ(context.venue.attempts, 1);

    // Still flat and fast (20) > slow (16.67): retries the buy.
    Feed(strategy, context, "20");
    EXPECT_EQ(context.venue.attempts, 2);

    // Drops below (fast 12.5 < slow 15): still flat, so it must not sell.
    Feed(strategy, context, "5");
    EXPECT_EQ(context.venue.attempts, 2);

    // Rises again: rejected once more, then bought on the next bar above.
    Feed(strategy, context, "25");  // fast 15 < slow 16.67: still below
    EXPECT_EQ(context.venue.attempts, 2);
    Feed(strategy, context, "30");  // fast 27.5 > slow 20: rejected
    EXPECT_EQ(context.venue.attempts, 3);
    context.venue.reject_orders = false;
    Feed(strategy, context, "35");  // fast 32.5 > slow 30: bought
    EXPECT_EQ(context.venue.attempts, 4);
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
}

TEST(MaCrossoverTest, RefusedSellRetriesWhileFastStaysBelowSlow) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy));
    Feed(strategy, context, "20");

    context.venue.reject_orders = true;
    Feed(strategy, context, "5");  // fast 12.5 < slow 15: sell refused
    EXPECT_EQ(context.venue.attempts, 2);
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Still long and fast (5) < slow (10): retries the sell on the next bar.
    context.venue.reject_orders = false;
    Feed(strategy, context, "5");
    EXPECT_EQ(context.venue.attempts, 3);
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

TEST(MaCrossoverTest, OrderClosedWithoutAFillDoesNotLeaveItWaiting) {
    MaCrossover strategy(Params());
    FakeContext context;
    context.venue.ack_state = types::OrderState::kExpired;
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);

    // Not pending and still flat: the very next bar above tries the buy again.
    Feed(strategy, context, "20");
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

TEST(MaCrossoverTest, OrderCancelledLaterRetriesOnNextBar) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);  // "order-1", accepted

    strategy.OnOrderUpdate(context,
                           Update("order-1", types::OrderState::kRejected));
    Feed(strategy, context, "20");  // fast 20 > slow 16.67: retries buy
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kBuy);
    strategy.OnFill(context, FillOf(Side::kBuy));

    Feed(strategy, context, "5");  // fast 12.5 < slow 15: "order-3" sell
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);

    strategy.OnOrderUpdate(context,
                           Update("order-3", types::OrderState::kCancelled));
    Feed(strategy, context, "5");  // fast 5 < slow 10: retries sell
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].side, Side::kSell);
}

TEST(MaCrossoverTest, IgnoresUpdatesThatAreNotAFailureOfItsOrder) {
    MaCrossover strategy(Params());
    FakeContext context;
    for (const char* close : {"10", "10", "10", "20"}) {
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
    for (const char* close : {"10", "10", "10", "20"}) {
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

TEST(MaCrossoverTest, AnEntryOverrideStandsInForTheSignal) {
    MaCrossover strategy(Params());
    AlwaysEnter entries;
    ASSERT_TRUE(strategy.SetEntryOverride(&entries));
    FakeContext context;
    Feed(strategy, context, "10");
    Feed(strategy, context, "10");
    EXPECT_TRUE(entries.signals.empty());  // the window is not full yet

    Feed(strategy, context, "10");  // fast == slow, but the override enters
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(entries.signals, std::vector<bool>{false});

    // Not asked while the entry order is still working.
    Feed(strategy, context, "10");
    EXPECT_EQ(entries.signals.size(), 1u);

    // Not asked while long; exits whenever fast falls below slow.
    strategy.OnFill(context, FillOf(Side::kBuy));
    Feed(strategy, context, "10");  // fast == slow: held
    EXPECT_EQ(context.venue.orders.size(), 1u);
    Feed(strategy, context, "5");  // fast 7.5 under slow 8.33: sells
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(entries.signals.size(), 1u);
}

class NeverEnter : public strategy::EntryOverride {
   public:
    bool Enter(const types::Symbol& symbol, bool signal) override {
        calls.emplace_back(symbol, signal);
        return false;
    }
    std::vector<std::pair<types::Symbol, bool>> calls;
};

TEST(MaCrossoverTest, EntryOverrideSeesStateSignalOnEveryFlatBar) {
    MaCrossover strategy(Params());
    NeverEnter entries;
    ASSERT_TRUE(strategy.SetEntryOverride(&entries));
    FakeContext context;

    Feed(strategy, context, "10");
    Feed(strategy, context, "10");
    Feed(strategy, context, "10");  // fast 10 == slow 10 -> false
    Feed(strategy, context, "5");   // fast 7.5 < slow 8.33 -> false
    Feed(strategy, context, "20");  // fast 12.5 > slow 11.67 -> true
    Feed(strategy, context, "20");  // fast 20 > slow 15 -> true again
    EXPECT_EQ(entries.calls,
              (std::vector<std::pair<types::Symbol, bool>>{
                  {"BTC/USD", false},
                  {"BTC/USD", false},
                  {"BTC/USD", true},
                  {"BTC/USD", true},
              }));
    EXPECT_EQ(context.venue.attempts, 0);

    // Clearing the override restores the strategy's own signal.
    ASSERT_TRUE(strategy.SetEntryOverride(nullptr));
    Feed(strategy, context, "25");  // fast 22.5 > slow 21.67: buys
    EXPECT_EQ(entries.calls.size(), 4u);
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
}

class PassThrough : public strategy::EntryOverride {
   public:
    bool Enter(const types::Symbol&, bool signal) override { return signal; }
};

TEST(MaCrossoverTest, PassThroughOverrideRetriesRejectedExitWhileBelow) {
    // As the real run under backtest --random-entries, with its counter.
    MaCrossover strategy(Params());
    PassThrough entries;
    ASSERT_TRUE(strategy.SetEntryOverride(&entries));
    FakeContext context;
    for (const char* close : {"10", "10", "10", "20"}) {
        Feed(strategy, context, close);
    }
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy));
    Feed(strategy, context, "5");  // fast 12.5 over slow 11.67: held
    Feed(strategy, context, "1");  // fast 3 under slow 8.67: sells
    ASSERT_EQ(context.venue.orders.size(), 2u);
    strategy.OnOrderUpdate(context,
                           Update("order-2", types::OrderState::kRejected));
    // Still long and still under (fast 1 < slow 2.33): retries the sell.
    Feed(strategy, context, "1");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
}

TEST(MaCrossoverTest, ARandomEntryUnderTheSlowAverageLeavesOnTheNextBarUnder) {
    MaCrossover strategy(Params());
    AlwaysEnter entries;
    ASSERT_TRUE(strategy.SetEntryOverride(&entries));
    FakeContext context;
    for (const char* close : {"10", "10", "9"}) {
        Feed(strategy, context, close);
    }
    // Entered with the fast average (9.5) already under the slow (9.67).
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy));
    Feed(strategy, context, "8");  // fast 8.5 under slow 9: sells
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

}  // namespace
