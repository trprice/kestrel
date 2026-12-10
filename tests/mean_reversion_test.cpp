#include "kestrel/strategy/mean_reversion.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <string>
#include <vector>

#include "kestrel/backtest/backtest.hpp"
#include "kestrel/backtest/replay_data_source.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/strategy/patterns.hpp"
#include "kestrel/strategy/runner.hpp"
#include "kestrel/strategy/state_store.hpp"
#include "kestrel/trading/paper_trading_venue.hpp"
#include "kestrel/trading/risk_gate.hpp"
#include "kestrel/trading/session_gated_venue.hpp"
#include "error_lines.hpp"
#include "gate_close_fakes.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace {

using namespace kestrel;
using kestrel::testing::D;
using kestrel::testing::GateCloseDataSource;
using kestrel::testing::RecordingVenue;
using kestrel::testing::StagedMarginVenue;
using strategy::MeanReversion;
using strategy::MeanReversionParams;
using types::OrderState;
using types::OrderType;
using types::Side;
using types::Timeframe;

class MemoryStateStore : public strategy::StateStore {
   public:
    types::Result<std::optional<std::string>> Load(
        const std::string& key) override {
        if (fail_load) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        const auto it = entries.find(key);
        return it == entries.end() ? std::optional<std::string>{}
                                   : std::optional<std::string>{it->second};
    }

    types::Result<void> Save(const std::string& key,
                             const std::string& value) override {
        if (fail_save) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        entries[key] = value;
        ++saves;
        return {};
    }

    types::Result<void> Erase(const std::string& key) override {
        if (fail_erase) {
            return types::MakeError(types::ErrorCategory::kNetwork, "down");
        }
        entries.erase(key);
        ++erases;
        return {};
    }

    bool fail_load = false;
    bool fail_save = false;
    bool fail_erase = false;
    int saves = 0;
    int erases = 0;
    std::map<std::string, std::string> entries;
};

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
    strategy::StateStore* State() override { return state; }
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
        bars.push_back(bar);
        return bars.back();
    }

    RecordingVenue venue;
    std::vector<types::Bar> bars;
    std::optional<types::SymbolInfo> symbol_info;
    bool market_open = true;
    strategy::StateStore* state = nullptr;
    std::vector<types::OrderStatus> tracked_orders;
};

MeanReversionParams Params() {
    MeanReversionParams p;
    p.symbol = "BTC/USD";
    p.timeframe = Timeframe::kH1;
    p.rsi_period = 2;
    p.oversold = D("25");
    p.overbought = D("75");
    p.quantity = D("0.5");
    return p;
}

void Feed(MeanReversion& strategy, FakeContext& context, const char* close,
          const types::Symbol& symbol = "BTC/USD") {
    const types::Bar& bar = context.Add(close);
    strategy.OnBar(context, symbol, Timeframe::kH1, bar);
}

types::Fill FillOf(Side side, const char* price = "100") {
    types::Fill fill;
    fill.symbol = "BTC/USD";
    fill.side = side;
    fill.price = D(price);
    fill.quantity = D("0.5");
    return fill;
}

TEST(MeanReversionTest, RejectsBadParameters) {
    auto p = Params();
    p.quantity = D("0");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.rsi_period = 0;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.oversold = D("0");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.oversold = D("-5");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.oversold = D("100");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.oversold = D("100");
    p.overbought = D("0");
    p.exit_sma = 5;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.oversold = D("100");
    p.overbought = D("100");
    p.exit_sma = 5;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.oversold = D("75");
    p.overbought = D("75");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.oversold = D("25");
    p.overbought = D("20");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.overbought = D("-1");
    p.exit_sma = 5;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.overbought = D("100.01");
    p.exit_sma = 5;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.overbought = D("101");
    p.exit_sma = 5;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    // Turning overbought off requires at least one other exit.
    p = Params();
    p.overbought = D("0");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.overbought = D("100");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    for (const char* off : {"0", "100"}) {
        p = Params();
        p.overbought = D(off);
        p.exit_sma = 2;
        EXPECT_NO_THROW(MeanReversion{p});

        p = Params();
        p.overbought = D(off);
        p.atr_stop = D("1");
        EXPECT_NO_THROW(MeanReversion{p});

        p = Params();
        p.overbought = D(off);
        p.max_hold_bars = 1;
        EXPECT_NO_THROW(MeanReversion{p});

        p = Params();
        p.overbought = D(off);
        p.flatten_at_close = true;
        EXPECT_NO_THROW(MeanReversion{p});
    }

    p = Params();
    p.bollinger_period = 1;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.bollinger_width = D("0");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.atr_stop = D("-1");
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.atr_bars = 0;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.exit_sma = 1;  // the close itself
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);

    p = Params();
    p.trend_sma = 1;
    EXPECT_THROW(MeanReversion{p}, std::invalid_argument);
}

TEST(MeanReversionTest, ComputesWarmupBarsFromEnabledIndicators) {
    MeanReversion plain(Params());
    EXPECT_EQ(plain.Needs().symbols, std::vector<types::Symbol>{"BTC/USD"});
    EXPECT_EQ(plain.Needs().bar_timeframes,
              std::vector<Timeframe>{Timeframe::kH1});
    EXPECT_TRUE(plain.Needs().state);
    EXPECT_TRUE(plain.MayAdopt());
    EXPECT_EQ(plain.Needs().warmup_bars, 13u);  // 6 * 2 + 1

    auto trend = Params();
    trend.trend_sma = 200;
    EXPECT_EQ(MeanReversion(trend).Needs().warmup_bars, 200u);

    auto atr = Params();
    atr.atr_stop = D("2");
    atr.atr_bars = 14;
    EXPECT_EQ(MeanReversion(atr).Needs().warmup_bars, 85u);  // 6 * 14 + 1
}

TEST(MeanReversionTest, BuysWhenOversoldAndSellsWhenOverbought) {
    MeanReversion strategy(Params());
    FakeContext context;

    // Two consecutive drops drive 2-period RSI to 0 (<= 25): buy.
    Feed(strategy, context, "100");
    Feed(strategy, context, "95");
    EXPECT_EQ(context.venue.orders.size(), 0u);  // only 2 bars (< period + 1)

    Feed(strategy, context, "90");  // RSI(2) = 0 <= 25
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(context.venue.orders[0].quantity, D("0.5"));

    strategy.OnFill(context, FillOf(Side::kBuy, "90"));

    // Still low: stays long.
    Feed(strategy, context, "89");
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Sharp bounce drives RSI(2) above 75: sell.
    Feed(strategy, context, "100");
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

TEST(MeanReversionTest, BollingerBandFilterRequiresCloseAtOrBelowLowerBand) {
    auto p = Params();
    p.bollinger_period = 4;
    p.bollinger_width = D("1.5");
    MeanReversion strategy(p);
    FakeContext context;

    // Gentle dip: RSI(2) is 0, but close is not below the 1.5-sigma lower band.
    Feed(strategy, context, "100");
    Feed(strategy, context, "105");
    Feed(strategy, context, "100");
    Feed(strategy, context, "99");  // mean=101, std~2.35, lower~97.48
    EXPECT_EQ(context.venue.orders.size(), 0u);

    // Sharp plunge pierces the lower Bollinger band: buys.
    Feed(strategy, context, "85");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
}

TEST(MeanReversionTest, TrendSmaFilterBlocksEntryBelowLongTermTrend) {
    auto p = Params();
    p.trend_sma = 7;
    MeanReversion strategy(p);
    FakeContext context;

    // Downtrend: close 90 is below the 7-bar SMA (97.14), so no buy.
    for (const char* close : {"100", "100", "100", "100", "98", "95", "90"}) {
        Feed(strategy, context, close);
    }
    EXPECT_EQ(context.venue.orders.size(), 0u);

    // Uptrend pullback: SMA(7) = 82.86 < 90, and RSI(2) is 21.57 <= 25.
    FakeContext up_context;
    MeanReversion up_strategy(p);
    for (const char* close : {"10", "10", "120", "120", "120", "110", "90"}) {
        Feed(up_strategy, up_context, close);
    }
    ASSERT_EQ(up_context.venue.orders.size(), 1u);
    EXPECT_EQ(up_context.venue.orders[0].side, Side::kBuy);
}

TEST(MeanReversionTest, ExitSmaClosesPositionWhenPriceReclaimsShortMean) {
    auto p = Params();
    p.overbought = D("99");  // keep RSI exit out of the way
    p.exit_sma = 3;
    MeanReversion strategy(p);
    FakeContext context;

    Feed(strategy, context, "100");
    Feed(strategy, context, "95");
    Feed(strategy, context, "90");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy, "90"));

    // Next bar closes at 88: below 3-bar SMA (95 + 90 + 88) / 3 = 91.
    Feed(strategy, context, "88");
    EXPECT_EQ(context.venue.orders.size(), 1u);

    // Rebound to 91: reaches 3-bar SMA (90 + 88 + 91) / 3 = 89.67 -> exits.
    Feed(strategy, context, "91");
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

TEST(MeanReversionTest, AtrStopExitsWhenCloseBreaksStopLevel) {
    auto p = Params();
    p.atr_stop = D("2");
    p.atr_bars = 2;
    MeanReversion strategy(p);
    FakeContext context;

    context.Add("100", "102", "98");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("96", "98", "94");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("92", "94", "90");  // ATR(2) = 6, entry at 92 -> stop at 80
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].type, OrderType::kMarket);

    // Entry fill places resting sell-stop at 80.
    strategy.OnFill(context, FillOf(Side::kBuy, "92"));
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].stop_price, D("80"));

    // If the resting stop is rejected and price closes <= 80, falls back to a
    // market sell so the position is not left unprotected.
    types::OrderStatus rejected;
    rejected.order_id = "order-2";
    rejected.symbol = "BTC/USD";
    rejected.side = Side::kSell;
    rejected.type = OrderType::kStop;
    rejected.state = OrderState::kRejected;
    strategy.OnOrderUpdate(context, rejected);

    context.Add("79", "81", "78");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].type, OrderType::kMarket);
    EXPECT_EQ(context.venue.orders[2].side, Side::kSell);
}

TEST(MeanReversionTest, MaxHoldBarsAndFlattenAtCloseExitPosition) {
    auto p = Params();
    p.max_hold_bars = 2;
    p.flatten_at_close = true;
    MeanReversion strategy(p);
    FakeContext context;

    Feed(strategy, context, "100");
    Feed(strategy, context, "95");
    Feed(strategy, context, "90");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy, "90"));

    Feed(strategy, context, "89");  // bar 1 held
    EXPECT_EQ(context.venue.orders.size(), 1u);
    Feed(strategy, context, "88");  // bar 2 held -> max_hold_bars exit
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    strategy.OnFill(context, FillOf(Side::kSell, "88"));

    // Enter again and flatten before the session closes.
    Feed(strategy, context, "85");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    strategy.OnFill(context, FillOf(Side::kBuy, "85"));

    strategy.OnSessionClosing(context, types::FromEpochSeconds(36000));
    ASSERT_EQ(context.venue.orders.size(), 4u);
    EXPECT_EQ(context.venue.orders[3].side, Side::kSell);
}

TEST(MeanReversionTest, DefersOrderUntilSessionOpenAndDeductsBaseFee) {
    MeanReversion strategy(Params());
    FakeContext context;
    context.market_open = false;
    context.symbol_info =
        types::SymbolInfo{"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}};

    Feed(strategy, context, "100");
    Feed(strategy, context, "95");
    Feed(strategy, context, "90");
    EXPECT_EQ(context.venue.orders.size(), 0u);  // market closed

    context.market_open = true;
    strategy.OnSessionOpen(context);
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);

    types::Fill buy = FillOf(Side::kBuy, "90");
    buy.fee = D("0.005");
    buy.fee_asset = "BTC";
    strategy.OnFill(context, buy);  // held = 0.495, lot_size = 0.01 -> 0.49

    Feed(strategy, context, "110");
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.49"));
}

TEST(MeanReversionTest, AnEntryDueAtTheOpenIsDroppedWhenItsSignalGoes) {
    MeanReversion strategy(Params());
    FakeContext context;
    context.market_open = false;

    Feed(strategy, context, "100");
    Feed(strategy, context, "95");
    Feed(strategy, context, "90");   // oversold while closed: due at the open
    Feed(strategy, context, "110");  // RSI(2) back up: no longer oversold
    context.market_open = true;
    strategy.OnSessionOpen(context);
    EXPECT_EQ(context.venue.orders.size(), 0u);
}

TEST(MeanReversionTest, NoEntryWhileAnExitIsStillFilling) {
    MeanReversion strategy(Params());
    FakeContext context;

    Feed(strategy, context, "100");
    Feed(strategy, context, "95");
    Feed(strategy, context, "90");
    strategy.OnFill(context, FillOf(Side::kBuy, "90"));
    Feed(strategy, context, "89");
    Feed(strategy, context, "100");  // overbought: sells
    ASSERT_EQ(context.venue.orders.size(), 2u);

    types::Fill part = FillOf(Side::kSell, "100");
    part.order_id = "order-2";
    part.quantity = D("0.2");
    strategy.OnFill(context, part);
    Feed(strategy, context, "80");  // oversold again, but the sell is working
    Feed(strategy, context, "70");
    EXPECT_EQ(context.venue.orders.size(), 2u);

    part.quantity = D("0.3");
    strategy.OnFill(context, part);  // the sell is done
    Feed(strategy, context, "60");
    ASSERT_EQ(context.venue.orders.size(), 3u);
    EXPECT_EQ(context.venue.orders[2].side, Side::kBuy);
}

TEST(MeanReversionTest, TheStopIsSetFromTheAveragePricePaid) {
    auto p = Params();
    p.atr_stop = D("1");
    p.atr_bars = 2;
    MeanReversion strategy(p);
    FakeContext context;

    context.Add("100", "102", "98");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("96", "98", "94");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("92", "94", "90");  // ATR(2) = 6
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    ASSERT_EQ(context.venue.orders.size(), 1u);

    types::Fill part = FillOf(Side::kBuy, "90");
    part.order_id = "order-1";
    part.quantity = D("0.25");
    strategy.OnFill(context, part);
    EXPECT_EQ(context.venue.orders.size(), 1u);  // still filling order-1
    part.price = D("94");
    strategy.OnFill(context, part);  // average 92: resting stop placed at 86

    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].type, OrderType::kStop);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[1].quantity, D("0.5"));
    EXPECT_EQ(context.venue.orders[1].stop_price, D("86"));
}

TEST(MeanReversionTest, NoEntryWhenTheStopWouldBeAtOrUnderZero) {
    auto p = Params();
    p.atr_stop = D("20");
    p.atr_bars = 2;
    MeanReversion strategy(p);
    FakeContext context;

    context.Add("100", "102", "98");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("96", "98", "94");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("92", "94", "90");  // ATR(2) = 6: 20 ATRs under 92 is -28
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    EXPECT_EQ(context.venue.orders.size(), 0u);
}

TEST(MeanReversionTest, AStopFromAnEarlierSignalIsNotUsedForAnotherBuy) {
    auto p = Params();
    p.atr_stop = D("2");
    p.atr_bars = 2;
    MeanReversion strategy(p);
    FakeContext context;
    context.venue.reject_orders = true;  // the signal's buy is refused

    context.Add("100", "102", "98");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("96", "98", "94");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("92", "94", "90");  // signal: ATR 6, stop 80
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("120", "121", "119");  // no signal: its ATR and stop go
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());

    // Another order buys (bought by hand, say), then the price falls under
    // the old stop: no stop of this strategy's is set, so nothing is sold.
    context.venue.reject_orders = false;
    types::Fill other = FillOf(Side::kBuy, "119");
    other.order_id = "manual-1";
    strategy.OnFill(context, other);
    context.Add("79", "80", "78");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    EXPECT_TRUE(context.venue.orders.empty());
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

TEST(MeanReversionTest, AnEntryOverrideStandsInForTheSignal) {
    MeanReversion strategy(Params());
    FixedEntries always(true);
    ASSERT_TRUE(strategy.SetEntryOverride(&always));
    FakeContext context;

    // Rising closes: RSI(2) is 100, no signal, but the override enters.
    Feed(strategy, context, "100");
    Feed(strategy, context, "101");
    Feed(strategy, context, "102");
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(always.signals, std::vector<bool>{false});

    // The exit is still the strategy's own: overbought sells.
    strategy.OnFill(context, FillOf(Side::kBuy, "102"));
    Feed(strategy, context, "103");
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(always.signals.size(), 1u);  // not asked while long
}

TEST(MeanReversionTest, AnEntryOverrideCanRefuseTheSignal) {
    MeanReversion strategy(Params());
    FixedEntries never(false);
    ASSERT_TRUE(strategy.SetEntryOverride(&never));
    FakeContext context;
    Feed(strategy, context, "100");
    Feed(strategy, context, "95");
    Feed(strategy, context, "90");  // RSI(2) = 0: the signal
    EXPECT_EQ(context.venue.orders.size(), 0u);
    EXPECT_EQ(never.signals, std::vector<bool>{true});

    // Back to its own signal.
    ASSERT_TRUE(strategy.SetEntryOverride(nullptr));
    Feed(strategy, context, "85");
    ASSERT_EQ(context.venue.orders.size(), 1u);
}

TEST(MeanReversionTest, AnEntryOverrideIsNotAskedWhenTheFiltersFail) {
    auto p = Params();
    p.trend_sma = 7;
    MeanReversion strategy(p);
    FixedEntries always(true);
    ASSERT_TRUE(strategy.SetEntryOverride(&always));
    FakeContext context;
    // Under the 7-bar average throughout: the trend filter blocks every bar.
    for (const char* close : {"100", "100", "100", "100", "98", "95", "90"}) {
        Feed(strategy, context, close);
    }
    EXPECT_EQ(context.venue.orders.size(), 0u);
    EXPECT_TRUE(always.signals.empty());
}

TEST(MeanReversionTest, ARandomEntryTakesTheAtrStop) {
    auto p = Params();
    p.atr_stop = D("2");
    p.atr_bars = 2;
    MeanReversion strategy(p);
    FixedEntries always(true);
    ASSERT_TRUE(strategy.SetEntryOverride(&always));
    FakeContext context;
    context.Add("100", "101", "99");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("101", "102", "100");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    context.Add("102", "103", "101");  // ATR(2) = 2: the stop at 98
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    ASSERT_EQ(context.venue.orders.size(), 1u);
    strategy.OnFill(context, FillOf(Side::kBuy, "102"));
    // A close at the stop sells (RSI(2) is low too, but not overbought).
    context.Add("97", "102", "97");
    strategy.OnBar(context, "BTC/USD", Timeframe::kH1, context.bars.back());
    ASSERT_EQ(context.venue.orders.size(), 2u);
    EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
}

TEST(MeanReversionTest, RsiExitOffHoldsAtRsiOneHundredUntilConfiguredExit) {
    for (const char* off : {"0", "100"}) {
        // Pure gains (zero losses): RSI(2) is 100 on every bar held, yet the
        // position waits for max_hold_bars.
        auto p = Params();
        p.overbought = D(off);
        p.max_hold_bars = 3;
        MeanReversion strategy(p);
        FixedEntries always(true);
        ASSERT_TRUE(strategy.SetEntryOverride(&always));
        FakeContext context;

        Feed(strategy, context, "100");
        Feed(strategy, context, "101");
        Feed(strategy, context, "102");
        ASSERT_EQ(context.venue.orders.size(), 1u);
        strategy.OnFill(context, FillOf(Side::kBuy, "102"));

        Feed(strategy, context, "103");  // bar 1 held, RSI(2) == 100
        EXPECT_EQ(strategy::Rsi(context.bars, 2), D("100"));
        EXPECT_EQ(context.venue.orders.size(), 1u);

        Feed(strategy, context, "104");  // bar 2 held, RSI(2) == 100
        EXPECT_EQ(strategy::Rsi(context.bars, 2), D("100"));
        EXPECT_EQ(context.venue.orders.size(), 1u);

        Feed(strategy, context, "105");  // bar 3 held -> max_hold_bars sells
        ASSERT_EQ(context.venue.orders.size(), 2u);
        EXPECT_EQ(context.venue.orders[1].side, Side::kSell);
    }
}

TEST(MeanReversionTest, CreateStrategyWithOverboughtOffHoldsUntilExitSma) {
    config::LoadOptions no_env;
    no_env.getenv = [](const std::string&) -> std::optional<std::string> {
        return std::nullopt;
    };
    no_env.base_dir =
        std::filesystem::temp_directory_path() / "kestrel-no-such-dir";

    auto make = [&](const std::string& strategy_body)
        -> types::Result<std::unique_ptr<strategy::Strategy>> {
        const std::string toml =
            "[general]\nprovider='binanceus'\nmode='paper'\n"
            "symbols=['BTC/USD']\n[strategy]\nsymbol='BTC/USD'\n"
            "quantity='0.5'\n" +
            strategy_body;
        auto cfg = config::BinanceUSConfiguration::Parse(toml, no_env);
        if (!cfg) {
            ADD_FAILURE() << cfg.error().ToString();
            return std::unexpected(cfg.error());
        }
        return CreateStrategy("mean_reversion", *cfg);
    };

    EXPECT_FALSE(make("overbought=-1\nexit_sma=5\n").has_value());
    EXPECT_FALSE(make("overbought=101\nexit_sma=5\n").has_value());
    EXPECT_FALSE(make("oversold=30\noverbought=20\nexit_sma=5\n").has_value());
    EXPECT_FALSE(make("overbought=0\n").has_value());
    EXPECT_FALSE(make("overbought=100\n").has_value());
    EXPECT_TRUE(make("overbought=100\nexit_sma=5\n").has_value());

    // Connors RSI(2): rsi_period = 2, oversold = 10, overbought = 0,
    // exit_sma = 5, trend_sma = 200.
    auto connors = make(
        "timeframe='1d'\nrsi_period=2\noversold=10\noverbought=0\n"
        "exit_sma=5\ntrend_sma=200\n");
    ASSERT_OK(connors);
    FakeContext connors_ctx;
    auto feed_daily = [](strategy::Strategy& s, FakeContext& ctx,
                         const char* close) {
        const types::Bar& bar = ctx.Add(close);
        s.OnBar(ctx, "BTC/USD", Timeframe::kD1, bar);
    };
    for (int i = 0; i < 196; ++i) {
        feed_daily(**connors, connors_ctx, "100");
    }
    for (int i = 0; i < 4; ++i) {
        feed_daily(**connors, connors_ctx, "1000");
    }
    // Pullback to 120 (> SMA(200) = 118.1, RSI(2) ~ 6.01 <= 10): buys.
    feed_daily(**connors, connors_ctx, "120");
    const auto connors_entry_rsi = strategy::Rsi(connors_ctx.bars, 2);
    ASSERT_TRUE(connors_entry_rsi.has_value());
    EXPECT_LE(*connors_entry_rsi, D("10"));
    ASSERT_EQ(connors_ctx.venue.orders.size(), 1u);
    EXPECT_EQ(connors_ctx.venue.orders[0].side, Side::kBuy);
    (*connors)->OnFill(connors_ctx, FillOf(Side::kBuy, "120"));

    // Multi-bar rally below SMA(5) holds, then close >= SMA(5) sells.
    feed_daily(**connors, connors_ctx, "130");
    feed_daily(**connors, connors_ctx, "550");
    auto sma5 = strategy::Sma(connors_ctx.bars, 5);
    ASSERT_TRUE(sma5.has_value());
    EXPECT_LT(connors_ctx.bars.back().close, *sma5);
    EXPECT_EQ(connors_ctx.venue.orders.size(), 1u);

    feed_daily(**connors, connors_ctx, "560");
    sma5 = strategy::Sma(connors_ctx.bars, 5);
    ASSERT_TRUE(sma5.has_value());
    EXPECT_GE(connors_ctx.bars.back().close, *sma5);
    ASSERT_EQ(connors_ctx.venue.orders.size(), 2u);
    EXPECT_EQ(connors_ctx.venue.orders[1].side, Side::kSell);

    // Multi-bar rally driving RSI(2) == 100 while close < exit_sma holds until
    // close >= exit_sma.
    auto long_sma = make(
        "timeframe='1d'\nrsi_period=2\noversold=10\noverbought=0\n"
        "exit_sma=50\ntrend_sma=200\n");
    ASSERT_OK(long_sma);
    FakeContext rally_ctx;
    for (int i = 0; i < 150; ++i) {
        feed_daily(**long_sma, rally_ctx, "10");
    }
    for (int i = 0; i < 49; ++i) {
        feed_daily(**long_sma, rally_ctx, "1000");
    }
    feed_daily(**long_sma, rally_ctx, "300");  // > SMA(200), RSI(2) <= 10
    const auto rally_entry_rsi = strategy::Rsi(rally_ctx.bars, 2);
    ASSERT_TRUE(rally_entry_rsi.has_value());
    EXPECT_LE(*rally_entry_rsi, D("10"));
    ASSERT_EQ(rally_ctx.venue.orders.size(), 1u);
    (*long_sma)->OnFill(rally_ctx, FillOf(Side::kBuy, "300"));

    for (int price = 301; price <= 345; ++price) {
        const std::string text = std::to_string(price);
        feed_daily(**long_sma, rally_ctx, text.c_str());
    }
    EXPECT_EQ(strategy::Rsi(rally_ctx.bars, 2), D("100"));
    auto sma50 = strategy::Sma(rally_ctx.bars, 50);
    ASSERT_TRUE(sma50.has_value());
    EXPECT_LT(rally_ctx.bars.back().close, *sma50);
    EXPECT_EQ(rally_ctx.venue.orders.size(), 1u);

    feed_daily(**long_sma, rally_ctx, "400");  // >= SMA(50): exits
    sma50 = strategy::Sma(rally_ctx.bars, 50);
    ASSERT_TRUE(sma50.has_value());
    EXPECT_GE(rally_ctx.bars.back().close, *sma50);
    ASSERT_EQ(rally_ctx.venue.orders.size(), 2u);
    EXPECT_EQ(rally_ctx.venue.orders[1].side, Side::kSell);
}

TEST(MeanReversionTest,
     RestingStopTriggersIntraBarInBacktestWhenCloseRecovers) {
    auto data = std::make_shared<backtest::ReplayDataSource>();
    data->SetSymbolInfo({"BTC/USD", D("0.01"), D("0.01"), D("0.01"), {}});

    std::vector<types::Bar> bars;
    bars.reserve(19);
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
    for (int h = 0; h < 14; ++h) {
        bars.push_back(make_bar(h, "108", "114", "108", "108"));
    }
    bars.push_back(make_bar(14, "108", "108", "102", "104"));
    bars.push_back(make_bar(15, "104", "104", "98", "100"));  // signal, ATR=6
    bars.push_back(make_bar(16, "100", "101", "92", "98"));   // buys @ 100
    bars.push_back(make_bar(17, "98", "99", "84", "99"));     // hits stop @ 88
    bars.push_back(make_bar(18, "99", "100", "97", "99"));
    data->AddBars("BTC/USD", Timeframe::kH1, bars);

    auto p = Params();
    p.quantity = D("1");
    p.atr_stop = D("2");
    p.atr_bars = 2;

    backtest::BacktestOptions opts;
    opts.start = types::FromEpochSeconds(std::int64_t{15} * 3600);
    opts.end = types::FromEpochSeconds(std::int64_t{20} * 3600);
    opts.paper.initial_balances = {{"USD", D("10000")}};
    opts.paper.maker_fee_rate = D("0");
    opts.paper.taker_fee_rate = D("0");
    opts.paper.slippage = D("0");
    opts.paper.allow_short = false;

    auto res =
        backtest::RunBacktest(data, std::make_unique<MeanReversion>(p), opts);
    ASSERT_OK(res);
    ASSERT_EQ(res->fills.size(), 2u);
    EXPECT_EQ(res->fills[0].side, Side::kBuy);
    EXPECT_EQ(res->fills[0].price, D("100"));
    EXPECT_EQ(res->fills[1].side, Side::kSell);
    EXPECT_EQ(res->fills[1].price, D("88"));
}

TEST(MeanReversionTest,
     PersistsPositionAcrossRestartAdoptsOrReplacesStopAndFailsClosedOnErrors) {
    MemoryStateStore store;
    auto p = Params();
    p.quantity = D("1");
    p.atr_stop = D("2");
    p.atr_bars = 2;
    p.max_hold_bars = 2;

    // Run #1: enter 1 BTC @ 100 (stop @ 88) and hold 1 bar.
    {
        MeanReversion s1(p);
        FakeContext ctx1;
        ctx1.state = &store;
        s1.OnStart(ctx1);
        ctx1.Add("108", "114", "108");
        s1.OnBar(ctx1, "BTC/USD", Timeframe::kH1, ctx1.bars.back());
        ctx1.Add("104", "108", "102");
        s1.OnBar(ctx1, "BTC/USD", Timeframe::kH1, ctx1.bars.back());
        ctx1.Add("100", "104", "98");
        s1.OnBar(ctx1, "BTC/USD", Timeframe::kH1, ctx1.bars.back());
        types::Fill buy = FillOf(Side::kBuy, "100");
        buy.order_id = "order-1";
        buy.quantity = D("1");
        s1.OnFill(ctx1, buy);
        ctx1.Add("99", "101", "97");  // bars_held = 1
        s1.OnBar(ctx1, "BTC/USD", Timeframe::kH1, ctx1.bars.back());
    }
    ASSERT_TRUE(store.entries.contains("mean_reversion/BTC/USD"));

    // Transient StateStore::Load or GetBalances failure fails closed without
    // placing duplicate buys or erasing StateStore.
    {
        store.fail_load = true;
        MeanReversion bad_load(p);
        FakeContext ctx;
        ctx.state = &store;
        bad_load.OnStart(ctx);
        ctx.Add("108", "114", "108");
        bad_load.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        ctx.Add("104", "108", "102");
        bad_load.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        ctx.Add("100", "104", "98");
        bad_load.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        EXPECT_TRUE(ctx.venue.orders.empty());
        store.fail_load = false;

        MeanReversion bad_bal(p);
        FakeContext bctx;
        bctx.state = &store;
        bctx.venue.fail_balances = true;
        bad_bal.OnStart(bctx);
        bctx.Add("108", "114", "108");
        bad_bal.OnBar(bctx, "BTC/USD", Timeframe::kH1, bctx.bars.back());
        bctx.Add("104", "108", "102");
        bad_bal.OnBar(bctx, "BTC/USD", Timeframe::kH1, bctx.bars.back());
        bctx.Add("100", "104", "98");
        bad_bal.OnBar(bctx, "BTC/USD", Timeframe::kH1, bctx.bars.back());
        EXPECT_TRUE(bctx.venue.orders.empty());
        EXPECT_TRUE(store.entries.contains("mean_reversion/BTC/USD"));
    }

    // Run #2: wallet holds 5 BTC (4 pre-existing + 1 strategy) and a matching
    // open kStop -> clamps AdoptedPositions to 1 BTC, adopts stop, exits on
    // bar 2 (max_hold_bars = 2), and erases StateStore.
    {
        MeanReversion s2(p);
        FakeContext ctx2;
        ctx2.state = &store;
        ctx2.venue.balances = {types::Balance{"BTC", D("5"), D("5"), D("0")}};
        types::OrderStatus open_stop;
        open_stop.order_id = "prior-stop";
        open_stop.symbol = "BTC/USD";
        open_stop.side = Side::kSell;
        open_stop.type = OrderType::kStop;
        open_stop.state = OrderState::kNew;
        open_stop.quantity = D("1");
        open_stop.stop_price = D("88");
        ctx2.venue.open_orders = {open_stop};

        s2.OnStart(ctx2);
        EXPECT_EQ(s2.HeldPositions()->at("BTC/USD"), D("1"));
        EXPECT_EQ(s2.AdoptedPositions().at("BTC/USD"), D("1"));
        EXPECT_EQ(ctx2.tracked_orders.size(), 1u);
        EXPECT_TRUE(ctx2.venue.orders.empty());

        ctx2.Add("98", "100", "96");  // bars_held = 2 -> cancels stop & sells 1
        s2.OnBar(ctx2, "BTC/USD", Timeframe::kH1, ctx2.bars.back());
        EXPECT_EQ(ctx2.venue.cancels, std::vector<std::string>{"prior-stop"});
        ASSERT_EQ(ctx2.venue.orders.size(), 1u);
        EXPECT_EQ(ctx2.venue.orders[0].type, OrderType::kMarket);
        EXPECT_EQ(ctx2.venue.orders[0].quantity, D("1"));

        types::Fill sell = FillOf(Side::kSell, "98");
        sell.order_id = "order-1";
        sell.quantity = D("1");
        s2.OnFill(ctx2, sell);
        EXPECT_FALSE(store.entries.contains("mean_reversion/BTC/USD"));
    }

    // Corrupt JSON fails closed.
    store.entries["mean_reversion/BTC/USD"] = "{\"held\":\"-1\"}";
    MeanReversion corrupt(p);
    FakeContext cctx;
    cctx.state = &store;
    corrupt.OnStart(cctx);
    cctx.Add("108", "114", "108");
    corrupt.OnBar(cctx, "BTC/USD", Timeframe::kH1, cctx.bars.back());
    cctx.Add("104", "108", "102");
    corrupt.OnBar(cctx, "BTC/USD", Timeframe::kH1, cctx.bars.back());
    cctx.Add("100", "104", "98");
    corrupt.OnBar(cctx, "BTC/USD", Timeframe::kH1, cctx.bars.back());
    EXPECT_TRUE(cctx.venue.orders.empty());
}

TEST(MeanReversionTest,
     PreMarketRestartAndOnStopPartialBuyManageRestingStopAndState) {
    MemoryStateStore store;
    auto p = Params();
    p.quantity = D("1");
    p.atr_stop = D("2");
    p.atr_bars = 2;
    p.flatten_at_close = true;

    // 1. Partial buy at OnStop finishes entry, saves state, and places kStop.
    {
        MeanReversion s1(p);
        FakeContext ctx1;
        ctx1.state = &store;
        s1.OnStart(ctx1);
        ctx1.Add("108", "114", "108");
        s1.OnBar(ctx1, "BTC/USD", Timeframe::kH1, ctx1.bars.back());
        ctx1.Add("104", "108", "102");
        s1.OnBar(ctx1, "BTC/USD", Timeframe::kH1, ctx1.bars.back());
        ctx1.Add("100", "104", "98");
        s1.OnBar(ctx1, "BTC/USD", Timeframe::kH1, ctx1.bars.back());
        s1.OnSessionClosing(ctx1, types::FromEpochSeconds(36000));

        types::Fill half_buy = FillOf(Side::kBuy, "100");
        half_buy.order_id = "order-1";
        half_buy.quantity = D("0.4");
        s1.OnFill(ctx1, half_buy);
        s1.OnStop(ctx1);
        ASSERT_EQ(ctx1.venue.orders.size(), 2u);
        EXPECT_EQ(ctx1.venue.orders[1].type, OrderType::kStop);
        EXPECT_EQ(ctx1.venue.orders[1].quantity, D("0.4"));
        EXPECT_TRUE(store.entries.contains("mean_reversion/BTC/USD"));
    }

    // 2. Pre-market restart defers kStop until OnSessionOpen, then
    // OnSessionClosing cancels kStop before flattening at market.
    {
        MeanReversion s2(p);
        FakeContext ctx2;
        ctx2.state = &store;
        ctx2.market_open = false;
        ctx2.venue.balances = {
            types::Balance{"BTC", D("0.4"), D("0.4"), D("0")}};
        s2.OnStart(ctx2);
        EXPECT_EQ(s2.HeldPositions()->at("BTC/USD"), D("0.4"));
        EXPECT_TRUE(ctx2.venue.orders.empty());

        ctx2.market_open = true;
        s2.OnSessionOpen(ctx2);
        ASSERT_EQ(ctx2.venue.orders.size(), 1u);
        EXPECT_EQ(ctx2.venue.orders[0].type, OrderType::kStop);
        EXPECT_EQ(ctx2.venue.orders[0].quantity, D("0.4"));

        s2.OnSessionClosing(ctx2, types::FromEpochSeconds(36000));
        EXPECT_EQ(ctx2.venue.cancels, std::vector<std::string>{"order-1"});
        ASSERT_EQ(ctx2.venue.orders.size(), 2u);
        EXPECT_EQ(ctx2.venue.orders[1].type, OrderType::kMarket);
        EXPECT_EQ(ctx2.venue.orders[1].side, Side::kSell);
        EXPECT_EQ(ctx2.venue.orders[1].quantity, D("0.4"));
    }
}

TEST(MeanReversionTest,
     DoesNotPlaceStopDuringWorkingMarketOrderAndSizesToRemainder) {
    auto p = Params();
    p.quantity = D("1");
    p.atr_stop = D("2");
    p.atr_bars = 2;

    MeanReversion s(p);
    FakeContext ctx;
    s.OnStart(ctx);
    ctx.Add("108", "114", "108");
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    ctx.Add("104", "108", "102");
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    ctx.Add("100", "104", "98");
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    types::Fill buy = FillOf(Side::kBuy, "100");
    buy.order_id = "order-1";
    buy.quantity = D("1");
    s.OnFill(ctx, buy);
    ASSERT_EQ(ctx.venue.orders.size(), 2u);

    ctx.Add("114", "115", "99");  // overbought -> cancels order-2, sells 1 BTC
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    ASSERT_EQ(ctx.venue.orders.size(), 3u);
    EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kMarket);

    types::Fill ext_buy = FillOf(Side::kBuy, "100");
    ext_buy.order_id = "manual-buy";
    ext_buy.quantity = D("0.4");
    s.OnFill(ctx, ext_buy);
    EXPECT_EQ(ctx.venue.orders.size(), 3u);

    types::OrderStatus late_cancel;
    late_cancel.order_id = "order-2";
    late_cancel.symbol = "BTC/USD";
    late_cancel.side = Side::kSell;
    late_cancel.type = OrderType::kStop;
    late_cancel.state = OrderState::kCancelled;
    late_cancel.quantity = D("1");
    late_cancel.filled_quantity = D("0.1");
    ctx.venue.order_states["order-2"] = late_cancel;
    s.OnOrderUpdate(ctx, late_cancel);
    for (int i = 0; i < 3; ++i) {
        ctx.Add("115", "116", "114");
        s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    }
    EXPECT_EQ(ctx.venue.orders.size(), 3u);

    types::Fill mkt_sell = FillOf(Side::kSell, "114");
    mkt_sell.order_id = "order-3";
    mkt_sell.quantity = D("1");
    s.OnFill(ctx, mkt_sell);
    EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0.3"));
    ASSERT_EQ(ctx.venue.orders.size(), 4u);
    EXPECT_EQ(ctx.venue.orders[3].type, OrderType::kStop);
    EXPECT_EQ(ctx.venue.orders[3].quantity, D("0.3"));
}

using OrderAck = types::OrderAcknowledgement;

class SyncCallbackVenue : public RecordingVenue {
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

class SyncCallbackContext : public FakeContext {
   public:
    SyncCallbackContext() {
        cb_venue.cancel_result.emplace(trading::CancelOutcome::kCancelled);
    }
    SyncCallbackVenue cb_venue;
    trading::TradingVenue& Venue() override { return cb_venue; }
};

TEST(MeanReversionTest,
     SynchronousPartialBuyRefusalAndSellApplyOnceAndSessionOpenReconcilesStop) {
    MemoryStateStore store;
    auto p = Params();
    p.quantity = D("1");
    p.atr_stop = D("2");
    p.atr_bars = 2;

    MeanReversion s(p);
    SyncCallbackContext ctx;
    ctx.state = &store;
    s.OnStart(ctx);

    ctx.Add("108", "114", "108");
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    ctx.Add("104", "108", "102");
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());

    // 1. Synchronous partial buy fill (0.4 @ 95) + ClosedUnfilled ack enters
    // once: persists StateStore, updates stop to 95 - 2*6 = 83, places kStop.
    ctx.cb_venue.on_place =
        [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
        if (req.side != Side::kBuy || req.type != OrderType::kMarket)
            return std::nullopt;
        types::Fill part = FillOf(Side::kBuy, "95");
        part.order_id = "buy-1";
        part.quantity = D("0.4");
        s.OnFill(ctx, part);
        return OrderAck{"buy-1", req.client_order_id, OrderState::kCancelled,
                        types::FromEpochSeconds(0)};
    };
    ctx.Add("100", "104", "98");
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    ctx.cb_venue.on_place = nullptr;

    EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0.4"));
    EXPECT_EQ(store.saves, 1);
    ASSERT_TRUE(store.entries.contains("mean_reversion/BTC/USD"));
    ASSERT_EQ(ctx.cb_venue.orders.size(), 2u);
    EXPECT_EQ(ctx.cb_venue.orders[1].type, OrderType::kStop);
    EXPECT_EQ(ctx.cb_venue.orders[1].quantity, D("0.4"));
    EXPECT_EQ(ctx.cb_venue.orders[1].stop_price, D("83"));

    // 2. Synchronous full sell fill inside PlaceOrder(kSell) erases StateStore
    // once (no duplicate Apply(kExited)).
    store.erases = 0;
    ctx.cb_venue.on_place =
        [&](const types::OrderRequest& req) -> std::optional<OrderAck> {
        if (req.side != Side::kSell || req.type != OrderType::kMarket)
            return std::nullopt;
        types::Fill sell = FillOf(Side::kSell, "115");
        sell.order_id = "sell-1";
        sell.quantity = D("0.4");
        s.OnFill(ctx, sell);
        return OrderAck{"sell-1", req.client_order_id, OrderState::kFilled,
                        types::FromEpochSeconds(0)};
    };
    ctx.Add("115", "116", "100");
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    ctx.cb_venue.on_place = nullptr;

    EXPECT_EQ(s.HeldPositions()->at("BTC/USD"), D("0"));
    EXPECT_FALSE(store.entries.contains("mean_reversion/BTC/USD"));
    EXPECT_EQ(store.erases, 1);

    // 3. Unanswered stop followed by manual exit is reconciled and cancelled
    // by OnSessionOpen even before the next bar arrives.
    ctx.market_open = false;
    ctx.Add("105", "107", "103");
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
    ctx.Add("95", "97", "93");  // oversold while closed -> mDueSide = kBuy
    s.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());

    ctx.cb_venue.reject_category = types::ErrorCategory::kNetwork;
    types::Fill manual_buy = FillOf(Side::kBuy, "95");
    manual_buy.order_id = "ext-buy";
    manual_buy.quantity = D("1");
    ctx.market_open = true;
    s.OnFill(ctx, manual_buy);  // SyncStop gets kNetwork -> mUnansweredStop
    ctx.cb_venue.reject_category.reset();

    types::Fill manual_sell = FillOf(Side::kSell, "95");
    manual_sell.order_id = "ext-sell";
    manual_sell.quantity = D("1");
    s.OnFill(ctx, manual_sell);  // exits to flat while mUnansweredStop is set
    EXPECT_TRUE(s.BusyWithOrders());

    types::OrderStatus orphan;
    orphan.order_id = "orphan-stop";
    orphan.symbol = "BTC/USD";
    orphan.side = Side::kSell;
    orphan.type = OrderType::kStop;
    orphan.state = OrderState::kNew;
    orphan.quantity = D("1");
    orphan.stop_price = D("80");
    ctx.cb_venue.open_orders = {orphan};

    ctx.market_open = true;
    s.OnSessionOpen(ctx);
    EXPECT_FALSE(s.BusyWithOrders());
    EXPECT_EQ(ctx.cb_venue.cancels.back(), "orphan-stop");
}

TEST(MeanReversionTest,
     ManualTrimWithoutStopStaysLongPersistsAcrossRestartExitsAndReenters) {
    MemoryStateStore store;
    auto p = Params();  // atr_stop = 0
    p.quantity = D("1");

    // Run #1: enter 1.0 BTC, manual sell trims 0.4 -> stays long in 0.6,
    // updates StateStore, and ignores a fresh oversold entry signal.
    {
        MeanReversion s1(p);
        FakeContext ctx1;
        ctx1.state = &store;
        s1.OnStart(ctx1);
        Feed(s1, ctx1, "100");
        Feed(s1, ctx1, "95");
        Feed(s1, ctx1, "90");
        ASSERT_EQ(ctx1.venue.orders.size(), 1u);
        EXPECT_EQ(ctx1.venue.orders[0].quantity, D("1"));

        types::Fill buy = FillOf(Side::kBuy, "90");
        buy.order_id = "order-1";
        buy.quantity = D("1");
        s1.OnFill(ctx1, buy);
        ASSERT_TRUE(store.entries.contains("mean_reversion/BTC/USD"));

        types::Fill trim = FillOf(Side::kSell, "92");
        trim.order_id = "manual-1";
        trim.quantity = D("0.4");
        s1.OnFill(ctx1, trim);
        EXPECT_EQ(s1.HeldPositions()->at("BTC/USD"), D("0.6"));
        ASSERT_TRUE(store.entries.contains("mean_reversion/BTC/USD"));
        EXPECT_NE(
            store.entries.at("mean_reversion/BTC/USD").find("\"held\":\"0.6\""),
            std::string::npos);

        // Another oversold drop does NOT buy 1.0 on top of the 0.6 still held.
        Feed(s1, ctx1, "80");
        EXPECT_EQ(ctx1.venue.orders.size(), 1u);
        EXPECT_EQ(s1.HeldPositions()->at("BTC/USD"), D("0.6"));
    }

    // Run #2: restart restores 0.6 from StateStore, exits 0.6 on an overbought
    // signal (erasing StateStore), and cleanly re-enters 1.0 on the next drop.
    {
        MeanReversion s2(p);
        FakeContext ctx2;
        ctx2.state = &store;
        ctx2.venue.balances = {
            types::Balance{"BTC", D("0.6"), D("0.6"), D("0")}};
        s2.OnStart(ctx2);
        EXPECT_EQ(s2.HeldPositions()->at("BTC/USD"), D("0.6"));
        EXPECT_EQ(s2.AdoptedPositions().at("BTC/USD"), D("0.6"));
        EXPECT_TRUE(ctx2.venue.orders.empty());

        Feed(s2, ctx2, "90");
        Feed(s2, ctx2, "95");
        Feed(s2, ctx2, "105");  // overbought -> sells remaining 0.6
        ASSERT_EQ(ctx2.venue.orders.size(), 1u);
        EXPECT_EQ(ctx2.venue.orders[0].side, Side::kSell);
        EXPECT_EQ(ctx2.venue.orders[0].quantity, D("0.6"));

        types::Fill exit_fill = FillOf(Side::kSell, "105");
        exit_fill.order_id = "order-1";
        exit_fill.quantity = D("0.6");
        s2.OnFill(ctx2, exit_fill);
        EXPECT_EQ(s2.HeldPositions()->at("BTC/USD"), D("0"));
        EXPECT_FALSE(store.entries.contains("mean_reversion/BTC/USD"));

        // Subsequent oversold drop enters a fresh 1.0 BTC position.
        Feed(s2, ctx2, "95");
        Feed(s2, ctx2, "85");
        ASSERT_EQ(ctx2.venue.orders.size(), 2u);
        EXPECT_EQ(ctx2.venue.orders[1].side, Side::kBuy);
        EXPECT_EQ(ctx2.venue.orders[1].quantity, D("1"));
    }
}

TEST(MeanReversionTest,
     DefersExitAndStopDuringMultiPartGateCloseAndResumesIfStoppedPartway) {
    // 1. Without a stop: gate closes 1.0 in two fills (0.4 + 0.6) with an
    // overbought exit bar between the fills -> zero competing sell sent, state
    // tracks 0.6 between fills and erases on the final fill.
    {
        MemoryStateStore store;
        auto p = Params();
        p.quantity = D("1");
        MeanReversion strategy(p);
        FakeContext ctx;
        ctx.state = &store;
        strategy.OnStart(ctx);
        Feed(strategy, ctx, "100");
        Feed(strategy, ctx, "95");
        Feed(strategy, ctx, "90");
        ASSERT_EQ(ctx.venue.orders.size(), 1u);

        types::Fill buy = FillOf(Side::kBuy, "90");
        buy.order_id = "order-1";
        buy.quantity = D("1");
        strategy.OnFill(ctx, buy);

        ctx.venue.closing_symbols.insert("BTC/USD");
        types::Fill gate1 = FillOf(Side::kSell, "85");
        gate1.order_id = "gate-1";
        gate1.quantity = D("0.4");
        strategy.OnFill(ctx, gate1);
        EXPECT_EQ(strategy.HeldPositions()->at("BTC/USD"), D("0.6"));
        ASSERT_TRUE(store.entries.contains("mean_reversion/BTC/USD"));
        EXPECT_NE(
            store.entries.at("mean_reversion/BTC/USD").find("\"held\":\"0.6\""),
            std::string::npos);

        // Overbought bar while gate is still closing: deferred, no sell sent.
        Feed(strategy, ctx, "105");
        EXPECT_EQ(ctx.venue.orders.size(), 1u);

        types::Fill gate2 = gate1;
        gate2.quantity = D("0.6");
        strategy.OnFill(ctx, gate2);
        EXPECT_EQ(strategy.HeldPositions()->at("BTC/USD"), D("0"));
        EXPECT_FALSE(store.entries.contains("mean_reversion/BTC/USD"));

        // Next bar after gate close finishes does not fire a stale retry sell.
        ctx.venue.closing_symbols.clear();
        Feed(strategy, ctx, "106");
        EXPECT_EQ(ctx.venue.orders.size(), 1u);
    }

    // 2. With a resting stop (atr_stop = 2): gate cancels stop and fills 0.4;
    // neither replacement stop nor market sell is sent while ClosingPosition is
    // true, and once ClosingPosition clears, a calm bar puts the stop back for
    // 0.6 while an exit-owed bar sells 0.6.
    {
        MemoryStateStore store;
        auto p = Params();
        p.quantity = D("1");
        p.atr_stop = D("2");
        p.atr_bars = 2;
        MeanReversion strategy(p);
        FakeContext ctx;
        ctx.state = &store;
        strategy.OnStart(ctx);
        ctx.Add("108", "114", "108");
        strategy.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        ctx.Add("104", "108", "102");
        strategy.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        ctx.Add("100", "104", "98");
        strategy.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());

        types::Fill buy = FillOf(Side::kBuy, "100");
        buy.order_id = "order-1";
        buy.quantity = D("1");
        strategy.OnFill(ctx, buy);
        ASSERT_EQ(ctx.venue.orders.size(), 2u);  // buy + resting kStop @ 88

        ctx.venue.closing_symbols.insert("BTC/USD");
        types::OrderStatus stop_cancelled;
        stop_cancelled.order_id = "order-2";
        stop_cancelled.symbol = "BTC/USD";
        stop_cancelled.side = Side::kSell;
        stop_cancelled.type = OrderType::kStop;
        stop_cancelled.state = OrderState::kCancelled;
        stop_cancelled.quantity = D("1");
        strategy.OnOrderUpdate(ctx, stop_cancelled);

        types::Fill gate1 = FillOf(Side::kSell, "89");
        gate1.order_id = "gate-1";
        gate1.quantity = D("0.4");
        strategy.OnFill(ctx, gate1);
        EXPECT_EQ(ctx.venue.orders.size(), 2u);

        // Calm bar while gate close is still working: still no stop placed.
        ctx.Add("98", "100", "96");
        strategy.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        EXPECT_EQ(ctx.venue.orders.size(), 2u);

        // Gate close stops partway: next calm bar puts stop back for 0.6 @ 88.
        ctx.venue.closing_symbols.clear();
        ctx.Add("98", "100", "96");
        strategy.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        ASSERT_EQ(ctx.venue.orders.size(), 3u);
        EXPECT_EQ(ctx.venue.orders[2].type, OrderType::kStop);
        EXPECT_EQ(ctx.venue.orders[2].quantity, D("0.6"));
        EXPECT_EQ(ctx.venue.orders[2].stop_price, D("88"));

        // Gate starts another close, cancels order-3, an overbought bar defers
        // exit, and then the close cancels partway -> finishes selling 0.6.
        ctx.venue.closing_symbols.insert("BTC/USD");
        stop_cancelled.order_id = "order-3";
        stop_cancelled.quantity = D("0.6");
        strategy.OnOrderUpdate(ctx, stop_cancelled);
        ctx.Add("114", "115", "99");  // overbought while closing
        strategy.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        EXPECT_EQ(ctx.venue.orders.size(), 3u);

        ctx.venue.closing_symbols.clear();
        ctx.Add("100", "101", "99");  // not overbought, yet mExitDue finishes
        strategy.OnBar(ctx, "BTC/USD", Timeframe::kH1, ctx.bars.back());
        ASSERT_EQ(ctx.venue.orders.size(), 4u);
        EXPECT_EQ(ctx.venue.orders[3].type, OrderType::kMarket);
        EXPECT_EQ(ctx.venue.orders[3].side, Side::kSell);
        EXPECT_EQ(ctx.venue.orders[3].quantity, D("0.6"));
    }
}

TEST(MeanReversionTest,
     FullRunnerStackCoordinatesMultiPartGateCloseAndCancelledCloseRecovery) {
    // Tests BOTH max_loss_per_position and max_drawdown_close, BOTH with and
    // without a resting atr_stop, through the full Runner wrapper stack:
    // OrderTracker -> SessionGatedVenue -> RiskGatedVenue -> TimedVenue ->
    // short-enabled venue (so any competing sell would open a short!).
    for (const bool drawdown_mode : {false, true}) {
        for (const bool with_stop : {false, true}) {
            for (const bool cancel_partway : {false, true}) {
                kestrel::testing::ErrorLines errors;
                auto hours = std::make_shared<const types::MarketHours>(
                    std::make_shared<types::UsEquityCalendar>(), false);
                auto data = std::make_shared<GateCloseDataSource>(hours);

                const auto step = std::chrono::minutes(1);
                const auto open = *types::ParseIso8601("2026-01-07T14:30:00Z");
                auto wt = open;
                for (int i = 0; i < 4; ++i) {
                    types::Bar b;
                    b.open_time = wt;
                    b.open = D("108");
                    b.high = D("114");
                    b.low = D("108");
                    b.close = D("108");
                    b.volume = D("10");
                    data->history.push_back(b);
                    wt += step;
                }
                {
                    types::Bar b;
                    b.open_time = wt;
                    b.open = D("108");
                    b.high = D("108");
                    b.low = D("102");
                    b.close = D("104");
                    b.volume = D("10");
                    data->history.push_back(b);
                    wt += step;
                }

                types::Timestamp now = wt;
                auto venue = std::make_shared<StagedMarginVenue>();
                venue->clock = [&now] { return now; };
                auto state = std::make_shared<MemoryStateStore>();
                auto trade_log =
                    std::make_shared<kestrel::testing::FakeTradeLog>();

                MeanReversionParams p;
                p.symbol = "SPY";
                p.quantity = D("10");
                p.timeframe = Timeframe::kM1;
                p.rsi_period = 2;
                p.oversold = D("25");
                p.overbought = D("75");
                p.atr_stop = with_stop ? D("2") : D("0");
                p.atr_bars = 2;

                trading::RiskLimits risk;
                risk.shorts = true;  // margin account: over-selling shorts!
                risk.watch_interval = std::chrono::milliseconds::zero();
                if (drawdown_mode) {
                    risk.max_drawdown_close = D("90");
                } else {
                    risk.max_loss_per_position = D("90");
                }

                strategy::RunnerOptions ropts;
                ropts.risk = risk;
                ropts.state_store = state;
                ropts.trade_log = trade_log;  // enables TimedVenue wrapper!
                ropts.fill_poll_interval = std::chrono::milliseconds::zero();
                ropts.holdings_check_interval =
                    std::chrono::milliseconds::zero();

                auto strat_box = std::make_unique<MeanReversion>(p);
                const MeanReversion* strat = strat_box.get();
                strategy::Runner runner(data, venue, std::move(strat_box),
                                        ropts, [&now] { return now; });
                ASSERT_OK(runner.Begin());

                // Signal bar closes at 100 -> buys 10 SPY @ 100 (+ stop @ 88).
                now += step;
                venue->fill_price = D("100");
                types::Quote q;
                q.symbol = "SPY";
                q.venue = "gate-feed";
                q.received_time = now;
                q.bid = q.ask = q.last = D("100");
                data->quote_cb(q);
                types::Bar sig;
                sig.open_time = now - step;
                sig.open = D("104");
                sig.high = D("104");
                sig.low = D("98");
                sig.close = D("100");
                sig.volume = D("10");
                data->bar_cb("SPY", Timeframe::kM1, sig);
                runner.Drain();

                ASSERT_EQ(venue->HeldQuantity("SPY"), D("10"));
                ASSERT_EQ(venue->orders.size(), with_stop ? 2u : 1u);

                // Stage market sells so the gate's close fills in two parts!
                venue->stage_market_sells = true;
                now += std::chrono::seconds(20);
                q.received_time = now;
                q.bid = q.ask = q.last = D("90");  // loss 100 >= 90, > stop 88!
                data->quote_cb(q);
                runner.Drain();

                // Gate cancelled resting stop (if any) and placed close order.
                const std::size_t expected_after_gate = with_stop ? 3u : 2u;
                ASSERT_EQ(venue->orders.size(), expected_after_gate);
                const std::string gate_id =
                    "ord-" + std::to_string(expected_after_gate);
                EXPECT_TRUE(runner.RiskGate()->ClosingPosition("SPY"));

                // Part 1 (4 of 10 shares) fills on the gate's close order.
                now += std::chrono::seconds(5);
                venue->FillPart(gate_id, D("4"), D("90"));
                runner.Drain();
                EXPECT_EQ(strat->HeldPositions()->at("SPY"), D("6"));
                ASSERT_TRUE(state->entries.contains("mean_reversion/SPY"));
                EXPECT_NE(state->entries.at("mean_reversion/SPY")
                              .find("\"held\":\"6\""),
                          std::string::npos);

                // Rebound exit-signal bar arrives 35s later (40s < 60s window)
                // BEFORE part 2 of the gate close!
                now += std::chrono::seconds(35);
                types::Bar exit_bar;
                exit_bar.open_time = now - step;
                exit_bar.open = D("90");
                exit_bar.high = D("115");
                exit_bar.low = D("90");
                exit_bar.close = D("114");  // RSI >= 75 overbought!
                exit_bar.volume = D("10");
                data->bar_cb("SPY", Timeframe::kM1, exit_bar);
                runner.Drain();

                // Zero competing market sell and zero replacement stop sent!
                EXPECT_EQ(venue->orders.size(), expected_after_gate);
                EXPECT_EQ(venue->HeldQuantity("SPY"), D("6"));
                EXPECT_TRUE(runner.RiskGate()->ClosingPosition("SPY"));
                EXPECT_EQ(errors.Count(""), 0u);

                if (!cancel_partway) {
                    // Part 2 (6 of 10 shares) fills -> flat, no short, state
                    // erased!
                    now += std::chrono::seconds(1);
                    venue->FillPart(gate_id, D("6"), D("90"));
                    runner.Drain();
                    EXPECT_EQ(venue->HeldQuantity("SPY"), D("0"));
                    EXPECT_EQ(strat->HeldPositions()->at("SPY"), D("0"));
                    EXPECT_FALSE(state->entries.contains("mean_reversion/SPY"));
                    EXPECT_FALSE(runner.RiskGate()->ClosingPosition("SPY"));
                } else {
                    // Gate close cancels partway at +45s (< 60s timeout)
                    // leaving 6 shares; next bar finishes selling the remaining
                    // 6 shares cleanly to 0!
                    now += std::chrono::seconds(5);
                    venue->stage_market_sells = false;
                    venue->fill_price = D("113");
                    ASSERT_OK(venue->CancelOrder(gate_id));
                    runner.Drain();
                    EXPECT_FALSE(runner.RiskGate()->ClosingPosition("SPY"));

                    now += step - std::chrono::seconds(5);
                    types::Bar next_bar;
                    next_bar.open_time = now - step;
                    next_bar.open = D("114");
                    next_bar.high = D("114");
                    next_bar.low = D("112");
                    next_bar.close = D("113");
                    next_bar.volume = D("10");
                    data->bar_cb("SPY", Timeframe::kM1, next_bar);
                    runner.Drain();

                    ASSERT_EQ(venue->orders.size(), expected_after_gate + 1);
                    EXPECT_EQ(venue->orders.back().type, OrderType::kMarket);
                    EXPECT_EQ(venue->orders.back().side, Side::kSell);
                    EXPECT_EQ(venue->orders.back().quantity, D("6"));
                    EXPECT_EQ(venue->HeldQuantity("SPY"), D("0"));
                    EXPECT_EQ(strat->HeldPositions()->at("SPY"), D("0"));
                    EXPECT_FALSE(state->entries.contains("mean_reversion/SPY"));
                }
                EXPECT_EQ(errors.Count(""), 0u);
                runner.End();
            }
        }
    }

    // Pre-wrapped RiskGatedVenue (no ropts.risk, ropts.trade_log set, equity
    // hours set) exercises OrderTracker -> SessionGatedVenue -> TimedVenue ->
    // RiskGatedVenue::ClosingPosition directly inside Strategy::OnBar.
    {
        struct ProbeStrategy : strategy::Strategy {
            std::vector<bool> observed_closing;
            std::string_view Name() const override { return "probe"; }
            strategy::Requirements Needs() const override {
                strategy::Requirements r;
                r.symbols = {"SPY"};
                r.bar_timeframes = {Timeframe::kM1};
                r.warmup_bars = 1;
                return r;
            }
            void OnBar(strategy::Context& ctx, const types::Symbol& sym,
                       Timeframe, const types::Bar&) override {
                observed_closing.push_back(ctx.Venue().ClosingPosition(sym));
            }
        };

        auto hours = std::make_shared<const types::MarketHours>(
            std::make_shared<types::UsEquityCalendar>(), false);
        auto data = std::make_shared<GateCloseDataSource>(hours);
        const auto open = *types::ParseIso8601("2026-01-07T14:30:00Z");
        types::Bar w;
        w.open_time = open;
        w.open = w.high = w.low = w.close = D("100");
        w.volume = D("10");
        data->history.push_back(w);

        types::Timestamp now = open + std::chrono::minutes(1);
        auto raw_venue = std::make_shared<StagedMarginVenue>();
        raw_venue->clock = [&now] { return now; };
        raw_venue->positions = {types::Position{"SPY", D("10"), D("100"), {}}};
        raw_venue->stage_market_sells = true;

        trading::RiskLimits limits;
        limits.max_loss_per_position = D("50");
        limits.watch_interval = std::chrono::milliseconds::zero();
        auto pre_gate = std::make_shared<trading::RiskGatedVenue>(
            raw_venue, limits, [&now] { return now; }, hours);
        ASSERT_OK(pre_gate->ResetDailyBaseline());

        strategy::RunnerOptions ropts;
        ropts.trade_log = std::make_shared<kestrel::testing::FakeTradeLog>();
        ropts.fill_poll_interval = std::chrono::milliseconds::zero();
        ropts.holdings_check_interval = std::chrono::milliseconds::zero();

        auto probe_box = std::make_unique<ProbeStrategy>();
        const ProbeStrategy* probe = probe_box.get();
        strategy::Runner runner(data, pre_gate, std::move(probe_box), ropts,
                                [&now] { return now; });
        ASSERT_OK(runner.Begin());

        now += std::chrono::minutes(1);
        types::Bar b1 = w;
        b1.open_time = now - std::chrono::minutes(1);
        data->bar_cb("SPY", Timeframe::kM1, b1);
        runner.Drain();

        // Trigger active gate close -> context.Venue().ClosingPosition("SPY")
        // traverses OrderTracker -> SessionGatedVenue -> TimedVenue -> gate.
        now += std::chrono::seconds(10);
        types::Quote crash;
        crash.symbol = "SPY";
        crash.venue = "gate-feed";
        crash.received_time = now;
        crash.bid = crash.ask = crash.last = D("90");
        data->quote_cb(crash);
        runner.Drain();
        ASSERT_EQ(raw_venue->orders.size(), 1u);

        now += std::chrono::seconds(20);
        types::Bar b2 = w;
        b2.open_time = now - std::chrono::minutes(1);
        b2.close = D("95");
        data->bar_cb("SPY", Timeframe::kM1, b2);
        runner.Drain();

        raw_venue->FillPart("ord-1", D("10"), D("90"));
        runner.Drain();

        now += std::chrono::seconds(20);
        types::Bar b3 = b2;
        b3.open_time = now - std::chrono::minutes(1);
        data->bar_cb("SPY", Timeframe::kM1, b3);
        runner.Drain();
        runner.End();

        EXPECT_EQ(probe->observed_closing,
                  (std::vector<bool>{false, true, false}));
    }
}

TEST(MeanReversionTest,
     TargetVolSizesAtSessionOpenAndRestoredPositionShrinksAllocationOnLoss) {
    MeanReversionParams p;
    p.symbol = "SPY";
    p.timeframe = Timeframe::kD1;
    p.rsi_period = 2;
    p.oversold = D("25");
    p.overbought = D("0");
    p.exit_sma = 3;
    p.target_vol = D("0.20");
    p.vol_bars = 3;
    p.days_per_year = 252;
    p.allocation = D("1000");

    MemoryStateStore store;
    // Simulate a restart holding 4 shares bought at 200 (800 deployed of 1,000)
    // that subsequently exits at 150 (-200 loss -> 800 remaining allocation).
    store.entries["mean_reversion/SPY"] =
        "{\"held\":\"4\",\"entry_price\":\"200\",\"entry_atr\":\"0\","
        "\"stop_price\":\"0\",\"bars_held\":1}";

    MeanReversion strategy(p);
    FakeContext ctx;
    ctx.state = &store;
    ctx.symbol_info =
        types::SymbolInfo{"SPY", D("0.01"), D("1"), D("1"), D("1")};
    ctx.venue.positions = {{"SPY", D("4"), D("200"), {}}};
    ctx.venue.balances = {{"USD", D("10000"), D("10000"), D("0")}};

    strategy.OnStart(ctx);
    ASSERT_TRUE(strategy.HeldPositions().has_value());
    EXPECT_EQ(strategy.HeldPositions()->at("SPY"), D("4"));

    auto feed_daily = [&](const char* close) {
        types::Bar bar;
        bar.open_time = types::FromEpochSeconds(
            86400 * static_cast<std::int64_t>(ctx.bars.size()));
        bar.open = bar.high = bar.low = bar.close = D(close);
        ctx.bars.push_back(bar);
        strategy.OnBar(ctx, "SPY", Timeframe::kD1, ctx.bars.back());
    };

    // Market closed when daily bars close: rebound above 3-day SMA queues exit
    // for OnSessionOpen, which sells the 4 restored shares at 150 (-200 loss).
    ctx.market_open = false;
    feed_daily("140");
    feed_daily("145");
    feed_daily("150");  // 3-day SMA = 145 <= 150 -> due sell
    EXPECT_TRUE(ctx.venue.orders.empty());

    ctx.market_open = true;
    strategy.OnSessionOpen(ctx);
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.orders[0].side, Side::kSell);
    EXPECT_EQ(ctx.venue.orders[0].quantity, D("4"));
    types::Fill exit_fill;
    exit_fill.symbol = "SPY";
    exit_fill.order_id = "order-1";
    exit_fill.side = Side::kSell;
    exit_fill.quantity = D("4");
    exit_fill.price = D("150");
    strategy.OnFill(ctx, exit_fill);
    ctx.venue.positions.clear();

    // Pullback triggers RSI(2) <= 25 while market is closed; entry waits for
    // OnSessionOpen and sizes from 800 remaining allocation (not 1,000 or
    // 10,000), buying whole shares at close 100. Use target_vol high enough
    // to hit the 99% capital cap (0.99 * 800 = 792 -> 7 whole shares @ 100,
    // whereas unshrunk 1,000 would buy 9 shares and 10,000 would buy 99).
    p.target_vol = D("10");
    MeanReversion high_tv(p);
    store.entries["mean_reversion/SPY"] =
        "{\"held\":\"4\",\"entry_price\":\"200\",\"entry_atr\":\"0\","
        "\"stop_price\":\"0\",\"bars_held\":1}";
    FakeContext ctx2;
    ctx2.state = &store;
    ctx2.symbol_info = ctx.symbol_info;
    ctx2.venue.positions = {{"SPY", D("4"), D("200"), {}}};
    ctx2.venue.balances = {{"USD", D("10000"), D("10000"), D("0")}};
    high_tv.OnStart(ctx2);

    auto feed2 = [&](const char* close) {
        types::Bar bar;
        bar.open_time = types::FromEpochSeconds(
            86400 * static_cast<std::int64_t>(ctx2.bars.size()));
        bar.open = bar.high = bar.low = bar.close = D(close);
        ctx2.bars.push_back(bar);
        high_tv.OnBar(ctx2, "SPY", Timeframe::kD1, ctx2.bars.back());
    };
    ctx2.market_open = false;
    feed2("140");
    feed2("145");
    feed2("150");
    ctx2.market_open = true;
    high_tv.OnSessionOpen(ctx2);
    ASSERT_EQ(ctx2.venue.orders.size(), 1u);
    high_tv.OnFill(ctx2, exit_fill);
    ctx2.venue.positions.clear();

    ctx2.market_open = false;
    feed2("149");
    feed2("148");
    feed2("100");
    EXPECT_EQ(ctx2.venue.orders.size(), 1u);

    ctx2.market_open = true;
    high_tv.OnSessionOpen(ctx2);
    ASSERT_EQ(ctx2.venue.orders.size(), 2u);
    EXPECT_EQ(ctx2.venue.orders[1].side, Side::kBuy);
    // Exact check: remaining allocation = 800 -> 0.99 * 800 / 100 = 7.92 ->
    // 7 whole shares (proving restored position's -200 loss shrank 1000 -> 800,
    // and first run's high-vol sub-1-share dip was cleanly skipped as dust).
    EXPECT_EQ(ctx2.venue.orders[1].quantity, D("7"));

    // Also verify the original p (target_vol = 0.20) skips an entry whose sized
    // notional ($54.96 at $100/share = 0 shares) rounds under 1 share.
    ctx.market_open = false;
    feed_daily("149");
    feed_daily("148");
    feed_daily("100");
    ctx.market_open = true;
    strategy.OnSessionOpen(ctx);
    EXPECT_EQ(ctx.venue.orders.size(), 1u);
}

}  // namespace
