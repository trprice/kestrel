#include "kestrel/strategy/momentum_rotation.hpp"

#include <gtest/gtest.h>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <map>
#include <memory>
#include <span>
#include <string>
#include <vector>

#include "kestrel/backtest/backtest.hpp"
#include "kestrel/backtest/replay_data_source.hpp"
#include "kestrel/config/configuration.hpp"
#include "kestrel/factory.hpp"
#include "kestrel/types/market_hours.hpp"
#include "strategy_fakes.hpp"
#include "test_helpers.hpp"

namespace kestrel::strategy {
namespace {

using backtest::ReplayDataSource;
using kestrel::testing::D;
using types::Side;
using types::Timeframe;

types::Timestamp Day(int d) {
    return types::FromEpochSeconds(std::int64_t{d} * 86400);
}

// Daily bars from closes, day 0 first, each opening at the close before it
// (as on a market that never closes); a null close leaves the day out.
std::vector<types::Bar> Daily(const std::vector<const char*>& closes) {
    std::vector<types::Bar> bars;
    for (std::size_t i = 0; i < closes.size(); ++i) {
        if (!closes[i]) {
            continue;
        }
        types::Bar bar;
        bar.open_time = Day(static_cast<int>(i));
        bar.close = D(closes[i]);
        bar.open = bars.empty() ? bar.close : bars.back().close;
        bar.high = std::max(bar.open, bar.close);
        bar.low = std::min(bar.open, bar.close);
        bars.push_back(bar);
    }
    return bars;
}

struct Series {
    const char* symbol;
    std::vector<const char*> closes;
};

std::shared_ptr<ReplayDataSource> Data(const std::vector<Series>& series) {
    auto data = std::make_shared<ReplayDataSource>();
    for (const auto& s : series) {
        data->AddBars(s.symbol, Timeframe::kD1, Daily(s.closes));
        data->SetSymbolInfo({s.symbol, D("0.01"), D("0.001"), D("0.001"), {}});
    }
    return data;
}

MomentumRotationParams Params() {
    MomentumRotationParams p;
    p.symbols = {"A/USD", "B/USD", "C/USD"};
    p.lookback_bars = 2;
    p.rebalance_bars = 1;
    p.top_n = 1;
    return p;
}

struct Trade {
    std::string symbol;
    Side side;
    types::Decimal price;
    types::Decimal quantity;
};

// `held`: coins the account holds at the start, beside 1000 USD.
std::vector<Trade> Rotate(
    const std::shared_ptr<ReplayDataSource>& data,
    MomentumRotationParams params, int end_day = 7,
    const std::map<std::string, types::Decimal>& held = {}) {
    backtest::BacktestOptions o;
    o.start = Day(3);
    o.end = Day(end_day);
    o.paper.initial_balances = {{"USD", D("1000")}};
    for (const auto& [asset, amount] : held) {
        o.paper.initial_balances[asset] = amount;
    }
    o.paper.slippage = D("0");
    o.paper.maker_fee_rate = D("0");
    o.paper.taker_fee_rate = D("0");
    auto result = backtest::RunBacktest(
        data, std::make_unique<MomentumRotation>(std::move(params)), o);
    EXPECT_TRUE(result.has_value()) << result.error().ToString();
    std::vector<Trade> trades;
    if (result) {
        for (const auto& fill : result->fills) {
            trades.push_back(
                {fill.symbol, fill.side, fill.price, fill.quantity});
        }
    }
    return trades;
}

// A rises steadily; B is flat, then jumps on day 4; C falls.
std::vector<Series> Rotating() {
    return {{"A/USD", {"10", "11", "12", "13", "14", "13", "12"}},
            {"B/USD", {"10", "10", "10", "10", "15", "18", "20"}},
            {"C/USD", {"10", "9", "8", "7", "6", "5", "4"}}};
}

// Day 3 ranks A first (13 / 11): bought at day 4's open, 13. Day 4 ranks B
// (15 / 10) over A: A is sold at day 5's open (14), and B bought once that
// sell is done, at its price then (15).
TEST(MomentumRotation, HoldsTheStrongestAndRotatesWhenItChanges) {
    const auto trades = Rotate(Data(Rotating()), Params());
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].symbol, "A/USD");
    EXPECT_EQ(trades[0].side, Side::kBuy);
    EXPECT_EQ(trades[0].price, D("13"));
    EXPECT_EQ(trades[1].symbol, "A/USD");
    EXPECT_EQ(trades[1].side, Side::kSell);
    EXPECT_EQ(trades[1].price, D("14"));
    EXPECT_EQ(trades[2].symbol, "B/USD");
    EXPECT_EQ(trades[2].side, Side::kBuy);
    EXPECT_EQ(trades[2].price, D("15"));
}

// The account holds 10 C. Adopted, C is ranked out on day 3 and sold at day
// 4's open (7) before A is bought; not adopted, it is never sold.
TEST(MomentumRotation, AdoptsTheCoinsTheAccountHolds) {
    auto params = Params();
    params.adopt_holdings = true;
    const auto trades = Rotate(Data(Rotating()), params, 7, {{"C", D("10")}});
    ASSERT_EQ(trades.size(), 4u);
    EXPECT_EQ(trades[0].symbol, "C/USD");
    EXPECT_EQ(trades[0].side, Side::kSell);
    EXPECT_EQ(trades[0].quantity, D("10"));
    EXPECT_EQ(trades[0].price, D("7"));
    EXPECT_EQ(trades[1].symbol, "A/USD");
    EXPECT_EQ(trades[1].side, Side::kBuy);

    const auto ignored =
        Rotate(Data(Rotating()), Params(), 7, {{"C", D("10")}});
    EXPECT_EQ(ignored.size(), 3u);
    EXPECT_TRUE(std::ranges::none_of(
        ignored, [](const Trade& t) { return t.symbol == "C/USD"; }));
}

// An adopted coin still in the top keeps its slot: A, held at the start, is
// not bought on day 3, and is sold whole when B overtakes it on day 4.
TEST(MomentumRotation, AnAdoptedCoinInTheTopKeepsItsSlot) {
    auto params = Params();
    params.adopt_holdings = true;
    const auto trades = Rotate(Data(Rotating()), params, 7, {{"A", D("10")}});
    ASSERT_EQ(trades.size(), 2u);
    EXPECT_EQ(trades[0].symbol, "A/USD");
    EXPECT_EQ(trades[0].side, Side::kSell);
    EXPECT_EQ(trades[0].quantity, D("10"));
    EXPECT_EQ(trades[0].price, D("14"));
    EXPECT_EQ(trades[1].symbol, "B/USD");
    EXPECT_EQ(trades[1].side, Side::kBuy);
    EXPECT_EQ(trades[1].price, D("15"));
}

TEST(MomentumRotation, SitsInCashWhenNothingRose) {
    const auto trades =
        Rotate(Data({{"A/USD", {"10", "9", "8", "7", "6", "5"}},
                     {"B/USD", {"10", "10", "10", "10", "10", "10"}},
                     {"C/USD", {"10", "9", "8", "7", "6", "5"}}}),
               Params(), 6);
    EXPECT_TRUE(trades.empty());
}

TEST(MomentumRotation, WithoutPositiveOnlyHoldsTheLeastBad) {
    auto params = Params();
    params.positive_only = false;
    const auto trades =
        Rotate(Data({{"A/USD", {"10", "9", "8", "7", "6", "5"}},
                     {"B/USD", {"10", "10", "10", "10", "10", "10"}},
                     {"C/USD", {"10", "9", "8", "7", "6", "5"}}}),
               params, 6);
    ASSERT_FALSE(trades.empty());
    EXPECT_EQ(trades[0].symbol, "B/USD");
}

// Rebalancing every 3 bars: day 3 buys A; days 4 and 5 are not rebalance
// days, so B's jump on day 4 is acted on only on day 6.
TEST(MomentumRotation, RebalancesOnlyEveryRebalanceBars) {
    auto params = Params();
    params.rebalance_bars = 3;
    const auto trades = Rotate(Data(Rotating()), params);
    ASSERT_EQ(trades.size(), 1u);  // day 6's rebalance trades after the end
    EXPECT_EQ(trades[0].symbol, "A/USD");
}

// C has no bar for day 3: the period is ranked when day 4's bars arrive,
// from the day 3 bars of A and B, and A is bought.
TEST(MomentumRotation, RanksAPeriodWithABarMissingOnTheNext) {
    auto series = Rotating();
    series[2].closes[3] = nullptr;
    const auto trades = Rotate(Data(series), Params(), 6);
    ASSERT_FALSE(trades.empty());
    EXPECT_EQ(trades[0].symbol, "A/USD");
    EXPECT_EQ(trades[0].side, Side::kBuy);
}

// Two slots of equity * 0.95 / 2 each: 475 USD at day 4's open.
TEST(MomentumRotation, SplitsEquityOverTheSlots) {
    auto params = Params();
    params.top_n = 2;
    params.positive_only = false;
    backtest::BacktestOptions o;
    o.start = Day(3);
    o.end = Day(5);
    o.paper.initial_balances = {{"USD", D("1000")}};
    o.paper.slippage = D("0");
    o.paper.maker_fee_rate = D("0");
    o.paper.taker_fee_rate = D("0");
    auto result = backtest::RunBacktest(
        Data(Rotating()), std::make_unique<MomentumRotation>(params), o);
    ASSERT_TRUE(result.has_value());
    ASSERT_EQ(result->fills.size(), 2u);
    for (const auto& fill : result->fills) {
        // Sized at day 3's close, filled at day 4's open.
        EXPECT_LE(fill.quantity * fill.price, D("550"));
        EXPECT_GE(fill.quantity * fill.price, D("400"));
    }
}

// A context over fixed daily bars and a RecordingVenue, for what a backtest
// cannot show: fees in the base asset, lost updates, fills after updates.
class FakeContext : public Context {
   public:
    types::Timestamp Now() const override { return Day(day); }
    trading::TradingVenue& Venue() override { return venue; }
    types::Result<types::SymbolInfo> SymbolInfo(
        const types::Symbol& symbol) override {
        return types::SymbolInfo{symbol, D("0.01"), D("0.001"), D("0.01"), {}};
    }
    std::span<const types::Bar> Bars(const types::Symbol& symbol,
                                     Timeframe) const override {
        // Up to the current day, as the runner's window would hold.
        const auto it = bars.find(symbol);
        if (it == bars.end()) {
            return {};
        }
        std::size_t n = 0;
        while (n < it->second.size() && it->second[n].open_time <= Day(day)) {
            ++n;
        }
        return std::span<const types::Bar>(it->second.data(), n);
    }
    // Bars for each symbol from closes; a null close leaves the day out.
    void Set(const std::vector<Series>& series) {
        for (const auto& s : series) {
            bars[s.symbol] = Daily(s.closes);
        }
    }
    // Delivers each symbol's bar for `d` (those it has).
    void Close(MomentumRotation& strategy, int d) {
        day = d;
        for (const auto& [symbol, series] : bars) {
            for (const auto& bar : series) {
                if (bar.open_time == Day(d)) {
                    strategy.OnBar(*this, symbol, Timeframe::kD1, bar);
                }
            }
        }
    }
    void Cash(const char* usd) {
        venue.balances = {{"USD", D(usd), D(usd), D("0")}};
    }

    const trading::PaperAccountState* ResumedAccount() const override {
        return resumed ? &*resumed : nullptr;
    }

    kestrel::testing::RecordingVenue venue;
    std::optional<trading::PaperAccountState> resumed;  // [paper] account
    std::map<types::Symbol, std::vector<types::Bar>> bars;
    int day = 0;
};

types::Fill FillOf(const std::string& order_id, const char* symbol, Side side,
                   const char* quantity, const char* price,
                   const char* fee = "0", const char* fee_asset = "USD") {
    types::Fill fill;
    fill.order_id = order_id;
    fill.symbol = symbol;
    fill.side = side;
    fill.quantity = D(quantity);
    fill.price = D(price);
    fill.fee = D(fee);
    fill.fee_asset = fee_asset;
    return fill;
}

types::OrderStatus Filled(const std::string& order_id, const char* symbol) {
    types::OrderStatus status;
    status.order_id = order_id;
    status.symbol = symbol;
    status.state = types::OrderState::kFilled;
    return status;
}

// What adopt_holdings takes over is what the runner's risk gate counts
// (Strategy::AdoptedPositions), and only with it set (MayAdopt).
TEST(MomentumRotation, ReportsWhatItAdoptsForTheRiskGate) {
    for (const bool adopt : {true, false}) {
        auto params = Params();
        params.adopt_holdings = adopt;
        MomentumRotation strategy(params);
        EXPECT_EQ(strategy.MayAdopt(), adopt);
        FakeContext context;
        context.venue.balances = {{"USD", D("1000"), D("1000"), D("0")},
                                  {"C", D("10"), D("8"), D("2")}};
        strategy.OnStart(context);
        if (adopt) {
            EXPECT_EQ(strategy.AdoptedPositions(),
                      (std::map<types::Symbol, types::Decimal>{
                          {"C/USD", D("8")}}));
        } else {
            EXPECT_TRUE(strategy.AdoptedPositions().empty());
        }
    }
}

// On a saved paper account what the last run bought is its own without
// adopt_holdings, and sold when it is ranked out.
TEST(MomentumRotation, TakesUpWhatASavedAccountHolds) {
    MomentumRotation strategy(Params());
    FakeContext context;
    context.Set(Rotating());
    context.day = 3;
    context.Cash("0");
    context.resumed.emplace();
    context.resumed->balances = {{"USD", D("0")}, {"A", D("4")}};
    context.resumed->positions = {{"A/USD", D("4"), D("100"), D("0")}};
    strategy.OnStart(context);
    EXPECT_TRUE(context.venue.orders.empty());
    context.Close(strategy, 4);  // B is first now
    ASSERT_EQ(context.venue.orders.size(), 1u);
    EXPECT_EQ(context.venue.orders[0].symbol, "A/USD");
    EXPECT_EQ(context.venue.orders[0].side, Side::kSell);
    EXPECT_EQ(context.venue.orders[0].quantity, D("4"));
}

// Days 0-6 of Rotating(), A first on days 2 and 3, B first from day 4.
struct Live {
    MomentumRotation strategy{Params()};
    FakeContext context;
    Live() {
        context.Set(Rotating());
        context.Cash("1000");
    }
    // Day 2 ranks A first: one market buy.
    const types::OrderRequest& BuyA() {
        context.Close(strategy, 2);
        EXPECT_EQ(context.venue.orders.size(), 1u);
        return context.venue.orders.back();
    }
};

// Binance.US takes a buy's fee in the coin: what is sold is what is left.
TEST(MomentumRotation, SellsWhatIsLeftAfterAFeeInTheCoin) {
    Live live;
    live.BuyA();
    live.strategy.OnFill(live.context, FillOf("order-1", "A/USD", Side::kBuy,
                                              "10", "12", "0.01", "A"));
    live.strategy.OnOrderUpdate(live.context, Filled("order-1", "A/USD"));
    live.context.Close(live.strategy, 4);  // B overtakes A
    ASSERT_EQ(live.context.venue.orders.size(), 2u);
    const auto& sell = live.context.venue.orders[1];
    EXPECT_EQ(sell.symbol, "A/USD");
    EXPECT_EQ(sell.side, Side::kSell);
    EXPECT_EQ(sell.quantity, D("9.99"));
}

// B is bought only once A's sell has filled and its fill has been seen,
// even when the sell's closing update comes before the fill.
TEST(MomentumRotation, BuysOnlyOnceTheSellsFillHasBeenSeen) {
    Live live;
    live.BuyA();
    live.strategy.OnFill(live.context,
                         FillOf("order-1", "A/USD", Side::kBuy, "10", "12"));
    live.strategy.OnOrderUpdate(live.context, Filled("order-1", "A/USD"));
    live.context.Close(live.strategy, 4);
    ASSERT_EQ(live.context.venue.orders.size(), 2u);  // the sell of A
    live.strategy.OnOrderUpdate(live.context, Filled("order-2", "A/USD"));
    EXPECT_EQ(live.context.venue.orders.size(), 2u);  // no buy yet
    live.context.Cash("1140");
    live.strategy.OnFill(live.context,
                         FillOf("order-2", "A/USD", Side::kSell, "10", "14"));
    ASSERT_EQ(live.context.venue.orders.size(), 3u);
    const auto& buy = live.context.venue.orders[2];
    EXPECT_EQ(buy.symbol, "B/USD");
    // Equity 1140 (cash only now) * 0.95 at B's close of 15.
    EXPECT_EQ(buy.quantity, D("72.2"));
}

// A rebalance skipped for a sell still out leaves the last one's buys
// queued: B is bought once the sell of A, still open on day 5, fills.
TEST(MomentumRotation, ARebalanceSkippedForASellStillOutKeepsItsBuys) {
    Live live;
    live.BuyA();
    live.strategy.OnFill(live.context,
                         FillOf("order-1", "A/USD", Side::kBuy, "10", "12"));
    live.strategy.OnOrderUpdate(live.context, Filled("order-1", "A/USD"));
    live.context.Close(live.strategy, 4);
    ASSERT_EQ(live.context.venue.orders.size(), 2u);  // the sell of A
    types::OrderStatus open;
    open.order_id = "order-2";
    open.state = types::OrderState::kNew;
    live.context.venue.order_states["order-2"] = open;
    live.context.Close(live.strategy, 5);  // skipped: the sell is out
    EXPECT_EQ(live.context.venue.orders.size(), 2u);
    live.context.Cash("1140");
    live.strategy.OnFill(live.context,
                         FillOf("order-2", "A/USD", Side::kSell, "10", "14"));
    ASSERT_EQ(live.context.venue.orders.size(), 3u);
    EXPECT_EQ(live.context.venue.orders[2].symbol, "B/USD");
}

// A held symbol without a bar for the ranked period is kept, not sold.
TEST(MomentumRotation, KeepsAHoldingThatCouldNotBeRanked) {
    auto series = Rotating();
    series[0].closes[4] = nullptr;  // A has no day 4 or 5: days 4 and 5
    series[0].closes[5] = nullptr;  // are ranked late without it, and day 6
    Live live;                      // has no bar 2 days before it
    live.context.Set(series);
    live.BuyA();
    live.strategy.OnFill(live.context,
                         FillOf("order-1", "A/USD", Side::kBuy, "10", "12"));
    live.strategy.OnOrderUpdate(live.context, Filled("order-1", "A/USD"));
    for (int d = 4; d <= 6; ++d) {
        live.context.Close(live.strategy, d);
    }
    // B ranks first each time, but A, unranked, keeps the one slot.
    EXPECT_EQ(live.context.venue.orders.size(), 1u);
}

// Dust left after a sell does not count as held: the symbol can be bought
// again.
TEST(MomentumRotation, DustDoesNotBlockBuyingAgain) {
    Live live;
    live.BuyA();
    live.strategy.OnFill(live.context,
                         FillOf("order-1", "A/USD", Side::kBuy, "10", "12"));
    live.strategy.OnOrderUpdate(live.context, Filled("order-1", "A/USD"));
    live.context.Close(live.strategy, 4);  // sell A for B
    live.strategy.OnFill(
        live.context, FillOf("order-2", "A/USD", Side::kSell, "9.995", "14"));
    live.strategy.OnOrderUpdate(live.context, Filled("order-2", "A/USD"));
    // 0.005 A is left, under the 0.01 minimum: B is bought, as if A were
    // gone.
    ASSERT_EQ(live.context.venue.orders.size(), 3u);
    EXPECT_EQ(live.context.venue.orders[2].symbol, "B/USD");
}

// An order whose closing update never came is checked with the venue, so
// the next rebalance is not skipped forever.
TEST(MomentumRotation, AsksTheVenueAboutAnOrderThatNeverClosed) {
    Live live;
    live.BuyA();  // order-1: no fill or update reaches the strategy
    live.context.venue.order_states["order-1"] = Filled("order-1", "A/USD");
    live.context.Close(live.strategy, 4);  // B first; A was never seen held
    ASSERT_EQ(live.context.venue.orders.size(), 2u);
    EXPECT_EQ(live.context.venue.orders[1].symbol, "B/USD");
    EXPECT_EQ(live.context.venue.orders[1].side, Side::kBuy);
}

// The venue's status of an order closed unnoticed counts what it filled;
// that order's fills, arriving later, are not counted again.
TEST(MomentumRotation, AFillOfAnOrderFoundClosedIsNotCountedTwice) {
    Live live;
    live.BuyA();
    auto status = Filled("order-1", "A/USD");
    status.filled_quantity = D("10");
    live.context.venue.order_states["order-1"] = status;
    live.context.Close(live.strategy, 4);  // B first: A, counted, is sold
    ASSERT_EQ(live.context.venue.orders.size(), 2u);
    EXPECT_EQ(live.context.venue.orders[1].symbol, "A/USD");
    EXPECT_EQ(live.context.venue.orders[1].side, Side::kSell);
    EXPECT_EQ(live.context.venue.orders[1].quantity, D("10"));

    live.strategy.OnFill(live.context,
                         FillOf("order-1", "A/USD", Side::kBuy, "10", "12"));
    live.strategy.OnOrderUpdate(live.context, Filled("order-2", "A/USD"));
    live.strategy.OnFill(live.context,
                         FillOf("order-2", "A/USD", Side::kSell, "10", "14"));
    // Flat in A, so B is bought.
    ASSERT_EQ(live.context.venue.orders.size(), 3u);
    EXPECT_EQ(live.context.venue.orders[2].symbol, "B/USD");
}

TEST(MomentumRotation, RefusesBadParameters) {
    auto bad = Params();
    bad.symbols = {"A/USD"};
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = Params();
    bad.symbols = {"A/USD", "B/USDT"};
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = Params();
    bad.top_n = 4;
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = Params();
    bad.lookback_bars = 0;
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = Params();
    bad.invest_fraction = D("1.5");
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = Params();
    bad.symbols = {"A/USD", "B/USD", "A/USD"};
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = Params();
    bad.timeframe = Timeframe::kMo1;
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    auto stocks = Params();
    stocks.symbols = {"AAPL", "MSFT"};
    EXPECT_NO_THROW(MomentumRotation{stocks});
    bad = stocks;
    bad.default_quote_asset.clear();
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = stocks;
    bad.symbols = {"AAPL", "B/USDT"};
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = stocks;
    bad.symbols = {"AAPL", "USD"};
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
    bad = Params();
    bad.allocation = D("-0.01");
    EXPECT_THROW(MomentumRotation{bad}, std::invalid_argument);
}

TEST(MomentumRotation,
     AllocationCapsBudgetExcludesSiblingLocksAndClampsAboveCap) {
    // 1. Account has 1000 USD, allocation = 400, invest_fraction = 0.95:
    // day 2 buys A/USD at 12 for at most 400 * 0.95 = 380 USD (31.666 units),
    // leaving over 600 USD untouched for sibling slots.
    auto budgeted_params = Params();
    budgeted_params.allocation = D("400");
    MomentumRotation budgeted(budgeted_params);
    FakeContext ctx;
    ctx.Set(Rotating());
    ctx.Cash("1000");
    ctx.Close(budgeted, 2);
    ASSERT_EQ(ctx.venue.orders.size(), 1u);
    EXPECT_EQ(ctx.venue.orders[0].symbol, "A/USD");
    EXPECT_EQ(ctx.venue.orders[0].side, Side::kBuy);
    EXPECT_EQ(ctx.venue.orders[0].quantity, D("31.666"));

    // 2. Holdings appreciating above allocation (top_n = 2, allocation = 400):
    // A/USD bought earlier appreciates to 500 (> 400) while 700 USD sits in
    // the account; when B/USD enters top 2 alongside kept A/USD, FreeCash == 0
    // prevents spending sibling cash on B/USD.
    auto two_slot = Params();
    two_slot.top_n = 2;
    two_slot.allocation = D("400");
    MomentumRotation kept_risen(two_slot);
    FakeContext risen_ctx;
    risen_ctx.Set({{"A/USD", {"10", "11", "12", "13", "50"}},
                   {"B/USD", {"10", "10", "10", "10", "15"}},
                   {"C/USD", {"10", "9", "8", "7", "6"}}});
    risen_ctx.Cash("1000");
    risen_ctx.Close(kept_risen, 2);  // only A has positive momentum -> buys A
    ASSERT_EQ(risen_ctx.venue.orders.size(), 1u);
    kept_risen.OnFill(risen_ctx,
                      FillOf("order-1", "A/USD", Side::kBuy, "15", "12"));
    kept_risen.OnOrderUpdate(risen_ctx, Filled("order-1", "A/USD"));
    risen_ctx.Cash("820");  // 1000 - 180
    // Day 4: A is at 50 (H = 15 x 50 = 750 > 400), B rises to 15 (top 2).
    risen_ctx.Close(kept_risen, 4);
    EXPECT_EQ(risen_ctx.venue.orders.size(), 1u);  // FreeCash == 0 -> no B buy

    // 3. Sibling locked cash (total 1000, available 300, locked 700) is
    // excluded for both allocation == 0 and allocation == 600 (> available).
    for (const char* alloc : {"0", "600"}) {
        auto p = Params();
        p.allocation = D(alloc);
        MomentumRotation shared(p);
        FakeContext shared_ctx;
        shared_ctx.Set(Rotating());
        shared_ctx.venue.balances = {{"USD", D("1000"), D("300"), D("700")}};
        shared_ctx.Close(shared, 2);
        ASSERT_EQ(shared_ctx.venue.orders.size(), 1u);
        // 300 * 0.95 = 285 USD at 12 -> 23.75 units (excludes locked 700).
        EXPECT_EQ(shared_ctx.venue.orders[0].quantity, D("23.75"));
    }

    // 4. End-to-end RunBacktest rotation with allocation = 400 on 1000 USD
    // account: initial buy and rotation re-entry both stay capped to ~380 USD.
    const auto trades = Rotate(Data(Rotating()), budgeted_params);
    ASSERT_EQ(trades.size(), 3u);
    EXPECT_EQ(trades[0].side, Side::kBuy);
    EXPECT_LE(trades[0].quantity * trades[0].price, D("420"));
    EXPECT_EQ(trades[2].symbol, "B/USD");
    EXPECT_EQ(trades[2].side, Side::kBuy);
    // After selling A at a profit, account cash exceeds 1000 USD, yet B is
    // still sized from allocation = 400 (~380 USD), not the 1000+ USD account.
    EXPECT_LE(trades[2].quantity * trades[2].price, D("381"));

    // 5. Realized losses shrink remaining allocation rather than refilling back
    // to 400 from the shared 1000 USD account, and exhausting 400 stops buying.
    auto loss_params = Params();
    loss_params.top_n = 1;
    loss_params.allocation = D("400");
    auto loss_data = Data(
        {{"A/USD", {"10", "10", "12", "20", "10", "10", "10", "10"}},
         {"B/USD", {"10", "10", "10", "10", "12", "1", "1", "1"}},
         {"C/USD", {"10", "10", "10", "10", "10", "12", "12", "12"}}});
    const auto loss_trades = Rotate(loss_data, loss_params, 8);
    // Day 3 buys A (~380 USD at 20 = 19 units); day 4 sells A at 10 (190 USD
    // loss -> remaining allocation = 210) and buys B with 0.95 * 210 = 199.5
    // USD (not 380 USD!). Day 5 sells B at 1 (~183 USD loss -> remaining ~27
    // USD) and buys C with only ~25.7 USD, leaving > 600 USD untouched.
    ASSERT_GE(loss_trades.size(), 4u);
    EXPECT_EQ(loss_trades[0].symbol, "A/USD");
    const types::Decimal first_buy =
        loss_trades[0].quantity * loss_trades[0].price;
    EXPECT_GE(first_buy, D("379"));
    EXPECT_LE(first_buy, D("381"));
    EXPECT_EQ(loss_trades[2].symbol, "B/USD");
    EXPECT_EQ(loss_trades[2].side, Side::kBuy);
    const types::Decimal second_buy =
        loss_trades[2].quantity * loss_trades[2].price;
    EXPECT_GE(second_buy, D("197.5"));
    EXPECT_LE(second_buy, D("201.5"));
    types::Decimal net_spent;
    for (const auto& f : loss_trades) {
        net_spent +=
            (f.side == Side::kBuy ? D("1") : D("-1")) * f.quantity * f.price;
    }
    EXPECT_LE(net_spent, D("400"));
}

// Consecutive US equity trading days starting at or after `first`.
std::vector<std::chrono::year_month_day> EquityDates(
    std::chrono::year_month_day first, std::size_t count) {
    const types::UsEquityCalendar calendar;
    std::vector<std::chrono::year_month_day> out;
    std::chrono::sys_days cur{first};
    while (out.size() < count) {
        const std::chrono::year_month_day ymd{cur};
        if (calendar.On(ymd)) {
            out.push_back(ymd);
        }
        cur += std::chrono::days(1);
    }
    return out;
}

types::Timestamp UtcDay(std::chrono::year_month_day date) {
    return types::Timestamp{std::chrono::sys_days{date}};
}

struct EquitySeries {
    const char* symbol;
    std::vector<const char*> closes;  // one per session; null skips the bar
};

std::shared_ptr<ReplayDataSource> EquityData(
    const std::vector<std::chrono::year_month_day>& dates,
    const std::vector<EquitySeries>& series) {
    auto data = std::make_shared<ReplayDataSource>();
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false));
    for (const auto& s : series) {
        std::vector<types::Bar> bars;
        for (std::size_t i = 0; i < s.closes.size() && i < dates.size(); ++i) {
            if (!s.closes[i]) {
                continue;
            }
            types::Bar bar;
            bar.open_time = UtcDay(dates[i]);
            bar.close = D(s.closes[i]);
            bar.open = bars.empty() ? bar.close : bars.back().close;
            bar.high = std::max(bar.open, bar.close);
            bar.low = std::min(bar.open, bar.close);
            bars.push_back(bar);
        }
        data->AddBars(s.symbol, Timeframe::kD1, std::move(bars));
        data->SetSymbolInfo({s.symbol, D("0.01"), D("0.001"), D("0.001"), {}});
    }
    return data;
}

std::vector<types::Fill> RunEquity(
    const std::shared_ptr<ReplayDataSource>& data,
    MomentumRotationParams params, types::Timestamp start, types::Timestamp end,
    const std::map<std::string, types::Decimal>& held = {}) {
    backtest::BacktestOptions o;
    o.start = start;
    o.end = end;
    o.paper.initial_balances = {{"USD", D("1000")}};
    for (const auto& [asset, amount] : held) {
        o.paper.initial_balances[asset] = amount;
    }
    o.paper.slippage = D("0");
    o.paper.maker_fee_rate = D("0");
    o.paper.taker_fee_rate = D("0");
    auto result = backtest::RunBacktest(
        data, std::make_unique<MomentumRotation>(std::move(params)), o);
    EXPECT_TRUE(result.has_value()) << result.error().ToString();
    return result ? result->fills : std::vector<types::Fill>{};
}

// Non-multiple-of-7 lookbacks (5, 10 and 20 sessions) on stock daily bars:
// subtracting `lookback_bars` 24-hour days lands on a weekend, but counting in
// bars ranks every stock and rotates at the next session's open.
TEST(MomentumRotation, CountsLookbackInBarsAcrossWeekendsOnStocks) {
    using namespace std::chrono_literals;
    const types::UsEquityCalendar cal;
    for (const std::size_t lookback : {5u, 10u, 20u}) {
        const std::size_t total = lookback + 12;
        const auto dates =
            EquityDates(2026y / std::chrono::February / 2, total);
        // Pick the first session after warmup whose calendar lookback (`date -
        // lookback` days) falls on a closed day (Saturday or Sunday).
        std::size_t idx = lookback + 2;
        while (idx + 3 < total) {
            const std::chrono::year_month_day by_calendar{
                std::chrono::sys_days{dates[idx]} -
                std::chrono::days(static_cast<int>(lookback))};
            if (!cal.On(by_calendar)) {
                break;
            }
            ++idx;
        }
        ASSERT_LT(idx + 3, total);

        std::vector<const char*> aapl(total, "10");
        std::vector<const char*> msft(total, "10");
        std::vector<const char*> goog(total, "9");
        // Session `idx`: AAPL is 12 / 10 (+20%), MSFT is 10 / 10.
        aapl[idx] = "12";
        aapl[idx + 1] = "12";
        aapl[idx + 2] = "12";
        // Session `idx + 1`: MSFT jumps to 15 (+50%), overtaking AAPL.
        msft[idx + 1] = "15";
        msft[idx + 2] = "15";

        MomentumRotationParams p;
        p.symbols = {"AAPL", "MSFT", "GOOG"};
        p.lookback_bars = lookback;
        p.rebalance_bars = 1;
        p.top_n = 1;

        const auto fills = RunEquity(
            EquityData(dates,
                       {{"AAPL", aapl}, {"MSFT", msft}, {"GOOG", goog}}),
            p, UtcDay(dates[idx]), UtcDay(dates[idx + 3]));
        const auto open1 = cal.On(dates[idx + 1]);
        const auto open2 = cal.On(dates[idx + 2]);
        ASSERT_TRUE(open1 && open2);
        ASSERT_EQ(fills.size(), 3u) << "lookback=" << lookback;
        EXPECT_EQ(fills[0].symbol, "AAPL");
        EXPECT_EQ(fills[0].side, Side::kBuy);
        EXPECT_EQ(fills[0].time, open1->open);
        EXPECT_EQ(fills[1].symbol, "AAPL");
        EXPECT_EQ(fills[1].side, Side::kSell);
        EXPECT_EQ(fills[2].symbol, "MSFT");
        EXPECT_EQ(fills[2].side, Side::kBuy);
        EXPECT_EQ(fills[2].time, open2->open);
    }
}

// Good Friday (2026-04-03) is closed. On Friday 2026-04-10, 7 calendar days
// back is Good Friday (no bars), and 5 trading sessions back is Thursday
// 2026-04-02 (skipping Good Friday and the weekend). AAPL doubled before
// 2026-04-02 and stayed flat from 2026-04-02 to 2026-04-10 (20 -> 20, 0%),
// while MSFT rose over those 5 sessions (10 -> 15, +50%), so MSFT wins.
TEST(MomentumRotation, RanksAcrossAMarketHolidayOnStocks) {
    using namespace std::chrono_literals;
    const types::UsEquityCalendar cal;
    ASSERT_FALSE(cal.On(2026y / std::chrono::April / 3));  // Good Friday
    // Sessions from 2026-03-24:
    //  0: Mar 24, 1: Mar 25, 2: Mar 26, 3: Mar 27, 4: Mar 30, 5: Mar 31,
    //  6: Apr 1,  7: Apr 2,  8: Apr 6,  9: Apr 7, 10: Apr 8, 11: Apr 9,
    // 12: Apr 10 (rebalance), 13: Apr 13 (Monday fill), 14: Apr 14.
    const auto dates = EquityDates(2026y / std::chrono::March / 24, 15);
    ASSERT_EQ(dates[7], 2026y / std::chrono::April / 2);
    ASSERT_EQ(dates[12], 2026y / std::chrono::April / 10);

    std::vector<const char*> aapl(15, "10");
    for (std::size_t i = 7; i < 15; ++i) {
        aapl[i] = "20";  // flat from Apr 2 onward
    }
    std::vector<const char*> msft(15, "10");
    msft[12] = "15";  // +50% from Apr 2 (session 7) to Apr 10 (session 12)
    msft[13] = "15";
    std::vector<const char*> goog(15, "9");

    MomentumRotationParams p;
    p.symbols = {"AAPL", "MSFT", "GOOG"};
    p.lookback_bars = 5;
    p.rebalance_bars = 1;
    p.top_n = 1;

    const auto fills = RunEquity(
        EquityData(dates, {{"AAPL", aapl}, {"MSFT", msft}, {"GOOG", goog}}), p,
        UtcDay(dates[12]), UtcDay(dates[14]));
    const auto mon_open = cal.On(dates[13]);
    ASSERT_TRUE(mon_open);
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_EQ(fills[0].symbol, "MSFT");
    EXPECT_EQ(fills[0].side, Side::kBuy);
    EXPECT_EQ(fills[0].time, mon_open->open);
}

// On a 24/7 market (crypto), the lookback is still found by exact time: when
// every symbol is missing the bar at `mRanked - lookback_bars * step`, it does
// not step back to an older bar and stretch the lookback.
TEST(MomentumRotation, KeepsExactTimeLookbackOnMarketsThatNeverClose) {
    auto p = Params();
    p.lookback_bars = 5;
    p.rebalance_bars = 2;  // rebalance only on Day 8
    // Day 8 looks back 5 days to Day 3, which is missing on all three pairs;
    // Days 0..2 are present (so each series has 7 warmup bars and 5 bars
    // before Day 8), but 24/7 time matching refuses to stretch to Day 2.
    const auto data = Data({{"A/USD",
                             {"10", "10", "10", nullptr, "11", "12", "13",
                              "14", "20", "21"}},
                            {"B/USD",
                             {"10", "10", "10", nullptr, "10", "10", "10",
                              "10", "15", "15"}},
                            {"C/USD",
                             {"10", "10", "10", nullptr, "9", "9", "9", "9",
                              "9", "9"}}});
    backtest::BacktestOptions o;
    o.start = Day(8);
    o.end = Day(10);
    o.paper.initial_balances = {{"USD", D("1000")}};
    auto result = backtest::RunBacktest(
        data, std::make_unique<MomentumRotation>(p), o);
    ASSERT_TRUE(result.has_value()) << result.error().ToString();
    EXPECT_TRUE(result->fills.empty());
}

// Intraday (30m) stock bars across a weekend: on Monday's second 30m bar
// (10:00-10:30 NY), 5 bars back is Friday's 14:30 bar (skipping Friday night
// and the weekend), and the rebalance trades immediately during Monday's
// open session.
TEST(MomentumRotation, CountsLookbackInBarsOnIntradayStockBars) {
    using namespace std::chrono_literals;
    const types::UsEquityCalendar cal;
    const auto fri = cal.On(2026y / std::chrono::March / 6);
    const auto mon = cal.On(2026y / std::chrono::March / 9);
    ASSERT_TRUE(fri && mon);

    auto data = std::make_shared<ReplayDataSource>();
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false));

    const auto step = std::chrono::minutes(30);
    std::vector<types::Timestamp> slots;
    for (auto t = fri->open; t < fri->close; t += step) {
        slots.push_back(t);  // 13 bars on Friday (indices 0..12)
    }
    for (auto t = mon->open; t < mon->close; t += step) {
        slots.push_back(t);  // 13 bars on Monday (indices 13..25)
    }
    // Index 14 is Monday 10:00 (closes 10:30); 5 bars back is index 9
    // (Friday 14:30).
    const auto make_bars = [&](std::size_t jump_at, const char* after) {
        std::vector<types::Bar> out;
        for (std::size_t i = 0; i < slots.size(); ++i) {
            types::Bar b;
            b.open_time = slots[i];
            b.close = i >= jump_at ? D(after) : D("10");
            b.open = out.empty() ? b.close : out.back().close;
            b.high = std::max(b.open, b.close);
            b.low = std::min(b.open, b.close);
            out.push_back(b);
        }
        return out;
    };
    // AAPL jumped before index 9 (flat 20 from index 9 to 14: 0%); MSFT jumps
    // at index 14 (10 -> 15 over [9, 14]: +50%).
    data->AddBars("AAPL", Timeframe::kM30, make_bars(5, "20"));
    data->AddBars("MSFT", Timeframe::kM30, make_bars(14, "15"));
    data->AddBars("GOOG", Timeframe::kM30, make_bars(26, "10"));
    for (const char* sym : {"AAPL", "MSFT", "GOOG"}) {
        data->SetSymbolInfo({sym, D("0.01"), D("0.001"), D("0.001"), {}});
    }

    MomentumRotationParams p;
    p.symbols = {"AAPL", "MSFT", "GOOG"};
    p.timeframe = Timeframe::kM30;
    p.lookback_bars = 5;
    p.rebalance_bars = 1;
    p.top_n = 1;

    // Replay from Monday 10:00 (`slots[14]`): warmup loads up to `slots[13]`,
    // so `slots[14]` is the first replayed period (`mPeriods == 0`, rebalances
    // at 10:30 when `slots[14]` closes, filled on `slots[15]`'s open).
    const auto fills = RunEquity(data, p, slots[14], slots[16]);
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_EQ(fills[0].symbol, "MSFT");
    EXPECT_EQ(fills[0].side, Side::kBuy);
    EXPECT_EQ(fills[0].time, slots[15]);
}

// Multi-symbol gap alignment on stocks: HALT traded on sessions 0..4 at $10,
// was halted on sessions 5..6 (missing session 5, the universe's 5-bar
// lookback start for session 10), and traded at $50 on sessions 7..10 (so
// HALT's warmup window holds 7 bars, and 5 of HALT's own bars back from
// session 10 lands on session 3 at $10 -> +400%). Anchoring `from` to the
// latest lookback bar across the universe (session 5) leaves HALT unranked so
// AAPL (+20%) is bought, and an adopted HALT keeps its slot rather than being
// sold.
TEST(MomentumRotation, DoesNotStretchAGappedStocksLookbackIntoEarlierSessions) {
    using namespace std::chrono_literals;
    const auto dates = EquityDates(2026y / std::chrono::March / 2, 13);

    std::vector<const char*> aapl(13, "10");
    aapl[10] = "12";  // +20% over [session 5, session 10]
    aapl[11] = "12";
    std::vector<const char*> msft(13, "10");
    msft[10] = "11";  // +10%
    msft[11] = "11";
    std::vector<const char*> goog(13, "9");
    std::vector<const char*> halt(13, "10");
    halt[5] = nullptr;  // halted across session 5..6
    halt[6] = nullptr;
    for (std::size_t i = 7; i < 13; ++i) {
        halt[i] = "50";  // 7 bars in window; 5 own bars back = session 3 ($10)
    }

    MomentumRotationParams p;
    p.symbols = {"AAPL", "MSFT", "GOOG", "HALT"};
    p.lookback_bars = 5;
    p.rebalance_bars = 1;
    p.top_n = 1;

    const auto data = EquityData(
        dates,
        {{"AAPL", aapl}, {"MSFT", msft}, {"GOOG", goog}, {"HALT", halt}});
    const auto fills = RunEquity(data, p, UtcDay(dates[10]), UtcDay(dates[12]));
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_EQ(fills[0].symbol, "AAPL");
    EXPECT_EQ(fills[0].side, Side::kBuy);

    // Adopted HALT (unranked at session 10) keeps its single slot and is not
    // sold.
    p.adopt_holdings = true;
    const auto kept = RunEquity(data, p, UtcDay(dates[10]), UtcDay(dates[12]),
                                {{"HALT", D("5")}});
    EXPECT_TRUE(kept.empty());
}

// An illiquid stock that missed a bar *inside* the lookback window (zero
// volume on session 4), while trading on both the universe's lookback start
// (session 2) and the ranked session (session 7), is still ranked over that
// exact [session 2, session 7] window rather than dropped or measured from
// session 1.
TEST(MomentumRotation, RanksAStockThatMissedABarInsideTheLookbackWindow) {
    using namespace std::chrono_literals;
    const auto dates = EquityDates(2026y / std::chrono::March / 2, 10);

    std::vector<const char*> aapl(10, "10");
    aapl[7] = "12";  // +20% over [2, 7]
    aapl[8] = "12";
    std::vector<const char*> msft(10, "10");
    msft[7] = "11";  // +10%
    msft[8] = "11";
    std::vector<const char*> illiq(10, "10");
    illiq[1] = "100";     // 5 of ILLIQ's own bars back would give -75%
    illiq[2] = "10";      // universe's lookback start (session 7 - 5 sessions)
    illiq[4] = nullptr;   // missed one session inside the window
    illiq[7] = "25";      // +150% over [2, 7]
    illiq[8] = "25";

    MomentumRotationParams p;
    p.symbols = {"AAPL", "MSFT", "ILLIQ"};
    p.lookback_bars = 5;
    p.rebalance_bars = 1;
    p.top_n = 1;

    const auto fills = RunEquity(
        EquityData(dates, {{"AAPL", aapl}, {"MSFT", msft}, {"ILLIQ", illiq}}),
        p, UtcDay(dates[7]), UtcDay(dates[9]));
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_EQ(fills[0].symbol, "ILLIQ");
    EXPECT_EQ(fills[0].side, Side::kBuy);
}

// `Needs().warmup_bars` (`lookback_bars + 2`) retains enough bars even when
// the very first period after warmup is ranked one bar late: GOOG misses
// `slots[7]`, so `slots[7]` completes on AAPL's `slots[8]` bar, after AAPL's
// 7-bar window has evicted `slots[0]` and `slots[1]` and holds `slots[2..8]`
// (`*at == lookback_bars`, with `slots[2]` at `bars[0]`).
TEST(MomentumRotation, WarmupWindowCoversAPeriodRankedOneBarLateOnStocks) {
    using namespace std::chrono_literals;
    const types::UsEquityCalendar cal;
    const auto mon = cal.On(2026y / std::chrono::March / 9);
    ASSERT_TRUE(mon);

    auto data = std::make_shared<ReplayDataSource>();
    data->SetHours(std::make_shared<types::MarketHours>(
        std::make_shared<types::UsEquityCalendar>(), false));

    const auto step = std::chrono::minutes(30);
    std::vector<types::Timestamp> slots;
    for (auto t = mon->open; t < mon->close; t += step) {
        slots.push_back(t);  // 13 bars: 09:30 .. 15:30
    }
    const auto make_bars = [&](const char* at_7, bool skip_7) {
        std::vector<types::Bar> out;
        for (std::size_t i = 0; i < slots.size(); ++i) {
            if (skip_7 && i == 7) {
                continue;
            }
            types::Bar b;
            b.open_time = slots[i];
            b.close = i >= 7 ? D(at_7) : D("10");
            b.open = out.empty() ? b.close : out.back().close;
            b.high = std::max(b.open, b.close);
            b.low = std::min(b.open, b.close);
            out.push_back(b);
        }
        return out;
    };
    data->AddBars("AAPL", Timeframe::kM30, make_bars("14", false));
    data->AddBars("MSFT", Timeframe::kM30, make_bars("11", false));
    data->AddBars("GOOG", Timeframe::kM30, make_bars("9", true));
    for (const char* sym : {"AAPL", "MSFT", "GOOG"}) {
        data->SetSymbolInfo({sym, D("0.01"), D("0.001"), D("0.001"), {}});
    }

    MomentumRotationParams p;
    p.symbols = {"AAPL", "MSFT", "GOOG"};
    p.timeframe = Timeframe::kM30;
    p.lookback_bars = 5;
    p.rebalance_bars = 2;  // rebalance on period 0 (`slots[7]`), skip 1
    p.top_n = 1;

    // At `slots[7]`, warmup loads the 7 bars `slots[0..6]`.
    const auto fills = RunEquity(data, p, slots[7], slots[10]);
    ASSERT_EQ(fills.size(), 1u);
    EXPECT_EQ(fills[0].symbol, "AAPL");
    EXPECT_EQ(fills[0].side, Side::kBuy);
    EXPECT_EQ(fills[0].time, slots[9]);
}

TEST(MomentumRotation, CreateStrategyBuildsAndTradesStockSymbols) {
    using namespace std::chrono_literals;
    config::LoadOptions opts;
    opts.getenv = [](const std::string&) -> std::optional<std::string> {
        return std::nullopt;
    };
    auto cfg = config::DatabentoConfiguration::Parse(
        "[general]\n"
        "provider = \"databento\"\n"
        "mode = \"paper\"\n"
        "symbols = [\"AAPL\", \"MSFT\", \"GOOG\"]\n"
        "[strategy]\n"
        "lookback_bars = 5\n"
        "rebalance_bars = 1\n"
        "top_n = 1\n",
        opts);
    ASSERT_OK(cfg);
    auto strategy = CreateStrategy("momentum_rotation", *cfg);
    ASSERT_OK(strategy);

    const auto dates = EquityDates(2026y / std::chrono::March / 2, 10);
    std::vector<const char*> aapl(10, "10");
    aapl[7] = "13";
    aapl[8] = "13";
    std::vector<const char*> msft(10, "10");
    std::vector<const char*> goog(10, "9");

    backtest::BacktestOptions o;
    o.start = UtcDay(dates[7]);
    o.end = UtcDay(dates[9]);
    o.paper.initial_balances = {{"USD", D("1000")}};
    o.paper.slippage = D("0");
    o.paper.maker_fee_rate = D("0");
    o.paper.taker_fee_rate = D("0");
    auto result = backtest::RunBacktest(
        EquityData(dates, {{"AAPL", aapl}, {"MSFT", msft}, {"GOOG", goog}}),
        std::move(*strategy), o);
    ASSERT_OK(result);
    ASSERT_EQ(result->fills.size(), 1u);
    EXPECT_EQ(result->fills[0].symbol, "AAPL");
    EXPECT_EQ(result->fills[0].side, Side::kBuy);
}

}  // namespace
}  // namespace kestrel::strategy
