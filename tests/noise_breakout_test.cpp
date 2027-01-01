#include "kestrel/strategy/noise_breakout.hpp"

#include <gtest/gtest.h>

#include <chrono>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "kestrel/backtest/backtest.hpp"
#include "kestrel/backtest/replay_data_source.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::RecordingVenue;
using strategy::NoiseBreakout;
using strategy::NoiseBreakoutParams;
using types::OrderState;
using types::OrderType;
using types::Side;
using types::Timeframe;

class MemoryState : public strategy::StateStore {
   public:
    types::Result<std::optional<std::string>> Load(
        const std::string& key) override {
        if (fail_load) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        const auto it = values.find(key);
        if (it == values.end()) {
            return std::optional<std::string>();
        }
        return std::optional<std::string>(it->second);
    }
    types::Result<void> Save(const std::string& key,
                             const std::string& value) override {
        values[key] = value;
        return {};
    }
    types::Result<void> Erase(const std::string& key) override {
        values.erase(key);
        return {};
    }
    std::map<std::string, std::string> values;
    bool fail_load = false;
};

// 5-minute bars in New York time on December 2026 days (EST, UTC-5), with
// the US equity calendar.
class FakeContext : public strategy::Context {
   public:
    FakeContext()
        : hours(std::make_shared<types::MarketHours>(
              std::make_shared<types::UsEquityCalendar>(), false)) {
        venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    }
    types::Timestamp Now() const override { return now; }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(const types::Symbol&) override {
        return types::SymbolInfo{"QQQ", D("0.01"), D("1"), D("1"), {}};
    }
    std::span<const types::Bar> Bars(const types::Symbol&,
                                     Timeframe) const override {
        return bars;
    }
    bool MarketOpen() const override { return market_open; }
    std::shared_ptr<const types::MarketHours> Hours() const override {
        return hours;
    }
    std::optional<types::MarketHours::Session> CurrentOrNextSession()
        const override {
        return trading_hours ? trading_hours->CurrentOrNext(now) : std::nullopt;
    }
    std::string Contract(const types::Symbol&) const override {
        return contract;
    }
    strategy::StateStore* State() override { return state; }
    strategy::StateStore* AccountState() override {
        return paper_account ? state : nullptr;
    }
    const trading::PaperAccountState* ResumedAccount() const override {
        return resumed ? &*resumed : nullptr;
    }
    void TrackOrder(const types::OrderStatus& order) override {
        tracked.push_back(order);
    }

    // Adds the bar opening at `hour`:`minute` New York time on `day`.
    const types::Bar& Add(int day, int hour, int minute, const char* close,
                          const char* high = nullptr,
                          const char* low = nullptr) {
        using namespace std::chrono;
        types::Bar bar;
        bar.open_time = types::Timestamp(sys_days{year{2026} / December / day} +
                                         hours_t(hour + 5) + minutes(minute));
        bar.close = D(close);
        bar.open = bars.empty() ? bar.close : bars.back().close;
        bar.high = high ? D(high) : std::max(bar.open, bar.close) + D("0.5");
        bar.low = low ? D(low) : std::min(bar.open, bar.close) - D("0.5");
        bar.volume = D("1000");
        bars.push_back(bar);
        now = bar.open_time + minutes(5);
        return bars.back();
    }
    using hours_t = std::chrono::hours;

    RecordingVenue venue;
    std::shared_ptr<const types::MarketHours> hours;
    // When the venue trades, extended hours included.
    std::shared_ptr<const types::MarketHours> trading_hours;
    std::vector<types::Bar> bars;
    types::Timestamp now;
    bool market_open = true;
    std::string contract;  // the futures contract; empty: not a future
    strategy::StateStore* state = nullptr;
    bool paper_account = false;  // [paper] account
    std::optional<trading::PaperAccountState> resumed;
    std::vector<types::OrderStatus> tracked;
};

// Small windows so that a few bars make a signal: the 2-bar average, the
// 2 bars before, a 2-bar ratio and ATR, and one day of noise.
NoiseBreakoutParams Params() {
    NoiseBreakoutParams p;
    p.symbol = "QQQ";
    p.quantity = D("10");
    p.sma_bars = 2;
    p.breakout_bars = 2;
    p.er_bars = 2;
    p.noise_days = 1;
    p.atr_bars = 2;
    p.trail_atr = D("1");
    return p;
}

void Feed(NoiseBreakout& strategy, FakeContext& context, int day, int hour,
          int minute, const char* close, const char* high = nullptr,
          const char* low = nullptr) {
    const types::Bar& bar = context.Add(day, hour, minute, close, high, low);
    strategy.OnBar(context, "QQQ", Timeframe::kM5, bar);
}

// Monday Dec 14 at a flat 100 (every move from the open is 0, so the noise
// area is today's open and yesterday's close), then Tuesday's opening bar.
void FlatDayThenOpen(NoiseBreakout& strategy, FakeContext& context) {
    for (int k = 0; k < 78; ++k) {
        Feed(strategy, context, 14, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    strategy.OnSessionOpen(context);
    Feed(strategy, context, 15, 9, 30, "100", "100.5", "99.5");
}

types::Fill FillOf(Side side, const char* price, const char* qty,
                   const std::string& order) {
    types::Fill fill;
    fill.order_id = order;
    fill.symbol = "QQQ";
    fill.side = side;
    fill.price = D(price);
    fill.quantity = D(qty);
    return fill;
}

TEST(NoiseBreakoutTest, PinsDefaultsAndRejectsInvalidParameters) {
    NoiseBreakoutParams defaults;
    EXPECT_EQ(defaults.timeframe, Timeframe::kM5);
    EXPECT_EQ(defaults.direction, NoiseBreakoutParams::Direction::kBoth);
    EXPECT_EQ(defaults.sma_bars, 16u);
    EXPECT_EQ(defaults.breakout_bars, 8u);
    EXPECT_EQ(defaults.er_bars, 20u);
    EXPECT_EQ(defaults.min_er, D("0.40"));
    EXPECT_EQ(defaults.noise_days, 14u);
    EXPECT_EQ(defaults.atr_bars, 14u);
    EXPECT_EQ(defaults.atr_stop, D("2"));
    EXPECT_EQ(defaults.trail_atr, D("3.5"));
    EXPECT_EQ(defaults.entry_after_open_minutes, 10u);
    EXPECT_EQ(defaults.entry_before_close_minutes, 60u);
    EXPECT_EQ(defaults.exit_before_close_minutes, 5u);
    EXPECT_EQ(strategy::DefaultNoiseBreakoutWarmup(defaults), 1248u);
    EXPECT_EQ(strategy::MinimumNoiseBreakoutWarmup(defaults), 21u);

    defaults.symbol = "QQQ";
    defaults.quantity = D("1");
    const NoiseBreakout plain(defaults);
    EXPECT_EQ(plain.Needs().warmup_bars, 1248u);
    EXPECT_TRUE(plain.Needs().state);

    const auto bad = [](auto change) {
        auto p = Params();
        change(p);
        EXPECT_THROW(NoiseBreakout{p}, std::invalid_argument);
    };
    bad([](auto& p) { p.symbol = "not valid!"; });
    bad([](auto& p) { p.quantity = D("0"); });
    bad([](auto& p) { p.risk_per_trade = D("-1"); });
    bad([](auto& p) { p.timeframe = Timeframe::kD1; });
    bad([](auto& p) { p.sma_bars = 1; });
    bad([](auto& p) { p.breakout_bars = 0; });
    bad([](auto& p) { p.noise_days = 0; });
    bad([](auto& p) { p.min_er = D("1"); });
    bad([](auto& p) { p.atr_stop = D("0"); });
    bad([](auto& p) { p.trail_atr = D("-0.5"); });
    bad([](auto& p) { p.warmup_bars = 2; });
    bad([](auto& p) {
        p.entry_before_close_minutes = 1;
        p.exit_before_close_minutes = 5;
    });
    auto p = Params();
    p.quantity = D("0");
    p.risk_per_trade = D("10");  // quantity is then an optional cap
    EXPECT_NO_THROW(NoiseBreakout{p});
}

TEST(NoiseBreakoutTest, EntersLongPlacesTheStopFromTheFillAndTrails) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    EXPECT_TRUE(context.venue.orders.empty());

    // 09:35-09:40 closes at 103: above the rising average, the two bars
    // before (high 100.5), the band (100) with an ER of 1. ATR(2): true
    // ranges 1 and 4.
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[0].type, OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[0].quantity, D("10"));

    // Filled at 103.2: the stop is 2 ATRs (5) under the price paid.
    strategy.OnFill(context, FillOf(Side::kBuy, "103.2", "10", "order-1"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].type, OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("98.2"));

    // The next bar's high of 106.5, less 1 ATR (4), is tighter: it moves.
    Feed(strategy, context, 15, 9, 40, "106", "106.5", "102.5");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"order-2"});
    EXPECT_EQ(context.venue.orders[2].stop_price, D("102.5"));
    // A lower high, with the ATR up to 5, would trail at 101.5: it stays.
    Feed(strategy, context, 15, 9, 45, "104", "104.5", "100");
    EXPECT_EQ(context.venue.orders.size(), 3u);
}

// The ATR is kept to 8 places, so 1.5 ATRs of a true trail of exactly 4
// came out as 4.000000005, and the trail under a 106 high as 101.999999995,
// rounded down a whole cent to 101.99. The NQ check against the tested rule
// found 26 such trades, stopped a minute or more late.
TEST(NoiseBreakoutTest, AStopOnTheTickIsNotPushedATickAwayByTheAtrsRounding) {
    FakeContext context;
    auto p = Params();
    p.atr_bars = 3;
    p.trail_atr = D("1.5");
    NoiseBreakout strategy(p);
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    // True ranges 1, 1 and 4: an ATR of 2, the stop 4 under 103.2.
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    strategy.OnFill(context, FillOf(Side::kBuy, "103.2", "10", "order-1"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("99.2"));
    // True ranges 1, 4 and 3: an ATR of 2.66666667 (8/3), so 1.5 ATRs is 4.
    Feed(strategy, context, 15, 9, 40, "105", "106", "103");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].stop_price, D("102"));
}

TEST(NoiseBreakoutTest, EntersShortWithTheSidesSwapped) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "97", "100.5", "96.5");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[0].type, OrderType::kMarket);

    strategy.OnFill(context, FillOf(Side::kSell, "96.8", "10", "order-1"));
    const auto held = strategy.HeldPositions();
    ASSERT_TRUE(held);
    EXPECT_EQ(held->at("QQQ"), D("-10"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[1].type, OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("101.8"));

    // The trail follows the lowest low down: 93.5 + 1 ATR (4).
    Feed(strategy, context, 15, 9, 40, "94", "97.5", "93.5");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[2].stop_price, D("97.5"));
}

TEST(NoiseBreakoutTest, DirectionLimitsTheSides) {
    FakeContext context;
    auto p = Params();
    p.direction = NoiseBreakoutParams::Direction::kLong;
    NoiseBreakout strategy(p);
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "97", "100.5", "96.5");
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(NoiseBreakoutTest, EachFilterBlocksAnEntryOnItsOwn) {
    struct Case {
        const char* name;
        void (*change)(NoiseBreakoutParams&);
    };
    // Tuesday 104, 100, 100, then 103 at the bar ending 09:50.
    const Case cases[] = {
        // Over 3 bars the net move is 1 over a path of 7: 0.14, under 0.6.
        {"ratio",
         [](auto& p) {
             p.er_bars = 3;
             p.min_er = D("0.6");
         }},
        // Over three bars the first bar's high of 104.5 stands.
        {"breakout", [](auto& p) { p.breakout_bars = 3; }},
        // A 3-bar average falls (from 101.33 to 101): 103 is above it.
        {"average", [](auto& p) { p.sma_bars = 3; }},
        // Outside the window: from 30 minutes after the open.
        {"window", [](auto& p) { p.entry_after_open_minutes = 30; }},
    };
    for (const auto& c : cases) {
        FakeContext context;
        auto p = Params();
        c.change(p);
        NoiseBreakout strategy(p);
        strategy.OnStart(context);
        for (int k = 0; k < 78; ++k) {
            Feed(strategy, context, 14, 9 + (30 + 5 * k) / 60,
                 (30 + 5 * k) % 60, "100", "100.5", "99.5");
        }
        strategy.OnSessionOpen(context);
        Feed(strategy, context, 15, 9, 30, "104", "104.5", "99.5");
        Feed(strategy, context, 15, 9, 35, "100", "100.5", "99.5");
        Feed(strategy, context, 15, 9, 40, "100", "100.5", "99.5");
        Feed(strategy, context, 15, 9, 45, "103", "103.5", "99.5");
        EXPECT_TRUE(context.venue.orders.empty()) << c.name;
    }
    // With none changed, the same bars enter (the control).
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    for (int k = 0; k < 78; ++k) {
        Feed(strategy, context, 14, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    strategy.OnSessionOpen(context);
    Feed(strategy, context, 15, 9, 30, "104", "104.5", "99.5");
    Feed(strategy, context, 15, 9, 35, "100", "100.5", "99.5");
    Feed(strategy, context, 15, 9, 40, "100", "100.5", "99.5");
    Feed(strategy, context, 15, 9, 45, "103", "103.5", "99.5");
    EXPECT_EQ(context.venue.orders.size(), 1u);
}

TEST(NoiseBreakoutTest, TheNoiseBandBlocksAnEntry) {
    {
        // Monday moved 5% by 09:40, so Tuesday's band is 5% over the open:
        // 105, which 103 does not reach.
        FakeContext context;
        NoiseBreakout strategy(Params());
        strategy.OnStart(context);
        Feed(strategy, context, 14, 9, 30, "100", "100.5", "99.5");
        Feed(strategy, context, 14, 9, 35, "105", "105.5", "99.5");
        for (int k = 2; k < 78; ++k) {
            Feed(strategy, context, 14, 9 + (30 + 5 * k) / 60,
                 (30 + 5 * k) % 60, "100", "100.5", "99.5");
        }
        strategy.OnSessionOpen(context);
        Feed(strategy, context, 15, 9, 30, "100", "100.5", "99.5");
        Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
        EXPECT_TRUE(context.venue.orders.empty());
    }
}

TEST(NoiseBreakoutTest, NoEntryInTheFirstSessionOnANewContract) {
    FakeContext context;
    context.contract = "NQH7";
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    for (int k = 0; k < 78; ++k) {
        Feed(strategy, context, 14, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    // Rolled overnight: the indicators still hold the old contract's bars.
    context.contract = "NQM7";
    strategy.OnSessionOpen(context);
    Feed(strategy, context, 15, 9, 30, "100", "100.5", "99.5");
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    EXPECT_TRUE(context.venue.orders.empty());
    // Nor the day after, as the tested rule. The rest of Tuesday is flat at
    // 100; Wednesday's breakout, past a band Tuesday's move widened to 3% at
    // this time of day, is passed over too.
    for (int k = 2; k < 78; ++k) {
        Feed(strategy, context, 15, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    strategy.OnSessionOpen(context);
    Feed(strategy, context, 16, 9, 30, "100", "100.5", "99.5");
    Feed(strategy, context, 16, 9, 35, "110", "110.5", "99.5");
    EXPECT_TRUE(context.venue.orders.empty());
    // Thursday trades again (past a band Wednesday's move widened to 10%).
    for (int k = 2; k < 78; ++k) {
        Feed(strategy, context, 16, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    strategy.OnSessionOpen(context);
    Feed(strategy, context, 17, 9, 30, "100", "100.5", "99.5");
    Feed(strategy, context, 17, 9, 35, "120", "120.5", "99.5");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
}

TEST(NoiseBreakoutTest, AStartOnTheNewContractTradesItsFirstSession) {
    // Started after the roll, the warmup bars are the new contract's alone.
    FakeContext context;
    context.contract = "NQM7";
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
}

TEST(NoiseBreakoutTest, OneTradeASession) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    strategy.OnFill(context, FillOf(Side::kBuy, "103", "10", "order-1"));
    // The stop fills: flat, and a new breakout the same day is not taken.
    strategy.OnFill(context, FillOf(Side::kSell, "98", "10", "order-2"));
    EXPECT_EQ(strategy.HeldPositions()->at("QQQ"), D("0"));
    const auto orders = context.venue.orders.size();
    Feed(strategy, context, 15, 9, 40, "102", "103", "101.5");
    Feed(strategy, context, 15, 9, 45, "108", "108.5", "98.5");
    EXPECT_EQ(context.venue.orders.size(), orders);
}

// Hands the strategy a bar missed in a disconnect: it closed long before
// `now`.
void FeedLate(NoiseBreakout& strategy, FakeContext& context,
              types::Timestamp now, int day, int hour, int minute,
              const char* close, const char* high, const char* low) {
    const types::Bar bar = context.Add(day, hour, minute, close, high, low);
    context.now = now;
    strategy.OnBar(context, "QQQ", Timeframe::kM5, bar);
}

types::Timestamp NewYork(int day, int hour, int minute) {
    using namespace std::chrono;
    return types::Timestamp(sys_days{year{2026} / December / day} +
                            hours(hour + 5) + minutes(minute));
}

TEST(NoiseBreakoutTest, ASignalWhoseNextBarHasClosedIsMissed) {
    // The signal bar ends at 09:40, the one after it at 09:45.
    for (const bool late : {false, true}) {
        FakeContext context;
        MemoryState state;
        context.state = &state;
        NoiseBreakout strategy(Params());
        strategy.OnStart(context);
        FlatDayThenOpen(strategy, context);
        const auto now = NewYork(15, 9, 45);
        FeedLate(strategy, context, late ? now : now - std::chrono::seconds(1),
                 15, 9, 35, "103", "103.5", "99.5");
        ASSERT_EQ(context.venue.orders.size(), late ? 0u : 1u);
        if (!late) {
            continue;
        }
        // It used up the session's trade: a later breakout is not taken.
        EXPECT_NE(state.values["noise_breakout/QQQ"].find(std::to_string(
                      types::ToEpochSeconds(NewYork(15, 9, 30)))),
                  std::string::npos);
        Feed(strategy, context, 15, 9, 40, "106", "106.5", "102.5");
        EXPECT_TRUE(context.venue.orders.empty());
    }
}

// The NQ paper run of Dec 30 2026: the data was gone for a session, came back
// during the next, and the missed session's signal was traded there, its
// closing bars then blocking the new session's own entry.
TEST(NoiseBreakoutTest, AMissedSessionsBarsNeitherTradeNorEndTheNextSession) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    context.now = NewYork(16, 9, 30);
    strategy.OnSessionOpen(context);
    const auto back = NewYork(16, 9, 36);
    // Tuesday's bars: a breakout at 11:00, then flat to the close.
    for (int k = 1; k < 78; ++k) {
        const int minutes = 30 + 5 * k;
        const bool before = k < 18;
        const bool signal = k == 18;
        FeedLate(strategy, context, back, 15, 9 + minutes / 60, minutes % 60,
                 before ? "100" : "103", before ? "100.5" : "103.5",
                 before || signal ? "99.5" : "102.5");
    }
    FeedLate(strategy, context, back, 16, 9, 30, "103", "103.5", "102.5");
    EXPECT_TRUE(context.venue.orders.empty());
    // Wednesday's own breakout, as it closes.
    Feed(strategy, context, 16, 9, 35, "106", "106.5", "102.5");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
}

// With extended hours the session opens, and OnSessionOpen comes, before the
// regular open: a bar of the day before that comes in between must not end it.
TEST(NoiseBreakoutTest, AMissedCloseInThePreMarketDoesNotEndTheDay) {
    FakeContext context;
    context.trading_hours = std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), true);
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    context.now = NewYork(16, 8, 0);
    strategy.OnSessionOpen(context);
    for (int k = 1; k < 78; ++k) {
        const int minutes = 30 + 5 * k;
        FeedLate(strategy, context, NewYork(16, 8, 30), 15, 9 + minutes / 60,
                 minutes % 60, "100", "100.5", "99.5");
    }
    Feed(strategy, context, 16, 9, 30, "100", "100.5", "99.5");
    Feed(strategy, context, 16, 9, 35, "103", "103.5", "99.5");
    EXPECT_EQ(context.venue.orders.size(), 1u);
}

TEST(NoiseBreakoutTest, AMissedBarClosesATradeHeldIntoALaterSession) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    strategy.OnFill(context, FillOf(Side::kBuy, "103", "10", "order-1"));
    ASSERT_EQ(context.venue.orders.size(), 2u);  // the entry and its stop
    // The next bar arrives a day late: closed, not trailed.
    FeedLate(strategy, context, NewYork(16, 10, 0), 15, 9, 40, "106", "106.5",
             "102.5");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[2].type, OrderType::kMarket);
}

TEST(NoiseBreakoutTest, NoSignalBarEndsAfterTheWindow) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    // Flat to 15:00; the bar ending 15:05 breaks out: one too late.
    for (int k = 1; k < 66; ++k) {
        Feed(strategy, context, 15, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    Feed(strategy, context, 15, 15, 0, "103", "103.5", "99.5");
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(NoiseBreakoutTest, TheLastSignalBarEndsAtThreeOClock) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    for (int k = 1; k < 65; ++k) {
        Feed(strategy, context, 15, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    Feed(strategy, context, 15, 14, 55, "103", "103.5", "99.5");
    EXPECT_EQ(context.venue.orders.size(), 1u);
}

TEST(NoiseBreakoutTest, ClosesWhenTheBarEndingAt1555Closes) {
    FakeContext context;
    auto p = Params();
    p.trail_atr = D("0");  // the stop stays put
    NoiseBreakout strategy(p);
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    strategy.OnFill(context, FillOf(Side::kBuy, "103", "10", "order-1"));
    ASSERT_EQ(context.venue.orders.size(), 2u);  // the entry and its stop
    for (int k = 2; k < 76; ++k) {
        Feed(strategy, context, 15, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "104", "104.5", "103.5");
    }
    EXPECT_EQ(context.venue.orders.size(), 2u);
    // 15:50-15:55: the stop is cancelled and the position sold at market.
    Feed(strategy, context, 15, 15, 50, "104", "104.5", "103.5");
    EXPECT_EQ(context.venue.cancels.back(), "order-2");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[2].type, OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[2].quantity, D("10"));
}

TEST(NoiseBreakoutTest, TheSessionClosingHookClosesAndBlocksEntries) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    strategy.OnFill(context, FillOf(Side::kBuy, "103", "10", "order-1"));
    strategy.OnSessionClosing(context, context.now);
    EXPECT_EQ(context.venue.orders.back().side, Side::kSell);
    EXPECT_EQ(context.venue.orders.back().type, OrderType::kMarket);
}

TEST(NoiseBreakoutTest, AnEntryFilledAfterTheCloseBeganIsClosedAtOnce) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    strategy.OnSessionClosing(context, context.now);  // still working
    strategy.OnFill(context, FillOf(Side::kBuy, "103", "10", "order-1"));
    ASSERT_EQ(context.venue.orders.size(), 2u);  // no stop: the exit
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].type, OrderType::kMarket);
}

TEST(NoiseBreakoutTest, RiskPerTradeSizesFromTheStopsDistance) {
    FakeContext context;
    auto p = Params();
    p.risk_per_trade = D("100");  // over a stop 5 away: 20 shares
    p.quantity = D("25");
    {
        NoiseBreakout strategy(p);
        strategy.OnStart(context);
        FlatDayThenOpen(strategy, context);
        Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
        ASSERT_EQ(context.venue.orders.size(), 1u);
        EXPECT_EQ(context.venue.orders[0].quantity, D("20"));
    }
    {
        FakeContext capped;
        p.quantity = D("12");  // the cap
        NoiseBreakout strategy(p);
        strategy.OnStart(capped);
        FlatDayThenOpen(strategy, capped);
        Feed(strategy, capped, 15, 9, 35, "103", "103.5", "99.5");
        ASSERT_EQ(capped.venue.orders.size(), 1u);
        EXPECT_EQ(capped.venue.orders[0].quantity, D("12"));
    }
    {
        FakeContext small;
        p.quantity = D("0");
        p.risk_per_trade = D("4");  // under one share: no entry
        NoiseBreakout strategy(p);
        strategy.OnStart(small);
        FlatDayThenOpen(strategy, small);
        Feed(strategy, small, 15, 9, 35, "103", "103.5", "99.5");
        EXPECT_TRUE(small.venue.orders.empty());
    }
}

TEST(NoiseBreakoutTest, ExtendedHoursBarsAreLeftOutOfTheIndicators) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    for (int k = 0; k < 78; ++k) {
        Feed(strategy, context, 14, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    // A wild pre-market bar: counted, its high would block the breakout.
    Feed(strategy, context, 15, 8, 0, "100", "200", "99.5");
    strategy.OnSessionOpen(context);
    Feed(strategy, context, 15, 9, 30, "100", "100.5", "99.5");
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    EXPECT_EQ(context.venue.orders.size(), 1u);
}

TEST(NoiseBreakoutTest, SavesTheTradeAndTakesItUpAfterARestart) {
    MemoryState state;
    FakeContext context;
    context.state = &state;
    {
        NoiseBreakout strategy(Params());
        strategy.OnStart(context);
        FlatDayThenOpen(strategy, context);
        Feed(strategy, context, 15, 9, 35, "97", "100.5", "96.5");
        strategy.OnFill(context, FillOf(Side::kSell, "96.8", "10", "order-1"));
        Feed(strategy, context, 15, 9, 40, "94", "97.5", "93.5");
    }
    ASSERT_EQ(state.values.size(), 1u);
    const std::string saved = state.values.begin()->second;
    EXPECT_NE(saved.find("\"short\":true"), std::string::npos) << saved;
    EXPECT_NE(saved.find("\"stop\":\"97.5\""), std::string::npos) << saved;
    EXPECT_NE(saved.find("\"best\":\"93.5\""), std::string::npos) << saved;

    // The restart: the venue owes 10 and the buy-stop rests.
    FakeContext after;
    after.state = &state;
    after.bars = context.bars;
    after.now = context.now;
    after.venue.positions = {types::Position{"QQQ", D("-10"), {}, {}}};
    types::OrderStatus stop;
    stop.order_id = "order-3";
    stop.symbol = "QQQ";
    stop.side = Side::kBuy;
    stop.type = OrderType::kStop;
    stop.state = OrderState::kNew;
    stop.quantity = D("10");
    stop.stop_price = D("97.5");
    after.venue.open_orders = {stop};
    NoiseBreakout restarted(Params());
    restarted.OnStart(after);
    EXPECT_EQ(restarted.HeldPositions()->at("QQQ"), D("-10"));
    EXPECT_TRUE(after.venue.orders.empty());  // its stop was adopted
    EXPECT_TRUE(after.venue.cancels.empty());
    // The trail goes on: a low of 93 plus the ATR of 2.5 is under 97.5.
    Feed(restarted, after, 15, 9, 45, "93", "94", "93");
    EXPECT_EQ(after.venue.cancels, std::vector<std::string>{"order-3"});
    ASSERT_EQ(after.venue.orders.size(), 1u);
    EXPECT_EQ(after.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(after.venue.orders[0].stop_price, D("95.5"));
}

TEST(NoiseBreakoutTest, AStateThatCannotBeReadStopsTrading) {
    MemoryState state;
    state.fail_load = true;
    FakeContext context;
    context.state = &state;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    EXPECT_TRUE(context.venue.orders.empty());

    state.fail_load = false;
    state.values["noise_breakout/QQQ"] = "{\"held\":\"x\"}";
    NoiseBreakout garbled(Params());
    garbled.OnStart(context);
    Feed(garbled, context, 15, 9, 40, "106", "106.5", "99.5");
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(NoiseBreakoutTest, AMarketWithoutSessionsDoesNotTrade) {
    FakeContext context;
    context.hours = types::MarketHours::AlwaysOpen();
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    EXPECT_TRUE(context.venue.orders.empty());
}

TEST(NoiseBreakoutTest, ABacktestShortsOnThePaperVenueAndIsStoppedOut) {
    // Monday flat at 100; Tuesday's 09:35 bar breaks down to 97 (the short
    // signal of EntersShortWithTheSidesSwapped), the sale fills at the next
    // bar's open of 97, and that bar's rally to 103 takes the buy-stop at
    // 97 + 2 ATRs (5) = 102.
    FakeContext times;  // for its bar times only
    for (int k = 0; k < 78; ++k) {
        times.Add(14, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60, "100", "100.5",
                  "99.5");
    }
    times.Add(15, 9, 30, "100", "100.5", "99.5");
    times.Add(15, 9, 35, "97", "100.5", "96.5");
    times.Add(15, 9, 40, "102.5", "103", "97");
    times.Add(15, 9, 45, "102", "102.5", "101.5");

    auto data = std::make_shared<backtest::ReplayDataSource>();
    data->SetHours(times.hours);
    data->SetSymbolInfo({"QQQ", D("0.01"), D("1"), D("1"), {}});
    data->AddBars("QQQ", Timeframe::kM5, times.bars);

    backtest::BacktestOptions opts;
    opts.start = times.bars.front().open_time;
    opts.end = times.now;
    opts.paper.initial_balances = {{"USD", D("10000")}};
    opts.paper.maker_fee_rate = D("0");
    opts.paper.taker_fee_rate = D("0");
    opts.paper.slippage = D("0");
    opts.paper.allow_short = true;
    opts.paper.default_quote_asset = "USD";

    auto res = backtest::RunBacktest(
        data, std::make_unique<NoiseBreakout>(Params()), opts);
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 2u);
    EXPECT_EQ(res->fills[0].side, Side::kSell);
    EXPECT_EQ(res->fills[0].quantity, D("10"));
    EXPECT_EQ(res->fills[0].price, D("97"));
    EXPECT_EQ(res->fills[1].side, Side::kBuy);
    EXPECT_EQ(res->fills[1].quantity, D("10"));
    EXPECT_EQ(res->fills[1].price, D("102"));
}

TEST(NoiseBreakoutTest, AnEntryFilledInALaterSessionIsClosedAtOnce) {
    FakeContext context;
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    FlatDayThenOpen(strategy, context);
    for (int k = 1; k < 65; ++k) {
        Feed(strategy, context, 15, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60,
             "100", "100.5", "99.5");
    }
    Feed(strategy, context, 15, 14, 55, "103", "103.5", "99.5");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    // Still working at the close and at the next open: busy both times.
    strategy.OnSessionClosing(context, context.now);
    context.now =
        types::Timestamp(std::chrono::sys_days{std::chrono::year{2026} /
                                               std::chrono::December / 16} +
                         std::chrono::hours(14) + std::chrono::minutes(31));
    strategy.OnSessionOpen(context);
    ASSERT_EQ(context.venue.orders.size(), 1u);
    // It fills on Wednesday: closed at once, with no stop placed.
    strategy.OnFill(context, FillOf(Side::kBuy, "103", "10", "order-1"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].type, OrderType::kMarket);
}

TEST(NoiseBreakoutTest, ATradeTakenUpInALaterSessionIsClosedAtTheFirstBar) {
    using namespace std::chrono;
    MemoryState state;
    const auto tuesday_open = types::Timestamp(
        sys_days{year{2026} / December / 15} + hours(14) + minutes(30));
    state.values["noise_breakout/QQQ"] =
        "{\"traded_session\":" +
        std::to_string(types::ToEpochSeconds(tuesday_open)) +
        ",\"held\":\"10\",\"short\":false,\"entry_price\":\"103\","
        "\"entry_atr\":\"2.5\",\"stop\":\"98\"}";
    FakeContext context;
    context.state = &state;
    context.venue.positions = {types::Position{"QQQ", D("10"), {}, {}}};
    types::OrderStatus stop;
    stop.order_id = "old-stop";
    stop.symbol = "QQQ";
    stop.side = Side::kSell;
    stop.type = OrderType::kStop;
    stop.state = OrderState::kNew;
    stop.quantity = D("10");
    stop.stop_price = D("98");
    context.venue.open_orders = {stop};
    // The run starts on Wednesday, mid-session: no session-open hook.
    for (int k = 0; k < 78; ++k) {
        context.Add(15, 9 + (30 + 5 * k) / 60, (30 + 5 * k) % 60, "100",
                    "100.5", "99.5");
    }
    NoiseBreakout strategy(Params());
    strategy.OnStart(context);
    ASSERT_EQ(strategy.HeldPositions()->at("QQQ"), D("10"));
    ASSERT_TRUE(context.venue.orders.empty());
    Feed(strategy, context, 16, 10, 0, "100", "100.5", "99.5");
    EXPECT_EQ(context.venue.cancels, std::vector<std::string>{"old-stop"});
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[0].type, OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[0].quantity, D("10"));
}

// With [paper] account, killed between the entry's fill and the trade's save:
// the position is taken up at the account's cost with the stop it would have
// had, on either side. Holding what was never entered, it does not trade.
TEST(NoiseBreakoutTest, TakesUpAnEntryThatFilledBeforeItWasSaved) {
    struct Case {
        const char* close;
        const char* high;
        const char* low;
        const char* filled;
        const char* quantity;
        const char* stop;
    };
    for (const auto& c :
         {Case{"103", "103.5", "99.5", "103.2", "10", "98.2"},
          Case{"97", "100.5", "96.5", "96.8", "-10", "101.8"}}) {
        MemoryState state;
        FakeContext context;
        context.state = &state;
        context.paper_account = true;
        {
            NoiseBreakout strategy(Params());
            strategy.OnStart(context);
            FlatDayThenOpen(strategy, context);
            Feed(strategy, context, 15, 9, 35, c.close, c.high, c.low);
            ASSERT_EQ(context.venue.orders.size(), 1u);
        }  // killed: the fill was never seen
        FakeContext after;
        after.state = &state;
        after.paper_account = true;
        after.bars = context.bars;
        after.now = context.now;
        const types::Position position{"QQQ", D(c.quantity), D(c.filled), {}};
        after.venue.positions = {position};
        after.venue.balances = {{"QQQ", D("10"), D("10"), D("0")}};
        after.resumed.emplace().positions = {position};
        const auto saved = state.values;
        NoiseBreakout restarted(Params());
        restarted.OnStart(after);
        EXPECT_EQ(restarted.HeldPositions()->at("QQQ"), D(c.quantity));
        ASSERT_EQ(after.venue.orders.size(), 1u);
        EXPECT_EQ(after.venue.orders[0].type, OrderType::kStop);
        EXPECT_EQ(after.venue.orders[0].stop_price, D(c.stop));
        // Saved as held now: a second restart needs no entry to go by.
        EXPECT_NE(state.values.begin()->second.find("\"held\""),
                  std::string::npos);

        // The other side of what was being entered is no trade of its own.
        state.values = saved;
        after.venue.orders.clear();
        after.resumed->positions[0].quantity = -D(c.quantity);
        after.venue.positions = after.resumed->positions;
        NoiseBreakout unexplained(Params());
        unexplained.OnStart(after);
        Feed(unexplained, after, 15, 9, 40, "106", "106.5", "99.5");
        EXPECT_TRUE(after.venue.orders.empty());
        state.values.clear();
        NoiseBreakout unsaved(Params());
        unsaved.OnStart(after);
        Feed(unsaved, after, 15, 9, 45, "110", "110.5", "105.5");
        EXPECT_TRUE(after.venue.orders.empty());
    }
}

// The bars that closed while nothing ran move the trail as they would have,
// and more of an entry than was saved is taken at the account's cost.
TEST(NoiseBreakoutTest, TrailsOverTheBarsMissedWhileDown) {
    MemoryState state;
    FakeContext context;
    context.state = &state;
    context.paper_account = true;
    {
        NoiseBreakout strategy(Params());
        strategy.OnStart(context);
        FlatDayThenOpen(strategy, context);
        Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
        strategy.OnFill(context, FillOf(Side::kBuy, "103", "4", "order-1"));
    }
    // 9:40 and 9:45 close unseen: a high of 110.5, then ATR(2) of 5.75.
    context.Add(15, 9, 40, "108", "110.5", "102.5");
    context.Add(15, 9, 45, "107", "108", "104.5");
    context.venue.orders.clear();
    context.venue.positions = {types::Position{"QQQ", D("10"), D("103.2"), {}}};
    context.venue.balances = {{"QQQ", D("10"), D("10"), D("0")}};
    context.resumed.emplace().positions = context.venue.positions;
    NoiseBreakout restarted(Params());
    restarted.OnStart(context);
    EXPECT_EQ(restarted.HeldPositions()->at("QQQ"), D("10"));
    ASSERT_FALSE(context.venue.orders.empty());
    EXPECT_EQ(context.venue.orders.back().quantity, D("10"));
    EXPECT_EQ(context.venue.orders.back().stop_price, D("104.75"));
    EXPECT_NE(state.values.begin()->second.find("\"entry_price\":\"103.2\""),
              std::string::npos)
        << state.values.begin()->second;
}

// The rest of an entry filled unseen, with no bar since: the stop follows the
// price paid for all of it, and all of it is saved.
TEST(NoiseBreakoutTest, TheRestOfAnEntryFilledUnseenMovesTheStop) {
    MemoryState state;
    FakeContext context;
    context.state = &state;
    context.paper_account = true;
    {
        NoiseBreakout strategy(Params());
        strategy.OnStart(context);
        FlatDayThenOpen(strategy, context);
        Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
        strategy.OnFill(context, FillOf(Side::kBuy, "103", "10", "order-1"));
        ASSERT_EQ(context.venue.orders.back().stop_price, D("98"));
    }
    // As if its order had closed with 4 filled, before a last fill of 6.
    auto& text = state.values.begin()->second;
    const std::string all = "\"held\":\"10\"";
    const auto at = text.find(all);
    ASSERT_NE(at, std::string::npos) << text;
    text.replace(at, all.size(), "\"held\":\"4\"");
    context.venue.orders.clear();
    context.venue.positions = {types::Position{"QQQ", D("10"), D("103.2"), {}}};
    context.venue.balances = {{"QQQ", D("10"), D("10"), D("0")}};
    context.resumed.emplace().positions = context.venue.positions;
    NoiseBreakout restarted(Params());
    restarted.OnStart(context);
    ASSERT_FALSE(context.venue.orders.empty());
    EXPECT_EQ(context.venue.orders.back().quantity, D("10"));
    EXPECT_EQ(context.venue.orders.back().stop_price, D("98.2"));
    const auto& saved = state.values.begin()->second;
    EXPECT_NE(saved.find("\"held\":\"10\""), std::string::npos) << saved;
}

// Taken up in a later session, the trade is closed at once, not at the next
// bar.
TEST(NoiseBreakoutTest, ATradeOfAnEarlierSessionIsClosedAtTheRestart) {
    MemoryState state;
    FakeContext context;
    context.state = &state;
    context.paper_account = true;
    {
        NoiseBreakout strategy(Params());
        strategy.OnStart(context);
        FlatDayThenOpen(strategy, context);
        Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
        strategy.OnFill(context, FillOf(Side::kBuy, "103.2", "10", "order-1"));
    }
    context.venue.orders.clear();
    context.venue.positions = {types::Position{"QQQ", D("10"), D("103.2"), {}}};
    context.venue.balances = {{"QQQ", D("10"), D("10"), D("0")}};
    context.resumed.emplace().positions = context.venue.positions;
    context.now += std::chrono::hours(24);
    NoiseBreakout restarted(Params());
    restarted.OnStart(context);
    ASSERT_FALSE(context.venue.orders.empty());
    EXPECT_EQ(context.venue.orders.back().type, OrderType::kMarket);
    EXPECT_EQ(context.venue.orders.back().side, Side::kSell);
}

// Killed with the entry placed and not filled: flat, with the session's one
// trade still to take. A run without an account saves no entry.
TEST(NoiseBreakoutTest, AnEntryThatNeverFilledLeavesItFlat) {
    MemoryState state;
    FakeContext context;
    context.state = &state;
    context.paper_account = true;
    {
        NoiseBreakout strategy(Params());
        strategy.OnStart(context);
        FlatDayThenOpen(strategy, context);
        Feed(strategy, context, 15, 9, 35, "103", "103.5", "99.5");
    }
    context.resumed.emplace();
    context.venue.orders.clear();
    NoiseBreakout restarted(Params());
    restarted.OnStart(context);
    EXPECT_TRUE(restarted.HeldPositions()->at("QQQ").IsZero());
    EXPECT_TRUE(context.venue.orders.empty());

    MemoryState plain;
    FakeContext other;
    other.state = &plain;
    NoiseBreakout strategy(Params());
    strategy.OnStart(other);
    FlatDayThenOpen(strategy, other);
    Feed(strategy, other, 15, 9, 35, "103", "103.5", "99.5");
    ASSERT_EQ(other.venue.orders.size(), 1u);
    for (const auto& [key, value] : plain.values) {
        EXPECT_EQ(value.find("entering"), std::string::npos) << value;
    }
}

}  // namespace
