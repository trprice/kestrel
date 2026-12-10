#include "kestrel/strategy/squeeze_breakout.hpp"

#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <stdexcept>
#include <string>
#include <vector>

#include "kestrel/backtest/backtest.hpp"
#include "kestrel/backtest/random_entries.hpp"
#include "kestrel/backtest/replay_data_source.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/strategy/patterns.hpp"
#include "kestrel/trading/risk_gate.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::RecordingVenue;
using strategy::SqueezeBreakout;
using strategy::SqueezeBreakoutParams;
using types::OrderState;
using types::OrderType;
using types::Side;
using types::Timeframe;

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
        return types::MakeError(types::ErrorCategory::kNotFound, "none");
    }
    std::span<const types::Bar> Bars(const types::Symbol&,
                                     Timeframe) const override {
        return bars;
    }
    bool MarketOpen() const override { return market_open; }
    void TrackOrder(const types::OrderStatus& order) override {
        tracked_orders.push_back(order);
    }

    const types::Bar& Add(const char* close, const char* high = nullptr,
                          const char* low = nullptr) {
        types::Bar bar;
        bar.open_time = types::FromEpochSeconds(
            3600 * static_cast<std::int64_t>(bars.size()));
        bar.open = bar.close = D(close);
        bar.high = high ? D(high) : bar.close;
        bar.low = low ? D(low) : bar.close;
        bar.volume = D("10");
        bars.push_back(bar);
        return bars.back();
    }

    RecordingVenue venue;
    std::vector<types::Bar> bars;
    std::optional<types::SymbolInfo> symbol_info;
    bool market_open = true;
    std::vector<types::OrderStatus> tracked_orders;
};

// Compact parameters (period 6) where a flat close of 100 with [98, 102]
// range sits strictly inside Keltner (bb = [100, 100], kc = [94, 106]) and a
// jump to 130 (with [100, 130] range) widens bb.upper (~127.36) outside
// kc.upper (~121.07) with close (130) > bb.upper.
SqueezeBreakoutParams Params() {
    SqueezeBreakoutParams p;
    p.symbol = "BTC/USD";
    p.quantity = D("0.5");
    p.timeframe = Timeframe::kH1;
    p.bb_period = 6;
    p.bb_width = D("2");
    p.kc_ema_period = 6;
    p.kc_atr_period = 6;
    p.kc_multiplier = D("1.5");
    p.squeeze_bars = 1;
    return p;
}

void Feed(strategy::Strategy& strategy, FakeContext& context, const char* close,
          const char* high = nullptr, const char* low = nullptr,
          const types::Symbol& symbol = "BTC/USD",
          Timeframe tf = Timeframe::kH1) {
    const types::Bar& bar = context.Add(close, high, low);
    strategy.OnBar(context, symbol, tf, bar);
}

types::Fill FillOf(Side side, const char* price = "130",
                   const char* qty = "0.5") {
    types::Fill fill;
    fill.symbol = "BTC/USD";
    fill.side = side;
    fill.price = D(price);
    fill.quantity = D(qty);
    return fill;
}

// Answers every question with `answer`, recording the signals it was given.
class FixedEntries : public strategy::EntryOverride {
   public:
    explicit FixedEntries(bool answer) : mAnswer(answer) {}
    bool Enter(const types::Symbol&, bool signal) override {
        signals.push_back(signal);
        return mAnswer;
    }
    std::vector<bool> signals;

   private:
    bool mAnswer;
};

TEST(SqueezeBreakoutTest, PinsDefaultsAndRejectsInvalidParameters) {
    SqueezeBreakoutParams defaults;
    EXPECT_EQ(defaults.timeframe, Timeframe::kH1);
    EXPECT_EQ(defaults.bb_period, 20u);
    EXPECT_EQ(defaults.bb_width, D("2.0"));
    EXPECT_EQ(defaults.kc_ema_period, 20u);
    EXPECT_EQ(defaults.kc_atr_period, 20u);
    EXPECT_EQ(defaults.kc_multiplier, D("1.5"));
    EXPECT_EQ(defaults.squeeze_bars, 6u);
    EXPECT_EQ(defaults.trend_sma, 0u);
    EXPECT_EQ(defaults.atr_stop, D("0"));
    EXPECT_EQ(defaults.max_hold_bars, 0u);
    EXPECT_FALSE(defaults.flatten_at_close);

    defaults.symbol = "BTC/USD";
    defaults.quantity = D("1");
    SqueezeBreakout valid_default(defaults);
    EXPECT_EQ(valid_default.Name(), "squeeze_breakout");
    EXPECT_FALSE(valid_default.Needs().state);
    EXPECT_FALSE(valid_default.MayAdopt());
    EXPECT_TRUE(valid_default.AdoptedPositions().empty());

    for (const char* bad_sym : {"", "   ", "not valid!", "A/B/C"}) {
        auto p = Params();
        p.symbol = bad_sym;
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument) << bad_sym;
    }

    for (const char* bad_qty : {"0", "-0.5"}) {
        auto p = Params();
        p.quantity = D(bad_qty);
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument) << bad_qty;
    }

    for (std::size_t bad_bb : {std::size_t{0}, std::size_t{1}}) {
        auto p = Params();
        p.bb_period = bad_bb;
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument);
    }
    {
        auto p = Params();
        p.bb_period = 2;
        EXPECT_NO_THROW(SqueezeBreakout{p});
    }

    for (const char* bad_width : {"0", "-1"}) {
        auto p = Params();
        p.bb_width = D(bad_width);
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument);
    }

    {
        auto p = Params();
        p.kc_ema_period = 0;
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument);
        p.kc_ema_period = 1;
        EXPECT_NO_THROW(SqueezeBreakout{p});
    }

    {
        auto p = Params();
        p.kc_atr_period = 0;
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument);
        p.kc_atr_period = 1;
        EXPECT_NO_THROW(SqueezeBreakout{p});
    }

    for (const char* bad_mult : {"0", "-1.5"}) {
        auto p = Params();
        p.kc_multiplier = D(bad_mult);
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument);
    }

    {
        auto p = Params();
        p.squeeze_bars = 0;
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument);
    }

    {
        auto p = Params();
        p.trend_sma = 1;
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument);
        p.trend_sma = 2;
        EXPECT_NO_THROW(SqueezeBreakout{p});
    }

    {
        auto p = Params();
        p.atr_stop = D("-0.01");
        EXPECT_THROW(SqueezeBreakout{p}, std::invalid_argument);
    }
}

TEST(SqueezeBreakoutTest, ComputesWarmupBarsAcrossAllIndicators) {
    SqueezeBreakoutParams defaults;
    defaults.symbol = "BTC/USD";
    defaults.quantity = D("1");
    SqueezeBreakout carter(defaults);
    EXPECT_EQ(carter.Needs().symbols, std::vector<types::Symbol>{"BTC/USD"});
    EXPECT_EQ(carter.Needs().bar_timeframes,
              std::vector<Timeframe>{Timeframe::kH1});
    EXPECT_FALSE(carter.Needs().state);
    // max(20 + 6, max(3 * 20, 6 * 20 + 1) + 6, 0) = 127.
    EXPECT_EQ(carter.Needs().warmup_bars, 127u);

    auto ema_heavy = Params();
    ema_heavy.bb_period = 10;
    ema_heavy.kc_ema_period = 30;
    ema_heavy.kc_atr_period = 5;
    ema_heavy.squeeze_bars = 2;
    // max(10 + 2, max(90, 31) + 2, 0) = 92.
    EXPECT_EQ(SqueezeBreakout(ema_heavy).Needs().warmup_bars, 92u);

    auto bb_heavy = Params();
    bb_heavy.bb_period = 50;
    bb_heavy.kc_ema_period = 5;
    bb_heavy.kc_atr_period = 5;
    bb_heavy.squeeze_bars = 3;
    // max(50 + 3, max(15, 31) + 3, 0) = 53.
    EXPECT_EQ(SqueezeBreakout(bb_heavy).Needs().warmup_bars, 53u);

    auto trend_heavy = defaults;
    trend_heavy.trend_sma = 200;
    EXPECT_EQ(SqueezeBreakout(trend_heavy).Needs().warmup_bars, 200u);
}

TEST(SqueezeBreakoutTest, EntersOnWideningUpsideBreakAndExitsAtMidline) {
    SqueezeBreakout strategy(Params());  // squeeze_bars = 1
    FakeContext context;

    // 7 bars at 100 with [98, 102] range: ATR(6) = 4, kc = [94, 106],
    // bb = [100, 100] (strictly squeezed).
    for (int i = 0; i < 7; ++i) {
        Feed(strategy, context, "100", "102", "98");
    }
    EXPECT_TRUE(context.venue.orders.empty());

    // Wrong symbol or timeframe is ignored.
    Feed(strategy, context, "130", "130", "100", "ETH/USD");
    context.bars.pop_back();
    strategy.OnBar(context, "BTC/USD", Timeframe::kM15, context.bars.back());
    EXPECT_TRUE(context.venue.orders.empty());

    // Bar 7 jumps to 130: bb0.upper (~127.36) >= kc0.upper (~121.07) and
    // close (130) > bb0.upper -> buys 0.5 at market.
    Feed(strategy, context, "130", "130", "100");
    const auto bb_entry = strategy::Bollinger(context.bars, 6, D("2"));
    const auto kc_entry = strategy::Keltner(context.bars, 6, 6, D("1.5"));
    ASSERT_TRUE(bb_entry.has_value());
    ASSERT_TRUE(kc_entry.has_value());
    EXPECT_GE(bb_entry->upper, kc_entry->upper);
    EXPECT_GT(context.bars.back().close, bb_entry->upper);
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[0].type, OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[0].quantity, D("0.5"));

    strategy.OnFill(context, FillOf(Side::kBuy, "130"));
    EXPECT_EQ(strategy.HeldPositions()->at("BTC/USD"), D("0.5"));

    // Staying above bb.middle holds the position.
    Feed(strategy, context, "132", "134", "128");
    auto bb_hold = strategy::Bollinger(context.bars, 6, D("2"));
    ASSERT_TRUE(bb_hold.has_value());
    EXPECT_GT(context.bars.back().close, bb_hold->middle);
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Pullback at or below bb.middle exits at market.
    Feed(strategy, context, "100", "132", "99");
    auto bb_exit = strategy::Bollinger(context.bars, 6, D("2"));
    ASSERT_TRUE(bb_exit.has_value());
    EXPECT_LE(context.bars.back().close, bb_exit->middle);
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].type, OrderType::kMarket);
}

TEST(SqueezeBreakoutTest, EnforcesConsecutiveSqueezeBarsRequirement) {
    for (std::size_t required : {std::size_t{3}, std::size_t{6}}) {
        SCOPED_TRACE(required);
        auto p = Params();
        p.squeeze_bars = required;

        // First produce wide, unsqueezed Bollinger bands: 4 bars at 80 and 4
        // bars at 120 with tight 2-point ranges (SD = 20 -> bb offset = 40,
        // while Keltner ATR ~ 6 -> kc offset ~ 9, so bb lies outside kc).
        auto seed_unsqueezed = [](SqueezeBreakout& s, FakeContext& ctx) {
            for (int i = 0; i < 4; ++i) {
                Feed(s, ctx, "80", "81", "79");
            }
            for (int i = 0; i < 4; ++i) {
                Feed(s, ctx, "120", "121", "119");
            }
        };

        // Once 6 bars in a row close at 120 with [115, 125] range (TR = 10),
        // Bollinger SD collapses to 0 (bb = [120, 120]), strictly inside kc.
        // Feed 5 + (required - 1) such bars so only `required - 1` bars are in
        // a squeeze, then break to 160: must NOT enter!
        {
            SqueezeBreakout too_few(p);
            FakeContext ctx;
            seed_unsqueezed(too_few, ctx);
            // 4 bars at 120 are already in; the 2nd extra bar at 120 fills
            // the 6-bar Bollinger window, so `required` extra bars leave
            // `required - 1` squeezed bars before the 160 breakout bar.
            for (std::size_t i = 0; i < required; ++i) {
                Feed(too_few, ctx, "120", "125", "115");
            }
            // Verify back = 1 .. required - 1 are squeezed, while back =
            // required (after adding the breakout bar) was NOT squeezed.
            Feed(too_few, ctx, "160", "160", "120");
            const auto bb_old =
                strategy::Bollinger(ctx.bars, 6, D("2"), required);
            const auto kc_old =
                strategy::Keltner(ctx.bars, 6, 6, D("1.5"), required);
            ASSERT_TRUE(bb_old.has_value());
            ASSERT_TRUE(kc_old.has_value());
            EXPECT_GE(bb_old->upper, kc_old->upper);
            EXPECT_TRUE(ctx.venue.orders.empty());
        }

        // One more squeezed bar (`required` squeezed bars in a row) before the
        // 160 breakout bar DOES enter.
        {
            SqueezeBreakout enough(p);
            FakeContext ctx;
            seed_unsqueezed(enough, ctx);
            for (std::size_t i = 0; i < required + 1; ++i) {
                Feed(enough, ctx, "120", "125", "115");
            }
            Feed(enough, ctx, "160", "160", "120");
            for (std::size_t back = 1; back <= required; ++back) {
                const auto bb = strategy::Bollinger(ctx.bars, 6, D("2"), back);
                const auto kc =
                    strategy::Keltner(ctx.bars, 6, 6, D("1.5"), back);
                ASSERT_TRUE(bb.has_value());
                ASSERT_TRUE(kc.has_value());
                EXPECT_LT(bb->upper, kc->upper);
                EXPECT_GT(bb->lower, kc->lower);
            }
            ASSERT_EQ(ctx.venue.orders.size(), 1u);
            EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
        }
    }
}

TEST(SqueezeBreakoutTest, IgnoresDownsideReleaseAndUnreleasedSqueeze) {
    // 1. Downside widening break: bb0.lower <= kc0.lower and close < bb0.middle
    // -> long-only strategy does not enter.
    {
        SqueezeBreakout strategy(Params());
        FakeContext ctx;
        for (int i = 0; i < 7; ++i) {
            Feed(strategy, ctx, "100", "102", "98");
        }
        Feed(strategy, ctx, "70", "100", "70");
        const auto bb0 = strategy::Bollinger(ctx.bars, 6, D("2"));
        const auto kc0 = strategy::Keltner(ctx.bars, 6, 6, D("1.5"));
        ASSERT_TRUE(bb0.has_value());
        ASSERT_TRUE(kc0.has_value());
        EXPECT_LE(bb0->lower, kc0->lower);
        EXPECT_LT(ctx.bars.back().close, bb0->middle);
        EXPECT_TRUE(ctx.venue.orders.empty());
    }

    // 2. Close above bb0.upper while bands remain strictly inside wide Keltner
    // channels (still squeezed) -> does not enter.
    {
        SqueezeBreakout strategy(Params());
        FakeContext ctx;
        for (int i = 0; i < 7; ++i) {
            Feed(strategy, ctx, "100", "130", "70");  // TR = 60, kc = [10, 190]
        }
        Feed(strategy, ctx, "110", "130", "70");  // close 110 > bb0.upper 109.1
        const auto bb0 = strategy::Bollinger(ctx.bars, 6, D("2"));
        const auto kc0 = strategy::Keltner(ctx.bars, 6, 6, D("1.5"));
        ASSERT_TRUE(bb0.has_value());
        ASSERT_TRUE(kc0.has_value());
        EXPECT_GT(ctx.bars.back().close, bb0->upper);
        EXPECT_LT(bb0->upper, kc0->upper);
        EXPECT_GT(bb0->lower, kc0->lower);
        EXPECT_TRUE(ctx.venue.orders.empty());
    }
}

TEST(SqueezeBreakoutTest, TrendSmaFilterBlocksBelowAndAllowsAboveTrend) {
    auto p = Params();
    p.trend_sma = 12;

    // Prior higher regime (300) leaves 12-bar SMA above the 130 breakout close.
    {
        SqueezeBreakout blocked(p);
        FakeContext ctx;
        for (int i = 0; i < 5; ++i) {
            Feed(blocked, ctx, "300", "302", "298");
        }
        for (int i = 0; i < 7; ++i) {
            Feed(blocked, ctx, "100", "102", "98");
        }
        Feed(blocked, ctx, "130", "130", "100");
        const auto sma = strategy::Sma(ctx.bars, 12);
        ASSERT_TRUE(sma.has_value());
        EXPECT_LT(ctx.bars.back().close, *sma);
        EXPECT_TRUE(ctx.venue.orders.empty());
    }

    // Prior lower regime (50) leaves 12-bar SMA below the 130 breakout close.
    {
        SqueezeBreakout allowed(p);
        FakeContext ctx;
        for (int i = 0; i < 5; ++i) {
            Feed(allowed, ctx, "50", "52", "48");
        }
        for (int i = 0; i < 7; ++i) {
            Feed(allowed, ctx, "100", "102", "98");
        }
        Feed(allowed, ctx, "130", "130", "100");
        const auto sma = strategy::Sma(ctx.bars, 12);
        ASSERT_TRUE(sma.has_value());
        EXPECT_GT(ctx.bars.back().close, *sma);
        ASSERT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
    }
}

TEST(SqueezeBreakoutTest,
     PlacesRestingAtrStopFromActualFillPriceAndFallsBackWhenRejected) {
    auto p = Params();
    p.atr_stop = D("2");
    SqueezeBreakout strategy(p);
    FakeContext ctx;
    ctx.symbol_info =
        types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}};

    for (int i = 0; i < 7; ++i) {
        Feed(strategy, ctx, "100", "102", "98");
    }
    Feed(strategy, ctx, "130", "130", "100");
    const auto kc0 = strategy::Keltner(ctx.bars, 6, 6, D("1.5"));
    ASSERT_TRUE(kc0.has_value());
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.orders[0].type, OrderType::kMarket);

    // Fill in two parts at 132 and 136 (average 134), with a 0.005 BTC fee on
    // the second part (held = 0.495 -> rounded down to 0.49 lot).
    types::Fill part1 = FillOf(Side::kBuy, "132", "0.25");
    part1.order_id = "order-1";
    strategy.OnFill(ctx, part1);
    EXPECT_EQ(ctx.venue.orders.size(), 1u);  // still filling order-1

    types::Fill part2 = FillOf(Side::kBuy, "136", "0.25");
    part2.order_id = "order-1";
    part2.fee = D("0.005");
    part2.fee_asset = "BTC";
    strategy.OnFill(ctx, part2);

    const types::Decimal expected_stop =
        (D("134") - D("2") * kc0->atr)
            .RoundToIncrement(D("0.01"), types::Rounding::kDown)
            .Normalized();
    ASSERT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_EQ(ctx.venue.orders[1].type, OrderType::kStop);
    EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(ctx.venue.orders[1].quantity, D("0.49"));
    EXPECT_EQ(ctx.venue.orders[1].stop_price, expected_stop);

    // Reject the resting stop, then close at expected_stop (above bb0.middle
    // ~114.45 so midline_exit is false): unprotected stop fallback sells!
    types::OrderStatus rejected;
    rejected.order_id = "order-2";
    rejected.symbol = "BTC/USD";
    rejected.side = Side::kSell;
    rejected.type = OrderType::kStop;
    rejected.state = OrderState::kRejected;
    strategy.OnOrderUpdate(ctx, rejected);

    const std::string stop_str = expected_stop.ToString();
    Feed(strategy, ctx, stop_str.c_str(), "134", stop_str.c_str());
    const auto bb_after = strategy::Bollinger(ctx.bars, 6, D("2"));
    ASSERT_TRUE(bb_after.has_value());
    EXPECT_GT(ctx.bars.back().close, bb_after->middle);
    ASSERT_EQ(ctx.venue.orders.size(), 3u);
    EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kMarket);
    EXPECT_EQ(ctx.venue.orders[2].side, Side::kSell);
    EXPECT_EQ(ctx.venue.orders[2].quantity, D("0.49"));
}

TEST(SqueezeBreakoutTest,
     RestingStopTriggersIntraBarInBacktestAndSkipsNonPositiveStop) {
    // 1. Stop price <= 0 skips entry rather than trading unprotected.
    {
        auto p = Params();
        p.atr_stop = D("20");  // 130 - 20 * 8.33 < 0
        SqueezeBreakout no_stop(p);
        FakeContext ctx;
        for (int i = 0; i < 7; ++i) {
            Feed(no_stop, ctx, "100", "102", "98");
        }
        Feed(no_stop, ctx, "130", "130", "100");
        EXPECT_TRUE(ctx.venue.orders.empty());
    }

    // 2. Intra-bar stop fills in RunBacktest even when close recovers above
    // the Bollinger midline.
    auto data = std::make_shared<backtest::ReplayDataSource>();
    data->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}});

    std::vector<types::Bar> bars;
    bars.reserve(44);
    const auto make_bar = [](std::int64_t h, const char* o, const char* hi,
                             const char* lo, const char* c) {
        types::Bar b;
        b.open_time = types::FromEpochSeconds(h * 3600);
        b.open = D(o);
        b.high = D(hi);
        b.low = D(lo);
        b.close = D(c);
        b.volume = D("10");
        return b;
    };
    for (int h = 0; h < 40; ++h) {
        bars.push_back(make_bar(h, "100", "102", "98", "100"));
    }
    // h = 40: release bar (ATR(6) = 4 + 26/6 = 8.33333333).
    bars.push_back(make_bar(40, "100", "130", "100", "130"));
    // h = 41: fills buy at open 130 -> resting stop placed at
    // floor_0.01(130 - 1 * 8.33333333) = 121.66; holds through close 132.
    bars.push_back(make_bar(41, "130", "133", "128", "132"));
    // h = 42: dips to 118 intra-bar (triggers stop @ 121.66) and closes 133.
    bars.push_back(make_bar(42, "132", "134", "118", "133"));
    bars.push_back(make_bar(43, "133", "134", "131", "133"));
    data->AddBars("BTC/USD", Timeframe::kH1, bars);

    auto p = Params();
    p.quantity = D("1");
    p.atr_stop = D("1");

    backtest::BacktestOptions opts;
    opts.start = types::FromEpochSeconds(std::int64_t{40} * 3600);
    opts.end = types::FromEpochSeconds(std::int64_t{44} * 3600);
    opts.paper.initial_balances = {{"USD", D("10000")}};
    opts.paper.maker_fee_rate = D("0");
    opts.paper.taker_fee_rate = D("0");
    opts.paper.slippage = D("0");

    auto res = backtest::RunBacktest(
        data, std::make_unique<SqueezeBreakout>(p), opts);
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 2u);
    EXPECT_EQ(res->fills[0].side, Side::kBuy);
    EXPECT_EQ(res->fills[0].price, D("130"));
    EXPECT_EQ(res->fills[1].side, Side::kSell);
    EXPECT_EQ(res->fills[1].price, D("121.66"));
}

TEST(SqueezeBreakoutTest, MaxHoldBarsExitsWhileAboveMidline) {
    auto p = Params();
    p.max_hold_bars = 2;
    SqueezeBreakout strategy(p);
    FakeContext ctx;

    for (int i = 0; i < 7; ++i) {
        Feed(strategy, ctx, "100", "102", "98");
    }
    Feed(strategy, ctx, "130", "130", "100");
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    strategy.OnFill(ctx, FillOf(Side::kBuy, "130"));

    // Bar 1 held: rising close stays well above bb.middle.
    Feed(strategy, ctx, "135", "136", "130");
    EXPECT_EQ(ctx.venue.orders.size(), 1u);

    // Bar 2 held: still well above bb.middle, max_hold_bars triggers exit.
    Feed(strategy, ctx, "140", "141", "135");
    const auto bb = strategy::Bollinger(ctx.bars, 6, D("2"));
    ASSERT_TRUE(bb.has_value());
    EXPECT_GT(ctx.bars.back().close, bb->middle);
    ASSERT_EQ(ctx.venue.orders.size(), 2u);
    EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
}

TEST(SqueezeBreakoutTest,
     FlattenAtCloseHandlesOpenPositionInFlightEntryAndDeferredClosedExit) {
    auto p = Params();
    p.atr_stop = D("1");
    p.flatten_at_close = true;

    // 1. Long with a resting stop: OnSessionClosing cancels stop and sells,
    // and blocks new entries until OnSessionOpen.
    {
        SqueezeBreakout s(p);
        FakeContext ctx;
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");
        types::Fill buy = FillOf(Side::kBuy, "130");
        buy.order_id = "order-1";
        s.OnFill(ctx, buy);
        ASSERT_EQ(ctx.venue.orders.size(), 2u);  // buy + stop (order-2)

        s.OnSessionClosing(ctx, types::FromEpochSeconds(36000));
        EXPECT_EQ(ctx.venue.cancels, std::vector<std::string>{"order-2"});
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kMarket);

        types::Fill sell = FillOf(Side::kSell, "130");
        sell.order_id = "order-3";
        s.OnFill(ctx, sell);

        // Flat inside the closing window: another squeeze release will not buy
        // until OnSessionOpen clears mClosingSession.
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "130", "132", "128");
        }
        Feed(s, ctx, "170", "170", "130");
        EXPECT_EQ(ctx.venue.orders.size(), 3u);

        s.OnSessionOpen(ctx);
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "170", "172", "168");
        }
        Feed(s, ctx, "220", "220", "170");
        ASSERT_EQ(ctx.venue.orders.size(), 4u);
        EXPECT_EQ(ctx.venue.orders[3].side, Side::kBuy);
    }

    // 2. In-flight entry when OnSessionClosing fires: sold immediately once
    // the buy fill arrives; if the market has already closed by then, the
    // deferred sell goes out at OnSessionOpen.
    {
        SqueezeBreakout s(p);
        FakeContext ctx;
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");
        ASSERT_EQ(ctx.venue.orders.size(), 1u);

        s.OnSessionClosing(ctx, types::FromEpochSeconds(36000));
        EXPECT_EQ(ctx.venue.orders.size(), 1u);  // buy still in flight

        // Market closes before the late buy fill arrives -> defers exit to
        // OnSessionOpen.
        ctx.market_open = false;
        types::Fill late_buy = FillOf(Side::kBuy, "130");
        late_buy.order_id = "order-1";
        s.OnFill(ctx, late_buy);
        EXPECT_EQ(ctx.venue.orders.size(), 1u);

        ctx.market_open = true;
        s.OnSessionOpen(ctx);
        ASSERT_EQ(ctx.venue.orders.size(), 2u);
        EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[1].type, OrderType::kMarket);
    }

    // 3. Partial buy at OnStop finishes incomplete entry and places resting
    // stop for the partial holding.
    {
        SqueezeBreakout s(p);
        FakeContext ctx;
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");
        s.OnSessionClosing(ctx, types::FromEpochSeconds(36000));

        types::Fill part = FillOf(Side::kBuy, "130", "0.2");
        part.order_id = "order-1";
        s.OnFill(ctx, part);
        s.OnStop(ctx);
        ASSERT_EQ(ctx.venue.orders.size(), 2u);
        EXPECT_EQ(ctx.venue.orders[1].type, OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[1].quantity, D("0.2"));
    }
}

TEST(SqueezeBreakoutTest, ClosedMarketEntryWaitsForOpenAndDropsIfCancelled) {
    SqueezeBreakout s(Params());
    FakeContext ctx;
    ctx.market_open = false;

    for (int i = 0; i < 7; ++i) {
        Feed(s, ctx, "100", "102", "98");
    }
    Feed(s, ctx, "130", "130", "100");  // signal while closed -> mDueSide=kBuy
    EXPECT_TRUE(ctx.venue.orders.empty());

    // Next bar before open is NOT a squeeze release -> drops queued buy.
    Feed(s, ctx, "130", "132", "128");
    ctx.market_open = true;
    s.OnSessionOpen(ctx);
    EXPECT_TRUE(ctx.venue.orders.empty());

    // Signal again while closed, and open immediately -> buys at open.
    ctx.market_open = false;
    for (int i = 0; i < 7; ++i) {
        Feed(s, ctx, "130", "132", "128");
    }
    Feed(s, ctx, "170", "170", "130");
    EXPECT_TRUE(ctx.venue.orders.empty());

    ctx.market_open = true;
    s.OnSessionOpen(ctx);
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
}

TEST(SqueezeBreakoutTest, EntryOverrideIntegratesWithFiltersAndRandomBaseline) {
    // 1. FixedEntries respects indicator warmup, trend_sma, and closing window.
    {
        auto p = Params();
        p.squeeze_bars = 2;
        p.trend_sma = 9;
        p.flatten_at_close = true;
        SqueezeBreakout s(p);
        FixedEntries always(true);
        ASSERT_TRUE(s.SetEntryOverride(&always));
        FakeContext ctx;

        // First 8 bars (< trend_sma = 9, and Keltner(..., back = 2) needs 9
        // bars): override not asked yet.
        for (int i = 0; i < 8; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        EXPECT_TRUE(always.signals.empty());

        // 9th bar closes at 95 (< SMA(9)): trend_sma blocks before override.
        Feed(s, ctx, "95", "101", "95");
        EXPECT_TRUE(always.signals.empty());

        // Inside closing window: override not asked.
        s.OnSessionClosing(ctx, types::FromEpochSeconds(36000));
        Feed(s, ctx, "105", "106", "100");
        EXPECT_TRUE(always.signals.empty());

        // Session opens, bar closes at 106 (> SMA(9), still inside Keltner so
        // real signal is false): override IS asked with signal=false and buys!
        s.OnSessionOpen(ctx);
        Feed(s, ctx, "106", "108", "104");
        EXPECT_EQ(always.signals, std::vector<bool>{false});
        ASSERT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);

        // Strategy's own midline exit still closes the position.
        s.OnFill(ctx, FillOf(Side::kBuy, "106"));
        Feed(s, ctx, "90", "106", "90");
        ASSERT_EQ(ctx.venue.orders.size(), 2u);
        EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
    }

    // 2. FixedEntries(false) suppresses a real squeeze-breakout signal.
    {
        SqueezeBreakout s(Params());
        FixedEntries never(false);
        ASSERT_TRUE(s.SetEntryOverride(&never));
        FakeContext ctx;
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");
        EXPECT_TRUE(ctx.venue.orders.empty());
        EXPECT_EQ(never.signals.back(), true);
    }

    // 3. End-to-end RunRandomBaseline integration.
    auto data = std::make_shared<backtest::ReplayDataSource>();
    data->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}});
    std::vector<types::Bar> bars;
    bars.reserve(45);
    const auto make_bar = [](std::int64_t h, const char* o, const char* hi,
                             const char* lo, const char* c) {
        types::Bar b;
        b.open_time = types::FromEpochSeconds(h * 3600);
        b.open = D(o);
        b.high = D(hi);
        b.low = D(lo);
        b.close = D(c);
        b.volume = D("10");
        return b;
    };
    for (int h = 0; h < 40; ++h) {
        bars.push_back(make_bar(h, "100", "102", "98", "100"));
    }
    bars.push_back(make_bar(40, "100", "102", "98", "100"));  // flat eligible
    bars.push_back(make_bar(41, "100", "130", "100", "130"));  // signal!
    bars.push_back(make_bar(42, "130", "135", "128", "134"));  // buys @ 130
    bars.push_back(make_bar(43, "134", "134", "98", "100"));   // midline sell
    bars.push_back(make_bar(44, "100", "102", "98", "100"));   // sells @ 100
    data->AddBars("BTC/USD", Timeframe::kH1, bars);

    backtest::BacktestOptions opts;
    opts.start = types::FromEpochSeconds(std::int64_t{40} * 3600);
    opts.end = types::FromEpochSeconds(std::int64_t{45} * 3600);
    opts.paper.initial_balances = {{"USD", D("10000")}};
    opts.paper.maker_fee_rate = D("0");
    opts.paper.taker_fee_rate = D("0");
    opts.paper.slippage = D("0");
    opts.equity_interval = std::chrono::milliseconds::zero();

    auto make_strat = [] {
        auto p = Params();
        p.quantity = D("1");
        return std::make_unique<SqueezeBreakout>(p);
    };
    backtest::EntryCounter counter;
    auto real_strat = make_strat();
    ASSERT_TRUE(real_strat->SetEntryOverride(&counter));
    auto real = backtest::RunBacktest(data, std::move(real_strat), opts);
    ASSERT_OK(real);
    ASSERT_OK(real->summary);
    EXPECT_EQ(real->fills.size(), 2u);
    EXPECT_GT(counter.Signals(), 0u);
    EXPECT_GT(counter.Eligible(), counter.Signals());

    const auto real_outcome = backtest::OutcomeOf(
        *real->summary, backtest::CountEntries(real->fills));
    auto baseline = backtest::RunRandomBaseline(
        data,
        [&]() -> types::Result<std::unique_ptr<strategy::Strategy>> {
            return make_strat();
        },
        opts, real_outcome, counter.Rate(), 5, 42);
    ASSERT_OK(baseline);
    EXPECT_EQ(baseline->runs.size(), 5u);
}

using OrderAck = types::OrderAcknowledgement;

class SyncCallbackVenue : public RecordingVenue {
   public:
    std::function<std::optional<OrderAck>(const types::OrderRequest&)> on_place;

    types::Result<OrderAck> PlaceOrder(
        const types::OrderRequest& req) override {
        if (on_place) {
            orders.push_back(req);
            if (auto ack = on_place(req)) {
                return *ack;
            }
            orders.pop_back();
        }
        return RecordingVenue::PlaceOrder(req);
    }
};

class SyncCallbackContext : public FakeContext {
   public:
    SyncCallbackContext() {
        cb_venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    }
    SyncCallbackVenue cb_venue;
    trading::TradingVenue& Venue() override { return cb_venue; }
};

TEST(SqueezeBreakoutTest,
     HandlesSynchronousStopFillsShiftedEntryPriceRefusedBuyAndClosedOpenStop) {
    auto p = Params();
    p.atr_stop = D("1");

    // 1. Synchronous stop fill inside SetStop (at entry) and inside
    // SyncStopAndApply (after an initial rejected stop) exits cleanly.
    {
        SqueezeBreakout s(p);
        SyncCallbackContext ctx;
        ctx.symbol_info =
            types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}};
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");
        ASSERT_EQ(ctx.cb_venue.orders.size(), 1u);

        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            if (req.type != OrderType::kStop) {
                return std::nullopt;
            }
            types::Fill stop_fill = FillOf(Side::kSell, "121.66");
            stop_fill.order_id = "stop-1";
            s.OnFill(ctx, stop_fill);
            return OrderAck{"stop-1", req.client_order_id, OrderState::kFilled,
                            types::FromEpochSeconds(0)};
        };
        types::Fill buy = FillOf(Side::kBuy, "130");
        buy.order_id = "order-1";
        s.OnFill(ctx, buy);
        ctx.cb_venue.on_place = nullptr;

        EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0"));

        // Next squeeze release enters fresh; reject initial stop, then have
        // SyncStopAndApply on the next bar fill synchronously.
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "130", "132", "128");
        }
        Feed(s, ctx, "170", "170", "130");
        ASSERT_EQ(ctx.cb_venue.orders.size(), 3u);

        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            if (req.type != OrderType::kStop) {
                return std::nullopt;
            }
            return OrderAck{"stop-rej", req.client_order_id,
                            OrderState::kRejected, types::FromEpochSeconds(0)};
        };
        types::Fill buy2 = FillOf(Side::kBuy, "170");
        buy2.order_id = "order-3";
        s.OnFill(ctx, buy2);
        EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0.5"));

        ctx.cb_venue.on_place =
            [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
            if (req.type != OrderType::kStop) {
                return std::nullopt;
            }
            types::Fill stop_fill = FillOf(Side::kSell, "158");
            stop_fill.order_id = "stop-2";
            s.OnFill(ctx, stop_fill);
            return OrderAck{"stop-2", req.client_order_id, OrderState::kFilled,
                            types::FromEpochSeconds(0)};
        };
        Feed(s, ctx, "172", "174", "170");  // above midline -> SyncStopAndApply
        ctx.cb_venue.on_place = nullptr;
        EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0"));
    }

    // 2. Subsequent buy fill while long shifts EntryPrice() and moves the
    // resting stop in OnFill.
    {
        SqueezeBreakout s(p);
        FakeContext ctx;
        ctx.symbol_info =
            types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}};
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");
        const auto kc0 = strategy::Keltner(ctx.bars, 6, 6, D("1.5"));
        ASSERT_TRUE(kc0.has_value());

        types::Fill buy = FillOf(Side::kBuy, "130", "0.5");
        buy.order_id = "order-1";
        s.OnFill(ctx, buy);
        ASSERT_EQ(ctx.venue.orders.size(), 2u);
        EXPECT_EQ(ctx.venue.orders[1].type, OrderType::kStop);

        // External buy of 0.5 @ 150 raises average EntryPrice() to 140.
        types::Fill add_buy = FillOf(Side::kBuy, "150", "0.5");
        add_buy.order_id = "ext-buy";
        s.OnFill(ctx, add_buy);
        const types::Decimal moved_stop =
            (D("140") - kc0->atr)
                .RoundToIncrement(D("0.01"), types::Rounding::kDown)
                .Normalized();
        EXPECT_EQ(ctx.venue.cancels,
                  (std::vector<std::string>{"order-2", "order-3"}));
        ASSERT_EQ(ctx.venue.orders.size(), 4u);
        EXPECT_EQ(ctx.venue.orders[3].type, OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[3].quantity, D("1"));
        EXPECT_EQ(ctx.venue.orders[3].stop_price, moved_stop);
    }

    // 3. Refused Buy clears mEntryAtr / mStopPrice so an unrelated buy does
    // not inherit a stale stop.
    {
        SqueezeBreakout s(p);
        FakeContext ctx;
        ctx.venue.reject_orders = true;
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");  // refused
        ctx.venue.reject_orders = false;

        types::Fill manual = FillOf(Side::kBuy, "130");
        manual.order_id = "manual-1";
        s.OnFill(ctx, manual);
        EXPECT_TRUE(ctx.venue.orders.empty());
        // Close at 120 (below old 121.66 stop, above bb.middle ~108.33): stays
        // in with no stale stop.
        Feed(s, ctx, "120", "131", "119");
        EXPECT_TRUE(ctx.venue.orders.empty());
    }

    // 4. Queued mDueSide == kBuy while closed + external buy before
    // OnSessionOpen does not double-buy and places the deferred stop at open.
    {
        SqueezeBreakout s(p);
        FakeContext ctx;
        ctx.market_open = false;
        ctx.symbol_info =
            types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}};
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");  // sets mDueSide=kBuy and mEntryAtr
        const auto kc0 = strategy::Keltner(ctx.bars, 6, 6, D("1.5"));
        ASSERT_TRUE(kc0.has_value());

        types::Fill ext = FillOf(Side::kBuy, "130");
        ext.order_id = "ext-open";
        s.OnFill(ctx, ext);  // enters while closed; stop deferred until open
        EXPECT_TRUE(ctx.venue.orders.empty());

        ctx.market_open = true;
        s.OnSessionOpen(ctx);
        const types::Decimal expected_stop =
            (D("130") - kc0->atr)
                .RoundToIncrement(D("0.01"), types::Rounding::kDown)
                .Normalized();
        ASSERT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(ctx.venue.orders[0].type, OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[0].stop_price, expected_stop);
    }
}

TEST(SqueezeBreakoutTest,
     PartialExternalSellStaysLongAndDefersCompetingExitAndStopDuringGateClose) {
    // 1. Without a stop (atr_stop = 0): external partial sell keeps the
    // strategy long in the remainder (no double-buy on a fresh release) and
    // exits only the remainder on a midline cross, then re-enters cleanly.
    {
        SqueezeBreakout s(Params());
        FakeContext ctx;
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");
        ASSERT_EQ(ctx.venue.orders.size(), 1u);

        types::Fill buy = FillOf(Side::kBuy, "130", "0.5");
        buy.order_id = "order-1";
        s.OnFill(ctx, buy);
        EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0.5"));

        types::Fill trim = FillOf(Side::kSell, "132", "0.2");
        trim.order_id = "manual-1";
        s.OnFill(ctx, trim);
        EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0.3"));

        // Another squeeze + upside release (gently rising closes stay above
        // bb0.middle) while still holding 0.3 does not buy a second 0.5.
        for (int price = 131; price <= 137; ++price) {
            const std::string c = std::to_string(price);
            const std::string hi = std::to_string(price + 5);
            const std::string lo = std::to_string(price - 5);
            Feed(s, ctx, c.c_str(), hi.c_str(), lo.c_str());
        }
        Feed(s, ctx, "180", "180", "137");
        const auto bb_rel = strategy::Bollinger(ctx.bars, 6, D("2"));
        const auto kc_rel = strategy::Keltner(ctx.bars, 6, 6, D("1.5"));
        ASSERT_TRUE(bb_rel.has_value());
        ASSERT_TRUE(kc_rel.has_value());
        EXPECT_GE(bb_rel->upper, kc_rel->upper);
        EXPECT_GT(ctx.bars.back().close, bb_rel->upper);
        EXPECT_EQ(ctx.venue.orders.size(), 1u);
        EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0.3"));

        // Midline pullback sells only the remaining 0.3, then re-enters 0.5.
        Feed(s, ctx, "120", "180", "119");
        ASSERT_EQ(ctx.venue.orders.size(), 2u);
        EXPECT_EQ(ctx.venue.orders[1].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[1].type, OrderType::kMarket);
        EXPECT_EQ(ctx.venue.orders[1].quantity, D("0.3"));

        types::Fill exit_fill = FillOf(Side::kSell, "120", "0.3");
        exit_fill.order_id = "order-2";
        s.OnFill(ctx, exit_fill);
        EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0"));

        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "120", "122", "118");
        }
        Feed(s, ctx, "160", "160", "120");
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].side, Side::kBuy);
        EXPECT_EQ(ctx.venue.orders[2].quantity, D("0.5"));
    }

    // 2. Real RiskGatedVenue multi-part close (with atr_stop = 1): gate
    // cancels the resting stop and places its market close; while active, both
    // stop replacement and midline market sells are deferred, and if the gate
    // close cancels partway, the owed exit finishes selling the remainder.
    {
        class ActiveRecordingVenue : public RecordingVenue {
           public:
            ActiveRecordingVenue() {
                cancel_result.emplace(trading::CancelOutcome::kCancelled);
            }
            types::Result<OrderAck> PlaceOrder(
                const types::OrderRequest& req) override {
                auto ack = RecordingVenue::PlaceOrder(req);
                if (ack && types::IsActive(ack->state)) {
                    types::OrderStatus st;
                    st.order_id = ack->order_id;
                    st.symbol = req.symbol;
                    st.side = req.side;
                    st.type = req.type;
                    st.quantity = req.quantity;
                    st.stop_price = req.stop_price;
                    st.state = ack->state;
                    order_states[ack->order_id] = st;
                    open_orders.push_back(st);
                }
                return ack;
            }
            types::Result<trading::CancelOutcome> CancelOrder(
                const std::string& order_id) override {
                std::erase_if(open_orders, [&](const types::OrderStatus& o) {
                    return o.order_id == order_id;
                });
                if (auto it = order_states.find(order_id);
                    it != order_states.end()) {
                    it->second.state = OrderState::kCancelled;
                }
                return RecordingVenue::CancelOrder(order_id);
            }
        };

        auto inner = std::make_shared<ActiveRecordingVenue>();
        trading::RiskLimits limits;
        limits.max_loss_per_position = D("10");
        limits.watch_interval = std::chrono::seconds(1);
        types::Timestamp now = types::FromEpochSeconds(std::int64_t{86400} * 5);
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
        ctx.symbol_info =
            types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}};

        auto p = Params();
        p.atr_stop = D("1");
        SqueezeBreakout s(p);

        gate.NoteReferencePrice("BTC/USD", D("100"));
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        gate.NoteReferencePrice("BTC/USD", D("130"));
        Feed(s, ctx, "130", "130", "100");
        ASSERT_EQ(inner->orders.size(), 1u);

        types::Fill buy = FillOf(Side::kBuy, "130", "0.5");
        buy.fill_id = "f-buy";
        buy.order_id = "order-1";
        buy.fee_asset = "USD";
        buy.time = now;
        inner->fills.push_back(buy);
        inner->order_states["order-1"].state = OrderState::kFilled;
        std::erase_if(inner->open_orders, [](const types::OrderStatus& o) {
            return o.order_id == "order-1";
        });
        inner->positions = {
            types::Position{"BTC/USD", D("0.5"), D("130"), D("0")}};
        s.OnFill(ctx, buy);
        ASSERT_EQ(inner->orders.size(), 2u);  // order-1 buy + order-2 kStop
        EXPECT_EQ(inner->orders[1].type, OrderType::kStop);

        // Unrealized loss (90 - 130) * 0.5 = -20 trips max_loss_per_position:
        // gate cancels order-2 and places order-3 market sell for 0.5.
        now += std::chrono::seconds(2);
        gate.NoteReferencePrice("BTC/USD", D("90"));
        EXPECT_TRUE(gate.ClosingPosition("BTC/USD"));
        ASSERT_EQ(inner->orders.size(), 3u);
        EXPECT_EQ(inner->orders[2].side, Side::kSell);
        EXPECT_EQ(inner->orders[2].type, OrderType::kMarket);
        EXPECT_EQ(inner->orders[2].quantity, D("0.5"));

        s.OnOrderUpdate(ctx, inner->order_states.at("order-2"));
        types::Fill gate_part = FillOf(Side::kSell, "90", "0.2");
        gate_part.fill_id = "f-gate-1";
        gate_part.order_id = "order-3";
        gate_part.fee_asset = "USD";
        gate_part.time = now;
        inner->fills.push_back(gate_part);
        inner->positions[0].quantity = D("0.3");
        inner->order_states["order-3"].state = OrderState::kPartiallyFilled;
        inner->order_states["order-3"].filled_quantity = D("0.2");
        s.OnFill(ctx, gate_part);
        EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0.3"));
        // Neither a replacement kStop nor a competing market sell goes out.
        EXPECT_EQ(inner->orders.size(), 3u);
        Feed(s, ctx, "90", "130", "89");  // <= bb0.middle while gate closing
        EXPECT_EQ(inner->orders.size(), 3u);

        // Gate close order-3 cancels partway with 0.3 still held: self-clears
        // ClosingPosition, and the deferred exit sells the remaining 0.3 even
        // after price rebounds above bb0.middle.
        inner->order_states["order-3"].state = OrderState::kCancelled;
        inner->open_orders.clear();
        now += std::chrono::seconds(2);
        gate.NoteReferencePrice("BTC/USD", D("140"));
        Feed(s, ctx, "140", "141", "90");
        ASSERT_EQ(inner->orders.size(), 4u);
        EXPECT_EQ(inner->orders[3].side, Side::kSell);
        EXPECT_EQ(inner->orders[3].type, OrderType::kMarket);
        EXPECT_EQ(inner->orders[3].quantity, D("0.3"));
    }

    // 3. When a gate close cancels partway with no exit signal owed, the next
    // calm bar restores the resting stop sized to the remaining 0.3 holding.
    {
        auto p = Params();
        p.atr_stop = D("1");
        SqueezeBreakout s(p);
        FakeContext ctx;
        ctx.symbol_info =
            types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}};
        for (int i = 0; i < 7; ++i) {
            Feed(s, ctx, "100", "102", "98");
        }
        Feed(s, ctx, "130", "130", "100");
        types::Fill buy = FillOf(Side::kBuy, "130", "0.5");
        buy.order_id = "order-1";
        s.OnFill(ctx, buy);
        ASSERT_EQ(ctx.venue.orders.size(), 2u);

        ctx.venue.closing_symbols.insert("BTC/USD");
        types::OrderStatus stop_cancelled;
        stop_cancelled.order_id = "order-2";
        stop_cancelled.symbol = "BTC/USD";
        stop_cancelled.side = Side::kSell;
        stop_cancelled.type = OrderType::kStop;
        stop_cancelled.state = OrderState::kCancelled;
        stop_cancelled.quantity = D("0.5");
        s.OnOrderUpdate(ctx, stop_cancelled);

        types::Fill gate_part = FillOf(Side::kSell, "131", "0.2");
        gate_part.order_id = "gate-1";
        s.OnFill(ctx, gate_part);
        Feed(s, ctx, "132", "133", "130");  // above midline while still closing
        EXPECT_EQ(ctx.venue.orders.size(), 2u);

        ctx.venue.closing_symbols.clear();
        Feed(s, ctx, "133", "134", "131");
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[2].quantity, D("0.3"));
    }
}

TEST(SqueezeBreakoutTest, TargetVolSizesSqueezeReleaseAndRespectsWarmup) {
    auto p = Params();
    p.quantity = D("0");  // uncapped
    p.target_vol = D("0.50");
    p.vol_bars = 200;  // exceeds default Keltner/BB warmup
    p.allocation = D("2000");

    SqueezeBreakout warm_check(p);
    EXPECT_EQ(warm_check.Needs().warmup_bars, 201u);

    p.vol_bars = 6;
    SqueezeBreakout s(p);
    FakeContext ctx;
    ctx.symbol_info =
        types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.01"), D("10")};
    ctx.venue.balances = {{"USD", D("10000"), D("10000"), D("0")}};

    for (int i = 0; i < 7; ++i) {
        Feed(s, ctx, "100", "102", "98");
    }
    // Squeeze release at close 130: sized dynamically from 2,000 allocation
    // (<= 0.99 * 2,000 / 130 = 15.23 BTC, rounded to 0.01 lot).
    Feed(s, ctx, "130", "130", "100");
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
    EXPECT_GT(ctx.venue.orders[0].quantity, D("0"));
    EXPECT_LE(ctx.venue.orders[0].quantity * D("130"), D("1980"));
}

}  // namespace
