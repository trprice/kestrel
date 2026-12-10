#include "kestrel/strategy/ma_crossover.hpp"

#include <chrono>
#include <memory>
#include <utility>
#include <vector>

#include "kestrel/trading/risk_gate.hpp"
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
        if (symbol_info) {
            return *symbol_info;
        }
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
    std::optional<types::SymbolInfo> symbol_info;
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

TEST(MaCrossoverTest,
     PartialExternalSellStaysLongAndDefersCompetingExitDuringGateClose) {
    // 1. Manual partial trim stays long (no second buy on bullish bars) and
    // exits only the remaining 0.3 on a bearish cross.
    {
        MaCrossover strategy(Params());
        FakeContext context;
        for (const char* close : {"10", "10", "10", "20"}) {
            Feed(strategy, context, close);
        }
        ASSERT_EQ(context.venue.orders.size(), 1u);
        types::Fill buy = FillOf(Side::kBuy);
        buy.order_id = "order-1";
        buy.quantity = D("0.5");
        strategy.OnFill(context, buy);

        types::Fill trim = FillOf(Side::kSell);
        trim.order_id = "manual-1";
        trim.quantity = D("0.2");
        strategy.OnFill(context, trim);
        EXPECT_EQ(strategy.HeldPositions()->at("BTC/USD"), D("0.3"));

        // Still long with fast > slow: does not buy a second 0.5 on top of 0.3.
        Feed(strategy, context, "25");
        EXPECT_EQ(context.venue.orders.size(), 1u);

        // Cross below sells the remaining 0.3.
        Feed(strategy, context, "5");
        ASSERT_EQ(context.venue.orders.size(), 2u);
        EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
        EXPECT_EQ(context.venue.orders[1].quantity, D("0.3"));
    }

    // 2. Risk-gate close in parts: bearish bar between fills sends no competing
    // sell; if the gate close cancels partway, RetrySell finishes even after
    // fast crosses back above slow (or on OnSessionOpen).
    {
        MaCrossover strategy(Params());
        FakeContext context;
        for (const char* close : {"10", "10", "10", "20"}) {
            Feed(strategy, context, close);
        }
        types::Fill buy = FillOf(Side::kBuy);
        buy.order_id = "order-1";
        buy.quantity = D("0.5");
        strategy.OnFill(context, buy);

        context.venue.closing_symbols.insert("BTC/USD");
        types::Fill gate_part = FillOf(Side::kSell);
        gate_part.order_id = "gate-1";
        gate_part.quantity = D("0.2");
        strategy.OnFill(context, gate_part);

        Feed(strategy, context, "20");
        Feed(strategy, context, "5");  // fast 12.5 < slow 15 while closing
        EXPECT_EQ(context.venue.orders.size(), 1u);

        // Gate close cancels partway; fast crosses back above slow on bar 40,
        // yet deferred RetrySell still finishes selling the remaining 0.3.
        context.venue.closing_symbols.clear();
        Feed(strategy, context, "40");
        ASSERT_EQ(context.venue.orders.size(), 2u);
        EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
        EXPECT_EQ(context.venue.orders[1].quantity, D("0.3"));

        types::Fill rest = FillOf(Side::kSell);
        rest.order_id = "order-2";
        rest.quantity = D("0.3");
        strategy.OnFill(context, rest);
        EXPECT_EQ(strategy.HeldPositions()->at("BTC/USD"), D("0"));
    }

    // 3. Full gate close in two fills clears RetrySell, and OnSessionOpen
    // finishes a deferred sell if a gate close stops partway before the open.
    {
        MaCrossover strategy(Params());
        FakeContext context;
        for (const char* close : {"10", "10", "10", "20"}) {
            Feed(strategy, context, close);
        }
        types::Fill buy = FillOf(Side::kBuy);
        buy.order_id = "order-1";
        buy.quantity = D("0.5");
        strategy.OnFill(context, buy);

        context.venue.closing_symbols.insert("BTC/USD");
        types::Fill gate1 = FillOf(Side::kSell);
        gate1.order_id = "gate-1";
        gate1.quantity = D("0.2");
        strategy.OnFill(context, gate1);
        Feed(strategy, context, "20");
        Feed(strategy, context, "5");  // fast 12.5 < slow 15 -> RetrySell
        EXPECT_EQ(context.venue.orders.size(), 1u);

        types::Fill gate2 = gate1;
        gate2.quantity = D("0.3");
        strategy.OnFill(context, gate2);
        context.venue.closing_symbols.clear();
        strategy.OnSessionOpen(context);
        EXPECT_EQ(context.venue.orders.size(), 1u);
    }

    // 4. Sell() that triggers RiskGatedVenue::Close() inside Admit() latches
    // RetrySell and still exits what remains if the close cancels partway after
    // fast crosses back above slow.
    {
        class ActiveRecordingVenue : public RecordingVenue {
           public:
            types::Result<types::OrderAcknowledgement> PlaceOrder(
                const types::OrderRequest& request) override {
                auto ack = RecordingVenue::PlaceOrder(request);
                if (ack && types::IsActive(ack->state)) {
                    types::OrderStatus st;
                    st.order_id = ack->order_id;
                    st.symbol = request.symbol;
                    st.side = request.side;
                    st.type = request.type;
                    st.quantity = request.quantity;
                    st.state = ack->state;
                    order_states[ack->order_id] = st;
                }
                return ack;
            }
        };

        auto inner = std::make_shared<ActiveRecordingVenue>();
        trading::RiskLimits limits;
        limits.max_loss_per_position = D("10");
        limits.watch_interval = std::chrono::minutes(5);
        types::Timestamp now = types::FromEpochSeconds(86400LL * 10);
        trading::RiskGatedVenue gate(inner, limits, [&] { return now; });

        class GateContext : public FakeContext {
           public:
            GateContext(trading::TradingVenue& v, types::Timestamp& t)
                : gated(v), clock(t) {}
            types::Timestamp Now() const override { return clock; }
            trading::TradingVenue& Venue() override { return gated; }
            trading::TradingVenue& gated;
            types::Timestamp& clock;
        } ctx(gate, now);

        MaCrossover strategy(Params());
        gate.NoteReferencePrice("BTC/USD", D("100"));
        for (const char* close : {"10", "10", "10", "20"}) {
            Feed(strategy, ctx, close);
        }
        ASSERT_EQ(inner->orders.size(), 1u);

        types::Fill buy = FillOf(Side::kBuy);
        buy.fill_id = "f-buy";
        buy.order_id = "order-1";
        buy.quantity = D("0.5");
        buy.price = D("100");
        buy.fee_asset = "USD";
        buy.time = now;
        inner->fills.push_back(buy);
        inner->order_states["order-1"].state = types::OrderState::kFilled;
        inner->positions = {
            types::Position{"BTC/USD", D("0.5"), D("100"), D("0")}};
        strategy.OnFill(ctx, buy);
        Feed(strategy, ctx, "20");

        // Price drops within watch_interval so NoteReferencePrice skips Watch;
        // OnBar's Sell() enters Admit -> Watch -> Close(), which starts order-2
        // and refuses MaCrossover's competing sell.
        now += std::chrono::seconds(1);
        gate.NoteReferencePrice("BTC/USD", D("5"));
        EXPECT_FALSE(gate.ClosingPosition("BTC/USD"));
        Feed(strategy, ctx, "5");  // fast 12.5 < slow 15
        ASSERT_EQ(inner->orders.size(), 2u);
        EXPECT_EQ(inner->orders[1].side, Side::kSell);
        EXPECT_EQ(inner->orders[1].quantity, D("0.5"));

        // Gate close order-2 fills 0.2 and cancels partway.
        types::Fill part = FillOf(Side::kSell);
        part.fill_id = "f-gate-1";
        part.order_id = "order-2";
        part.quantity = D("0.2");
        part.price = D("5");
        part.fee_asset = "USD";
        part.time = now;
        inner->fills.push_back(part);
        inner->positions[0].quantity = D("0.3");
        types::OrderStatus cancelled;
        cancelled.order_id = "order-2";
        cancelled.symbol = "BTC/USD";
        cancelled.side = Side::kSell;
        cancelled.type = types::OrderType::kMarket;
        cancelled.state = types::OrderState::kCancelled;
        cancelled.quantity = D("0.5");
        cancelled.filled_quantity = D("0.2");
        inner->order_states["order-2"] = cancelled;
        strategy.OnFill(ctx, part);

        // Price and fast MA jump back above slow, yet latched RetrySell still
        // exits the remaining 0.3 once the cancelled gate close clears.
        now += std::chrono::seconds(1);
        gate.NoteReferencePrice("BTC/USD", D("95"));
        Feed(strategy, ctx, "95");
        ASSERT_EQ(inner->orders.size(), 3u);
        EXPECT_EQ(inner->orders[2].side, Side::kSell);
        EXPECT_EQ(inner->orders[2].quantity, D("0.3"));
    }
}

TEST(MaCrossoverTest,
     TargetVolSizesFromBalanceCapsWithQuantityAndShrinksAllocationOnLoss) {
    auto p = Params();
    p.timeframe = Timeframe::kD1;
    p.days_per_year = 1;  // 1 period/yr so annualized vol == per-bar std dev
    p.vol_bars = 4;
    p.target_vol = D("0.01");
    p.quantity = D("0");  // uncapped
    p.allocation = D("1000");

    MaCrossover strategy(p);
    // Warmup is max(slow_period + 1 = 4, vol_bars + 1 = 5) = 5.
    EXPECT_EQ(strategy.Needs().warmup_bars, 5u);

    FakeContext ctx;
    ctx.symbol_info =
        types::SymbolInfo{"BTC/USD", D("0.01"), D("0.001"), D("0.001"), D("5")};
    ctx.venue.balances = {{"USD", D("10000"), D("10000"), D("0")}};

    auto add_day = [&](const char* close) {
        types::Bar bar;
        bar.open_time = types::FromEpochSeconds(
            86400 * static_cast<std::int64_t>(ctx.bars.size()));
        bar.open = bar.high = bar.low = bar.close = D(close);
        ctx.bars.push_back(bar);
        strategy.OnBar(ctx, "BTC/USD", Timeframe::kD1, ctx.bars.back());
    };

    // 4 bars (< vol_bars + 1 = 5): fast > slow on bar 4, but volatility is not
    // ready yet so no order is placed.
    add_day("100");
    add_day("98");
    add_day("100");
    add_day("104");  // fast=102 > slow=100.67, only 3 returns (< 4) -> waits
    EXPECT_TRUE(ctx.venue.orders.empty());

    // 5th bar completes 4 returns -> enters sized from 1,000 allocation.
    add_day("106");
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
    const types::Decimal first_qty = ctx.venue.orders[0].quantity;
    EXPECT_GT(first_qty, D("0"));

    types::Fill buy = FillOf(Side::kBuy);
    buy.order_id = "order-1";
    buy.quantity = first_qty;
    buy.price = D("106");
    strategy.OnFill(ctx, buy);

    // Cross down and sell at a loss (80 vs 106).
    add_day("90");
    add_day("80");
    ASSERT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
    types::Fill sell = FillOf(Side::kSell);
    sell.order_id = "order-2";
    sell.quantity = first_qty;
    sell.price = D("80");
    strategy.OnFill(ctx, sell);
    const types::Decimal loss = first_qty * D("26");
    EXPECT_EQ(loss.Sign(), 1);

    // Re-enter with low volatility (target_vol >= 0.99 * vol -> 99% weight):
    // remaining allocation is (1000 - loss), NOT replenished from 10,000 USD.
    add_day("80");
    add_day("80");
    add_day("80");
    add_day("80.1");  // fast=80.05 > slow=80.0333, tiny returns -> 0.99 weight
    ASSERT_EQ(ctx.venue.orders.size(), 3u);
    const types::Decimal expected_cap =
        ((D("1000") - loss) * D("0.99"));
    EXPECT_LE(ctx.venue.orders[2].quantity * D("80.1"), expected_cap);
    EXPECT_LT(ctx.venue.orders[2].quantity * D("80.1"), D("900"));

    // Positive `quantity` caps a volatility-sized entry when smaller.
    p.quantity = D("1.25");
    MaCrossover capped(p);
    FakeContext cap_ctx;
    cap_ctx.symbol_info = ctx.symbol_info;
    cap_ctx.venue.balances = ctx.venue.balances;
    for (const char* c : {"80", "80", "80", "80", "80.1"}) {
        types::Bar bar;
        bar.open_time = types::FromEpochSeconds(
            86400 * static_cast<std::int64_t>(cap_ctx.bars.size()));
        bar.open = bar.high = bar.low = bar.close = D(c);
        cap_ctx.bars.push_back(bar);
        capped.OnBar(cap_ctx, "BTC/USD", Timeframe::kD1, cap_ctx.bars.back());
    }
    ASSERT_EQ(cap_ctx.venue.orders.size(), 1u);
    EXPECT_EQ(cap_ctx.venue.orders[0].quantity, D("1.25"));

    // EntryOverride (--random-entries) is not asked before vol_bars + 1 bars
    // are loaded, nor across a >7-day halt gap before vol_bars + 1 new bars.
    struct CountingOverride : strategy::EntryOverride {
        bool Enter(const types::Symbol&, bool) override {
            ++calls;
            return true;
        }
        int calls = 0;
    } override_probe;
    p.quantity = D("0");
    MaCrossover with_override(p);
    ASSERT_TRUE(with_override.SetEntryOverride(&override_probe));
    FakeContext ov_ctx;
    ov_ctx.symbol_info = ctx.symbol_info;
    ov_ctx.venue.balances = ctx.venue.balances;
    auto push_at = [&](std::int64_t day, const char* c) {
        types::Bar bar;
        bar.open_time = types::FromEpochSeconds(day * 86400);
        bar.open = bar.high = bar.low = bar.close = D(c);
        ov_ctx.bars.push_back(bar);
        with_override.OnBar(ov_ctx, "BTC/USD", Timeframe::kD1,
                            ov_ctx.bars.back());
    };
    push_at(0, "100");
    push_at(1, "101");
    push_at(2, "102");
    push_at(3, "103");  // slow MA ready, but only 3 returns (< vol_bars=4)
    EXPECT_EQ(override_probe.calls, 0);
    // 30-day halt gap resets active segment: still not ready until 5 bars post.
    push_at(35, "100");
    push_at(36, "101");
    push_at(37, "102");
    push_at(38, "103");
    EXPECT_EQ(override_probe.calls, 0);
    push_at(39, "104");
    EXPECT_EQ(override_probe.calls, 1);
}

}  // namespace
